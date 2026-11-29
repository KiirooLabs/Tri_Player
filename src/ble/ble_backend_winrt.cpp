// ble_backend_winrt.cpp - native Windows BLE backend,
// implementing ble_backend.h directly on C++/WinRT. One device object does scan, connect,
// writes, reads and notifications, so we can use write-without-response and ask
// Windows for a fast connection interval.
//
// Needs the Windows 11 SDK (10.0.22621+), /std:c++20, WindowsApp.lib.
// NOT compiled by the author - expect to iterate on compiler errors.
#include "ble/ble_backend.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Storage.Streams.h>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

using namespace winrt;
using namespace Windows::Devices::Bluetooth;
using namespace Windows::Devices::Bluetooth::Advertisement;
using namespace Windows::Devices::Bluetooth::GenericAttributeProfile;
using namespace Windows::Storage::Streams;

namespace {

struct Found { uint64_t addr; BluetoothAddressType type; std::string name; int rssi; };
struct Chr   { GattCharacteristic c{ nullptr }; std::string svc, chr; unsigned flags = 0; bool nr_bad = false; };

std::mutex                 g_mx;            // scan results
std::vector<Found>         g_found, g_snap;
BluetoothLEAdvertisementWatcher g_watcher{ nullptr };
event_token                g_rx_token{};
bool                       g_scanning = false;

std::mutex                 g_cm;            // guards g_chars
std::vector<Chr>           g_chars;
BluetoothLEDevice          g_dev{ nullptr };
GattSession                g_sess{ nullptr };
BluetoothLEPreferredConnectionParametersRequest g_req{ nullptr };
event_token                g_conn_token{};
bool                       g_conn_token_set = false;
std::atomic<bool>          g_connected{ false };
uint64_t                   g_conn_addr = 0;

bool                       g_nr_announced = false;

std::mutex                 g_nmx;           // notifications + diagnostic note
std::deque<std::string>    g_nq;
std::deque<std::string>    g_notes;         // diagnostic notes, oldest first

void note(const char *fmt, ...) {
    char buf[240];
    va_list ap; va_start(ap, fmt); std::vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    std::lock_guard<std::mutex> l(g_nmx);
    if (g_notes.size() < 16) g_notes.emplace_back(buf);
}

int fail(char *err, size_t en, const char *fmt, ...) {
    if (err && en) { va_list ap; va_start(ap, fmt); std::vsnprintf(err, en, fmt, ap); va_end(ap); }
    return 1;
}

std::string guid_str(guid const &g) {
    char b[40];
    std::snprintf(b, sizeof b, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                  (unsigned)g.Data1, (unsigned)g.Data2, (unsigned)g.Data3,
                  g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return b;
}

bool ieq(std::string const &a, const char *b) {
    size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; i++) if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
    return true;
}

std::string addr_str(uint64_t a) {
    char b[24];
    std::snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X",
                  (unsigned)((a >> 40) & 0xFF), (unsigned)((a >> 32) & 0xFF), (unsigned)((a >> 24) & 0xFF),
                  (unsigned)((a >> 16) & 0xFF), (unsigned)((a >> 8) & 0xFF), (unsigned)(a & 0xFF));
    return b;
}

GattCharacteristic find_chr(const char *svc, const char *chr) {
    std::lock_guard<std::mutex> l(g_cm);
    for (auto const &x : g_chars) if (ieq(x.svc, svc) && ieq(x.chr, chr)) return x.c;
    return nullptr;
}

} // namespace

// ---------------------------------------------------------------- init / scan
extern "C" int ble_init(char *err, size_t en) {
    try { init_apartment(apartment_type::multi_threaded); } catch (hresult_error const &) { /* already initialised */ }
    try {
        auto a = BluetoothAdapter::GetDefaultAsync().get();
        if (!a) return fail(err, en, "No Bluetooth adapter found");
        if (!a.IsLowEnergySupported()) return fail(err, en, "Bluetooth adapter has no LE support");
        return 0;
    } catch (hresult_error const &e) { return fail(err, en, "Bluetooth init failed: %s", to_string(e.message()).c_str()); }
}

extern "C" void ble_shutdown(void) {
    char e[8]; ble_scan_stop(e, sizeof e);
    ble_disconnect();
}

