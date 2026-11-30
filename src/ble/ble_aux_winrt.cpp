/*
 * Tri_Player - Auxiliary Windows Bluetooth LE backend.
 *
 * Implements the independent BLE connection pool used by the auxiliary
 * devices. Handles discovery, multiple device connections, GATT operations,
 * and notification subscriptions through Windows Runtime APIs.
 *
 * Notes:
 * - This backend is separate from the primary BLE interface used by Keon 2.
 * - Preserve the WinRT apartment setup and per-connection lifetime handling.
 */
#include "ble/ble_aux.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>

using namespace winrt;
using namespace Windows::Devices::Bluetooth;
using namespace Windows::Devices::Bluetooth::Advertisement;
using namespace Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace Windows::Storage::Streams;

namespace 
{

    struct Found { uint64_t addr; BluetoothAddressType type; std::string name; int rssi; };
    struct Chr { GattCharacteristic c{ nullptr }; std::string svc, chr; unsigned flags = 0; };
    struct NotifyQueue { std::mutex mx; std::deque<std::string> lines; };

    std::mutex g_scan_mx;
    std::vector<Found> g_found, g_snapshot;
    BluetoothLEAdvertisementWatcher g_watcher{ nullptr };
    event_token g_scan_token{};

    bool g_scanning = false;
    
    std::mutex g_connections_mx;
    std::vector<BleAuxConnection *> g_connections;
    std::atomic<int> g_init_refs{ 0 };

    int fail(char *err, size_t en, const char *fmt, ...) 
    {

        if (err && en) 
        {

            va_list ap; va_start(ap, fmt); std::vsnprintf(err, en, fmt, ap); va_end(ap);
        }

        return 1;
    }

    std::string guid_str(guid const &g) 
    {
        
        char b[40];
        
        std::snprintf(b, sizeof b, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                    (unsigned)g.Data1, (unsigned)g.Data2, (unsigned)g.Data3,
                    g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
        return b;
    }

    bool ieq(std::string const &a, const char *b) 
    {

        size_t n = std::strlen(b);

        if (a.size() != n) return false;
        
        for (size_t i = 0; i < n; i++)
            if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
        return true;
    }

    std::string addr_str(uint64_t a) 
    {

        char b[24];
        
        std::snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X",
                    (unsigned)((a >> 40) & 0xFF), (unsigned)((a >> 32) & 0xFF),
                    (unsigned)((a >> 24) & 0xFF), (unsigned)((a >> 16) & 0xFF),
                    (unsigned)((a >> 8) & 0xFF), (unsigned)(a & 0xFF));
        return b;
    }

}

struct BleAuxConnection 
{

    BluetoothLEDevice dev{ nullptr };
    GattSession session{ nullptr };
    event_token conn_token{};

    bool conn_token_set = false;
    
    std::shared_ptr<std::atomic<bool>> link_state = std::make_shared<std::atomic<bool>>(false);
    
    uint64_t addr = 0;
    
    std::vector<Chr> chars;
    std::vector<std::pair<GattCharacteristic, event_token>> notify_tokens;
    std::shared_ptr<NotifyQueue> notify = std::make_shared<NotifyQueue>();
    std::mutex io_mx;
};

extern "C" int ble_aux_init(char *err, size_t en) 
{

    if (g_init_refs.load() > 0) 
    {

        g_init_refs.fetch_add(1);
        return 0;
    }

    try { init_apartment(apartment_type::multi_threaded); } catch (hresult_error const &) { }
    
    try 
    {

        auto a = BluetoothAdapter::GetDefaultAsync().get();

        if (!a) return fail(err, en, "No Bluetooth adapter found");
        if (!a.IsLowEnergySupported()) return fail(err, en, "Bluetooth adapter has no LE support");
        
        g_init_refs.store(1);
        
        return 0;
    } catch (hresult_error const &e) 
    {

        return fail(err, en, "BLE auxiliary init failed: %s", to_string(e.message()).c_str());
    }
}

extern "C" void ble_aux_thread_init(void) 
{

    try { init_apartment(apartment_type::multi_threaded); } catch (hresult_error const &) { }
}

extern "C" void ble_aux_thread_uninit(void) 
{

    try { uninit_apartment(); } catch (...) { }
}

