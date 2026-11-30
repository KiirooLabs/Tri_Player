/*
 * Tri_Player - PowerShot device engine.
 *
 * Handles the PowerShot auxiliary BLE connection, two motor outputs, video
 * analysis and funscript control modes, browser-driven position behavior, and
 * battery/status reporting.
 *
 * Notes:
 * - Keep the different control modes coordinated so their motor commands do
 *   not overwrite one another unexpectedly.
 * - Device I/O and notification handling are managed by the engine.
 */
#include "devices/powershot/powershot_engine.h"
#include "core/log.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>

#define PS_SVC "00001400-0000-1000-8000-00805f9b34fb"
#define PS_TX  "00001801-0000-1000-8000-00805f9b34fb"
#define PS_BAT "00002a19-0000-1000-8000-00805f9b34fb"
#define PS_BATTERY_POLL_MS 30000

static CRITICAL_SECTION g_cs;
static CRITICAL_SECTION g_io_cs;
static int g_cs_init, g_aux_initialized;
static int g_connected;
static HANDLE g_thread;
static volatile LONG g_run;
static BleAuxConnection *g_conn;
static int g_motor1, g_motor2;
static int g_script_mode, g_script_position = 100, g_max_intensity = 100;
static int g_video_mode, g_video_motor1_enabled, g_video_motor2_enabled;
static int g_keon_position = 100;
static int g_browser_mode, g_browser_position = 100;
static ULONGLONG g_script_cycle_start;
static int g_sent_motor1 = -1, g_sent_motor2 = -1;
static int g_battery, g_battery_valid;
static ULONGLONG g_last_battery_poll;
static char g_status[160] = "Not connected";
static char g_last_notify[160] = "";

static void set_status(const char *s)
{

    if (g_cs_init) EnterCriticalSection(&g_cs);
    snprintf(g_status, sizeof g_status, "%s", s ? s : "");
    if (g_cs_init) LeaveCriticalSection(&g_cs);
}

static int write_motors(int motor1, int motor2)
{

    unsigned char cmd[6] = { 0x01, 0x00, 0x00, (unsigned char)motor1, (unsigned char)motor2, 0x00 };
    char err[160];

    if (!g_conn) return 1;

    if (ble_aux_write(g_conn, PS_SVC, PS_TX, cmd, sizeof cmd, 1, err, sizeof err) != 0)
    {

        set_status(err);
        app_log("powershot", "write failed: %s", err);
        return 1;
    }

    g_sent_motor1 = motor1;
    g_sent_motor2 = motor2;

    app_log("powershot", "motors set: M1=%d M2=%d", motor1, motor2);

    return 0;
}

static void poll_battery(ULONGLONG now)
{

    unsigned char value[8];
    size_t got = 0;
    char err[160];

    if (!g_conn || now - g_last_battery_poll < PS_BATTERY_POLL_MS) return;
    g_last_battery_poll = now;

    if (ble_aux_read(g_conn, PS_SVC, PS_BAT, value, sizeof value, &got, err, sizeof err) == 0 && got > 0)
    {

        EnterCriticalSection(&g_cs);

        g_battery = value[0];
        g_battery_valid = 1;

        LeaveCriticalSection(&g_cs);
    }
    else
    {

        app_log("powershot", "battery read failed: %s", err);
    }
}

static int map_motor_level(int level);

static int keon_limited_level(int position)
{

    int level;

    if (position < 0) position = 0;
    if (position > 100) position = 100;
    if (g_max_intensity <= 0 || position >= 100) return 0;

    level = ((100 - position) * g_max_intensity + 50) / 100;
    return map_motor_level(level);
}

static int script_motor_level(int position)
{

    return keon_limited_level(position);
}

static void update_script_motors(ULONGLONG now)
{

    int level = script_motor_level(g_script_position);

    if (!g_script_mode || level == 0)
    {

        g_motor1 = 0;
        g_motor2 = 0;

        return;
    }

    if (g_script_position >= 50)
    {

        g_motor1 = level;
        g_motor2 = level;
    }
    else
    {

        ULONGLONG elapsed = now - g_script_cycle_start;
        
        if (((elapsed / 1000) % 2) == 0)
        {

            g_motor1 = level;
            g_motor2 = 0;
        }
        else
        {

            g_motor1 = 0;
            g_motor2 = level;
        }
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
            int motor1, motor2;

            EnterCriticalSection(&g_cs);
            g_connected = 1;
            
            if (g_browser_mode)
            {

                int intensity = (80 - g_browser_position) * 100 / 80;
                if (g_browser_position >= 80 || intensity <= 0 || g_max_intensity <= 0)
                    g_motor1 = g_motor2 = 0;
                else
                {

                    if (intensity > g_max_intensity) intensity = g_max_intensity;
                    int level = map_motor_level(intensity);
                    g_motor1 = g_motor2 = level;
                }
            }
            else if (g_script_mode) update_script_motors(now);

            motor1 = g_motor1;
            motor2 = g_motor2;

            LeaveCriticalSection(&g_cs);

            if (motor1 != g_sent_motor1 || motor2 != g_sent_motor2)
                write_motors(motor1, motor2);

            poll_battery(now);

            char line[160];

            while (ble_aux_poll_notify(g_conn, line, sizeof line))
            {

                EnterCriticalSection(&g_cs);
                snprintf(g_last_notify, sizeof g_last_notify, "%s", line);
                LeaveCriticalSection(&g_cs);
            }
        }
        else if (g_conn)
        {

            BleAuxConnection *lost = g_conn;

            g_conn = NULL;
            ble_aux_disconnect(lost);
            EnterCriticalSection(&g_cs);

            g_connected = 0;
            g_motor1 = g_motor2 = 0;
            g_video_mode = 0;
            g_video_motor1_enabled = g_video_motor2_enabled = 0;
            g_sent_motor1 = g_sent_motor2 = -1;

            snprintf(g_status, sizeof g_status, "%s", "PowerShot disconnected");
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

int powershot_start(void)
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
        app_log("powershot", "%s", err);

        return 1;
    }

    g_aux_initialized = 1;

    InterlockedExchange(&g_run, 1);
    g_thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);

    if (!g_thread)
    {

        InterlockedExchange(&g_run, 0);
        ble_aux_shutdown();
        g_aux_initialized = 0;

        set_status("Could not start PowerShot worker");

        return 1;
    }

    set_status("Ready - scan for PowerShot");
    return 0;
}

