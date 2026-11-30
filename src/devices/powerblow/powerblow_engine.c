/*
 * Tri_Player - PowerBlow R1 device engine.
 *
 * Handles the PowerBlow's auxiliary BLE connection, suction commands, Keon
 * position-linked behavior, intensity limits, battery/status reporting, and
 * release/cooldown safety behavior.
 *
 * Notes:
 * - Device communication and timing are managed by the engine's worker.
 * - Preserve the release and safety-cooldown logic when changing output behavior.
 */
#include "devices/powerblow/powerblow_engine.h"
#include "core/log.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define PB_SVC_1400 "00001400-0000-1000-8000-00805f9b34fb"
#define PB_CHR_1401 "00001401-0000-1000-8000-00805f9b34fb"
#define PB_CHR_1402 "00001402-0000-1000-8000-00805f9b34fb"
#define PB_SVC_1600 "00001600-0000-1000-8000-00805f9b34fb"
#define PB_CHR_1601 "00001601-0000-1000-8000-00805f9b34fb"
#define PB_SVC_1900 "00001900-0000-1000-8000-00805f9b34fb"
#define PB_CHR_1902 "00001902-0000-1000-8000-00805f9b34fb"
#define PB_CHR_1903 "00001903-0000-1000-8000-00805f9b34fb"
#define PB_BAT_SVC  "0000180f-0000-1000-8000-00805f9b34fb"
#define PB_BAT_CHR  "00002a19-0000-1000-8000-00805f9b34fb"

#define PB_REFRESH_MS 120
#define PB_HIGH_LIMIT_MS 5000
#define PB_COOLDOWN_MS 2000
#define PB_INACTIVE_RESET_MS 2000

static CRITICAL_SECTION g_cs;
static CRITICAL_SECTION g_io_cs;
static int g_cs_init, g_aux_initialized;
static int g_connected;
static HANDLE g_thread;
static volatile LONG g_run;
static BleAuxConnection *g_conn;
static int g_position = 100;
static int g_intensity;
static int g_max_intensity = 100;
static int g_released = 1;
static int g_safety_cooldown;
static int g_battery;
static int g_battery_valid;
static ULONGLONG g_active_ms, g_last_tick, g_inactive_since, g_cooldown_until, g_last_refresh, g_last_release_attempt;
static ULONGLONG g_last_battery_read;
static char g_status[160] = "Not connected";
static char g_last_notify[160] = "";

static void set_status(const char *s)
{

    if (g_cs_init) EnterCriticalSection(&g_cs);
    
    snprintf(g_status, sizeof g_status, "%s", s ? s : "");
    
    if (g_cs_init) LeaveCriticalSection(&g_cs);
}

static void update_battery_from_bytes(const unsigned char *data, size_t n)
{

    if (!data || n == 0 || data[0] > 100) return;

    EnterCriticalSection(&g_cs);
    
    g_battery = data[0];
    g_battery_valid = 1;
    
    LeaveCriticalSection(&g_cs);
}

static void update_battery_from_notification(const char *line)
{

    const char *colon = line ? strchr(line, ':') : NULL;
    unsigned int value = 0;

    if (!colon || sscanf(colon + 1, "%x", &value) != 1 || value > 100) return;

    EnterCriticalSection(&g_cs);
    
    g_battery = (int)value;
    g_battery_valid = 1;
    
    LeaveCriticalSection(&g_cs);
}

static void read_battery(void)
{

    unsigned char data[8] = {};
    size_t got = 0;
    char err[128] = {};

    if (!g_conn) return;
    if (ble_aux_read(g_conn, PB_BAT_SVC, PB_BAT_CHR, data, sizeof data, &got, err, sizeof err) == 0)
        update_battery_from_bytes(data, got);
    else
        app_log("powerblow", "battery read failed: %s", err);
}

static int write_pb(const char *svc, const char *chr, const unsigned char *data, size_t n)
{

    char err[160];
    
    if (!g_conn) return 1;
    if (ble_aux_write(g_conn, svc, chr, data, n, 1, err, sizeof err) != 0)
    {

        set_status(err);
        app_log("powerblow", "write failed %s: %s", chr, err);
        
        return 1;
    }

    return 0;
}

