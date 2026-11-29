/* tools/ble_probe/ble_probe_win32.c - generic BLE explorer for reverse-engineering new devices.
 *
 * Scan -> connect to ANY device -> list every characteristic with its flags -> send raw hex,
 * read, subscribe to notifications. Uses the same ble/ backend as the app, so what works here
 * works in the real driver (same write modes, same latency).
 *
 * Payload box: hex bytes like  "03 01 0C 32"  (0x prefixes and commas are fine).
 * The token XX is replaced by the slider value (0..255); with "Live" ticked the payload is
 * sent every time you move the slider - the fast way to find what a byte does.
 */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ble/ble_backend.h"
#include "ble/ble_util.h"
#include "core/log.h"

#pragma comment(lib, "Comctl32.lib")

enum {
    ID_FILTER = 100, ID_SCAN, ID_CONNECT, ID_DISCONNECT, ID_DEVLIST, ID_CHRLIST,
    ID_HEX, ID_RESP, ID_WRITE, ID_READ, ID_SUB, ID_SUBALL, ID_SLIDER, ID_SLBL, ID_LIVE, ID_LOG,
    ID_PB_SLIDER, ID_PB_LABEL, ID_PB_INIT, ID_PB_START, ID_PB_STOP,
    ID_PS_M1, ID_PS_M2,
    IDT_TICK = 300, IDT_PB_TICK
};

static HWND g_filter, g_scan, g_devlist, g_chrlist, g_hex, g_resp, g_slider, g_slbl, g_live, g_log;
static HWND g_pb_slider, g_pb_label, g_main_window;
static int g_pb_initialized, g_pb_running, g_pb_subscribed;
static BleDev  g_devs[BLE_MAX_DEVS];
static BleChar g_chars[BLE_MAX_CHARS];
static int     g_nchars, g_scanning, g_was_connected;
static LARGE_INTEGER g_qpf;

static void append_log(const char *s) {
    int len = GetWindowTextLengthA(g_log);
    if (len > 80000) { SetWindowTextA(g_log, ""); len = 0; }
    SendMessageA(g_log, EM_SETSEL, (WPARAM)len, (LPARAM)len);
    SendMessageA(g_log, EM_REPLACESEL, FALSE, (LPARAM)s);
    SendMessageA(g_log, EM_SCROLLCARET, 0, 0);
}

static void ui_log(const char *fmt, ...) {
    char buf[600];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    app_log("probe", "%s", buf);
    size_t n = strlen(buf);
    if (n + 3 < sizeof buf) { buf[n] = '\r'; buf[n + 1] = '\n'; buf[n + 2] = 0; }
    append_log(buf);
}

