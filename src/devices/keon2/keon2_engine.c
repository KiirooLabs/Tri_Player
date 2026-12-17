/*
 * Tri_Player - Keon 2 device engine.
 *
 * Owns Keon 2 connection-side command execution, manual positioning, funscript
 * timing, media-clock synchronization, speed calibration, and device status
 * reporting over the primary BLE backend.
 *
 * Notes:
 * - A dedicated worker owns BLE I/O so callers can submit commands without
 *   blocking the UI or media thread.
 * - Keep manual, script, calibration, and live-input control arbitration intact.
 */
#include "devices/keon2/keon2_engine.h"
#include "app/app_paths_c.h"
#include "ble/ble_backend.h"
#include "ble/ble_util.h"
#include "core/log.h"
#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#pragma comment(lib, "winmm.lib")

#define SVC "00001400-0000-1000-8000-00805f9b34fb"
#define CHR "00001801-0000-1000-8000-00805f9b34fb"

static CRITICAL_SECTION g_cs;
static int    g_cs_init;
static HANDLE g_thread, g_evt, g_disconnect_done_evt, g_halt_done_evt;
static volatile LONG g_run;
static LARGE_INTEGER g_qpf;

static int g_mb_valid, g_mb_pos, g_mb_spd;

static FunscriptAction *g_act;
static size_t     g_n;
static int64_t    g_clk_media;
static LONGLONG   g_clk_qpc;
static int        g_clk_playing;
static int        g_resync = 1;
static long       g_next;
static int        g_posd;

static FunscriptAction *g_manual_act;
static size_t g_manual_n, g_manual_capacity;
static long g_manual_next;
static int g_manual_posd;
static double g_manual_stream_next;
static LONGLONG g_manual_start_qpc, g_manual_last_action_qpc;
static int g_manual_last_input_pos;
static int g_manual_active, g_manual_fast_active, g_manual_fast_position;

static volatile LONG g_last_pos = -1;
static volatile LONG g_last_wire_pos = -1;
static volatile LONG g_position_range = (100 << 8);
static volatile LONG g_enabled = 1;

static volatile LONG g_with_resp = 0;
static volatile LONG g_halt_req;
static volatile LONG g_halt_done;
static volatile LONG g_disconnect_req;
static volatile LONG g_w_last_us, g_w_max_us, g_w_count, g_w_fail;

static volatile LONG g_lead_ms = 0;
static volatile LONG g_calib_req, g_calib_on;
static char g_calib_msg[96];

static LONGLONG qpc(void) { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }
static double ms_since(LONGLONG t0) { return (double)(qpc() - t0) * 1000.0 / (double)g_qpf.QuadPart; }

#define NB 7
#define STREAM_MS      50.0
#define ARRIVE_FACTOR  1.10
#define TOO_SLOW_MARGIN 1.25
static const double MB[NB] = { 12, 16, 24, 32, 48, 64, 99 };
static const double MD[3]  = { 25, 50, 99 };
static const double MT[3][NB] = {
    {  373,  311,  248,  213,  154,  121,   86 },
    {  629,  511,  390,  314,  250,  186,  143 },
    { 1290, 1022,  734,  581,  415,  323,  189 } };
static const double ML[NB] = { 125, 106, 64, 50, 40, 40, 40 };   /* write -> motion start, ms */

static double lerp(double x0, double y0, double x1, double y1, double x) { return y0 + (y1 - y0) * (x - x0) / (x1 - x0); }

static double byte_interp(const double *row, double b) 
{

    if (b <= MB[0]) return row[0];
    if (b >= MB[NB - 1]) return row[NB - 1];

    for (int i = 1; i < NB; i++) if (b <= MB[i]) return lerp(MB[i - 1], row[i - 1], MB[i], row[i], b);

    return row[NB - 1];
}

static double travel_ms(double dist, double b) 
{

    if (dist <= 0) return 0;

    double t25 = byte_interp(MT[0], b), t50 = byte_interp(MT[1], b), t99 = byte_interp(MT[2], b);

    if (dist < MD[0])  return t25 * sqrt(dist / MD[0]);
    if (dist <= MD[1]) return lerp(MD[0], t25, MD[1], t50, dist);
    if (dist <= MD[2]) return lerp(MD[1], t50, MD[2], t99, dist);

    return t99 * dist / MD[2];
}

static double onset_ms(int b) { return byte_interp(ML, (double)b); }

uint8_t keon2_speed_byte(int dist, uint32_t dt_ms) 
{

    if (dist < 0) dist = -dist;
    if (dist == 0) return 12;

    double want = (double)dt_ms / ARRIVE_FACTOR;

    if (want <= travel_ms(dist, 99)) return 99;
    if (want >= travel_ms(dist, 12)) return 12;

    int lo = 12, hi = 99;
    while (lo < hi) { int m = (lo + hi) / 2; if (travel_ms(dist, m) <= want) hi = m; else lo = m + 1; }

    return (uint8_t)lo;
}

