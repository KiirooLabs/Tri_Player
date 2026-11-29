#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "ble/ble_backend.h"
#include "core/funscript.h"
#include "core/log.h"
#include "devices/keon2/keon2_engine.h"
#include "devices/powerblow/powerblow_engine.h"
#include "devices/powershot/powershot_engine.h"

#pragma comment(lib, "Comctl32.lib")

#ifndef TARGET_DEVICE_NAME
#define TARGET_DEVICE_NAME "KEON2"
#endif
#define KEON2_POS_MIN 0
#define KEON2_POS_MAX 99
#define FUNSCRIPT_PATH "assets/temp.funscript"

enum {
    IDC_TAB = 100,
    IDC_BTN_DISC = 101, IDC_BTN_RESCAN, IDC_BTN_PLAY, IDC_BTN_STOP, IDC_BTN_CALIB, IDC_BTN_LEADM, IDC_BTN_LEADP,
    IDC_LBL_TOP, IDC_LBL_BOT, IDC_LBL_VAL, IDC_LBL_STATUS, IDC_LBL_STATS, IDC_SLIDER_RNG,
    IDC_PB_STATUS = 301, IDC_PB_SCAN, IDC_PB_CONNECT, IDC_PB_DISCONNECT, IDC_PB_DEVICES,
    IDC_PB_STATE, IDC_PB_NOTIFY,
    IDC_PS_STATUS = 401, IDC_PS_SCAN, IDC_PS_CONNECT, IDC_PS_DISCONNECT, IDC_PS_DEVICES,
    IDC_PS_MOTOR1, IDC_PS_MOTOR2, IDC_PS_MOTOR1_VAL, IDC_PS_MOTOR2_VAL, IDC_PS_STOP,
    IDC_PS_BATTERY, IDC_PS_NOTIFY, IDC_PS_MAX_INTENSITY, IDC_PS_MAX_INTENSITY_VAL,
    IDT_POLL = 201, IDT_CLOCK, IDT_PB_UI, IDT_PS_UI
};

static HWND g_tab;
static HWND g_slider, g_lbl_val, g_lbl_status, g_lbl_stats, g_btn_play, g_main_hwnd;
static HWND g_keon_controls[20];
static int g_keon_control_count;
static HWND g_pb_controls[12];
static int g_pb_control_count;
static HWND g_ps_controls[16];
static int g_ps_control_count;
static HWND g_pb_status, g_pb_devices, g_pb_state, g_pb_notify;
static HWND g_ps_status, g_ps_devices, g_ps_motor1, g_ps_motor2;
static HWND g_ps_motor1_val, g_ps_motor2_val, g_ps_battery, g_ps_notify;
static HWND g_ps_max_intensity, g_ps_max_intensity_val;
static BleDev g_devs[BLE_MAX_DEVS];
static BleAuxDev g_pb_devs[POWERBLOW_MAX_DEVS];
static int g_pb_dev_count;
static BleAuxDev g_ps_devs[POWERSHOT_MAX_DEVS];
static int g_ps_dev_count;
static Funscript g_script;
static int g_loaded = 0;
static int g_scanning = 0, g_auto_connect = 1, g_was_connected = 0;
static int g_pb_scanning = 0;
static int g_ps_scanning = 0;
static DWORD g_disconnected_at_ms = 0;
static int64_t g_media_ms = 0;
static LONGLONG g_clock_t0 = 0;
static int g_playing = 0;
static LARGE_INTEGER g_qpf;

static void log_line(const char *msg) { app_log("ui", "%s", msg); }
static void set_status(const char *msg) { SetWindowTextA(g_lbl_status, msg); }
static void add_keon(HWND h) { if (g_keon_control_count < 20) g_keon_controls[g_keon_control_count++] = h; }
static void add_pb(HWND h) { if (g_pb_control_count < 12) g_pb_controls[g_pb_control_count++] = h; }
static void add_ps(HWND h) { if (g_ps_control_count < 16) g_ps_controls[g_ps_control_count++] = h; }