extern "C" int ble_scan_start(char *err, size_t en) {
    try {
        { std::lock_guard<std::mutex> l(g_mx); g_found.clear(); }
        if (g_scanning) ble_scan_stop(nullptr, 0);
        g_watcher = BluetoothLEAdvertisementWatcher();
        g_watcher.ScanningMode(BluetoothLEScanningMode::Active);
        g_rx_token = g_watcher.Received([](BluetoothLEAdvertisementWatcher const &, BluetoothLEAdvertisementReceivedEventArgs const &a) {
            uint64_t ad = a.BluetoothAddress();
            std::string nm = to_string(a.Advertisement().LocalName());
            int rssi = a.RawSignalStrengthInDBm();
            auto ty = a.BluetoothAddressType();
            std::lock_guard<std::mutex> l(g_mx);
            for (auto &f : g_found) {
                if (f.addr == ad) { if (!nm.empty()) f.name = nm; f.rssi = rssi; return; }
            }
            g_found.push_back(Found{ ad, ty, nm, rssi });
        });
        g_watcher.Start();
        g_scanning = true;
        return 0;
    } catch (hresult_error const &e) { return fail(err, en, "scan start failed: %s", to_string(e.message()).c_str()); }
}

extern "C" int ble_scan_stop(char *err, size_t en) {
    try {
        if (g_watcher) { g_watcher.Received(g_rx_token); g_watcher.Stop(); }
        g_scanning = false;
        return 0;
    } catch (hresult_error const &e) { return fail(err, en, "scan stop failed: %s", to_string(e.message()).c_str()); }
}

extern "C" int ble_scan_results(BleDev *out, int max) {
    std::lock_guard<std::mutex> l(g_mx);
    if (g_connected) return (int)g_snap.size();            // keep list stable while connected
    g_snap.clear();
    for (auto const &f : g_found) {
        if ((int)g_snap.size() >= max || (int)g_snap.size() >= BLE_MAX_DEVS) break;
        BleDev &d = out[g_snap.size()];
        std::snprintf(d.name, sizeof d.name, "%s", f.name.empty() ? "(unnamed)" : f.name.c_str());
        std::snprintf(d.addr, sizeof d.addr, "%s", addr_str(f.addr).c_str());
        d.rssi = f.rssi;
        g_snap.push_back(f);
    }
    return (int)g_snap.size();
}

// ---------------------------------------------------------------- connection
extern "C" void ble_disconnect(void) {
    g_connected = false;
    try {
        g_req = nullptr;
        { std::lock_guard<std::mutex> l(g_cm); g_chars.clear(); }
        if (g_sess) { g_sess.MaintainConnection(false); g_sess.Close(); g_sess = nullptr; }
        if (g_dev) {
            if (g_conn_token_set) { g_dev.ConnectionStatusChanged(g_conn_token); g_conn_token_set = false; }
            g_dev.Close(); g_dev = nullptr;
        }
    } catch (hresult_error const &) { /* best effort */ }
}