static int too_slow(int dist, double D) 
{

    return dist == 0 || D > travel_ms(dist, 12) * ARRIVE_FACTOR * TOO_SLOW_MARGIN;
}

void keon2_set_with_response(int y) { InterlockedExchange(&g_with_resp, y ? 1 : 0); }

static LONGLONG g_fail_log_qpc;
static long     g_fail_suppressed;

static void position_range_values(int *minimum, int *maximum)
{

    const LONG packed = InterlockedCompareExchange(&g_position_range, 0, 0);
    int min_value = packed & 0xFF;
    int max_value = (packed >> 8) & 0xFF;

    if (min_value < 0 || min_value > 98 || max_value <= min_value || max_value > 100)
    {

        min_value = 0;
        max_value = 100;
    }

    if (minimum) *minimum = min_value;
    if (maximum) *maximum = max_value;
}

static int map_position_in_range(int position, int minimum, int maximum)
{

    if (position < 0) position = 0;
    if (position > 100) position = 100;

    const int mapped = minimum + (position * (maximum - minimum) + 50) / 100;
    return mapped > 99 ? 99 : mapped;
}

static int map_position(int position)
{

    int minimum = 0;
    int maximum = 100;
    position_range_values(&minimum, &maximum);

    return map_position_in_range(position, minimum, maximum);
}

static int unmap_position(int position)
{

    int minimum = 0;
    int maximum = 100;
    position_range_values(&minimum, &maximum);
    if (maximum > 99) maximum = 99;
    const int range = maximum - minimum;

    if (range <= 0) return 0;

    if (position < minimum) position = minimum;
    if (position > maximum) position = maximum;

    return ((position - minimum) * 100 + range / 2) / range;
}

void keon2_set_position_range(int minimum, int maximum)
{

    if (minimum < 0) minimum = 0;
    if (minimum > 98) minimum = 98;
    if (maximum < 1) maximum = 1;
    if (maximum > 100) maximum = 100;
    if (minimum >= maximum) maximum = minimum + 1;

    InterlockedExchange(&g_position_range, (LONG)((maximum << 8) | minimum));

    const LONG last_wire_position = InterlockedCompareExchange(&g_last_wire_pos, 0, 0);
    if (last_wire_position >= 0)
    {

        InterlockedExchange(&g_last_pos, (LONG)unmap_position((int)last_wire_position));
    }
}

void keon2_get_position_range(int *minimum, int *maximum)
{

    position_range_values(minimum, maximum);
}

int keon2_position_distance(int position_a, int position_b)
{

    int minimum = 0;
    int maximum = 100;
    position_range_values(&minimum, &maximum);

    return abs(map_position_in_range(position_a, minimum, maximum) -
               map_position_in_range(position_b, minimum, maximum));
}

static int tx(int pos, int spd, int allow_disabled, int apply_range)
{

    if (!allow_disabled && !InterlockedCompareExchange(&g_enabled, 0, 0)) return 0;

    char err[200];

    int source_position = pos;
    if (source_position < 0) source_position = 0;
    if (source_position > 100) source_position = 100;

    const int output_position = apply_range
        ? map_position(source_position)
        : source_position;
    int wire = output_position > 99 ? 99 : output_position;

    if (spd < 1) spd = 1;
    if (spd > 99) spd = 99;

    uint8_t pkt[4] = { 0x03, 0x01, (uint8_t)spd, (uint8_t)wire };
    LONGLONG t0 = qpc();

    int r;

    r = ble_write(SVC, CHR, pkt, 4, (int)g_with_resp, err, sizeof err);
    ble_log_backend_notes("keon2");

    LONG us = (LONG)(ms_since(t0) * 1000.0);

    InterlockedExchange(&g_w_last_us, us);

    if (us > g_w_max_us) InterlockedExchange(&g_w_max_us, us);
    InterlockedIncrement(&g_w_count);
    if (r) 
    {

        InterlockedIncrement(&g_w_fail);
        if (g_fail_log_qpc == 0 || ms_since(g_fail_log_qpc) >= 5000.0) 
        {

            if (g_fail_suppressed) app_log("keon2", "TX FAIL: %s (%ld more failures since the last report)", err, g_fail_suppressed);
            else                   app_log("keon2", "TX FAIL: %s", err);
            g_fail_suppressed = 0;
            g_fail_log_qpc = qpc();
        } else 
        {

            g_fail_suppressed++;
        }

        return 0;
    }

    g_fail_log_qpc = 0;
    g_fail_suppressed = 0;

    app_log("keon2", "TX 03 01 %02X %02X  (%ldus)", spd, wire, (long)us);
    InterlockedExchange(&g_last_pos, (LONG)(apply_range
        ? source_position
        : unmap_position(wire)));
    InterlockedExchange(&g_last_wire_pos, (LONG)wire);

    return 1;
}