static void show_tab(int tab)
{
    for (int i = 0; i < g_keon_control_count; i++) ShowWindow(g_keon_controls[i], tab == 0 ? SW_SHOW : SW_HIDE);
    for (int i = 0; i < g_pb_control_count; i++) ShowWindow(g_pb_controls[i], tab == 1 ? SW_SHOW : SW_HIDE);
    for (int i = 0; i < g_ps_control_count; i++) ShowWindow(g_ps_controls[i], tab == 2 ? SW_SHOW : SW_HIDE);
}

static int get_range_percent(void)
{
    int raw = (int)SendMessageA(g_slider, TBM_GETPOS, 0, 0);
    int pct = KEON2_POS_MAX - raw;
    return pct < KEON2_POS_MIN ? KEON2_POS_MIN : pct > KEON2_POS_MAX ? KEON2_POS_MAX : pct;
}

static void update_range_label(int pct)
{
    char b[32]; snprintf(b, sizeof b, "%d%%", pct); SetWindowTextA(g_lbl_val, b);
}

static int64_t media_now(void)
{
    if (!g_playing) return g_media_ms;
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    return g_media_ms + (int64_t)((n.QuadPart - g_clock_t0) * 1000 / g_qpf.QuadPart);
}

static int script_position_at(int64_t media_ms)
{
    if (!g_script.actions || !g_script.count) return 100;
    if (media_ms <= (int64_t)g_script.actions[0].at) return g_script.actions[0].pos;
    for (size_t i = 1; i < g_script.count; i++)
    {
        const FunscriptAction *a = &g_script.actions[i - 1];
        const FunscriptAction *b = &g_script.actions[i];
        if (media_ms <= (int64_t)b->at)
        {
            uint32_t span = b->at - a->at;
            if (!span) return b->pos;
            double t = (double)(media_ms - a->at) / (double)span;
            return (int)(a->pos + (b->pos - a->pos) * t + 0.5);
        }
    }
    return g_script.actions[g_script.count - 1].pos;
}

static void play_pause(void)
{
    if (!ble_is_connected()) { set_status("Connect to KEON2 first"); return; }
    if (!g_loaded)
    {
        char err[200];
        if (funscript_load(FUNSCRIPT_PATH, &g_script, err, sizeof err)) { set_status(err); return; }
        keon2_script_set(g_script.actions, g_script.count);
        g_loaded = 1;
    }
    if (g_playing)
    {
        g_media_ms = media_now(); g_playing = 0;
        keon2_clock(g_media_ms, 0);
        powerblow_set_keon_position(script_position_at(g_media_ms));
        powershot_set_funscript_position(script_position_at(g_media_ms), 0);
        SetWindowTextA(g_btn_play, "Play");
        set_status("Paused");
    }
    else
    {
        QueryPerformanceCounter((LARGE_INTEGER *)&g_clock_t0);
        g_playing = 1;
        keon2_clock(g_media_ms, 1);
        powerblow_set_keon_position(script_position_at(g_media_ms));
        powershot_set_funscript_position(script_position_at(g_media_ms), 1);
        SetWindowTextA(g_btn_play, "Pause");
        set_status("Playing temp.funscript...");
    }
}

static void stop_playback(void)
{
    g_playing = 0; g_media_ms = 0;
    keon2_clock(0, 0);
    powerblow_set_keon_position(100);
    powershot_set_funscript_position(100, 0);
    if (g_btn_play) SetWindowTextA(g_btn_play, "Play");
}

static void start_scan_for_target(void)
{
    char err[256], msg[360];
    if (g_scanning) return;
    if (ble_scan_start(err, sizeof err) == 0)
    {
        g_scanning = 1; g_auto_connect = 1;
        set_status("Scanning for " TARGET_DEVICE_NAME "...");
        log_line("Keon scan started");
    }
    else { snprintf(msg, sizeof msg, "Scan error: %s", err); set_status(msg); log_line(msg); }
}

static void stop_scan_if_running(void)
{
    char err[256];
    if (g_scanning) { ble_scan_stop(err, sizeof err); g_scanning = 0; }
}