/* "03 01, 0x0C XX" -> bytes. XX -> xx_val. Returns count, or -1 on a bad token. */
static int parse_hex(const char *s, uint8_t *out, int max, int xx_val, int *used_xx) {
    int n = 0;
    if (used_xx) *used_xx = 0;
    while (*s) {
        while (*s == ' ' || *s == ',' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        if (!*s) break;
        char tok[8]; int t = 0;
        while (*s && *s != ' ' && *s != ',' && *s != '\t' && *s != '\r' && *s != '\n' && t < 7) tok[t++] = *s++;
        tok[t] = 0;
        if (n >= max) return -1;
        if ((tok[0] == 'X' || tok[0] == 'x') && (tok[1] == 'X' || tok[1] == 'x') && !tok[2]) {
            out[n++] = (uint8_t)xx_val; if (used_xx) *used_xx = 1; continue;
        }
        const char *h = tok;
        if (h[0] == '0' && (h[1] == 'x' || h[1] == 'X')) h += 2;
        if (!*h || strlen(h) > 2) return -1;
        char *e = NULL; long v = strtol(h, &e, 16);
        if (*e) return -1;
        out[n++] = (uint8_t)v;
    }
    return n;
}

static int selected_char(void) {
    int i = (int)SendMessageA(g_chrlist, LB_GETCURSEL, 0, 0);
    return (i >= 0 && i < g_nchars) ? i : -1;
}

static int uuid_matches(const char *actual, const char *short_uuid) {
    size_t actual_len = strlen(actual);
    size_t short_len = strlen(short_uuid);
    if (actual_len == short_len) return _stricmp(actual, short_uuid) == 0;
    /* WinRT expands 16-bit Bluetooth UUIDs as 0000xxxx-0000-1000-8000-00805f9b34fb. */
    if (short_len == 4 && actual_len >= 9 && _strnicmp(actual, "0000", 4) == 0 &&
        _strnicmp(actual + 4, short_uuid, 4) == 0 && actual[8] == '-') return 1;
    return 0;
}

static int find_char(const char *svc, const char *chr) {
    for (int i = 0; i < g_nchars; i++) {
        if (uuid_matches(g_chars[i].svc, svc) && uuid_matches(g_chars[i].chr, chr)) return i;
    }
    return -1;
}

static int write_char(const char *svc, const char *chr, const uint8_t *data, size_t n) {
    int ci = find_char(svc, chr);
    if (ci < 0) {
        ui_log("PowerBlow characteristic %s/%s not found", svc, chr);
        return -1;
    }
    char err[240] = "";
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    int r = ble_write(g_chars[ci].svc, g_chars[ci].chr, data, n, 1, err, sizeof err);
    QueryPerformanceCounter(&b);
    long us = (long)((b.QuadPart - a.QuadPart) * 1000000 / g_qpf.QuadPart);
    char hex[100] = "";
    size_t k = 0;
    for (size_t i = 0; i < n && k < sizeof hex - 4; i++) k += (size_t)snprintf(hex + k, sizeof hex - k, "%02X ", data[i]);
    ui_log("PB WRITE %s/%s: %s-> %s (%ld us)", svc, chr, hex, r ? err : "ok", us);
    return r ? -1 : 0;
}

static int pb_intensity_byte(int percent) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    return 127 + (128 * percent + 50) / 100;
}

static void pb_update_label(void) {
    int percent = (int)SendMessageA(g_pb_slider, TBM_GETPOS, 0, 0);
    int value = pb_intensity_byte(percent);
    char line[80];
    snprintf(line, sizeof line, "%d%%  ->  %02X 04", percent, value);
    SetWindowTextA(g_pb_label, line);
}

static int pb_send_intensity(void) {
    int percent = (int)SendMessageA(g_pb_slider, TBM_GETPOS, 0, 0);
    uint8_t payload[2] = { (uint8_t)pb_intensity_byte(percent), 0x04 };
    return write_char("1400", "1401", payload, sizeof payload);
}

static int pb_initialize(void) {
    if (!ble_is_connected()) {
        ui_log("PowerBlow init requires a BLE connection");
        return -1;
    }
    if (g_pb_initialized) {
        ui_log("PowerBlow is already initialized for this connection");
        return 0;
    }

    /* Subscribe to the same status characteristics used by FeelConnect. */
    if (!g_pb_subscribed) {
        const char *subs[][2] = {
            { "180F", "2A19" }, { "1400", "1401" }, { "1400", "1402" },
            { "1600", "1601" }, { "1900", "1903" }
        };
        for (size_t i = 0; i < sizeof subs / sizeof subs[0]; i++) {
            int ci = find_char(subs[i][0], subs[i][1]);
            if (ci >= 0) {
                char err[200] = "";
                if (ble_subscribe(g_chars[ci].svc, g_chars[ci].chr, err, sizeof err))
                    ui_log("PB subscribe %s failed: %s", subs[i][1], err);
                else
                    ui_log("PB subscribed %s", subs[i][1]);
            }
        }
        g_pb_subscribed = 1;
    }

    const uint8_t init_payload[] = { 0x00, 0x32, 0x00, 0x00, 0x00 };
    if (write_char("1900", "1902", init_payload, sizeof init_payload)) return -1;
    g_pb_initialized = 1;
    ui_log("PowerBlow initialized");
    return 0;
}