extern "C" int ble_aux_scan_start(char *err, size_t en) 
{

    try 
    {

        if (g_scanning) ble_aux_scan_stop(nullptr, 0);
        { std::lock_guard<std::mutex> l(g_scan_mx); g_found.clear(); g_snapshot.clear(); }
        
        g_watcher = BluetoothLEAdvertisementWatcher();
        g_watcher.ScanningMode(BluetoothLEScanningMode::Active);
        g_scan_token = g_watcher.Received([](BluetoothLEAdvertisementWatcher const &, BluetoothLEAdvertisementReceivedEventArgs const &a) {
            Found f{ a.BluetoothAddress(), a.BluetoothAddressType(), to_string(a.Advertisement().LocalName()), a.RawSignalStrengthInDBm() };
            std::lock_guard<std::mutex> l(g_scan_mx);
            for (auto &x : g_found) {
                if (x.addr == f.addr) { if (!f.name.empty()) x.name = f.name; x.rssi = f.rssi; return; }
            }
            g_found.push_back(std::move(f));
        });

        g_watcher.Start();
        g_scanning = true;

        return 0;
    } catch (hresult_error const &e) 
    {

        return fail(err, en, "aux scan start failed: %s", to_string(e.message()).c_str());
    }
}

extern "C" int ble_aux_scan_stop(char *err, size_t en) 
{

    try 
    {

        if (g_watcher) { g_watcher.Received(g_scan_token); g_watcher.Stop(); }

        g_scanning = false;

        return 0;
    } catch (hresult_error const &e) 
    {

        return fail(err, en, "aux scan stop failed: %s", to_string(e.message()).c_str());
    }
}

extern "C" int ble_aux_scan_results(BleAuxDev *out, int max) 
{

    if (!out || max <= 0) return 0;
    std::lock_guard<std::mutex> l(g_scan_mx);
    g_snapshot = g_found;
    
    int n = (int)g_snapshot.size();
    if (n > max) n = max;
    
    for (int i = 0; i < n; i++) 
    {

        std::snprintf(out[i].name, sizeof out[i].name, "%s", g_snapshot[i].name.empty() ? "(unnamed)" : g_snapshot[i].name.c_str());
        std::snprintf(out[i].addr, sizeof out[i].addr, "%s", addr_str(g_snapshot[i].addr).c_str());
        out[i].rssi = g_snapshot[i].rssi;
    }

    return n;
}

extern "C" int ble_aux_connect(int index, BleAuxConnection **out, char *err, size_t en) {
    if (!out) return fail(err, en, "missing connection output");
    *out = nullptr;
    Found f{};
    {

        std::lock_guard<std::mutex> l(g_scan_mx);
        if (index < 0 || index >= (int)g_snapshot.size()) return fail(err, en, "bad scan index");
        f = g_snapshot[(size_t)index];
    }
    BleAuxConnection *c = new (std::nothrow) BleAuxConnection;
    if (!c) return fail(err, en, "out of memory");
    try 
    {

        c->dev = BluetoothLEDevice::FromBluetoothAddressAsync(f.addr, f.type).get();
        
        if (!c->dev) { delete c; return fail(err, en, "device not found"); }
        
        c->session = GattSession::FromDeviceIdAsync(c->dev.BluetoothDeviceId()).get();
        
        if (c->session) c->session.MaintainConnection(true);
        
        auto sr = c->dev.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
        
        if (sr.Status() != GattCommunicationStatus::Success) 
        {

            c->session = nullptr; c->dev.Close(); delete c;
            return fail(err, en, "service discovery failed (status %d)", (int)sr.Status());
        }

        for (auto const &s : sr.Services()) 
        {

            GattCharacteristicsResult cr{ nullptr };
            
            try { cr = s.GetCharacteristicsAsync(BluetoothCacheMode::Uncached).get(); }
            catch (hresult_error const &) { continue; }
            
            if (cr.Status() != GattCommunicationStatus::Success) continue;
            
            std::string sid = guid_str(s.Uuid());
            for (auto const &ch : cr.Characteristics()) 
            {

                Chr x; x.c = ch; x.svc = sid; x.chr = guid_str(ch.Uuid());
                uint32_t p = (uint32_t)ch.CharacteristicProperties();
                
                x.flags = ((p & 0x02) ? BLE_READ : 0) | ((p & 0x08) ? BLE_WRITE_REQ : 0) |
                          ((p & 0x04) ? BLE_WRITE_CMD : 0) | ((p & 0x10) ? BLE_NOTIFY : 0) |
                          ((p & 0x20) ? BLE_INDICATE : 0);
                c->chars.push_back(std::move(x));
            }
        }
        if (c->chars.empty()) 
        {

            if (c->session) { c->session.MaintainConnection(false); c->session.Close(); }
            
            c->dev.Close(); delete c;
            
            return fail(err, en, "no GATT characteristics discovered");
        }

        c->addr = f.addr;
        *c->link_state = true;
        std::weak_ptr<std::atomic<bool>> weak_state = c->link_state;
        c->conn_token = c->dev.ConnectionStatusChanged([weak_state](BluetoothLEDevice const &d, Windows::Foundation::IInspectable const &) {
            if (d.ConnectionStatus() == BluetoothConnectionStatus::Disconnected) 
            {

                if (auto state = weak_state.lock()) *state = false;
            }
        });

        c->conn_token_set = true;
        {

            std::lock_guard<std::mutex> l(g_connections_mx);
            g_connections.push_back(c);
        }

        *out = c;
        
        return 0;
    } catch (hresult_error const &e) 
    {
        
        try { if (c->session) { c->session.MaintainConnection(false); c->session.Close(); } if (c->dev) c->dev.Close(); } catch (...) { }
        
        delete c;
        
        return fail(err, en, "aux connect failed: hr=0x%08x %s", (unsigned)e.code(), to_string(e.message()).c_str());
    }
}

