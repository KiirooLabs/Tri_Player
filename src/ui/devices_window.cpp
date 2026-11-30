/*
 * Tri_Player - Device management window.
 *
 * Draws the device cards and controls for scanning, selecting, connecting,
 * disconnecting, and monitoring Keon 2, PowerBlow, and PowerShot devices.
 * Also manages remembered device identities and startup auto-connect attempts.
 *
 * Notes:
 * - A remembered device is matched by its saved identity data; do not replace
 *   discovery results with a hardcoded advertised-name filter.
 * - Device operations are handed to worker logic so the UI remains responsive.
 */
#include "devices_window.h"

#include "imgui.h"
#include "ble/ble_backend.h"
#include "core/log.h"
#include "devices/keon2/keon2_engine.h"
#include "devices/powerblow/powerblow_engine.h"
#include "devices/powershot/powershot_engine.h"
#include "net/live_input.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <string>
#include <thread>
#include <mutex>
#include <vector>

namespace
{

    struct DeviceEntry
    {

        std::string name;
        std::string address;
        int rssi = 0;
        int backend_index = -1;
    };

    struct DeviceCardState
    {

        std::vector<DeviceEntry> devices;
        int selected = -1;
        bool scanning = false;
        std::string message = "Not connected";
    };

    struct RememberedDevice
    {

        std::string name;
        std::string address;
    };

    enum class DeviceKind { PowerBlow, PowerShot, Keon2 };
    enum class AutoConnectStage { Idle, PowerBlow, PowerShot, Keon2, Complete };
    enum class DeviceOperationType { Connect, Disconnect };

    struct DeviceOperation
    {

        DeviceKind kind = DeviceKind::PowerBlow;
        DeviceOperationType type = DeviceOperationType::Connect;
        int backend_index = -1;
        DeviceEntry device;
        bool auto_connect = false;
    };

    struct DeviceOperationResult
    {

        DeviceOperation operation;
        bool success = false;
        char error[200] = {};
    };

    DeviceCardState g_keon;
    DeviceCardState g_powerblow;
    DeviceCardState g_powershot;

    bool g_initialized = false;
    bool g_keon_ble_initialized = false;
    enum class AuxScanOwner { None, PowerBlow, PowerShot };

    AuxScanOwner g_aux_scan_owner = AuxScanOwner::None;

    int g_manual_position = 100;
    int g_max_intensity = 100;

    RememberedDevice g_remembered[3];
    AutoConnectStage g_auto_connect_stage = AutoConnectStage::Idle;
    std::chrono::steady_clock::time_point g_auto_connect_deadline;
    std::mutex g_operation_mutex;
    std::condition_variable g_operation_cv;
    std::thread g_operation_thread;
    DeviceOperation g_pending_operation;
    DeviceOperationResult g_operation_result;

    bool g_operation_queued = false;
    bool g_operation_running = false;
    bool g_operation_result_ready = false;
    bool g_operation_shutdown = false;
    bool g_keon_connected = false;
    bool g_powershot_debug_overlay_enabled = false;

    int remembered_index(DeviceKind kind)
    {

        return static_cast<int>(kind);
    }

    std::filesystem::path device_settings_path(void)
    {

        const char* base = nullptr;
    #ifdef _WIN32
        base = std::getenv("APPDATA");
    #else
        base = std::getenv("XDG_CONFIG_HOME");

        if (!base || !*base)
        {

            const char* home = std::getenv("HOME");

            if (home && *home)
            {

                return std::filesystem::path(home) / ".config" / "Tri_Player" / "devices.ini";
            }
        }
    #endif
        if (base && *base)
        {

            return std::filesystem::path(base) / "Tri_Player" / "devices.ini";
        }

        return std::filesystem::current_path() / "devices.ini";
    }

    void load_remembered_devices(void)
    {
        std::ifstream file(device_settings_path());
        std::string key;
        std::string name;
        std::string address;

        while (file >> key >> std::quoted(name) >> std::quoted(address))
        {

            DeviceKind kind;

            if (key == "PowerBlow") kind = DeviceKind::PowerBlow;
            else if (key == "PowerShot") kind = DeviceKind::PowerShot;
            else if (key == "Keon2") kind = DeviceKind::Keon2;
            else continue;

            g_remembered[remembered_index(kind)] = {name, address};
        }
    }