extern "C" int ble_connect(int index, char *err, size_t en) {
    Found f;
    { std::lock_guard<std::mutex> l(g_mx);
      if (index < 0 || index >= (int)g_snap.size()) return fail(err, en, "bad index");
      f = g_snap[(size_t)index]; }
    try {
        ble_disconnect();
        g_dev = BluetoothLEDevice::FromBluetoothAddressAsync(f.addr, f.type).get();
        if (!g_dev) return fail(err, en, "device not found");

        g_sess = GattSession::FromDeviceIdAsync(g_dev.BluetoothDeviceId()).get();
        g_sess.MaintainConnection(true);

        auto sr = g_dev.GetGattServicesAsync(BluetoothCacheMode::Uncached).get();
        if (sr.Status() != GattCommunicationStatus::Success)
            return fail(err, en, "service discovery failed (status %d)", (int)sr.Status());

        std::vector<Chr> found;
        for (auto const &s : sr.Services()) {
            GattCharacteristicsResult cr{ nullptr };
            try { cr = s.GetCharacteristicsAsync(BluetoothCacheMode::Uncached).get(); } catch (hresult_error const &) { continue; }
            if (cr.Status() != GattCommunicationStatus::Success) continue;
            std::string sid = guid_str(s.Uuid());
            for (auto const &c : cr.Characteristics()) {
                Chr x; x.c = c; x.svc = sid; x.chr = guid_str(c.Uuid());
                uint32_t p = (uint32_t)c.CharacteristicProperties();
                x.flags = ((p & 0x02) ? BLE_READ : 0) | ((p & 0x08) ? BLE_WRITE_REQ : 0) | ((p & 0x04) ? BLE_WRITE_CMD : 0) |
                          ((p & 0x10) ? BLE_NOTIFY : 0) | ((p & 0x20) ? BLE_INDICATE : 0);
                found.push_back(std::move(x));
            }
        }
        if (found.empty()) { ble_disconnect(); return fail(err, en, "no characteristics readable (access denied?)"); }
        { std::lock_guard<std::mutex> l(g_cm); g_chars = std::move(found); }

        g_conn_addr = f.addr;
        g_connected = true;
        g_conn_token = g_dev.ConnectionStatusChanged([](BluetoothLEDevice const &d, Windows::Foundation::IInspectable const &) {
            if (d.ConnectionStatus() == BluetoothConnectionStatus::Disconnected) g_connected = false;
        });
        g_conn_token_set = true;

        try {   // Windows 11: ask for a short connection interval
            g_req = g_dev.RequestPreferredConnectionParameters(BluetoothLEPreferredConnectionParameters::ThroughputOptimized());
            int st = (int)g_req.Status();
            note("conn-params request: %s (status %d)", st == 1 ? "granted" : st == 2 ? "device not available" : st == 3 ? "access denied" : "unspecified", st);
        } catch (hresult_error const &) { note("conn-params request not available"); }
        return 0;
    } catch (hresult_error const &e) {
        ble_disconnect();
        return fail(err, en, "connect failed: hr=0x%08x %s", (unsigned)e.code(), to_string(e.message()).c_str());
    }
}

extern "C" int ble_is_connected(void) { return g_connected ? 1 : 0; }   // no WinRT call: cheap

extern "C" int ble_connected_addr(char *out, size_t n) {
    if (!g_connected) return 1;
    std::snprintf(out, n, "%s", addr_str(g_conn_addr).c_str());
    return 0;
}

extern "C" int ble_list_chars(BleChar *out, int max) {
    std::lock_guard<std::mutex> l(g_cm);
    int k = 0;
    for (auto const &x : g_chars) {
        if (k >= max) break;
        std::snprintf(out[k].svc, sizeof out[k].svc, "%s", x.svc.c_str());
        std::snprintf(out[k].chr, sizeof out[k].chr, "%s", x.chr.c_str());
        out[k].flags = x.flags;
        k++;
    }
    return k;
}

// ---------------------------------------------------------------- I/O
extern "C" int ble_write(const char *svc, const char *chr, const uint8_t *data, size_t n,
                         int with_response, char *err, size_t en) {
    if (!g_connected) return fail(err, en, "not connected");
    GattCharacteristic c{ nullptr };
    bool nr_bad = false, found = false;
    {   std::lock_guard<std::mutex> l(g_cm);
        for (auto const &x : g_chars) if (ieq(x.svc, svc) && ieq(x.chr, chr)) { c = x.c; nr_bad = x.nr_bad; found = true; break; } }
    if (!found) return fail(err, en, "characteristic not found");
    try {
        DataWriter w;
        w.WriteBytes(array_view<uint8_t const>(data, static_cast<uint32_t>(n)));
        IBuffer buf = w.DetachBuffer();

        if (!with_response && !nr_bad) {
            auto r = c.WriteValueWithResultAsync(buf, GattWriteOption::WriteWithoutResponse).get();
            if (r.Status() == GattCommunicationStatus::Success) {
                if (!g_nr_announced) { g_nr_announced = true; note("write-without-response accepted by Windows (%.8s)", chr); }
                return 0;
            }
            int s1 = (int)r.Status();
            // Rejected. Retry with response. Only if THAT works is it this characteristic's no-response mode that is
            // unsupported (a read-only characteristic fails both ways and must not poison later writes elsewhere).
            auto r2 = c.WriteValueWithResultAsync(buf, GattWriteOption::WriteWithResponse).get();
            if (r2.Status() == GattCommunicationStatus::Success) {
                { std::lock_guard<std::mutex> l(g_cm);
                  for (auto &x : g_chars) if (ieq(x.svc, svc) && ieq(x.chr, chr)) { x.nr_bad = true; break; } }
                note("write-without-response rejected on %.8s (status %d); using write request for this characteristic", chr, s1);
                return 0;
            }
            return fail(err, en, "write rejected: no-response status %d, with-response status %d", s1, (int)r2.Status());
        }
        auto r2 = c.WriteValueWithResultAsync(buf, GattWriteOption::WriteWithResponse).get();
        if (r2.Status() != GattCommunicationStatus::Success)
            return fail(err, en, "write failed: status %d", (int)r2.Status());
        return 0;
    } catch (hresult_error const &e) {
        return fail(err, en, "write failed: hr=0x%08x %s", (unsigned)e.code(), to_string(e.message()).c_str());
    }
}