extern "C" void ble_aux_disconnect(BleAuxConnection *c) {
    if (!c) return;
    *c->link_state = false;
    try 
    {

        std::lock_guard<std::mutex> io(c->io_mx);
        
        for (auto const &x : c->notify_tokens) 
        {

            try { x.first.ValueChanged(x.second); } catch (...) { }
        }
        c->notify_tokens.clear();
        
        if (c->conn_token_set && c->dev) { c->dev.ConnectionStatusChanged(c->conn_token); c->conn_token_set = false; }
        if (c->session) { c->session.MaintainConnection(false); c->session.Close(); c->session = nullptr; }
        if (c->dev) { c->dev.Close(); c->dev = nullptr; }
    } catch (...) { }
    {
        
        std::lock_guard<std::mutex> l(g_connections_mx);
        auto it = std::find(g_connections.begin(), g_connections.end(), c);
        if (it != g_connections.end()) g_connections.erase(it);
    }
    delete c;
}

extern "C" int ble_aux_is_connected(BleAuxConnection *c) { return c && *c->link_state ? 1 : 0; }

extern "C" int ble_aux_connected_addr(BleAuxConnection *c, char *out, size_t n) {
    if (!c || !*c->link_state || !out || !n) return 1;
    std::snprintf(out, n, "%s", addr_str(c->addr).c_str());
    return 0;
}

extern "C" int ble_aux_list_chars(BleAuxConnection *c, BleChar *out, int max) {
    if (!c || !*c->link_state || !out || max <= 0) return 0;
    
    int k = 0;
    
    for (auto const &x : c->chars) 
    {

        if (k >= max) break;
        std::snprintf(out[k].svc, sizeof out[k].svc, "%s", x.svc.c_str());
        std::snprintf(out[k].chr, sizeof out[k].chr, "%s", x.chr.c_str());
        out[k].flags = x.flags;
        k++;
    }

    return k;
}

extern "C" int ble_aux_write(BleAuxConnection *c, const char *svc, const char *chr,
                                const uint8_t *data, size_t n, int with_response, char *err, size_t en) {
    if (!c || !*c->link_state) return fail(err, en, "aux device not connected");
    
    std::lock_guard<std::mutex> io(c->io_mx);
    
    for (auto const &x : c->chars) 
    {

        if (!ieq(x.svc, svc) || !ieq(x.chr, chr)) continue;
        try 
        {

            DataWriter w; if (n) w.WriteBytes(array_view<uint8_t const>(data, (uint32_t)n));
            
            auto result = x.c.WriteValueWithResultAsync(w.DetachBuffer(), with_response ? GattWriteOption::WriteWithResponse : GattWriteOption::WriteWithoutResponse).get();
            
            if (result.Status() != GattCommunicationStatus::Success)
                return fail(err, en, "aux write failed: status %d", (int)result.Status());
            return 0;
        } catch (hresult_error const &e) 
        {

            return fail(err, en, "aux write failed: hr=0x%08x %s", (unsigned)e.code(), to_string(e.message()).c_str());
        }
    }
    
    return fail(err, en, "aux characteristic not found");
}