void powershot_stop(void)
{

    if (g_thread)
    {

        powershot_disconnect();
        InterlockedExchange(&g_run, 0);
        WaitForSingleObject(g_thread, INFINITE);
        CloseHandle(g_thread);

        g_thread = NULL;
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

int powershot_scan_start(char *err, size_t n)
{

    if (!g_aux_initialized)
    {

        if (err && n) snprintf(err, n, "PowerShot BLE is not initialized");

        return 1;
    }
    return ble_aux_scan_start(err, n);
}

int powershot_scan_stop(char *err, size_t n)
{

    if (!g_aux_initialized) return 0;
    return ble_aux_scan_stop(err, n);
}

int powershot_scan_results(BleAuxDev *out, int max)
{

    if (!g_aux_initialized) return 0;
    return ble_aux_scan_results(out, max);
}

int powershot_connect(int scan_index, char *err, size_t n)
{

    BleAuxConnection *c = NULL;

    if (!g_aux_initialized)
    {

        if (err && n) snprintf(err, n, "PowerShot BLE is not initialized");

        return 1;
    }

    EnterCriticalSection(&g_io_cs);

    if (g_conn)
    {

        LeaveCriticalSection(&g_io_cs);

        if (err && n) snprintf(err, n, "PowerShot is already connected");

        return 1;
    }

    if (ble_aux_connect(scan_index, &c, err, n) != 0)
    {

        LeaveCriticalSection(&g_io_cs);

        return 1;
    }

    g_conn = c;
    char sub_err[160];
    
    if (ble_aux_subscribe(c, PS_SVC, PS_BAT, sub_err, sizeof sub_err) != 0)
        app_log("powershot", "battery notification subscribe failed: %s", sub_err);

    g_sent_motor1 = -1;
    g_sent_motor2 = -1;

    if (write_motors(0, 0) != 0)
    {

        ble_aux_disconnect(c);
        g_conn = NULL;
        LeaveCriticalSection(&g_io_cs);

        if (err && n) snprintf(err, n, "Connected, but initial zero-speed command failed");

        return 1;
    }

    EnterCriticalSection(&g_cs);

    g_connected = 1;
    g_motor1 = 0;
    g_motor2 = 0;
    g_battery = 0;
    g_battery_valid = 0;
    g_last_battery_poll = GetTickCount64() - PS_BATTERY_POLL_MS;
    g_last_notify[0] = 0;

    snprintf(g_status, sizeof g_status, "%s", "Connected to PowerShot");
    LeaveCriticalSection(&g_cs);

    app_log("powershot", "connected; zero-speed command sent to 1801");
    LeaveCriticalSection(&g_io_cs);

    return 0;
}

void powershot_disconnect(void)
{

    if (!g_cs_init) return;

    EnterCriticalSection(&g_io_cs);
    if (g_conn)
    {

        write_motors(0, 0);
        ble_aux_disconnect(g_conn);
        g_conn = NULL;
    }

    EnterCriticalSection(&g_cs);

    g_connected = 0;
    g_motor1 = g_motor2 = 0;
    g_script_mode = 0;
    g_browser_mode = 0;
    g_video_mode = 0;
    g_video_motor1_enabled = g_video_motor2_enabled = 0;
    g_script_position = 100;
    g_sent_motor1 = g_sent_motor2 = -1;

    snprintf(g_status, sizeof g_status, "%s", "Disconnected");
    LeaveCriticalSection(&g_cs);
    LeaveCriticalSection(&g_io_cs);
}

int powershot_is_connected(void)
{

    int ok;
    if (!g_cs_init) return 0;

    EnterCriticalSection(&g_cs);
    ok = g_connected;
    LeaveCriticalSection(&g_cs);

    return ok;
}

static int map_motor_level(int level)
{

    if (level <= 0) return 0;
    if (level > 100) level = 100;

    return 40 + ((level - 1) * 60 + 49) / 99;
}

static void update_video_motor_levels(void)
{

    const int level = keon_limited_level(g_keon_position);

    g_motor1 = g_video_motor1_enabled ? level : 0;
    g_motor2 = g_video_motor2_enabled ? level : 0;
}

void powershot_set_motors(int motor1, int motor2)
{

    if (!g_cs_init) return;

    if (motor1 < 0) motor1 = 0;
    if (motor1 > 100) motor1 = 100;
    if (motor2 < 0) motor2 = 0;
    if (motor2 > 100) motor2 = 100;

    EnterCriticalSection(&g_cs);

    g_script_mode = 0;
    g_browser_mode = 0;
    g_video_mode = 0;
    g_video_motor1_enabled = 0;
    g_video_motor2_enabled = 0;

    g_motor1 = map_motor_level(motor1);
    g_motor2 = map_motor_level(motor2);

    LeaveCriticalSection(&g_cs);
}

void powershot_set_video_motors(int motor1_enabled, int motor2_enabled)
{

    if (!g_cs_init)
    {

        return;
    }

    EnterCriticalSection(&g_cs);

    g_script_mode = 0;
    g_browser_mode = 0;
    g_video_mode = 1;
    g_video_motor1_enabled = motor1_enabled != 0;
    g_video_motor2_enabled = motor2_enabled != 0;

    update_video_motor_levels();
    LeaveCriticalSection(&g_cs);
}

void powershot_set_keon_position(int position)
{

    if (!g_cs_init) return;
    if (position < 0) position = 0;
    if (position > 100) position = 100;

    EnterCriticalSection(&g_cs);
    g_keon_position = position;
    if (g_video_mode)
        update_video_motor_levels();
    LeaveCriticalSection(&g_cs);
}

void powershot_set_funscript_position(int position, int enabled)
{

    if (!g_cs_init) return;
    if (position < 0) position = 0;
    if (position > 100) position = 100;

    EnterCriticalSection(&g_cs);
    if (enabled && (!g_script_mode || (g_script_position >= 50 && position < 50)))
        g_script_cycle_start = GetTickCount64();
    g_script_mode = enabled ? 1 : 0;
    g_browser_mode = 0;
    g_video_mode = 0;
    g_video_motor1_enabled = 0;
    g_video_motor2_enabled = 0;
    g_script_position = position;
    if (g_script_mode)
        update_script_motors(GetTickCount64());
    else
        g_motor1 = g_motor2 = 0;
    LeaveCriticalSection(&g_cs);
}

void powershot_set_browser_keon(int position, int active)
{

    if (!g_cs_init) return;
    if (position < 0) position = 0;
    if (position > 100) position = 100;

    EnterCriticalSection(&g_cs);
    g_browser_mode = active != 0;
    g_browser_position = position;

    if (g_browser_mode)
    {

        g_script_mode = 0; g_video_mode = 0;
        g_video_motor1_enabled = g_video_motor2_enabled = 0;
        int intensity = (80 - position) * 100 / 80;
        if (position >= 80 || intensity <= 0 || g_max_intensity <= 0) g_motor1 = g_motor2 = 0;
        else { if (intensity > g_max_intensity) intensity = g_max_intensity; int level = map_motor_level(intensity); g_motor1 = g_motor2 = level; }
    }
    else if (!g_script_mode && !g_video_mode) g_motor1 = g_motor2 = 0;

    LeaveCriticalSection(&g_cs);
}

void powershot_set_max_intensity(int intensity)
{

    if (!g_cs_init) return;
    if (intensity < 0) intensity = 0;
    if (intensity > 100) intensity = 100;

    EnterCriticalSection(&g_cs);
    g_max_intensity = intensity;
    if (g_browser_mode)
    {

        int level = (80 - g_browser_position) * 100 / 80;
        if (g_browser_position >= 80 || level <= 0 || g_max_intensity <= 0) g_motor1 = g_motor2 = 0;
        else { if (level > g_max_intensity) level = g_max_intensity; level = map_motor_level(level); g_motor1 = g_motor2 = level; }
    }
    else if (g_script_mode)
    {

        update_script_motors(GetTickCount64());
    }
    else if (g_video_mode)
    {

        update_video_motor_levels();
    }

    LeaveCriticalSection(&g_cs);
}

void powershot_get_status(PowerShotStatus *out)
{

    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!g_cs_init)
    {

        snprintf(out->status, sizeof out->status, "Not initialized");
        return;
    }

    EnterCriticalSection(&g_cs);

    out->connected = g_connected;
    out->motor1 = g_motor1;
    out->motor2 = g_motor2;
    out->video_mode = g_video_mode;
    out->video_motor1_enabled = g_video_motor1_enabled;
    out->video_motor2_enabled = g_video_motor2_enabled;
    out->battery = g_battery;
    out->battery_valid = g_battery_valid;

    snprintf(out->status, sizeof out->status, "%s", g_status);
    snprintf(out->last_notify, sizeof out->last_notify, "%s", g_last_notify);

    LeaveCriticalSection(&g_cs);
}