extern "C" int ble_read(const char *svc, const char *chr, uint8_t *out, size_t max, size_t *got, char *err, size_t en) {
    if (!g_connected) return fail(err, en, "not connected");
    GattCharacteristic c = find_chr(svc, chr);
    if (!c) return fail(err, en, "characteristic not found");
    try {
        auto r = c.ReadValueAsync(BluetoothCacheMode::Uncached).get();
        if (r.Status() != GattCommunicationStatus::Success) return fail(err, en, "read failed: status %d", (int)r.Status());
        auto rd = DataReader::FromBuffer(r.Value());
        uint32_t len = rd.UnconsumedBufferLength();
        uint32_t take = len < (uint32_t)max ? len : (uint32_t)max;
        if (take) rd.ReadBytes(array_view<uint8_t>(out, take));
        *got = take;
        return 0;
    } catch (hresult_error const &e) {
        return fail(err, en, "read failed: hr=0x%08x %s", (unsigned)e.code(), to_string(e.message()).c_str());
    }
}

extern "C" int ble_subscribe(const char *svc, const char *chr, char *err, size_t en) {
    if (!g_connected) return fail(err, en, "not connected");
    GattCharacteristic c = find_chr(svc, chr);
    if (!c) return fail(err, en, "characteristic not found");
    try {
        c.ValueChanged([](GattCharacteristic const &ch, GattValueChangedEventArgs const &a) {
            auto rd = DataReader::FromBuffer(a.CharacteristicValue());
            uint32_t n = rd.UnconsumedBufferLength();
            std::vector<uint8_t> v(n);
            if (n) rd.ReadBytes(v);
            char line[128]; int k = std::snprintf(line, sizeof line, "notify %.8s:", guid_str(ch.Uuid()).c_str());
            for (uint32_t i = 0; i < n && k < (int)sizeof line - 4; i++) k += std::snprintf(line + k, sizeof line - (size_t)k, " %02X", v[i]);
            std::lock_guard<std::mutex> l(g_nmx);
            if (g_nq.size() < 64) g_nq.emplace_back(line);
        });
        auto st = c.WriteClientCharacteristicConfigurationDescriptorAsync(GattClientCharacteristicConfigurationDescriptorValue::Notify).get();
        if (st != GattCommunicationStatus::Success) return fail(err, en, "subscribe failed: status %d", (int)st);
        return 0;
    } catch (hresult_error const &e) {
        return fail(err, en, "subscribe failed: hr=0x%08x %s", (unsigned)e.code(), to_string(e.message()).c_str());
    }
}

extern "C" int ble_poll_notify(char *line, size_t n) {
    std::lock_guard<std::mutex> l(g_nmx);
    if (g_nq.empty()) return 0;
    std::snprintf(line, n, "%s", g_nq.front().c_str());
    g_nq.pop_front();
    return 1;
}

extern "C" int ble_backend_note(char *out, size_t n) {
    std::lock_guard<std::mutex> l(g_nmx);
    if (g_notes.empty()) return 0;
    std::snprintf(out, n, "%s", g_notes.front().c_str());
    g_notes.pop_front();
    return 1;
}