#define STAT_CHR "00001601-0000-1000-8000-00805f9b34fb"
#define BAT_CHR  "00002a19-0000-1000-8000-00805f9b34fb"

static volatile LONG g_battery = 0;
static volatile LONG g_battery_valid = 0;
static DWORD g_last_battery_poll = 0;

static int last_pos_value(void) { return (int)InterlockedCompareExchange(&g_last_pos, 0, 0); }
static int last_wire_pos_value(void) { return (int)InterlockedCompareExchange(&g_last_wire_pos, 0, 0); }

static LONG request_halt(void)
{

    if (!g_thread || !g_evt || !g_halt_done_evt || !ble_is_connected()) return 0;

    EnterCriticalSection(&g_cs);
    g_mb_valid = 0;
    LeaveCriticalSection(&g_cs);

    const LONG request_generation = InterlockedIncrement(&g_halt_req);
    SetEvent(g_evt);
    return request_generation;
}

void keon2_set_enabled(int enabled)
{

    const LONG next_enabled = enabled ? 1 : 0;
    const LONG previous_enabled = InterlockedExchange(&g_enabled, next_enabled);

    if (previous_enabled == next_enabled) return;

    if (next_enabled)
    {

        if (g_cs_init)
        {

            EnterCriticalSection(&g_cs);
            g_resync = 1;
            LeaveCriticalSection(&g_cs);
        }

        if (g_evt) SetEvent(g_evt);
        return;
    }

    InterlockedExchange(&g_calib_req, 0);
    request_halt();
}

int keon2_is_enabled(void)
{

    return InterlockedCompareExchange(&g_enabled, 0, 0) != 0;
}

static void do_halt(void) 
{

    uint8_t b[32]; size_t got = 0; char err[120]; int last_pos = last_wire_pos_value(); int unit = last_pos < 0 ? 0 : last_pos, ok = 0, raw_mm = -1;
    
    if (ble_read(SVC, STAT_CHR, b, sizeof b, &got, err, sizeof err) == 0 && got >= 12) 
    {

        unsigned u = ((unsigned)b[10] << 8) | b[11];

        raw_mm = b[9];
        unit = (int)(((double)u - 53.0) / 3.0 + 3.5 + 0.5);
        ok = 1;
    }

    if (unit < 0) unit = 0;
    if (unit > 99) unit = 99;
    if (ok) app_log("keon2", "HALT: status read %d mm -> hold at %d (last commanded %d)", raw_mm, unit, last_pos);
    else    app_log("keon2", "HALT: status read failed (%s) -> hold at last commanded %d", err, last_pos);

    tx(unit, 24, 1, 0);
}

void keon2_move(int pos, int spd) 
{

    if (!keon2_is_enabled()) return;

    EnterCriticalSection(&g_cs);

    g_mb_valid = 1; g_mb_pos = pos; g_mb_spd = spd;

    LeaveCriticalSection(&g_cs);
    SetEvent(g_evt);
}

static void manual_sequence_reset_locked(int initial_position, LONGLONG now_qpc)
{

    if (!g_manual_act)
    {

        g_manual_capacity = 16;
        g_manual_act = (FunscriptAction *)malloc(g_manual_capacity * sizeof *g_manual_act);
    }

    if (!g_manual_act)
    {

        g_manual_capacity = 0;
        g_manual_n = 0;
        g_manual_next = 0;
        return;
    }

    if (initial_position < 0) initial_position = 50;
    if (initial_position > 100) initial_position = 100;

    g_manual_act[0].at = 0;
    g_manual_act[0].pos = initial_position;
    g_manual_n = 1;
    g_manual_next = 0;
    g_manual_posd = 1;
    g_manual_stream_next = 0.0;
    g_manual_start_qpc = now_qpc;
    g_manual_last_action_qpc = now_qpc - g_qpf.QuadPart / 25;
    g_manual_last_input_pos = initial_position;
}

void keon2_manual_start(void)
{

    if (!g_cs_init || !g_thread || g_qpf.QuadPart <= 0) return;

    const LONGLONG now = qpc();
    EnterCriticalSection(&g_cs);

    g_mb_valid = 0;
    free(g_manual_act);
    g_manual_act = NULL;
    g_manual_capacity = 0;
    g_manual_n = 0;
    g_manual_active = 1;
    g_manual_fast_active = 0;
    g_manual_fast_position = -1;
    g_clk_playing = 0;
    g_clk_qpc = now;
    g_resync = 1;
    manual_sequence_reset_locked(last_pos_value(), now);

    LeaveCriticalSection(&g_cs);
    SetEvent(g_evt);
}