    void save_remembered_devices(void)
    {

        const std::filesystem::path path = device_settings_path();

        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream file(path, std::ios::trunc);

        if (!file) return;
        const char* keys[] = {"PowerBlow", "PowerShot", "Keon2"};
        for (int i = 0; i < 3; ++i)
        {

            if (!g_remembered[i].name.empty())
            {

                file << keys[i] << ' ' << std::quoted(g_remembered[i].name)
                    << ' ' << std::quoted(g_remembered[i].address) << '\n';
            }
        }
    }

    void remember_device(DeviceKind kind, const DeviceEntry& device)
    {

        g_remembered[remembered_index(kind)] = {device.name, device.address};
        save_remembered_devices();
    }

    bool matches_remembered_device(DeviceKind kind, const DeviceEntry& device)
    {

        const RememberedDevice& remembered = g_remembered[remembered_index(kind)];
        if (remembered.name.empty()) return false;
        const bool address_matches = !remembered.address.empty() && device.address == remembered.address;

        return address_matches || device.name == remembered.name;
    }

    void stop_keon_scan(void)
    {

        if (g_keon.scanning && g_keon_ble_initialized)
        {

            char err[160] = {};
            ble_scan_stop(err, sizeof(err));
            g_keon.scanning = false;
        }
    }

    void stop_aux_scan(void)
    {

        char err[160] = {};
        
        if (g_aux_scan_owner == AuxScanOwner::PowerBlow)
        {

            powerblow_scan_stop(err, sizeof(err));
        }
        else if (g_aux_scan_owner == AuxScanOwner::PowerShot)
        {

            powershot_scan_stop(err, sizeof(err));
        }

        g_powerblow.scanning = false;
        g_powershot.scanning = false;
        g_aux_scan_owner = AuxScanOwner::None;
    }

    void update_keon_scan(void)
    {

        if (!g_keon.scanning) return;

        BleDev found[BLE_MAX_DEVS] = {};
        const int count = std::min(ble_scan_results(found, BLE_MAX_DEVS), BLE_MAX_DEVS);
        std::vector<DeviceEntry> next;

        for (int i = 0; i < count; ++i)
        {

            next.push_back({found[i].name, found[i].addr, found[i].rssi, i});
        }
        g_keon.devices = std::move(next);

        if (g_keon.selected < 0 || g_keon.selected >= static_cast<int>(g_keon.devices.size()))
        {

            g_keon.selected = g_keon.devices.empty() ? -1 : 0;
        }
    }

    void update_aux_scan(void)
    {

        if (g_aux_scan_owner == AuxScanOwner::None) return;

        BleAuxDev found[BLE_MAX_DEVS] = {};
        const int raw_count = g_aux_scan_owner == AuxScanOwner::PowerBlow
            ? powerblow_scan_results(found, BLE_MAX_DEVS)
            : powershot_scan_results(found, BLE_MAX_DEVS);
        const int count = std::min(raw_count, BLE_MAX_DEVS);
        DeviceCardState& card = g_aux_scan_owner == AuxScanOwner::PowerBlow ? g_powerblow : g_powershot;
        std::vector<DeviceEntry> next;
        for (int i = 0; i < count; ++i)
        {

            next.push_back({found[i].name, found[i].addr, found[i].rssi, i});
        }
        card.devices = std::move(next);

        if (card.selected < 0 || card.selected >= static_cast<int>(card.devices.size()))
        {

            card.selected = card.devices.empty() ? -1 : 0;
        }
    }

    void start_keon_scan(void)
    {

        if (!g_keon_ble_initialized || ble_is_connected()) return;
        stop_keon_scan();
        char err[200] = {};
        if (ble_scan_start(err, sizeof(err)) == 0)
        {

            g_keon.scanning = true;
            g_keon.message = "Scanning for nearby Bluetooth LE devices...";
            g_keon.devices.clear();
            g_keon.selected = -1;
        }
        else g_keon.message = err;
    }

    void start_aux_scan(AuxScanOwner owner)
    {

        stop_aux_scan();
        DeviceCardState& card = owner == AuxScanOwner::PowerBlow ? g_powerblow : g_powershot;
        card.devices.clear();
        card.selected = -1;
        char err[200] = {};
        const int result = owner == AuxScanOwner::PowerBlow
            ? powerblow_scan_start(err, sizeof(err))
            : powershot_scan_start(err, sizeof(err));

        if (result == 0)
        {

            card.scanning = true;
            card.message = "Scanning for nearby devices...";
            g_aux_scan_owner = owner;
        }
        else card.message = err;
    }