static int pb_set_release(int released) {
    const uint8_t release_payload[] = { 0xFF, 0x04 };
    const uint8_t active_payload[] = { 0x00, 0x04 };
    const uint8_t *payload = released ? release_payload : active_payload;
    return write_char("1400", "1402", payload, 2);
}

static void pb_stop(void) {
    int was_running = g_pb_running;
    KillTimer(g_main_window, IDT_PB_TICK);
    g_pb_running = 0;
    if (ble_is_connected()) {
        const uint8_t stop_payload[] = { 0x00, 0xFF, 0x00, 0x00 };
        write_char("1600", "1601", stop_payload, sizeof stop_payload);
        if (pb_set_release(1))
            ui_log("PowerBlow release command failed");
        else
            ui_log("PowerBlow release state enabled");
    }
    if (was_running) ui_log("PowerBlow intensity refresh stopped");
}

static void pb_start(void) {
    if (!ble_is_connected()) {
        ui_log("connect to the PowerBlow R1 first");
        return;
    }
    if (g_pb_running) {
        ui_log("PowerBlow test is already running");
        return;
    }
    if (!g_pb_initialized && pb_initialize()) return;

    /* Clear the 1400/1402 release state before starting the 1600/1601 actuator. */
    if (pb_set_release(0)) return;

    const uint8_t start_payload[] = { 0xFF, 0x00, 0x00, 0x00 };
    if (write_char("1600", "1601", start_payload, sizeof start_payload)) {
        pb_set_release(1);
        return;
    }
    if (pb_send_intensity()) {
        const uint8_t stop_payload[] = { 0x00, 0xFF, 0x00, 0x00 };
        write_char("1600", "1601", stop_payload, sizeof stop_payload);
        pb_set_release(1);
        return;
    }
    g_pb_running = 1;
    SetTimer(g_main_window, IDT_PB_TICK, 120, NULL);
    ui_log("PowerBlow test started; release cleared and intensity refreshing every ~120 ms");
}

static void flags_str(unsigned f, char *o, size_t n) {
    snprintf(o, n, "%s%s%s%s%s", (f & BLE_READ) ? "read " : "", (f & BLE_WRITE_REQ) ? "write " : "",
             (f & BLE_WRITE_CMD) ? "write-no-resp " : "", (f & BLE_NOTIFY) ? "notify " : "", (f & BLE_INDICATE) ? "indicate" : "");
}

static void do_write(int xx) {
    int ci = selected_char();
    if (ci < 0) { ui_log("select a characteristic first"); return; }
    char txt[256]; GetWindowTextA(g_hex, txt, sizeof txt);
    uint8_t buf[64]; int used = 0;
    int n = parse_hex(txt, buf, sizeof buf, xx, &used);
    if (n < 0) { ui_log("bad hex payload: %s", txt); return; }
    int resp = (SendMessageA(g_resp, BM_GETCHECK, 0, 0) == BST_CHECKED);
    char err[240] = "";
    LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
    int r = ble_write(g_chars[ci].svc, g_chars[ci].chr, buf, (size_t)n, resp, err, sizeof err);
    QueryPerformanceCounter(&b);
    long us = (long)((b.QuadPart - a.QuadPart) * 1000000 / g_qpf.QuadPart);
    char hex[200]; int k = 0;
    for (int i = 0; i < n && k < 190; i++) k += snprintf(hex + k, sizeof hex - (size_t)k, "%02X ", buf[i]);
    ui_log("WRITE%s %.8s: %s-> %s (%ld us)", resp ? "(resp)" : "(no-resp)", g_chars[ci].chr, hex, r ? err : "ok", us);
    (void)used;
}