void keon2_manual_stop(void)
{

    if (!g_cs_init) return;

    EnterCriticalSection(&g_cs);

    g_manual_active = 0;
    g_manual_fast_active = 0;
    g_manual_fast_position = -1;
    g_mb_valid = 0;
    free(g_manual_act);
    g_manual_act = NULL;
    g_manual_n = 0;
    g_manual_capacity = 0;
    g_manual_next = 0;
    g_manual_posd = 0;
    g_manual_stream_next = 0.0;

    LeaveCriticalSection(&g_cs);
    if (g_evt) SetEvent(g_evt);
}

void keon2_manual_set_position(int position)
{

    if (position < 0) position = 0;
    if (position > 100) position = 100;
    if (!g_cs_init || !keon2_is_enabled()) return;

    const LONGLONG now = qpc();
    EnterCriticalSection(&g_cs);

    if (!g_manual_active)
    {

        LeaveCriticalSection(&g_cs);
        return;
    }

    if (g_manual_fast_active)
    {

        if (abs(position - g_manual_fast_position) <= 4)
        {

            g_manual_last_input_pos = position;
            LeaveCriticalSection(&g_cs);
            return;
        }

        g_mb_valid = 0;
        g_manual_fast_active = 0;
        int current_position = last_pos_value();
        if (current_position < 0) current_position = g_manual_fast_position;
        manual_sequence_reset_locked(current_position, now);
    }

    if (!g_manual_act || !g_manual_n)
    {

        manual_sequence_reset_locked(last_pos_value(), now);
    }

    if (position == g_manual_last_input_pos || !g_manual_act || !g_manual_n)
    {

        LeaveCriticalSection(&g_cs);
        return;
    }

    const double elapsed_since_action = (double)(now - g_manual_last_action_qpc) *
        1000.0 / (double)g_qpf.QuadPart;
    if (elapsed_since_action < 40.0)
    {

        LeaveCriticalSection(&g_cs);
        return;
    }

    if (g_manual_next > 0)
    {

        const size_t discard = (size_t)g_manual_next;
        const size_t remaining = g_manual_n - discard;
        memmove(g_manual_act, g_manual_act + discard,
                remaining * sizeof *g_manual_act);
        g_manual_n = remaining;
        g_manual_next = 0;
    }

    if (g_manual_n == g_manual_capacity)
    {

        size_t next_capacity = g_manual_capacity ? g_manual_capacity * 2 : 16;
        FunscriptAction *next_actions = (FunscriptAction *)realloc(
            g_manual_act, next_capacity * sizeof *next_actions);
        if (!next_actions)
        {

            LeaveCriticalSection(&g_cs);
            return;
        }
        g_manual_act = next_actions;
        g_manual_capacity = next_capacity;
    }

    const double elapsed_ms = (double)(now - g_manual_start_qpc) *
        1000.0 / (double)g_qpf.QuadPart;
    uint64_t action_time = (uint64_t)(elapsed_ms + 100.0);
    if (action_time > UINT32_MAX) action_time = UINT32_MAX;
    if (action_time <= g_manual_act[g_manual_n - 1].at)
    {

        action_time = (uint64_t)g_manual_act[g_manual_n - 1].at + 1;
    }
    if (action_time > UINT32_MAX) action_time = UINT32_MAX;

    g_manual_act[g_manual_n].at = (uint32_t)action_time;
    g_manual_act[g_manual_n].pos = position;
    g_manual_n++;
    g_manual_last_input_pos = position;
    g_manual_last_action_qpc = now;

    LeaveCriticalSection(&g_cs);
    SetEvent(g_evt);
}

void keon2_manual_move_fast(int position)
{

    if (position < 0) position = 0;
    if (position > 100) position = 100;
    if (!g_cs_init || !g_thread || !keon2_is_enabled()) return;

    EnterCriticalSection(&g_cs);

    if (!g_manual_active)
    {

        LeaveCriticalSection(&g_cs);
        return;
    }

    g_manual_fast_active = 1;
    g_manual_fast_position = position;
    g_manual_last_input_pos = position;
    g_manual_n = 0;
    g_manual_next = 0;
    g_manual_posd = 0;
    g_manual_stream_next = 0.0;
    g_mb_valid = 1;
    g_mb_pos = position;
    g_mb_spd = 99;

    LeaveCriticalSection(&g_cs);
    SetEvent(g_evt);
}