static void handle_link_lost(const char *reason)
{
    char b[380];
    stop_playback(); ble_disconnect(); g_was_connected = 0;
    g_disconnected_at_ms = GetTickCount();
    snprintf(b, sizeof b, "Keon link lost: %s", reason); log_line(b);
    set_status(g_auto_connect ? "Keon disconnected - waiting to rescan..." : "Keon disconnected (hit Rescan)");
}

static void poll_scan_and_connection(void)
{
    char err[256], msg[360];
    if (ble_is_connected()) { g_was_connected = 1; return; }
    if (g_was_connected) { handle_link_lost("connection dropped"); return; }
    if (g_auto_connect && !g_scanning)
    {
        if (!g_disconnected_at_ms || GetTickCount() - g_disconnected_at_ms >= 1500) start_scan_for_target();
        return;
    }
    if (!g_scanning || !g_auto_connect) return;
    int count = ble_scan_results(g_devs, BLE_MAX_DEVS);
    for (int i = 0; i < count; i++)
    {
        if (strcmp(g_devs[i].name, TARGET_DEVICE_NAME) == 0)
        {
            stop_scan_if_running(); set_status("Found " TARGET_DEVICE_NAME ", connecting...");
            if (ble_connect(i, err, sizeof err) == 0)
            {
                g_was_connected = 1; g_disconnected_at_ms = 0;
                keon2_log_chars(); set_status("Keon connected - ready to play");
            }
            else { snprintf(msg, sizeof msg, "Connect failed: %s", err); set_status(msg); g_disconnected_at_ms = GetTickCount(); }
            break;
        }
    }
}

static void pb_scan(void)
{
    char err[256];
    if (g_ps_scanning) { powershot_scan_stop(err, sizeof err); g_ps_scanning = 0; }
    if (g_pb_scanning) { powerblow_scan_stop(err, sizeof err); g_pb_scanning = 0; }
    SendMessageA(g_pb_devices, CB_RESETCONTENT, 0, 0);
    g_pb_dev_count = 0;
    if (powerblow_scan_start(err, sizeof err) == 0)
    {
        g_pb_scanning = 1;
        SetWindowTextA(g_pb_status, "Scanning for PowerBlow R1...");
    }
    else SetWindowTextA(g_pb_status, err);
}

static void pb_update_scan_results(void)
{
    if (!g_pb_scanning) return;
    int count = powerblow_scan_results(g_pb_devs, POWERBLOW_MAX_DEVS);
    if (count > POWERBLOW_MAX_DEVS) count = POWERBLOW_MAX_DEVS;
    if (count == g_pb_dev_count) return;
    g_pb_dev_count = count;
    SendMessageA(g_pb_devices, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < count; i++)
    {
        char b[180];
        snprintf(b, sizeof b, "%s  [%s]  RSSI %d", g_pb_devs[i].name, g_pb_devs[i].addr, g_pb_devs[i].rssi);
        SendMessageA(g_pb_devices, CB_ADDSTRING, 0, (LPARAM)b);
    }
    if (count) SendMessageA(g_pb_devices, CB_SETCURSEL, 0, 0);
}

static void pb_connect_selected(void)
{
    int index = (int)SendMessageA(g_pb_devices, CB_GETCURSEL, 0, 0);
    char err[256];
    if (index < 0 || index >= g_pb_dev_count) { SetWindowTextA(g_pb_status, "Scan and select a device first"); return; }
    if (g_pb_scanning) { powerblow_scan_stop(err, sizeof err); g_pb_scanning = 0; }
    SetWindowTextA(g_pb_status, "Connecting to PowerBlow...");
    if (powerblow_connect(index, err, sizeof err) == 0) SetWindowTextA(g_pb_status, "Connected to PowerBlow R1");
    else SetWindowTextA(g_pb_status, err);
}