static void rebuild_devlist(void) {
    int n = ble_scan_results(g_devs, BLE_MAX_DEVS);
    char filt[64]; GetWindowTextA(g_filter, filt, sizeof filt);
    char sel_addr[48] = "";
    int cur = (int)SendMessageA(g_devlist, LB_GETCURSEL, 0, 0);
    if (cur >= 0) {
        int idx = (int)SendMessageA(g_devlist, LB_GETITEMDATA, (WPARAM)cur, 0);
        if (idx >= 0 && idx < n) snprintf(sel_addr, sizeof sel_addr, "%s", g_devs[idx].addr);
    }
    SendMessageA(g_devlist, WM_SETREDRAW, FALSE, 0);
    SendMessageA(g_devlist, LB_RESETCONTENT, 0, 0);
    for (int i = 0; i < n; i++) {
        if (filt[0]) {   /* case-insensitive substring match */
            char a[64], b[64];
            size_t j;
            for (j = 0; g_devs[i].name[j] && j < 63; j++) {
                a[j] = (char)tolower((unsigned char)g_devs[i].name[j]);
            }
            a[j] = 0;
            for (j = 0; filt[j] && j < 63; j++) {
                b[j] = (char)tolower((unsigned char)filt[j]);
            }
            b[j] = 0;
            if (!strstr(a, b)) continue;
        }
        char line[160];
        snprintf(line, sizeof line, "%-22s %s  %d dBm", g_devs[i].name, g_devs[i].addr, g_devs[i].rssi);
        int row = (int)SendMessageA(g_devlist, LB_ADDSTRING, 0, (LPARAM)line);
        SendMessageA(g_devlist, LB_SETITEMDATA, (WPARAM)row, (LPARAM)i);
        if (sel_addr[0] && strcmp(sel_addr, g_devs[i].addr) == 0) SendMessageA(g_devlist, LB_SETCURSEL, (WPARAM)row, 0);
    }
    SendMessageA(g_devlist, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_devlist, NULL, TRUE);
}

static void toggle_scan(void) {
    char err[200];
    if (g_scanning) {
        ble_scan_stop(err, sizeof err); g_scanning = 0; SetWindowTextA(g_scan, "Scan");
        ui_log("scan stopped");
    } else {
        if (ble_is_connected()) { ui_log("disconnect first"); return; }
        if (ble_scan_start(err, sizeof err)) { ui_log("scan failed: %s", err); return; }
        g_scanning = 1; SetWindowTextA(g_scan, "Stop");
        ui_log("scanning...");
    }
}

static void do_connect(void) {
    int cur = (int)SendMessageA(g_devlist, LB_GETCURSEL, 0, 0);
    if (cur < 0) { ui_log("select a device first"); return; }
    int idx = (int)SendMessageA(g_devlist, LB_GETITEMDATA, (WPARAM)cur, 0);
    char err[240];
    if (g_scanning) toggle_scan();
    ui_log("connecting to %s ...", g_devs[idx].name);
    UpdateWindow(g_log);
    if (ble_connect(idx, err, sizeof err)) { ui_log("connect failed: %s", err); return; }
    g_was_connected = 1;
    g_nchars = ble_list_chars(g_chars, BLE_MAX_CHARS);
    SendMessageA(g_chrlist, LB_RESETCONTENT, 0, 0);
    ui_log("connected. %d characteristics:", g_nchars);
    for (int i = 0; i < g_nchars; i++) {
        char fl[64], line[200];
        flags_str(g_chars[i].flags, fl, sizeof fl);
        snprintf(line, sizeof line, "%.8s/%.8s  %s", g_chars[i].svc, g_chars[i].chr, fl);
        SendMessageA(g_chrlist, LB_ADDSTRING, 0, (LPARAM)line);
        ui_log("  svc %s  chr %s  %s", g_chars[i].svc, g_chars[i].chr, fl);
    }
    ble_log_characteristics("probe");
}

static void do_disconnect(void) {
    pb_stop();
    ble_disconnect(); g_was_connected = 0; g_nchars = 0;
    g_pb_initialized = 0; g_pb_subscribed = 0;
    SendMessageA(g_chrlist, LB_RESETCONTENT, 0, 0);
    ui_log("disconnected");
}