int keon2_get_last_position(void) 
{

    return last_pos_value();
}

void keon2_hold(void) 
{

    const LONG request_generation = request_halt();
    if (!request_generation) return;

    const DWORD started_at = GetTickCount();

    while (InterlockedCompareExchange(&g_halt_done, 0, 0) < request_generation) 
    {

        const DWORD elapsed = GetTickCount() - started_at;

        if (elapsed >= 1500) 
        {

            app_log("keon2", "Timed out waiting for the device hold command");

            return;
        }

        ResetEvent(g_halt_done_evt);

        if (InterlockedCompareExchange(&g_halt_done, 0, 0) >= request_generation) 
        {

            break;
        }

        const DWORD remaining = 1500 - elapsed;

        WaitForSingleObject(g_halt_done_evt, remaining);
    }
}

void keon2_script_suspend(void) 
{

    if (!g_thread || !g_cs_init) return;

    EnterCriticalSection(&g_cs);

    g_clk_playing = 0;
    g_clk_qpc = qpc();
    g_resync = 1;

    LeaveCriticalSection(&g_cs);
    keon2_hold();
}

int keon2_script_set(const FunscriptAction *a, size_t n) 
{

    FunscriptAction *c = NULL;

    if (n) { c = (FunscriptAction *)malloc(n * sizeof *c); if (!c) return 1; memcpy(c, a, n * sizeof *c); }

    EnterCriticalSection(&g_cs);
    free(g_act); g_act = c; g_n = n; g_resync = 1;
    LeaveCriticalSection(&g_cs);

    return 0;
}

void keon2_clock(int64_t media_ms, int playing) 
{

    LONGLONG now = qpc();

    EnterCriticalSection(&g_cs);

    double expect = (double)g_clk_media + (g_clk_playing ? (double)(now - g_clk_qpc) * 1000.0 / (double)g_qpf.QuadPart : 0.0);

    if (media_ms < expect - 250.0 || media_ms > expect + 250.0) g_resync = 1;
    if (g_clk_playing && !playing && g_n) InterlockedIncrement(&g_halt_req);

    g_clk_media = media_ms; g_clk_qpc = now; g_clk_playing = playing;

    LeaveCriticalSection(&g_cs);
    SetEvent(g_evt);
}

static double g_stream_next;

static void schedule_actions_tick(const FunscriptAction *actions, size_t count,
                                  double t, long *next, int *positioned,
                                  double *stream_next, int *do_send,
                                  int *position, int *speed)
{

    if (!actions || count < 2) return;

    if (!*positioned)
    {

        if (t < (double)actions[0].at)
        {

            double dt = (double)actions[0].at - t;
            if (dt < 300.0) dt = 300.0;
            if (dt > 3000.0) dt = 3000.0;

            int last_pos = last_pos_value();
            int dist = last_pos < 0 ? 50 : keon2_position_distance(actions[0].pos, last_pos);
            *position = actions[0].pos;
            *speed = keon2_speed_byte(dist, (uint32_t)dt);
            *do_send = 1;
        }

        *positioned = 1;
    }

    while (!*do_send && *next + 1 < (long)count)
    {

        long k = *next;
        double a0 = (double)actions[k].at;
        double a1 = (double)actions[k + 1].at;
        double duration = a1 - a0;
        int p0 = actions[k].pos;
        int p1 = actions[k + 1].pos;
        int distance = keon2_position_distance(p1, p0);

        if (a1 <= t)
        {

            *next += 1;
            continue;
        }

        if (too_slow(distance, duration))
        {

            double lead = onset_ms(12);
            if (t < a0 - lead) break;
            if (t >= a1 - lead)
            {

                *next += 1;
                continue;
            }

            if (t >= *stream_next)
            {

                double target_time = t + lead + STREAM_MS;
                if (target_time < a0) target_time = a0;
                if (target_time > a1) target_time = a1;

                int target = (int)((double)p0 + (double)(p1 - p0) *
                    (target_time - a0) / duration + 0.5);
                *stream_next = t + STREAM_MS;

                if (target != last_pos_value())
                {

                    *position = target;
                    *speed = 12;
                    *do_send = 1;
                }
            }

            break;
        }

        int command_speed = keon2_speed_byte(distance, (uint32_t)duration);
        double lead = onset_ms(command_speed);
        if (t < a0 - lead) break;

        int last_pos = last_pos_value();
        if (t > a0 - lead + 15.0 && last_pos >= 0)
        {

            double remaining = a1 - (t + lead);
            if (remaining < 1.0) remaining = 1.0;
            command_speed = keon2_speed_byte(
                keon2_position_distance(p1, last_pos), (uint32_t)remaining);
        }

        *position = p1;
        *speed = command_speed;
        *do_send = 1;
        *next += 1;
    }
}