static int position_to_intensity(int pos)
{
    
    if (pos < 0) pos = 0;
    if (pos > 100) pos = 100;
    if (pos <= 50) return 100 - pos;
    if (pos <= 75) return 50 - ((pos - 50) * 49 + 12) / 25;
    
    return 0;
}

static void process_position_locked(ULONGLONG now, int *release,
                                    int *send_intensity, unsigned char intensity_cmd[2])
{

    int desired = position_to_intensity(g_position);

    desired = (desired * g_max_intensity + 50) / 100;

    int wants_suction = g_position < 76 && desired > 0;

    ULONGLONG dt = g_last_tick ? now - g_last_tick : 0;

    g_last_tick = now;

    if (wants_suction && !g_safety_cooldown)
    {

        g_active_ms += dt;
        g_inactive_since = 0;
    }
    else if (!wants_suction)
    {

        if (!g_inactive_since) g_inactive_since = now;
        if (now - g_inactive_since >= PB_INACTIVE_RESET_MS) g_active_ms = 0;
    }

    if (!g_safety_cooldown && g_active_ms >= PB_HIGH_LIMIT_MS)
    {

        g_safety_cooldown = 1;
        g_cooldown_until = now + PB_COOLDOWN_MS;

        app_log("powerblow", "safety cooldown started after 5 seconds of accumulated suction-active time");
    }

    if (g_safety_cooldown && now >= g_cooldown_until)
    {

        g_safety_cooldown = 0;
        g_active_ms = 0;
        g_inactive_since = 0;

        app_log("powerblow", "safety cooldown ended");
    }

    *release = (!wants_suction || g_safety_cooldown) ? 1 : 0;
    g_intensity = desired;
    *send_intensity = 0;

    if (!*release && now - g_last_refresh >= PB_REFRESH_MS)
    {

        intensity_cmd[0] = (unsigned char)(127 + (128 * desired + 50) / 100);
        intensity_cmd[1] = 0x04;

        g_last_refresh = now;

        *send_intensity = 1;
    }
}

static void apply_release(int release)
{

    static const unsigned char active[] = { 0x00, 0x04 };
    static const unsigned char released[] = { 0xFF, 0x04 };

    ULONGLONG now = GetTickCount64();

    int current;

    EnterCriticalSection(&g_cs);

    current = g_released;

    if (current == release || now - g_last_release_attempt < 250)
    {

        LeaveCriticalSection(&g_cs);
        return;
    }

    g_last_release_attempt = now;
    LeaveCriticalSection(&g_cs);

    if (write_pb(PB_SVC_1400, PB_CHR_1402, release ? released : active, 2) == 0)
    {

        EnterCriticalSection(&g_cs);

        g_released = release;

        LeaveCriticalSection(&g_cs);

        app_log("powerblow", "%s suction", release ? "released" : "active");
    }
}

static DWORD WINAPI worker(void *unused)
{

    (void)unused;
    ble_aux_thread_init();

    while (InterlockedCompareExchange(&g_run, 0, 0))
    {

        EnterCriticalSection(&g_io_cs);

        if (g_conn && ble_aux_is_connected(g_conn))
        {

            ULONGLONG now = GetTickCount64();

            int release = 1;
            int send_intensity = 0;
            unsigned char intensity_cmd[2] = {};

            EnterCriticalSection(&g_cs);
            g_connected = 1;
            process_position_locked(now, &release, &send_intensity, intensity_cmd);
            LeaveCriticalSection(&g_cs);

            apply_release(release);
            if (send_intensity)
                write_pb(PB_SVC_1400, PB_CHR_1401, intensity_cmd, sizeof intensity_cmd);

            EnterCriticalSection(&g_cs);
            int read_battery_now = now - g_last_battery_read >= 10000;
            if (read_battery_now) g_last_battery_read = now;
            LeaveCriticalSection(&g_cs);

            if (read_battery_now)
                read_battery();

            char line[160];
            while (ble_aux_poll_notify(g_conn, line, sizeof line))
            {

                EnterCriticalSection(&g_cs);
                snprintf(g_last_notify, sizeof g_last_notify, "%s", line);
                LeaveCriticalSection(&g_cs);
                if (strstr(line, "00002a19") || strstr(line, "00002A19"))
                    update_battery_from_notification(line);
            }
        }
        else if (g_conn)
        {

            BleAuxConnection *lost = g_conn;
            g_conn = NULL;

            ble_aux_disconnect(lost);
            EnterCriticalSection(&g_cs);

            g_connected = 0;
            g_released = 1;
            g_battery = 0;
            g_battery_valid = 0;

            snprintf(g_status, sizeof g_status, "%s", "PowerBlow disconnected");
            LeaveCriticalSection(&g_cs);
        }
        else
        {

            EnterCriticalSection(&g_cs);

            g_connected = 0;

            LeaveCriticalSection(&g_cs);
        }

        LeaveCriticalSection(&g_io_cs);
        Sleep(20);
    }

    ble_aux_thread_uninit();
    return 0;
}