extern "C" int ble_aux_read(BleAuxConnection *c, const char *svc, const char *chr,
                               uint8_t *out, size_t max, size_t *got, char *err, size_t en) {
    if (!c || !*c->link_state || !got) return fail(err, en, "aux device not connected");
    
    std::lock_guard<std::mutex> io(c->io_mx);
    
    for (auto const &x : c->chars) 
    {

        if (!ieq(x.svc, svc) || !ieq(x.chr, chr)) continue;
        
        try 
        {
            auto r = x.c.ReadValueAsync(BluetoothCacheMode::Uncached).get();
            if (r.Status() != GattCommunicationStatus::Success) return fail(err, en, "aux read failed: status %d", (int)r.Status());
            auto rd = DataReader::FromBuffer(r.Value());
            uint32_t take = rd.UnconsumedBufferLength() < max ? rd.UnconsumedBufferLength() : (uint32_t)max;
            if (take) rd.ReadBytes(array_view<uint8_t>(out, take));
            *got = take;
            return 0;
        } catch (hresult_error const &e) 
        {
            
            return fail(err, en, "aux read failed: hr=0x%08x %s", (unsigned)e.code(), to_string(e.message()).c_str());
        }
    }

    return fail(err, en, "aux characteristic not found");
}

extern "C" int ble_aux_subscribe(BleAuxConnection *c, const char *svc, const char *chr, char *err, size_t en) {
    if (!c || !*c->link_state) return fail(err, en, "aux device not connected");
    
    std::lock_guard<std::mutex> io(c->io_mx);
    
    for (auto const &x : c->chars) 
    {

        if (!ieq(x.svc, svc) || !ieq(x.chr, chr)) continue;
        
        try 
        {

            std::weak_ptr<NotifyQueue> weak = c->notify;
            auto token = x.c.ValueChanged([weak](GattCharacteristic const &ch, GattValueChangedEventArgs const &a) {
                auto q = weak.lock(); if (!q) return;
                auto rd = DataReader::FromBuffer(a.CharacteristicValue());
                uint32_t len = rd.UnconsumedBufferLength();
                std::vector<uint8_t> bytes(len); if (len) rd.ReadBytes(bytes);
                char line[160]; int k = std::snprintf(line, sizeof line, "notify %.8s:", guid_str(ch.Uuid()).c_str());
                for (uint32_t i = 0; i < len && k < (int)sizeof line - 4; i++) k += std::snprintf(line + k, sizeof line - (size_t)k, " %02X", bytes[i]);
                std::lock_guard<std::mutex> l(q->mx); if (q->lines.size() < 64) q->lines.emplace_back(line);
            });
            
            auto st = x.c.WriteClientCharacteristicConfigurationDescriptorAsync(GattClientCharacteristicConfigurationDescriptorValue::Notify).get();
            
            if (st != GattCommunicationStatus::Success) { x.c.ValueChanged(token); return fail(err, en, "aux subscribe failed: status %d", (int)st); }
            
            c->notify_tokens.emplace_back(x.c, token);
            
            return 0;
        } catch (hresult_error const &e) 
        {

            return fail(err, en, "aux subscribe failed: hr=0x%08x %s", (unsigned)e.code(), to_string(e.message()).c_str());
        }
    }

    return fail(err, en, "aux characteristic not found");
}

extern "C" int ble_aux_poll_notify(BleAuxConnection *c, char *line, size_t n) {
    if (!c || !line || !n) return 0;
    
    std::lock_guard<std::mutex> l(c->notify->mx);
    
    if (c->notify->lines.empty()) return 0;
    
    std::snprintf(line, n, "%s", c->notify->lines.front().c_str());
    
    c->notify->lines.pop_front();
    
    return 1;
}

extern "C" void ble_aux_shutdown(void) {
    int refs = g_init_refs.load();
    
    if (refs <= 0) return;
    
    if (g_init_refs.fetch_sub(1) > 1) return;

    ble_aux_scan_stop(nullptr, 0);
    
    for (;;) 
    {

        BleAuxConnection *c = nullptr;
        { std::lock_guard<std::mutex> l(g_connections_mx); if (g_connections.empty()) break; c = g_connections.back(); }
        ble_aux_disconnect(c);
    }
}