static void ps_scan(void)
{
    char err[256];
    if (g_pb_scanning) { powerblow_scan_stop(err, sizeof err); g_pb_scanning = 0; }
    if (g_ps_scanning)
    {
        powershot_scan_stop(err, sizeof err);
        g_ps_scanning = 0;
        SetWindowTextA(g_ps_status, "Scan stopped");
        return;
    }

    SendMessageA(g_ps_devices, CB_RESETCONTENT, 0, 0);
    g_ps_dev_count = 0;
    if (powershot_scan_start(err, sizeof err) == 0)
    {
        g_ps_scanning = 1;
        SetWindowTextA(g_ps_status, "Scanning for PowerShot...");
    }
    else SetWindowTextA(g_ps_status, err);
}

static void ps_update_scan_results(void)
{
    if (!g_ps_scanning) return;
    int count = powershot_scan_results(g_ps_devs, POWERSHOT_MAX_DEVS);
    if (count > POWERSHOT_MAX_DEVS) count = POWERSHOT_MAX_DEVS;
    if (count == g_ps_dev_count) return;
    g_ps_dev_count = count;
    SendMessageA(g_ps_devices, CB_RESETCONTENT, 0, 0);
    for (int i = 0; i < count; i++)
    {
        char b[180];
        snprintf(b, sizeof b, "%s  [%s]  RSSI %d", g_ps_devs[i].name, g_ps_devs[i].addr, g_ps_devs[i].rssi);
        SendMessageA(g_ps_devices, CB_ADDSTRING, 0, (LPARAM)b);
    }
    if (count) SendMessageA(g_ps_devices, CB_SETCURSEL, 0, 0);
}

static void ps_connect_selected(void)
{
    int index = (int)SendMessageA(g_ps_devices, CB_GETCURSEL, 0, 0);
    char err[256];
    if (index < 0 || index >= g_ps_dev_count)
    {
        SetWindowTextA(g_ps_status, "Scan and select a device first");
        return;
    }
    if (g_ps_scanning)
    {
        powershot_scan_stop(err, sizeof err);
        g_ps_scanning = 0;
    }
    SetWindowTextA(g_ps_status, "Connecting to PowerShot...");
    if (powershot_connect(index, err, sizeof err) == 0)
        SetWindowTextA(g_ps_status, "Connected to PowerShot");
    else SetWindowTextA(g_ps_status, err);
}

static void ps_update_motor_labels(void)
{
    char b[40];
    int m1 = (int)SendMessageA(g_ps_motor1, TBM_GETPOS, 0, 0);
    int m2 = (int)SendMessageA(g_ps_motor2, TBM_GETPOS, 0, 0);
    snprintf(b, sizeof b, "Motor 1: %d%%", m1); SetWindowTextA(g_ps_motor1_val, b);
    snprintf(b, sizeof b, "Motor 2: %d%%", m2); SetWindowTextA(g_ps_motor2_val, b);
    powershot_set_motors(m1, m2);
}

static void ps_update_max_intensity(void)
{
    int value = (int)SendMessageA(g_ps_max_intensity, TBM_GETPOS, 0, 0);
    char b[48];
    snprintf(b, sizeof b, "Maximum intensity: %d%%", value);
    SetWindowTextA(g_ps_max_intensity_val, b);
    powershot_set_max_intensity(value);
}