int powerblow_start(void)
{

    if (g_thread) return 0;
    
    if (!g_cs_init)
    {

        InitializeCriticalSection(&g_cs);
        InitializeCriticalSection(&g_io_cs);
        
        g_cs_init = 1;
    }

    char err[160];

    if (ble_aux_init(err, sizeof err) != 0)
    {

        set_status(err);
        app_log("powerblow", "%s", err);

        return 1;
    }

    g_aux_initialized = 1;
    InterlockedExchange(&g_run, 1);
    g_thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);

    if (!g_thread)
    {

        InterlockedExchange(&g_run, 0);
        ble_aux_shutdown(); g_aux_initialized = 0;

        set_status("Could not start PowerBlow worker");

        return 1;
    }

    set_status("Ready - scan for PowerBlow R1");

    return 0;
}

void powerblow_stop(void)
{

    if (g_thread)
    {

        powerblow_disconnect();
        InterlockedExchange(&g_run, 0);
        
        WaitForSingleObject(g_thread, INFINITE);
        CloseHandle(g_thread); g_thread = NULL;
    }
    if (g_cs_init)
    {

        if (g_aux_initialized) ble_aux_shutdown();
        g_aux_initialized = 0;

        DeleteCriticalSection(&g_io_cs);
        DeleteCriticalSection(&g_cs);

        g_cs_init = 0;
    }
}

int powerblow_scan_start(char *err, size_t n)
{

    if (!g_aux_initialized) { if (err && n) snprintf(err, n, "PowerBlow BLE is not initialized"); return 1; }
    return ble_aux_scan_start(err, n);
}

int powerblow_scan_stop(char *err, size_t n)
{

    if (!g_aux_initialized) return 0;
    return ble_aux_scan_stop(err, n);
}

int powerblow_scan_results(BleAuxDev *out, int max)
{

    if (!g_aux_initialized) return 0;
    return ble_aux_scan_results(out, max);
}