static void script_tick(void)
{

    int do_send = 0, pos = 0, speed = 0;

    EnterCriticalSection(&g_cs);

    if (!g_manual_active && keon2_is_enabled() && g_n >= 2 && g_clk_playing)
    {

        double t = (double)g_clk_media +
            (double)(qpc() - g_clk_qpc) * 1000.0 / (double)g_qpf.QuadPart +
            (double)g_lead_ms;

        if (g_resync)
        {

            long k = 0;
            while (k + 1 < (long)g_n && (double)g_act[k + 1].at <= t) k++;
            g_next = k;
            g_posd = t >= (double)g_act[0].at;
            g_stream_next = 0.0;
            g_resync = 0;
        }

        schedule_actions_tick(g_act, g_n, t, &g_next, &g_posd,
                              &g_stream_next, &do_send, &pos, &speed);
    }

    LeaveCriticalSection(&g_cs);
    if (do_send) tx(pos, speed, 0, 1);
}

static void manual_tick(void)
{

    int do_send = 0, pos = 0, speed = 0;

    EnterCriticalSection(&g_cs);

    if (g_manual_active && !g_manual_fast_active && keon2_is_enabled() &&
        g_manual_n >= 2 && g_qpf.QuadPart > 0)
    {

        const double t = (double)(qpc() - g_manual_start_qpc) *
            1000.0 / (double)g_qpf.QuadPart;
        schedule_actions_tick(g_manual_act, g_manual_n, t,
                              &g_manual_next, &g_manual_posd,
                              &g_manual_stream_next, &do_send, &pos, &speed);
    }

    LeaveCriticalSection(&g_cs);
    if (do_send) tx(pos, speed, 0, 1);
}

static void hex_of(const uint8_t *d, size_t n, char *o, size_t on) 
{

    size_t k = 0; o[0] = 0;
    for (size_t i = 0; i < n && k + 3 < on; i++) k += (size_t)snprintf(o + k, on - k, "%02x", d[i]);
}

static int read_pos(const BleChar *c, int *mm, double *fine, char *hx, size_t hn) 
{
    
    uint8_t b[32]; size_t got = 0; char err[120];
    if (ble_read(c->svc, c->chr, b, sizeof b, &got, err, sizeof err) || got < 12) return 0;
    unsigned u = ((unsigned)b[10] << 8) | b[11];
    *mm = b[9]; *fine = ((double)u - 53.0) / 3.0;
    hex_of(b, got, hx, hn);

    return 1;
}

typedef struct { double t, mm; } CalS;

static int sleep_run(int ms) { while (ms > 0 && g_run && keon2_is_enabled()) { Sleep(ms > 20 ? 20 : ms); ms -= 20; } return g_run && keon2_is_enabled(); }