static void create_ui(HWND hwnd)
{
    TCITEMA ti;
    g_tab = CreateWindowA(WC_TABCONTROLA, "", WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
                          10, 8, 420, 30, hwnd, (HMENU)IDC_TAB, NULL, NULL);
    memset(&ti, 0, sizeof ti); ti.mask = TCIF_TEXT; ti.pszText = "Keon 2"; TabCtrl_InsertItem(g_tab, 0, &ti);
    ti.pszText = "PowerBlow"; TabCtrl_InsertItem(g_tab, 1, &ti);
    ti.pszText = "PowerShot"; TabCtrl_InsertItem(g_tab, 2, &ti);

    g_lbl_status = CreateWindowA("STATIC", "Starting Bluetooth...", WS_CHILD | WS_VISIBLE, 12, 48, 400, 22, hwnd, (HMENU)IDC_LBL_STATUS, NULL, NULL); add_keon(g_lbl_status);
    add_keon(CreateWindowA("BUTTON", "Rescan", WS_CHILD | WS_VISIBLE, 12, 78, 70, 28, hwnd, (HMENU)IDC_BTN_RESCAN, NULL, NULL));
    add_keon(CreateWindowA("BUTTON", "Disconnect", WS_CHILD | WS_VISIBLE, 88, 78, 86, 28, hwnd, (HMENU)IDC_BTN_DISC, NULL, NULL));
    g_btn_play = CreateWindowA("BUTTON", "Play", WS_CHILD | WS_VISIBLE, 180, 78, 62, 28, hwnd, (HMENU)IDC_BTN_PLAY, NULL, NULL); add_keon(g_btn_play);
    add_keon(CreateWindowA("BUTTON", "Stop", WS_CHILD | WS_VISIBLE, 248, 78, 62, 28, hwnd, (HMENU)IDC_BTN_STOP, NULL, NULL));
    add_keon(CreateWindowA("BUTTON", "Calibrate", WS_CHILD | WS_VISIBLE, 316, 78, 80, 28, hwnd, (HMENU)IDC_BTN_CALIB, NULL, NULL));
    add_keon(CreateWindowA("BUTTON", "Lead -", WS_CHILD | WS_VISIBLE, 230, 186, 70, 26, hwnd, (HMENU)IDC_BTN_LEADM, NULL, NULL));
    add_keon(CreateWindowA("BUTTON", "Lead +", WS_CHILD | WS_VISIBLE, 306, 186, 70, 26, hwnd, (HMENU)IDC_BTN_LEADP, NULL, NULL));
    add_keon(CreateWindowA("STATIC", "TOP", WS_CHILD | WS_VISIBLE | SS_CENTER, 125, 122, 60, 18, hwnd, (HMENU)IDC_LBL_TOP, NULL, NULL));
    g_slider = CreateWindowA(TRACKBAR_CLASSA, NULL, WS_CHILD | WS_VISIBLE | TBS_VERT | TBS_BOTH | TBS_NOTICKS, 134, 144, 42, 210, hwnd, (HMENU)IDC_SLIDER_RNG, NULL, NULL); add_keon(g_slider);
    SendMessageA(g_slider, TBM_SETRANGE, TRUE, MAKELONG(KEON2_POS_MIN, KEON2_POS_MAX));
    SendMessageA(g_slider, TBM_SETPOS, TRUE, KEON2_POS_MAX);
    add_keon(CreateWindowA("STATIC", "BOTTOM", WS_CHILD | WS_VISIBLE | SS_CENTER, 120, 358, 70, 18, hwnd, (HMENU)IDC_LBL_BOT, NULL, NULL));
    g_lbl_val = CreateWindowA("STATIC", "0%", WS_CHILD | WS_VISIBLE | SS_CENTER, 120, 380, 70, 22, hwnd, (HMENU)IDC_LBL_VAL, NULL, NULL); add_keon(g_lbl_val);
    g_lbl_stats = CreateWindowA("STATIC", "", WS_CHILD | WS_VISIBLE, 12, 414, 410, 22, hwnd, (HMENU)IDC_LBL_STATS, NULL, NULL); add_keon(g_lbl_stats);

    g_pb_status = CreateWindowA("STATIC", "PowerBlow not initialized", WS_CHILD, 16, 52, 400, 24, hwnd, (HMENU)IDC_PB_STATUS, NULL, NULL); add_pb(g_pb_status);
    add_pb(CreateWindowA("BUTTON", "Scan", WS_CHILD, 16, 88, 75, 30, hwnd, (HMENU)IDC_PB_SCAN, NULL, NULL));
    g_pb_devices = CreateWindowA("COMBOBOX", "", WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL, 102, 88, 310, 180, hwnd, (HMENU)IDC_PB_DEVICES, NULL, NULL); add_pb(g_pb_devices);
    add_pb(CreateWindowA("BUTTON", "Connect", WS_CHILD, 16, 130, 85, 30, hwnd, (HMENU)IDC_PB_CONNECT, NULL, NULL));
    add_pb(CreateWindowA("BUTTON", "Disconnect", WS_CHILD, 108, 130, 95, 30, hwnd, (HMENU)IDC_PB_DISCONNECT, NULL, NULL));
    g_pb_state = CreateWindowA("STATIC", "Position: 100 | Intensity: 0% | Released", WS_CHILD, 16, 184, 400, 24, hwnd, (HMENU)IDC_PB_STATE, NULL, NULL); add_pb(g_pb_state);
    g_pb_notify = CreateWindowA("STATIC", "Notifications: none", WS_CHILD, 16, 216, 400, 42, hwnd, (HMENU)IDC_PB_NOTIFY, NULL, NULL); add_pb(g_pb_notify);

    g_ps_status = CreateWindowA("STATIC", "PowerShot not initialized", WS_CHILD, 16, 52, 410, 24, hwnd, (HMENU)IDC_PS_STATUS, NULL, NULL); add_ps(g_ps_status);
    add_ps(CreateWindowA("BUTTON", "Scan", WS_CHILD, 16, 88, 75, 30, hwnd, (HMENU)IDC_PS_SCAN, NULL, NULL));
    g_ps_devices = CreateWindowA("COMBOBOX", "", WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL, 102, 88, 310, 180, hwnd, (HMENU)IDC_PS_DEVICES, NULL, NULL); add_ps(g_ps_devices);
    add_ps(CreateWindowA("BUTTON", "Connect", WS_CHILD, 16, 130, 85, 30, hwnd, (HMENU)IDC_PS_CONNECT, NULL, NULL));
    add_ps(CreateWindowA("BUTTON", "Disconnect", WS_CHILD, 108, 130, 95, 30, hwnd, (HMENU)IDC_PS_DISCONNECT, NULL, NULL));
    add_ps(CreateWindowA("BUTTON", "Stop motors", WS_CHILD, 216, 130, 100, 30, hwnd, (HMENU)IDC_PS_STOP, NULL, NULL));
    g_ps_battery = CreateWindowA("STATIC", "Battery: --", WS_CHILD, 16, 176, 180, 22, hwnd, (HMENU)IDC_PS_BATTERY, NULL, NULL); add_ps(g_ps_battery);
    g_ps_motor1_val = CreateWindowA("STATIC", "Motor 1: 0%", WS_CHILD, 16, 218, 120, 20, hwnd, (HMENU)IDC_PS_MOTOR1_VAL, NULL, NULL); add_ps(g_ps_motor1_val);
    g_ps_motor1 = CreateWindowA(TRACKBAR_CLASSA, NULL, WS_CHILD | TBS_HORZ | TBS_AUTOTICKS, 140, 210, 270, 32, hwnd, (HMENU)IDC_PS_MOTOR1, NULL, NULL); add_ps(g_ps_motor1);
    SendMessageA(g_ps_motor1, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
    SendMessageA(g_ps_motor1, TBM_SETTICFREQ, 10, 0);
    g_ps_motor2_val = CreateWindowA("STATIC", "Motor 2: 0%", WS_CHILD, 16, 274, 120, 20, hwnd, (HMENU)IDC_PS_MOTOR2_VAL, NULL, NULL); add_ps(g_ps_motor2_val);
    g_ps_motor2 = CreateWindowA(TRACKBAR_CLASSA, NULL, WS_CHILD | TBS_HORZ | TBS_AUTOTICKS, 140, 266, 270, 32, hwnd, (HMENU)IDC_PS_MOTOR2, NULL, NULL); add_ps(g_ps_motor2);
    SendMessageA(g_ps_motor2, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
    SendMessageA(g_ps_motor2, TBM_SETTICFREQ, 10, 0);
    g_ps_notify = CreateWindowA("STATIC", "Notifications: none", WS_CHILD, 16, 322, 400, 42, hwnd, (HMENU)IDC_PS_NOTIFY, NULL, NULL); add_ps(g_ps_notify);
    g_ps_max_intensity_val = CreateWindowA("STATIC", "Maximum intensity: 100%", WS_CHILD, 16, 376, 170, 22, hwnd, (HMENU)IDC_PS_MAX_INTENSITY_VAL, NULL, NULL); add_ps(g_ps_max_intensity_val);
    g_ps_max_intensity = CreateWindowA(TRACKBAR_CLASSA, NULL, WS_CHILD | TBS_HORZ | TBS_AUTOTICKS, 190, 368, 220, 32, hwnd, (HMENU)IDC_PS_MAX_INTENSITY, NULL, NULL); add_ps(g_ps_max_intensity);
    SendMessageA(g_ps_max_intensity, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
    SendMessageA(g_ps_max_intensity, TBM_SETPOS, TRUE, 100);
    SendMessageA(g_ps_max_intensity, TBM_SETTICFREQ, 10, 0);
    powershot_set_max_intensity(100);
    show_tab(0);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    char err[256];
    switch (msg)
    {
    case WM_CREATE:
    {
        g_main_hwnd = hwnd; QueryPerformanceFrequency(&g_qpf);
        INITCOMMONCONTROLSEX icc = { sizeof icc, ICC_BAR_CLASSES | ICC_TAB_CLASSES }; InitCommonControlsEx(&icc);
        create_ui(hwnd);
        app_log_init("tri_player.log");
        keon2_start();
        if (ble_init(err, sizeof err) != 0) { set_status(err); log_line(err); }
        else start_scan_for_target();
        if (powerblow_start() != 0) SetWindowTextA(g_pb_status, "PowerBlow BLE initialization failed - see log");
        if (powershot_start() != 0) SetWindowTextA(g_ps_status, "PowerShot BLE initialization failed - see log");
        SetTimer(hwnd, IDT_POLL, 150, NULL);
        SetTimer(hwnd, IDT_CLOCK, 10, NULL);
        SetTimer(hwnd, IDT_PB_UI, 250, NULL);
        SetTimer(hwnd, IDT_PS_UI, 250, NULL);
        return 0;
    }
    case WM_NOTIFY:
        if (((NMHDR *)lp)->idFrom == IDC_TAB && ((NMHDR *)lp)->code == TCN_SELCHANGE)
            show_tab(TabCtrl_GetCurSel(g_tab));
        return 0;
    case WM_VSCROLL:
        if ((HWND)lp == g_slider)
        {
            int pct = get_range_percent(); update_range_label(pct);
            if (!g_playing && ble_is_connected()) keon2_move(pct, 60);
            if (!g_playing) powerblow_set_keon_position(pct);
        }
        return 0;
    case WM_HSCROLL:
        if ((HWND)lp == g_ps_max_intensity)
            ps_update_max_intensity();
        else if (((HWND)lp == g_ps_motor1 || (HWND)lp == g_ps_motor2) && !g_playing)
            ps_update_motor_labels();
        return 0;
    case WM_TIMER:
        if (wp == IDT_POLL)
        {
            poll_scan_and_connection();
            char discard[128]; while (ble_poll_notify(discard, sizeof discard)) { }
            Keon2Stats st; keon2_get_stats(&st);
            char b[220], cs[96] = ""; int busy = keon2_calib_running(cs, sizeof cs);
            snprintf(b, sizeof b, "write %ld us (max %ld) ok %ld fail %ld lead %d ms %s", st.last_us, st.max_us, st.writes - st.failures, st.failures, keon2_get_lead_ms(), busy ? cs : "");
            SetWindowTextA(g_lbl_stats, b);
        }
        else if (wp == IDT_CLOCK && g_playing)
        {
            int64_t t = media_now();
            keon2_clock(t, 1);
            int position = script_position_at(t);
            powerblow_set_keon_position(position);
            powershot_set_funscript_position(position, 1);
        }
        else if (wp == IDT_PB_UI)
        {
            pb_update_scan_results();
            PowerBlowStatus st; powerblow_get_status(&st);
            char b[220];
            snprintf(b, sizeof b, "Keon position: %d | PowerBlow intensity: %d%% | %s%s", st.keon_position, st.intensity,
                     st.released ? "Released" : "Suction active", st.safety_cooldown ? " | SAFETY COOLDOWN" : "");
            SetWindowTextA(g_pb_state, b);
            if (st.last_notify[0]) { snprintf(b, sizeof b, "Last notification: %s", st.last_notify); SetWindowTextA(g_pb_notify, b); }
            if (!st.connected && !g_pb_scanning) SetWindowTextA(g_pb_status, st.status);
        }
        else if (wp == IDT_PS_UI)
        {
            ps_update_scan_results();
            PowerShotStatus st; powershot_get_status(&st);
            char b[180];
            if (st.battery_valid) snprintf(b, sizeof b, "Battery: %d%%", st.battery);
            else snprintf(b, sizeof b, "Battery: --");
            SetWindowTextA(g_ps_battery, b);
            if (st.last_notify[0]) { snprintf(b, sizeof b, "Last notification: %s", st.last_notify); SetWindowTextA(g_ps_notify, b); }
            if (!st.connected && !g_ps_scanning) SetWindowTextA(g_ps_status, st.status);
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(wp))
        {
        case IDC_BTN_RESCAN:
            ble_disconnect(); g_was_connected = 0; g_disconnected_at_ms = 0; start_scan_for_target(); break;
        case IDC_BTN_DISC:
            stop_playback(); stop_scan_if_running(); ble_disconnect(); g_auto_connect = 0; g_was_connected = 0; set_status("Keon disconnected"); break;
        case IDC_BTN_LEADM: keon2_set_lead_ms(keon2_get_lead_ms() - 20); break;
        case IDC_BTN_LEADP: keon2_set_lead_ms(keon2_get_lead_ms() + 20); break;
        case IDC_BTN_PLAY: play_pause(); break;
        case IDC_BTN_STOP: stop_playback(); set_status("Stopped"); break;
        case IDC_BTN_CALIB:
            if (!ble_is_connected()) { set_status("Connect first"); break; }
            stop_playback(); keon2_calib_start(); set_status("Calibrating - see calib.csv"); break;
        case IDC_PB_SCAN: pb_scan(); break;
        case IDC_PB_CONNECT: pb_connect_selected(); break;
        case IDC_PB_DISCONNECT: powerblow_disconnect(); SetWindowTextA(g_pb_status, "Disconnected"); break;
        case IDC_PS_SCAN: ps_scan(); break;
        case IDC_PS_CONNECT: ps_connect_selected(); break;
        case IDC_PS_DISCONNECT: powershot_disconnect(); SetWindowTextA(g_ps_status, "Disconnected"); break;
        case IDC_PS_STOP:
            SendMessageA(g_ps_motor1, TBM_SETPOS, TRUE, 0);
            SendMessageA(g_ps_motor2, TBM_SETPOS, TRUE, 0);
            ps_update_motor_labels();
            break;
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, IDT_POLL); KillTimer(hwnd, IDT_CLOCK); KillTimer(hwnd, IDT_PB_UI); KillTimer(hwnd, IDT_PS_UI);
        stop_playback();
        keon2_stop();
        powershot_stop();
        powerblow_stop();
        app_log_flush(); funscript_free(&g_script);
        stop_scan_if_running(); ble_shutdown(); app_log_shutdown();
        PostQuitMessage(0); return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

int WINAPI WinMain(HINSTANCE hInst, HINSTANCE hPrev, LPSTR cmd, int show)
{
    (void)hPrev; (void)cmd;
    WNDCLASSA wc = {0}; wc.lpfnWndProc = wnd_proc; wc.hInstance = hInst;
    wc.lpszClassName = "TriPlayerSliderGui"; wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1); RegisterClassA(&wc);
    HWND hwnd = CreateWindowA("TriPlayerSliderGui", TARGET_DEVICE_NAME " Funscript Player",
                              WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 460, 510,
                              NULL, NULL, hInst, NULL);
    ShowWindow(hwnd, show); UpdateWindow(hwnd);
    MSG m; while (GetMessageA(&m, NULL, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageA(&m); }
    return (int)m.wParam;
}