int powerblow_connect(int scan_index, char *err, size_t n)
{

    BleAuxConnection *c = NULL;

    static const unsigned char init_cmd[] = { 0x00, 0x32, 0x00, 0x00, 0x00 };
    static const unsigned char start_cmd[] = { 0xFF, 0x00, 0x00, 0x00 };
    static const unsigned char release_cmd[] = { 0xFF, 0x04 };

    const char *subs[][2] = { { PB_BAT_SVC, PB_BAT_CHR }, { PB_SVC_1400, PB_CHR_1401 },
        { PB_SVC_1400, PB_CHR_1402 }, { PB_SVC_1600, PB_CHR_1601 }, { PB_SVC_1900, PB_CHR_1903 } };

    if (!g_aux_initialized) { if (err && n) snprintf(err, n, "PowerBlow BLE is not initialized"); return 1; }

    EnterCriticalSection(&g_io_cs);
    if (g_conn)
    {

        LeaveCriticalSection(&g_io_cs);
        if (err && n) snprintf(err, n, "PowerBlow is already connected");
        return 1;
    }
    if (ble_aux_connect(scan_index, &c, err, n) != 0)
    {

        LeaveCriticalSection(&g_io_cs);
        return 1;
    }
    g_conn = c;

    for (size_t i = 0; i < sizeof subs / sizeof subs[0]; i++)
    {

        char sub_err[128];
        if (ble_aux_subscribe(c, subs[i][0], subs[i][1], sub_err, sizeof sub_err) != 0)
            app_log("powerblow", "subscribe %s failed: %s", subs[i][1], sub_err);
    }
    if (write_pb(PB_SVC_1900, PB_CHR_1902, init_cmd, sizeof init_cmd) ||
        write_pb(PB_SVC_1600, PB_CHR_1601, start_cmd, sizeof start_cmd) ||
        write_pb(PB_SVC_1400, PB_CHR_1402, release_cmd, sizeof release_cmd))
    {

        ble_aux_disconnect(c);
        g_conn = NULL;
        LeaveCriticalSection(&g_io_cs);
        return 1;
    }

    EnterCriticalSection(&g_cs);

    g_connected = 1;
    g_released = 1;
    g_battery = 0;
    g_battery_valid = 0;
    g_last_battery_read = 0;
    g_position = 100;
    g_intensity = 0;
    g_active_ms = 0;
    g_last_tick = GetTickCount64();
    g_inactive_since = 0;
    g_safety_cooldown = 0;
    g_cooldown_until = 0;
    g_last_refresh = 0;
    g_last_release_attempt = 0;

    snprintf(g_status, sizeof g_status, "%s", "Connected to PowerBlow R1");
    LeaveCriticalSection(&g_cs);

    app_log("powerblow", "connected; init and start commands sent");
    LeaveCriticalSection(&g_io_cs);

    return 0;
}

void powerblow_disconnect(void)
{

    static const unsigned char stop_cmd[] = { 0x00, 0xFF, 0x00, 0x00 };

    if (!g_cs_init) return;
    EnterCriticalSection(&g_io_cs);

    if (g_conn)
    {

        apply_release(1);
        write_pb(PB_SVC_1600, PB_CHR_1601, stop_cmd, sizeof stop_cmd);
        ble_aux_disconnect(g_conn);
        g_conn = NULL;
    }

    EnterCriticalSection(&g_cs);

    g_connected = 0;
    g_released = 1;
    g_safety_cooldown = 0;
    g_active_ms = 0;
    g_battery = 0;
    g_battery_valid = 0;
    g_last_battery_read = 0;

    snprintf(g_status, sizeof g_status, "%s", "Disconnected");
    LeaveCriticalSection(&g_cs);
    LeaveCriticalSection(&g_io_cs);
}

int powerblow_is_connected(void)
{

    int ok;
    if (!g_cs_init) return 0;
    EnterCriticalSection(&g_cs);

    ok = g_connected;

    LeaveCriticalSection(&g_cs);
    return ok;
}

void powerblow_set_keon_position(int position)
{

    if (!g_cs_init) return;
    if (position < 0) position = 0; if (position > 100) position = 100;

    EnterCriticalSection(&g_cs); g_position = position; LeaveCriticalSection(&g_cs);
}

void powerblow_set_max_intensity(int intensity)
{

    if (!g_cs_init) return;
    if (intensity < 0) intensity = 0;
    if (intensity > 100) intensity = 100;

    EnterCriticalSection(&g_cs);
    g_max_intensity = intensity;
    LeaveCriticalSection(&g_cs);
}

void powerblow_get_status(PowerBlowStatus *out)
{

    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!g_cs_init) { snprintf(out->status, sizeof out->status, "Not initialized"); return; }
    EnterCriticalSection(&g_cs);

    out->connected = g_connected;
    out->keon_position = g_position;
    out->intensity = g_intensity;
    out->released = g_released;
    out->safety_cooldown = g_safety_cooldown;
    out->battery = g_battery;
    out->battery_valid = g_battery_valid;
    out->active_ms = g_active_ms;

    snprintf(out->status, sizeof out->status, "%s", g_status);
    snprintf(out->last_notify, sizeof out->last_notify, "%s", g_last_notify);
    LeaveCriticalSection(&g_cs);
}