static void run_calib(void) 
{

    static const int speeds[] = { 0x02, 0x04, 0x06, 0x08, 0x0C, 0x10, 0x18, 0x20, 0x30, 0x40, 0x63 };
    static const int dists[]  = { 99, 50, 25 };

    BleChar ch[BLE_MAX_CHARS]; int nc = ble_list_chars(ch, BLE_MAX_CHARS), si = -1;

    for (int i = 0; i < nc; i++)
        if (_strnicmp(ch[i].chr, "00001601", 8) == 0 && (ch[i].flags & BLE_READ)) { si = i; break; }
    if (si < 0) { snprintf(g_calib_msg, sizeof g_calib_msg, "calib: status char 00001601 not found"); return; }
    wchar_t calibration_path[32768];
    wchar_t summary_path[32768];
    FILE *f = app_paths_user_data_file_w(L"keon2_calib.csv", calibration_path,
                                         sizeof calibration_path / sizeof calibration_path[0])
        ? _wfopen(calibration_path, L"w") : NULL;
    FILE *g = app_paths_user_data_file_w(L"keon2_calib_summary.csv", summary_path,
                                         sizeof summary_path / sizeof summary_path[0])
        ? _wfopen(summary_path, L"w") : NULL;
    
    if (!f || !g) { if (f) fclose(f); if (g) fclose(g); snprintf(g_calib_msg, sizeof g_calib_msg, "cannot open calib files"); return; }
    
    fprintf(f, "dist,speed_byte,t_before_ms,t_after_ms,mm,mm_fine,hex\n");
    fprintf(g, "dist,speed_byte,final_mm,t10_ms,t90_ms,avg_mm_per_s_10_90,samples\n");
    
    static CalS S[600];
    for (size_t d = 0; d < sizeof dists / sizeof *dists && g_run && keon2_is_enabled(); d++)
    
    for (size_t s = 0; s < sizeof speeds / sizeof *speeds && g_run && keon2_is_enabled(); s++)
    {

        int dist = dists[d], sp = speeds[s], mm; double fine; char hx[128];
        snprintf(g_calib_msg, sizeof g_calib_msg, "calib d=%d b=%02X: homing", dist, sp);
        tx(0, 0x40, 0, 0);

        for (int i = 0; i < 60 && g_run && keon2_is_enabled(); i++)
        {

            if (read_pos(&ch[si], &mm, &fine, hx, sizeof hx) && mm <= 4) break;
            Sleep(30);
        }

        if (!sleep_run(400)) break;
        
        snprintf(g_calib_msg, sizeof g_calib_msg, "calib d=%d b=%02X: stroke", dist, sp);
        LONGLONG t0 = qpc(); tx(dist, sp, 0, 0);
        int ns = 0; double last_change = 0, last_fine = -999;
        
        for (;;) 
        {

            if (!g_run || !keon2_is_enabled()) break;
            double tb = ms_since(t0);
            if (!read_pos(&ch[si], &mm, &fine, hx, sizeof hx)) { Sleep(10); if (tb > 14000) break; continue; }
            double ta = ms_since(t0);
            fprintf(f, "%d,%d,%.1f,%.1f,%d,%.1f,%s\n", dist, sp, tb, ta, mm, fine, hx);
            if (ns < 600) { S[ns].t = (tb + ta) / 2.0; S[ns].mm = fine; ns++; }
            if (fabs(fine - last_fine) > 1.0) { last_change = ta; last_fine = fine; }
            if (!g_run || !keon2_is_enabled() || ta > 14000.0) break;
            if (ta > 400.0 && ta - last_change > 700.0) break;
        }
        fflush(f);

        double fin = ns ? S[ns - 1].mm : 0, a10 = fin * 0.1, a90 = fin * 0.9, t10 = -1, t90 = -1;
        
        for (int i = 1; i < ns && fin > 5.0; i++) 
        {

            if (t10 < 0 && S[i - 1].mm < a10 && S[i].mm >= a10) t10 = S[i - 1].t + (a10 - S[i - 1].mm) * (S[i].t - S[i - 1].t) / (S[i].mm - S[i - 1].mm);
            if (t90 < 0 && S[i - 1].mm < a90 && S[i].mm >= a90) t90 = S[i - 1].t + (a90 - S[i - 1].mm) * (S[i].t - S[i - 1].t) / (S[i].mm - S[i - 1].mm);
        }

        if (t10 >= 0 && t90 > t10) fprintf(g, "%d,%d,%.1f,%.0f,%.0f,%.1f,%d\n", dist, sp, fin, t10, t90, (a90 - a10) * 1000.0 / (t90 - t10), ns);
        else                       fprintf(g, "%d,%d,%.1f,,,,%d\n", dist, sp, fin, ns);
        fflush(g);
    }

    tx(0, 0x40, 0, 0);
    
    fclose(f); fclose(g);
    snprintf(g_calib_msg, sizeof g_calib_msg, keon2_is_enabled()
        ? "calib done -> keon2_calib.csv, keon2_calib_summary.csv"
        : "calib stopped: Keon 2 output disabled");
}

void keon2_calib_start(void) { if (keon2_is_enabled()) { InterlockedExchange(&g_calib_req, 1); SetEvent(g_evt); } }

int  keon2_calib_running(char *st, size_t n) 
{

    if (st && n) { EnterCriticalSection(&g_cs); snprintf(st, n, "%s", g_calib_msg); LeaveCriticalSection(&g_cs); }
    return (int)g_calib_on || (int)g_calib_req;
}