    void perform_device_operation(const DeviceOperation& operation, DeviceOperationResult& result)
    {

        result.operation = operation;
        result.success = false;
        result.error[0] = 0;

        if (operation.type == DeviceOperationType::Connect)
        {

            if (operation.kind == DeviceKind::PowerBlow)
            {

                result.success = powerblow_connect(operation.backend_index, result.error, sizeof result.error) == 0;
            }
            else if (operation.kind == DeviceKind::PowerShot)
            {

                result.success = powershot_connect(operation.backend_index, result.error, sizeof result.error) == 0;
            }
            else
            {

                result.success = ble_connect(operation.backend_index, result.error, sizeof result.error) == 0;
            }
        }
        else
        {

            if (operation.kind == DeviceKind::PowerBlow)
            {

                powerblow_disconnect();
                result.success = true;
            }
            else if (operation.kind == DeviceKind::PowerShot)
            {

                powershot_disconnect();
                result.success = true;
            }
            else
            {

                keon2_disconnect();
                result.success = true;
            }
        }

        if (!result.success && result.error[0] == 0)
            std::snprintf(result.error, sizeof result.error, "%s", "Bluetooth operation failed");
    }

    void device_operation_worker(void)
    {

        for (;;)
        {

            DeviceOperation operation;
            {

                std::unique_lock<std::mutex> lock(g_operation_mutex);
                g_operation_cv.wait(lock, [] { return g_operation_shutdown || g_operation_queued; });
                if (g_operation_shutdown && !g_operation_queued) return;
                operation = g_pending_operation;
                g_operation_queued = false;
                g_operation_running = true;
            }

            DeviceOperationResult result;
            perform_device_operation(operation, result);

            {

                std::lock_guard<std::mutex> lock(g_operation_mutex);
                g_operation_result = result;
                g_operation_result_ready = true;
                g_operation_running = false;
            }
        }
    }

    bool device_operation_busy(void)
    {

        std::lock_guard<std::mutex> lock(g_operation_mutex);
        return g_operation_queued || g_operation_running || g_operation_result_ready;
    }

    bool queue_device_operation(DeviceKind kind, DeviceOperationType type,
                                const DeviceEntry* device, bool auto_connect = false)
    {

        std::lock_guard<std::mutex> lock(g_operation_mutex);
        if (g_operation_shutdown || g_operation_queued || g_operation_running || g_operation_result_ready)
            return false;

        DeviceOperation operation;
        operation.kind = kind;
        operation.type = type;
        operation.auto_connect = auto_connect;
        if (type == DeviceOperationType::Connect)
        {

            if (!device) return false;

            operation.backend_index = device->backend_index;
            operation.device = *device;
        }
        else
        {

            operation.backend_index = -1;
        }

        g_pending_operation = operation;
        g_operation_queued = true;
        g_operation_cv.notify_one();

        return true;
    }

    void advance_auto_connect(void);

    void update_device_operation(void)
    {

        DeviceOperationResult result;
        {

            std::lock_guard<std::mutex> lock(g_operation_mutex);
            if (!g_operation_result_ready) return;
            result = g_operation_result;
            g_operation_result_ready = false;
        }

        DeviceCardState& card = result.operation.kind == DeviceKind::PowerBlow ? g_powerblow
            : result.operation.kind == DeviceKind::PowerShot ? g_powershot : g_keon;

        if (result.operation.type == DeviceOperationType::Connect)
        {

            if (result.success)
            {

                card.message = result.operation.kind == DeviceKind::PowerBlow ? "Connected to PowerBlow R1"
                    : result.operation.kind == DeviceKind::PowerShot ? "Connected to PowerShot" : "Ready";
                remember_device(result.operation.kind, result.operation.device);
                if (result.operation.kind == DeviceKind::Keon2) g_keon_connected = true;
            }
            else
            {

                card.message = result.error;
                if (result.operation.kind == DeviceKind::Keon2) g_keon_connected = false;
            }
        }
        else
        {

            card.message = result.success ? "Disconnected" : result.error;
            if (result.operation.kind == DeviceKind::Keon2) g_keon_connected = false;
        }

        if (result.operation.auto_connect)
            advance_auto_connect();
    }