static void select_powershot_motor_preset(int motor)
{
    if (!ble_is_connected()) { ui_log("connect to the PowerShot first"); return; }

    int found = -1;
    for (int i = 0; i < g_nchars; i++)
    {
        if (_stricmp(g_chars[i].svc, "00001400-0000-1000-8000-00805f9b34fb") == 0 &&
            _stricmp(g_chars[i].chr, "00001801-0000-1000-8000-00805f9b34fb") == 0)
        {
            found = i;
            break;
        }
    }
    if (found < 0) { ui_log("PowerShot TX characteristic 1801 was not found"); return; }

    SendMessageA(g_chrlist, LB_SETCURSEL, (WPARAM)found, 0);
    SetWindowTextA(g_hex, motor == 1 ? "01 00 00 XX 00 00" : "01 00 00 00 XX 00");
    SendMessageA(g_resp, BM_SETCHECK, BST_CHECKED, 0);
    SendMessageA(g_live, BM_SETCHECK, BST_UNCHECKED, 0);
    SendMessageA(g_slider, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
    SendMessageA(g_slider, TBM_SETPOS, TRUE, 0);
    SetWindowTextA(g_slbl, "XX = 0 (0x00)");
    ui_log("PowerShot motor %d preset selected; set 0-100 and press Write (or enable Live)", motor);
}

static void do_read(void) {
    int ci = selected_char();
    if (ci < 0) { ui_log("select a characteristic first"); return; }
    uint8_t buf[512]; size_t got = 0; char err[240];
    if (ble_read(g_chars[ci].svc, g_chars[ci].chr, buf, sizeof buf, &got, err, sizeof err)) { ui_log("READ %.8s failed: %s", g_chars[ci].chr, err); return; }
    char hex[1200] = "", asc[260] = ""; size_t k = 0;
    for (size_t i = 0; i < got && k < sizeof hex - 4; i++) k += (size_t)snprintf(hex + k, sizeof hex - k, "%02X ", buf[i]);
    for (size_t i = 0; i < got && i < 255; i++) asc[i] = (buf[i] >= 32 && buf[i] < 127) ? (char)buf[i] : '.';
    ui_log("READ %.8s (%d bytes): %s | %s", g_chars[ci].chr, (int)got, hex, asc);
}

static void do_subscribe(void) {
    int ci = selected_char();
    if (ci < 0) { ui_log("select a characteristic first"); return; }
    char err[240];
    if (ble_subscribe(g_chars[ci].svc, g_chars[ci].chr, err, sizeof err)) ui_log("SUBSCRIBE %.8s failed: %s", g_chars[ci].chr, err);
    else ui_log("subscribed to %.8s - notifications will appear here", g_chars[ci].chr);
}

static void do_subscribe_all(void) {
    int ok = 0, bad = 0;
    for (int i = 0; i < g_nchars; i++) {
        if (!(g_chars[i].flags & (BLE_NOTIFY | BLE_INDICATE))) continue;
        char err[240];
        if (ble_subscribe(g_chars[i].svc, g_chars[i].chr, err, sizeof err)) { ui_log("  subscribe %.8s failed: %s", g_chars[i].chr, err); bad++; }
        else { ui_log("  subscribed %.8s", g_chars[i].chr); ok++; }
    }
    ui_log("subscribed to %d characteristics (%d failed). Notifications will appear here.", ok, bad);
}

static HWND mk(const char *cls, const char *txt, DWORD style, int x, int y, int w, int h, HWND parent, int id) {
    HWND c = CreateWindowA(cls, txt, WS_CHILD | WS_VISIBLE | style, x, y, w, h, parent, (HMENU)(INT_PTR)id, NULL, NULL);
    SendMessageA(c, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
    return c;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        g_main_window = hwnd;
        QueryPerformanceFrequency(&g_qpf);
        INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_BAR_CLASSES };
        InitCommonControlsEx(&icc);
        mk("STATIC", "Name filter:", 0, 10, 14, 75, 18, hwnd, 0);
        g_filter = mk("EDIT", "", WS_BORDER | ES_AUTOHSCROLL, 90, 10, 120, 22, hwnd, ID_FILTER);
        g_scan = mk("BUTTON", "Scan", 0, 220, 9, 70, 24, hwnd, ID_SCAN);
        mk("BUTTON", "Connect", 0, 296, 9, 80, 24, hwnd, ID_CONNECT);
        mk("BUTTON", "Disconnect", 0, 382, 9, 90, 24, hwnd, ID_DISCONNECT);
        mk("BUTTON", "PS Motor 1", 0, 480, 9, 82, 24, hwnd, ID_PS_M1);
        mk("BUTTON", "PS Motor 2", 0, 568, 9, 82, 24, hwnd, ID_PS_M2);
        g_devlist = mk("LISTBOX", "", WS_BORDER | WS_VSCROLL | LBS_NOTIFY, 10, 40, 462, 110, hwnd, ID_DEVLIST);
        g_chrlist = mk("LISTBOX", "", WS_BORDER | WS_VSCROLL | LBS_NOTIFY, 482, 40, 268, 110, hwnd, ID_CHRLIST);
        mk("STATIC", "Payload (hex; XX = slider value):", 0, 10, 160, 250, 18, hwnd, 0);
        g_hex = mk("EDIT", "00", WS_BORDER | ES_AUTOHSCROLL, 10, 180, 390, 22, hwnd, ID_HEX);
        g_resp = mk("BUTTON", "with response", BS_AUTOCHECKBOX, 410, 181, 100, 20, hwnd, ID_RESP);
        mk("BUTTON", "Write", 0, 515, 179, 50, 24, hwnd, ID_WRITE);
        mk("BUTTON", "Read", 0, 570, 179, 50, 24, hwnd, ID_READ);
        mk("BUTTON", "Sub", 0, 625, 179, 55, 24, hwnd, ID_SUB);
        mk("BUTTON", "Sub all", 0, 685, 179, 65, 24, hwnd, ID_SUBALL);
        g_slider = mk(TRACKBAR_CLASSA, "", TBS_HORZ | TBS_AUTOTICKS, 10, 210, 520, 32, hwnd, ID_SLIDER);
        SendMessageA(g_slider, TBM_SETRANGE, TRUE, MAKELONG(0, 255));
        SendMessageA(g_slider, TBM_SETTICFREQ, 16, 0);
        g_slbl = mk("STATIC", "XX = 0 (0x00)", 0, 540, 216, 110, 18, hwnd, ID_SLBL);
        g_live = mk("BUTTON", "Live", BS_AUTOCHECKBOX, 660, 214, 80, 20, hwnd, ID_LIVE);
        mk("STATIC", "PowerBlow R1 test (0-100%):", 0, 10, 250, 190, 18, hwnd, 0);
        g_pb_slider = mk(TRACKBAR_CLASSA, "", TBS_HORZ | TBS_AUTOTICKS, 10, 270, 430, 32, hwnd, ID_PB_SLIDER);
        SendMessageA(g_pb_slider, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
        SendMessageA(g_pb_slider, TBM_SETPOS, TRUE, 50);
        SendMessageA(g_pb_slider, TBM_SETTICFREQ, 10, 0);
        g_pb_label = mk("STATIC", "50%  ->  BF 04", 0, 450, 278, 105, 20, hwnd, ID_PB_LABEL);
        mk("BUTTON", "PB Init", 0, 555, 266, 58, 26, hwnd, ID_PB_INIT);
        mk("BUTTON", "Start", 0, 618, 266, 58, 26, hwnd, ID_PB_START);
        mk("BUTTON", "STOP", 0, 681, 266, 58, 26, hwnd, ID_PB_STOP);
        g_log = CreateWindowA("EDIT", "", WS_CHILD | WS_VISIBLE | WS_BORDER | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                              10, 310, 740, 355, hwnd, (HMENU)(INT_PTR)ID_LOG, NULL, NULL);
        SendMessageA(g_log, WM_SETFONT, (WPARAM)GetStockObject(ANSI_FIXED_FONT), TRUE);
        SendMessageA(g_log, EM_SETLIMITTEXT, 200000, 0);

        app_log_init("tri_player.log");
        char err[240];
        if (ble_init(err, sizeof err)) ui_log("Bluetooth init failed: %s", err);
        else ui_log("ready. Press Scan, pick your device, Connect.");
        SetTimer(hwnd, IDT_TICK, 250, NULL);
        return 0;
    }
    case WM_TIMER: {
        if (wp == IDT_TICK) {
            if (g_scanning) rebuild_devlist();
            char line[200];
            while (ble_poll_notify(line, sizeof line)) ui_log("%s", line);
            while (ble_backend_note(line, sizeof line)) ui_log("BLE: %s", line);
            if (g_was_connected && !ble_is_connected()) {
                ui_log("link lost");
                g_was_connected = 0;
                g_pb_running = 0;
                g_pb_initialized = 0;
                g_pb_subscribed = 0;
                KillTimer(hwnd, IDT_PB_TICK);
            }
            app_log_flush();
            return 0;
        }
        if (wp == IDT_PB_TICK && g_pb_running) {
            if (!ble_is_connected()) {
                g_pb_running = 0;
                g_pb_initialized = 0;
                g_pb_subscribed = 0;
                KillTimer(hwnd, IDT_PB_TICK);
                ui_log("PowerBlow refresh stopped: BLE disconnected");
            } else {
                if (pb_send_intensity()) pb_stop();
            }
            return 0;
        }
        break;
    }
    case WM_HSCROLL:
        if ((HWND)lp == g_pb_slider) {
            pb_update_label();
        } else if ((HWND)lp == g_slider) {
            int v = (int)SendMessageA(g_slider, TBM_GETPOS, 0, 0);
            char b[40]; snprintf(b, sizeof b, "XX = %d (0x%02X)", v, v);
            SetWindowTextA(g_slbl, b);
            if (SendMessageA(g_live, BM_GETCHECK, 0, 0) == BST_CHECKED && ble_is_connected()) do_write(v);
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp)) {
        case ID_SCAN: toggle_scan(); break;
        case ID_CONNECT: do_connect(); break;
        case ID_DISCONNECT: do_disconnect(); break;
        case ID_WRITE: do_write((int)SendMessageA(g_slider, TBM_GETPOS, 0, 0)); break;
        case ID_READ: do_read(); break;
        case ID_SUB: do_subscribe(); break;
        case ID_SUBALL: do_subscribe_all(); break;
        case ID_PS_M1: select_powershot_motor_preset(1); break;
        case ID_PS_M2: select_powershot_motor_preset(2); break;
        case ID_PB_INIT: pb_initialize(); break;
        case ID_PB_START: pb_start(); break;
        case ID_PB_STOP: pb_stop(); break;
        case ID_FILTER: if (HIWORD(wp) == EN_CHANGE && g_scanning) rebuild_devlist(); break;
        }
        return 0;
    case WM_DESTROY:
        pb_stop();
        KillTimer(hwnd, IDT_TICK);
        KillTimer(hwnd, IDT_PB_TICK);
        if (g_scanning) { char e[8]; ble_scan_stop(e, sizeof e); }
        ble_shutdown();
        app_log_shutdown();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmd, int show) {
    (void)hPrev; (void)cmd;
    WNDCLASSA wc = { 0 };
    wc.lpfnWndProc = wnd_proc; wc.hInstance = hInst; wc.lpszClassName = "BleProbe";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassA(&wc);
    HWND w = CreateWindowA("BleProbe", "BLE Probe - Tri_Player tools", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                           CW_USEDEFAULT, CW_USEDEFAULT, 776, 710, NULL, NULL, hInst, NULL);
    ShowWindow(w, show);
    MSG m;
    while (GetMessageA(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageA(&m); }
    return 0;
}