static DWORD WINAPI worker(LPVOID arg) 
{

    (void)arg;
    DWORD last_flush = GetTickCount();
    
    while (g_run) 
    {

        WaitForSingleObject(g_evt, 1);
        
        if (InterlockedExchange(&g_disconnect_req, 0)) 
        {

            ble_disconnect();
            InterlockedExchange(&g_battery_valid, 0);
            InterlockedExchange(&g_last_wire_pos, -1);
            
            if (g_disconnect_done_evt) SetEvent(g_disconnect_done_evt);
            
            continue;
        }

        if (g_calib_req) 
        {

            InterlockedExchange(&g_calib_on, 1); InterlockedExchange(&g_calib_req, 0);
            run_calib();
            
            InterlockedExchange(&g_calib_on, 0);
            continue;
        }

        int v, pos, spd;
        
        EnterCriticalSection(&g_cs);
        
        v = g_mb_valid; pos = g_mb_pos; spd = g_mb_spd; g_mb_valid = 0;
        
        LeaveCriticalSection(&g_cs);
        if (v) tx(pos, spd, 0, 1);
        const LONG halt_requested = InterlockedCompareExchange(&g_halt_req, 0, 0);
        const LONG halt_completed = InterlockedCompareExchange(&g_halt_done, 0, 0);
        
        if (halt_requested > halt_completed) 
        {

            do_halt();
            InterlockedExchange(&g_halt_done, halt_requested);
            if (g_halt_done_evt) SetEvent(g_halt_done_evt);
        }

        manual_tick();
        script_tick();
        
        if (ble_is_connected() && GetTickCount() - g_last_battery_poll >= 10000)
        {

            uint8_t battery = 0;
            size_t got = 0;

            char err[120] = {};

            g_last_battery_poll = GetTickCount();

            if (ble_read(SVC, BAT_CHR, &battery, sizeof battery, &got, err, sizeof err) == 0 && got >= 1 && battery <= 100)
            {

                InterlockedExchange(&g_battery, battery);
                InterlockedExchange(&g_battery_valid, 1);
            }
        }
        else if (!ble_is_connected())
        {

            InterlockedExchange(&g_battery_valid, 0);
        }

        if (GetTickCount() - last_flush > 500) { app_log_flush(); last_flush = GetTickCount(); }
    }

    app_log_flush();
    return 0;
}

int keon2_start(void) 
{

    if (g_thread) return 0;
    if (!g_cs_init) { InitializeCriticalSection(&g_cs); g_cs_init = 1; }

    QueryPerformanceFrequency(&g_qpf);
    timeBeginPeriod(1);

    g_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_disconnect_done_evt = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_halt_done_evt = CreateEventA(NULL, TRUE, FALSE, NULL);

    if (!g_evt || !g_disconnect_done_evt || !g_halt_done_evt) 
    {

        if (g_evt) CloseHandle(g_evt);
        if (g_disconnect_done_evt) CloseHandle(g_disconnect_done_evt);
        if (g_halt_done_evt) CloseHandle(g_halt_done_evt);

        g_evt = NULL;
        g_disconnect_done_evt = NULL;
        g_halt_done_evt = NULL;

        timeEndPeriod(1);
        return 1;
    }

    InterlockedExchange(&g_disconnect_req, 0);
    InterlockedExchange(&g_halt_req, 0);
    InterlockedExchange(&g_enabled, 1);
    InterlockedExchange(&g_halt_done, 0);

    g_run = 1;
    g_thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);

    if (!g_thread) 
    {

        g_run = 0;

        CloseHandle(g_evt); g_evt = NULL;
        CloseHandle(g_disconnect_done_evt); g_disconnect_done_evt = NULL;
        CloseHandle(g_halt_done_evt); g_halt_done_evt = NULL;

        timeEndPeriod(1);

        return 1;
    }

    SetThreadPriority(g_thread, THREAD_PRIORITY_ABOVE_NORMAL);

    return 0;
}

void keon2_disconnect(void) 
{

    if (!g_thread) 
    {

        ble_disconnect();
        return;
    }

    if (g_disconnect_done_evt) ResetEvent(g_disconnect_done_evt);

    InterlockedExchange(&g_disconnect_req, 1);

    if (g_evt) SetEvent(g_evt);
    if (g_disconnect_done_evt) WaitForSingleObject(g_disconnect_done_evt, 5000);
}

void keon2_stop(void) 
{

    if (!g_thread) return;

    g_run = 0; SetEvent(g_evt);

    WaitForSingleObject(g_thread, 5000);
    CloseHandle(g_thread); g_thread = NULL;
    CloseHandle(g_evt); g_evt = NULL;

    if (g_disconnect_done_evt) CloseHandle(g_disconnect_done_evt);
    if (g_halt_done_evt) CloseHandle(g_halt_done_evt);

    g_disconnect_done_evt = NULL;
    g_halt_done_evt = NULL;

    timeEndPeriod(1);
    free(g_act); g_act = NULL; g_n = 0;
}

void keon2_set_lead_ms(int ms) { if (ms < -200) ms = -200; if (ms > 600) ms = 600; InterlockedExchange(&g_lead_ms, ms); }
int  keon2_get_lead_ms(void) { return (int)g_lead_ms; }

void keon2_log_chars(void) 
{

    ble_log_backend_notes("keon2");
    ble_log_characteristics("keon2");
}

void keon2_get_stats(Keon2Stats *s) 
{

    if (!s) return;

    s->last_us = g_w_last_us; s->max_us = g_w_max_us; s->writes = g_w_count; s->failures = g_w_fail;
    s->battery = (int)g_battery; s->battery_valid = (int)g_battery_valid;
    s->connected = ble_is_connected() != 0; s->enabled = keon2_is_enabled();
}