    bool request_connect(DeviceKind kind, DeviceCardState& card, bool auto_connect = false)
    {

        if (card.selected < 0 || card.selected >= static_cast<int>(card.devices.size())) return false;
        const DeviceEntry device = card.devices[card.selected];
        card.message = "Connecting...";

        return queue_device_operation(kind, DeviceOperationType::Connect, &device, auto_connect);
    }

    bool request_disconnect(DeviceKind kind, DeviceCardState& card)
    {

        card.message = "Disconnecting...";

        return queue_device_operation(kind, DeviceOperationType::Disconnect, nullptr);
    }

    void begin_auto_connect_stage(AutoConnectStage stage)
    {

        g_auto_connect_stage = stage;
        g_auto_connect_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);

        if (stage == AutoConnectStage::PowerBlow)
        {

            start_aux_scan(AuxScanOwner::PowerBlow);
        }
        else if (stage == AutoConnectStage::PowerShot)
        {

            start_aux_scan(AuxScanOwner::PowerShot);
        }
        else if (stage == AutoConnectStage::Keon2)
        {

            start_keon_scan();
        }
        else
        {

            g_auto_connect_stage = AutoConnectStage::Complete;
        }
    }

    void advance_auto_connect(void)
    {

        if (g_auto_connect_stage == AutoConnectStage::PowerBlow)
        {

            stop_aux_scan();
            begin_auto_connect_stage(AutoConnectStage::PowerShot);
        }
        else if (g_auto_connect_stage == AutoConnectStage::PowerShot)
        {

            stop_aux_scan();
            begin_auto_connect_stage(AutoConnectStage::Keon2);
        }
        else if (g_auto_connect_stage == AutoConnectStage::Keon2)
        {

            stop_keon_scan();
            g_auto_connect_stage = AutoConnectStage::Complete;
        }
    }

    void cancel_auto_connect(void)
    {

        g_auto_connect_stage = AutoConnectStage::Complete;
    }

    void update_auto_connect(void)
    {

        if (g_auto_connect_stage == AutoConnectStage::Idle ||
            g_auto_connect_stage == AutoConnectStage::Complete || device_operation_busy()) return;

        if (g_auto_connect_stage == AutoConnectStage::PowerBlow)
        {

            for (int i = 0; i < static_cast<int>(g_powerblow.devices.size()); ++i)
            {

                if (matches_remembered_device(DeviceKind::PowerBlow, g_powerblow.devices[i]))
                {

                    g_powerblow.selected = i;
                    stop_aux_scan();
                    request_connect(DeviceKind::PowerBlow, g_powerblow, true);

                    return;
                }
            }
        }
        else if (g_auto_connect_stage == AutoConnectStage::PowerShot)
        {

            for (int i = 0; i < static_cast<int>(g_powershot.devices.size()); ++i)
            {

                if (matches_remembered_device(DeviceKind::PowerShot, g_powershot.devices[i]))
                {

                    g_powershot.selected = i;
                    stop_aux_scan();
                    request_connect(DeviceKind::PowerShot, g_powershot, true);

                    return;
                }
            }
        }
        else if (g_auto_connect_stage == AutoConnectStage::Keon2)
        {

            for (int i = 0; i < static_cast<int>(g_keon.devices.size()); ++i)
            {

                if (matches_remembered_device(DeviceKind::Keon2, g_keon.devices[i]))
                {

                    g_keon.selected = i;
                    stop_keon_scan();
                    request_connect(DeviceKind::Keon2, g_keon, true);

                    return;
                }
            }
        }

        if (std::chrono::steady_clock::now() >= g_auto_connect_deadline)
        {

            advance_auto_connect();
        }
    }

    void draw_device_selector(DeviceCardState& card, const char* id)
    {

        const char* preview = card.selected >= 0 && card.selected < static_cast<int>(card.devices.size())
            ? card.devices[card.selected].name.c_str() : "No device found";
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo(id, preview))
        {

            for (int i = 0; i < static_cast<int>(card.devices.size()); ++i)
            {

                const DeviceEntry& device = card.devices[i];
                char label[180];
                std::snprintf(label, sizeof(label), "%s  |  RSSI %d dBm", device.name.c_str(), device.rssi);
                const bool selected = card.selected == i;
                if (ImGui::Selectable(label, selected)) card.selected = i;
                if (selected) ImGui::SetItemDefaultFocus();
            }

            ImGui::EndCombo();
        }
    }

    void draw_keon_card(float height)
    {

        ImGui::PushID("Keon2Card");
        ImGui::BeginChild("DeviceCard", ImVec2(0.0f, height), ImGuiChildFlags_Borders);

        const bool connected = device_operation_busy() ? g_keon_connected : (g_keon_connected = ble_is_connected() != 0);
        const live_input::Status live_status = live_input::get_status();

        ImGui::Text("Keon 2");
        ImGui::SameLine();
        ImGui::TextDisabled("Primary  |  Bluetooth LE");
        ImGui::SameLine();
        ImGui::TextColored(connected ? ImVec4(0.35f, 0.82f, 0.48f, 1.0f)
                                    : ImVec4(0.90f, 0.67f, 0.30f, 1.0f),
                        "%s", connected ? "Connected" : (g_keon.scanning ? "Scanning" : "Disconnected"));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", g_keon.message.c_str());
        Keon2Stats keon_stats = {};

        keon2_get_stats(&keon_stats);

        if (live_status.active)
        {

            ImGui::TextColored(ImVec4(0.35f, 0.82f, 0.55f, 1.0f),
                            "Live control: %d -> %d", live_status.position, live_status.target_position);
        }
        else if (live_status.connected && !connected)
        {

            ImGui::TextColored(ImVec4(0.90f, 0.55f, 0.30f, 1.0f), "Site connected; connect Keon 2 to enable movement");
        }
        else if (live_status.connected)
        {

            ImGui::TextColored(ImVec4(0.90f, 0.67f, 0.30f, 1.0f), "Site connected; waiting for motion");
        }
        else
        {

            ImGui::TextDisabled("Live site control: idle");
        }

        draw_device_selector(g_keon, "##KeonDevices");
        const float button_width = (ImGui::GetContentRegionAvail().x - 12.0f) / 3.0f;
        ImGui::BeginDisabled(device_operation_busy());

        if (ImGui::Button(g_keon.scanning ? "Stop scan" : "Scan", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            if (g_keon.scanning) stop_keon_scan(); else start_keon_scan();
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(connected || g_keon.selected < 0 || g_keon.selected >= static_cast<int>(g_keon.devices.size()));

        if (ImGui::Button("Connect", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            stop_keon_scan();
            request_connect(DeviceKind::Keon2, g_keon);
        }

        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!connected || device_operation_busy());

        if (ImGui::Button("Disconnect", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            stop_keon_scan();
            keon2_clock(0, 0);
            request_disconnect(DeviceKind::Keon2, g_keon);
        }

        ImGui::EndDisabled();
        ImGui::EndDisabled();

        ImGui::BeginDisabled(device_operation_busy() || live_status.active);
        ImGui::SetNextItemWidth(-70.0f);

        if (ImGui::SliderInt("Position", &g_manual_position, 0, 100))
        {

            powerblow_set_keon_position(g_manual_position);
            powershot_set_keon_position(g_manual_position);
            if (connected) keon2_move(g_manual_position, 100);
        }

        ImGui::EndDisabled();
        ImGui::TextDisabled("Battery: %s", keon_stats.battery_valid ? (std::to_string(keon_stats.battery) + "%").c_str() : "--");

        ImGui::EndChild();
        ImGui::PopID();
    }

    void draw_powerblow_card(float height)
    {
        ImGui::PushID("PowerBlowCard");
        ImGui::BeginChild("DeviceCard", ImVec2(0.0f, height), ImGuiChildFlags_Borders);
        PowerBlowStatus status = {};

        powerblow_get_status(&status);

        ImGui::Text("PowerBlow R1");
        ImGui::SameLine();
        ImGui::TextDisabled("Auxiliary");
        ImGui::SameLine();
        ImGui::TextColored(status.connected ? ImVec4(0.35f, 0.82f, 0.48f, 1.0f)
                                        : ImVec4(0.90f, 0.67f, 0.30f, 1.0f),
                        "%s", status.connected ? "Connected" : (g_powerblow.scanning ? "Scanning" : "Disconnected"));
        draw_device_selector(g_powerblow, "##PowerBlowDevices");
        const float button_width = (ImGui::GetContentRegionAvail().x - 12.0f) / 3.0f;
        ImGui::BeginDisabled(device_operation_busy());
        if (ImGui::Button(g_powerblow.scanning ? "Stop scan" : "Scan", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            if (g_powerblow.scanning) stop_aux_scan(); else start_aux_scan(AuxScanOwner::PowerBlow);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(status.connected || g_powerblow.selected < 0 || g_powerblow.selected >= static_cast<int>(g_powerblow.devices.size()));
        
        if (ImGui::Button("Connect", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            stop_aux_scan();
            request_connect(DeviceKind::PowerBlow, g_powerblow);
        }

        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!status.connected);
        
        if (ImGui::Button("Disconnect", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            request_disconnect(DeviceKind::PowerBlow, g_powerblow);
        }

        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::TextDisabled("%s", status.connected ? (status.safety_cooldown ? "SAFETY COOLDOWN" : (status.released ? "Suction released" : "Suction active")) : status.status);
        ImGui::SameLine();
        ImGui::TextDisabled("Battery: %s", status.battery_valid ? (std::to_string(status.battery) + "%").c_str() : "--");
        ImGui::SameLine();
        ImGui::Text("Position %d  |  Intensity %d%%", status.keon_position, status.intensity);
        ImGui::EndChild();
        ImGui::PopID();
    }

    void draw_powershot_card(float height)
    {

        ImGui::PushID("PowerShotCard");
        ImGui::BeginChild("DeviceCard", ImVec2(0.0f, height), ImGuiChildFlags_Borders);
        PowerShotStatus status = {};
        
        powershot_get_status(&status);
        
        ImGui::Text("PowerShot");
        ImGui::SameLine();
        ImGui::TextDisabled("Auxiliary");
        ImGui::SameLine();
        ImGui::TextColored(status.connected ? ImVec4(0.35f, 0.82f, 0.48f, 1.0f)
                                        : ImVec4(0.90f, 0.67f, 0.30f, 1.0f),
                        "%s", status.connected ? "Connected" : (g_powershot.scanning ? "Scanning" : "Disconnected"));
        draw_device_selector(g_powershot, "##PowerShotDevices");
        const float button_width = (ImGui::GetContentRegionAvail().x - 12.0f) / 3.0f;
        ImGui::BeginDisabled(device_operation_busy());
        
        if (ImGui::Button(g_powershot.scanning ? "Stop scan" : "Scan", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            if (g_powershot.scanning) stop_aux_scan(); else start_aux_scan(AuxScanOwner::PowerShot);
        }
        ImGui::SameLine();
        ImGui::BeginDisabled(status.connected || g_powershot.selected < 0 || g_powershot.selected >= static_cast<int>(g_powershot.devices.size()));
        
        if (ImGui::Button("Connect", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            stop_aux_scan();
            request_connect(DeviceKind::PowerShot, g_powershot);
        }

        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::BeginDisabled(!status.connected);
        
        if (ImGui::Button("Disconnect", ImVec2(button_width, 0.0f)))
        {

            cancel_auto_connect();
            request_disconnect(DeviceKind::PowerShot, g_powershot);
        }

        ImGui::EndDisabled();
        ImGui::EndDisabled();
        ImGui::TextDisabled("Battery: %s", status.battery_valid ? (std::to_string(status.battery) + "%").c_str() : "--");
        ImGui::SameLine();
        
        if (ImGui::Button(g_powershot_debug_overlay_enabled
                            ? "Hide analysis debug"
                            : "Show analysis debug", ImVec2(174.0f, 26.0f)))
        {

            g_powershot_debug_overlay_enabled = !g_powershot_debug_overlay_enabled;
        }

        ImGui::EndChild();
        ImGui::PopID();
    }

}

bool devices_window_powershot_debug_overlay_enabled(void)
{

    return g_powershot_debug_overlay_enabled;
}

void devices_window_init(void)
{

    if (g_initialized) return;

    load_remembered_devices();

    g_operation_shutdown = false;
    g_operation_queued = false;
    g_operation_running = false;
    g_operation_result_ready = false;
    g_keon_connected = false;
    g_operation_thread = std::thread(device_operation_worker);

    if (keon2_start() != 0) g_keon.message = "Keon engine failed to start";

    char err[200] = {};

    if (ble_init(err, sizeof(err)) == 0)
    {

        g_keon_ble_initialized = true;
    }

    else g_keon.message = err;

    if (powerblow_start() != 0) g_powerblow.message = "PowerBlow BLE initialization failed";
    if (powershot_start() != 0) g_powershot.message = "PowerShot BLE initialization failed";

    powershot_set_max_intensity(g_max_intensity);
    g_initialized = true;

    begin_auto_connect_stage(AutoConnectStage::PowerBlow);
}

void devices_window_shutdown(void)
{

    if (!g_initialized) return;

    stop_keon_scan();
    stop_aux_scan();
    keon2_clock(0, 0);
    {

        std::lock_guard<std::mutex> lock(g_operation_mutex);
        g_operation_shutdown = true;
    }
    g_operation_cv.notify_one();
    if (g_operation_thread.joinable()) g_operation_thread.join();

    keon2_stop();
    powershot_stop();
    powerblow_stop();
    ble_disconnect();
    ble_shutdown();

    g_initialized = false;
}

void devices_window_render(bool* open, bool* request_open)
{

    if (!g_initialized || !open || !request_open) return;

    if (*request_open)
    {

        ImGui::OpenPopup("Connect your devices");
        *request_open = false;
    }

    update_device_operation();
    update_keon_scan();
    update_aux_scan();
    update_auto_connect();

    if (!*open) return;

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(920.0f, 0.0f), ImVec2(920.0f, 1200.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 15.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f, 14.0f));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.035f, 0.042f, 0.055f, 0.98f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.20f, 0.23f, 0.28f, 0.85f));
    ImGui::PushStyleColor(ImGuiCol_TitleBg, ImVec4(0.035f, 0.042f, 0.055f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, ImVec4(0.035f, 0.042f, 0.055f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, ImVec4(0.0f, 0.0f, 0.0f, 0.60f));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.10f, 0.13f, 0.18f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.52f, 0.86f, 1.0f));

    if (ImGui::BeginPopupModal("Connect your devices", open,
                               ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoSavedSettings |
                                   ImGuiWindowFlags_AlwaysAutoResize))
    {
        ImGui::TextDisabled("DEVICE SETUP");
        ImGui::SameLine();
        const float done_width = 90.0f;
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - done_width);
        
        if (ImGui::Button("Done", ImVec2(done_width, 34.0f)))
        {

            *open = false;
            ImGui::CloseCurrentPopup();
        }

        ImGui::TextWrapped("Scan, select, and connect each device. Closing this window will not disconnect connected devices.");
        
        ImGui::Separator();
        ImGui::Spacing();

        const float image_width = 384.0f;
        const float image_height = 560.5f;
        const float dot_x = 303.5f;
        const float dot_y[3] = {82.5f, 267.5f, 417.5f};
        const float card_y[3] = {82.5f, 247.5f, 441.5f};
        const float card_height = 154.0f;
        const float keon_card_height = 194.0f;
        const ImVec2 origin = ImGui::GetCursorPos();
        const ImVec2 screen_origin = ImGui::GetCursorScreenPos();
        const unsigned int device_image = ui_load_device_image();

        if (device_image != 0)
            ImGui::Image((ImTextureID)(intptr_t)device_image, ImVec2(image_width, image_height));
        else
            ImGui::Dummy(ImVec2(image_width, image_height));
        const ImVec2 image_end = ImGui::GetCursorPos();

        const float card_x = origin.x + dot_x + 30.0f;
        ImDrawList* modal_draw = ImGui::GetWindowDrawList();
        
        for (int i = 0; i < 3; ++i)
        {

            const float line_y = screen_origin.y + dot_y[i];
            modal_draw->AddLine(ImVec2(screen_origin.x + dot_x + 8.0f, line_y),
                                ImVec2(screen_origin.x + dot_x + 30.0f, line_y),
                                IM_COL32(87, 98, 116, 255), 2.0f);
            ImGui::SetCursorPos(ImVec2(card_x, origin.y + card_y[i] - card_height * 0.5f));
            if (i == 0) draw_powerblow_card(card_height);
            else if (i == 1) draw_powershot_card(card_height);
            else
            {

                ImGui::SetCursorPosY(origin.y + card_y[i] - keon_card_height * 0.5f);
                draw_keon_card(keon_card_height);
            }
        }

        ImGui::SetCursorPos(image_end);
        ImGui::Dummy(ImVec2(1.0f, 16.0f));
        ImGui::EndPopup();
    }

    ImGui::PopStyleColor(7);
    ImGui::PopStyleVar(4);
}
