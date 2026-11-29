#include "devices/keon2/keon2_engine.h"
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

/* mailbox (manual moves) */
static int g_mb_valid, g_mb_pos, g_mb_spd;

/* script + clock (guarded by g_cs) */
static FunscriptAction *g_act;
static size_t     g_n;
static int64_t    g_clk_media;
static LONGLONG   g_clk_qpc;
static int        g_clk_playing;
static int        g_resync = 1;
static long       g_next;                      /* next script segment to command (worker-only) */
static int        g_posd;                      /* initial positioning done */

/* worker-only tx state */
static volatile LONG g_last_pos = -1;

static volatile LONG g_with_resp = 0;      /* try write-without-response first */
static volatile LONG g_halt_req;
static volatile LONG g_halt_done;
static volatile LONG g_disconnect_req;
static volatile LONG g_w_last_us, g_w_max_us, g_w_count, g_w_fail;

static volatile LONG g_lead_ms = 0;        /* extra trim (ms) on top of the per-command onset compensation */
static volatile LONG g_calib_req, g_calib_on;
static char g_calib_msg[96];

/* ---- helpers ----------------------------------------------------------- */
static LONGLONG qpc(void) { LARGE_INTEGER v; QueryPerformanceCounter(&v); return v.QuadPart; }
static double ms_since(LONGLONG t0) { return (double)(qpc() - t0) * 1000.0 / (double)g_qpf.QuadPart; }

/* ---- measured device model ---------------------------------------------
 * From calib.csv / calib_summary.csv (strokes of 25, 50 and 99 units).
 *  - Byte is a VELOCITY with a floor of ~66 mm/s (bytes <= 12 are identical).
 *  - Short moves are dominated by accel/decel, so travel time is not dist/speed.
 *  - Time from write to first motion (onset) depends on the byte.
 * MT[] = ms from motion start to 90% of the travel. */
#define NB 7
#define STREAM_MS      50.0
#define ARRIVE_FACTOR  1.10    /* 90% -> ~full arrival; raise if peaks look short */
#define TOO_SLOW_MARGIN 1.25
static const double MB[NB] = { 12, 16, 24, 32, 48, 64, 99 };
static const double MD[3]  = { 25, 50, 99 };
static const double MT[3][NB] = {
    {  373,  311,  248,  213,  154,  121,   86 },
    {  629,  511,  390,  314,  250,  186,  143 },
    { 1290, 1022,  734,  581,  415,  323,  189 } };
static const double ML[NB] = { 125, 106, 64, 50, 40, 40, 40 };   /* write -> motion start, ms */

static double lerp(double x0, double y0, double x1, double y1, double x) { return y0 + (y1 - y0) * (x - x0) / (x1 - x0); }

static double byte_interp(const double *row, double b) {
    if (b <= MB[0]) return row[0];
    if (b >= MB[NB - 1]) return row[NB - 1];
    for (int i = 1; i < NB; i++) if (b <= MB[i]) return lerp(MB[i - 1], row[i - 1], MB[i], row[i], b);
    return row[NB - 1];
}

static double travel_ms(double dist, double b) {          /* ms to ~90% of 'dist' units at byte b */
    if (dist <= 0) return 0;
    double t25 = byte_interp(MT[0], b), t50 = byte_interp(MT[1], b), t99 = byte_interp(MT[2], b);
    if (dist < MD[0])  return t25 * sqrt(dist / MD[0]);
    if (dist <= MD[1]) return lerp(MD[0], t25, MD[1], t50, dist);
    if (dist <= MD[2]) return lerp(MD[1], t50, MD[2], t99, dist);
    return t99 * dist / MD[2];
}

static double onset_ms(int b) { return byte_interp(ML, (double)b); }

uint8_t keon2_speed_byte(int dist, uint32_t dt_ms) {        /* smallest byte that arrives within dt */
    if (dist < 0) dist = -dist;
    if (dist == 0) return 12;
    double want = (double)dt_ms / ARRIVE_FACTOR;
    if (want <= travel_ms(dist, 99)) return 99;            /* physically too fast: go as fast as possible */
    if (want >= travel_ms(dist, 12)) return 12;
    int lo = 12, hi = 99;
    while (lo < hi) { int m = (lo + hi) / 2; if (travel_ms(dist, m) <= want) hi = m; else lo = m + 1; }
    return (uint8_t)lo;
}

static int too_slow(int dist, double D) {                  /* slower than the device's floor speed can do */
    return dist == 0 || D > travel_ms(dist, 12) * ARRIVE_FACTOR * TOO_SLOW_MARGIN;
}

void keon2_set_with_response(int y) { InterlockedExchange(&g_with_resp, y ? 1 : 0); }

/* A disconnected device fails every command (~20 per second while a script plays), so failures are
   logged once and then summarised every 5 s instead of flooding the log. */
static LONGLONG g_fail_log_qpc;
static long     g_fail_suppressed;

/* ---- the one place that writes ----------------------------------------- */
static int tx(int pos, int spd) {
    char err[200];
    if (pos < 0) pos = 0;
    int wire = pos > 99 ? 99 : pos;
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
    if (r) {
        InterlockedIncrement(&g_w_fail);
        if (g_fail_log_qpc == 0 || ms_since(g_fail_log_qpc) >= 5000.0) {
            if (g_fail_suppressed) app_log("keon2", "TX FAIL: %s (%ld more failures since the last report)", err, g_fail_suppressed);
            else                   app_log("keon2", "TX FAIL: %s", err);
            g_fail_suppressed = 0;
            g_fail_log_qpc = qpc();
        } else {
            g_fail_suppressed++;
        }
        return 0;
    }
    g_fail_log_qpc = 0;   /* a success re-arms the immediate log of the next failure */
    g_fail_suppressed = 0;
    app_log("keon2", "TX 03 01 %02X %02X  (%ldus)", spd, wire, (long)us);
    InterlockedExchange(&g_last_pos, (LONG)pos);
    return 1;
}

/* Stop motion: the device has no known stop command, so read its real position
 * and command it to hold there. (command unit ~= mm + 3.5, from calib data) */
#define STAT_CHR "00001601-0000-1000-8000-00805f9b34fb"
#define BAT_CHR  "00002a19-0000-1000-8000-00805f9b34fb"
static volatile LONG g_battery = 0;
static volatile LONG g_battery_valid = 0;
static DWORD g_last_battery_poll = 0;
static int last_pos_value(void) { return (int)InterlockedCompareExchange(&g_last_pos, 0, 0); }
static void do_halt(void) {
    uint8_t b[32]; size_t got = 0; char err[120]; int last_pos = last_pos_value(); int unit = last_pos < 0 ? 0 : last_pos, ok = 0, raw_mm = -1;
    if (ble_read(SVC, STAT_CHR, b, sizeof b, &got, err, sizeof err) == 0 && got >= 12) {
        unsigned u = ((unsigned)b[10] << 8) | b[11];
        raw_mm = b[9];
        unit = (int)(((double)u - 53.0) / 3.0 + 3.5 + 0.5);
        ok = 1;
    }
    if (unit < 0) unit = 0;
    if (unit > 99) unit = 99;
    if (ok) app_log("keon2", "HALT: status read %d mm -> hold at %d (last commanded %d)", raw_mm, unit, last_pos);
    else    app_log("keon2", "HALT: status read failed (%s) -> hold at last commanded %d", err, last_pos);
    tx(unit, 24);
}

/* ---- public manual / script API ---------------------------------------- */
void keon2_move(int pos, int spd) {
    EnterCriticalSection(&g_cs);
    g_mb_valid = 1; g_mb_pos = pos; g_mb_spd = spd;       /* overwrite: latest wins */
    LeaveCriticalSection(&g_cs);
    SetEvent(g_evt);
}

int keon2_get_last_position(void) {
    return last_pos_value();
}

void keon2_hold(void) {
    if (!g_thread || !g_evt || !g_halt_done_evt || !ble_is_connected()) return;

    EnterCriticalSection(&g_cs);
    g_mb_valid = 0; /* discard any pending manual move before holding */
    LeaveCriticalSection(&g_cs);

    const LONG request_generation = InterlockedIncrement(&g_halt_req);
    SetEvent(g_evt);

    const DWORD started_at = GetTickCount();
    while (InterlockedCompareExchange(&g_halt_done, 0, 0) < request_generation) {
        const DWORD elapsed = GetTickCount() - started_at;
        if (elapsed >= 1500) {
            app_log("keon2", "Timed out waiting for the device hold command");
            return;
        }
        ResetEvent(g_halt_done_evt);
        // Recheck after resetting to avoid missing a completion between the
        // first check and ResetEvent.
        if (InterlockedCompareExchange(&g_halt_done, 0, 0) >= request_generation) {
            break;
        }
        const DWORD remaining = 1500 - elapsed;
        WaitForSingleObject(g_halt_done_evt, remaining);
    }
}

void keon2_script_suspend(void) {
    if (!g_thread || !g_cs_init) return;

    EnterCriticalSection(&g_cs);
    g_clk_playing = 0;
    g_clk_qpc = qpc();
    g_resync = 1;
    LeaveCriticalSection(&g_cs);

    /* Always sample and hold the physical position before another source takes
       control. This also initializes the starting position when no funscript
       was playing and the engine has not yet sent a position command. */
    keon2_hold();
}

int keon2_script_set(const FunscriptAction *a, size_t n) {
    FunscriptAction *c = NULL;
    if (n) { c = (FunscriptAction *)malloc(n * sizeof *c); if (!c) return 1; memcpy(c, a, n * sizeof *c); }
    EnterCriticalSection(&g_cs);
    free(g_act); g_act = c; g_n = n; g_resync = 1;
    LeaveCriticalSection(&g_cs);
    return 0;
}

void keon2_clock(int64_t media_ms, int playing) {
    LONGLONG now = qpc();
    EnterCriticalSection(&g_cs);
    double expect = (double)g_clk_media + (g_clk_playing ? (double)(now - g_clk_qpc) * 1000.0 / (double)g_qpf.QuadPart : 0.0);
    if (media_ms < expect - 250.0 || media_ms > expect + 250.0) g_resync = 1;   /* seek */
    if (g_clk_playing && !playing && g_n) InterlockedIncrement(&g_halt_req);   /* pause/stop: hold position */
    g_clk_media = media_ms; g_clk_qpc = now; g_clk_playing = playing;
    LeaveCriticalSection(&g_cs);
    SetEvent(g_evt);
}

/* ---- script scheduler (worker thread) ----------------------------------
 * Segment k = action k -> action k+1. Each command is sent early by the
 * device's own write-to-motion delay for that speed byte, so motion STARTS at
 * at[k] and (per the time model) ARRIVES at at[k+1].
 * Segments slower than the floor speed are streamed as small waypoints. */
static double g_stream_next;

static void script_tick(void) {
    int do_send = 0, pos = 0, spd = 0;
    EnterCriticalSection(&g_cs);
    if (g_n >= 2 && g_clk_playing) {
        double t = (double)g_clk_media + (double)(qpc() - g_clk_qpc) * 1000.0 / (double)g_qpf.QuadPart + (double)g_lead_ms;
        if (g_resync) {
            long k = 0;
            while (k + 1 < (long)g_n && (double)g_act[k + 1].at <= t) k++;   /* segment active at t */
            g_next = k; g_posd = (t >= (double)g_act[0].at); g_stream_next = 0; g_resync = 0;
        }
        if (!g_posd) {                                      /* before the first action: go to its position once */
            if (t < (double)g_act[0].at) {
                double dt = (double)g_act[0].at - t;
                if (dt < 300) dt = 300;
                if (dt > 3000) dt = 3000;
                int last_pos = last_pos_value();
                int dist = last_pos < 0 ? 50 : abs(g_act[0].pos - last_pos);
                pos = g_act[0].pos; spd = keon2_speed_byte(dist, (uint32_t)dt); do_send = 1;
            }
            g_posd = 1;
        }
        while (!do_send && g_next + 1 < (long)g_n) {
            long k = g_next;
            double a0 = (double)g_act[k].at, a1 = (double)g_act[k + 1].at, D = a1 - a0;
            int p0 = g_act[k].pos, p1 = g_act[k + 1].pos, dist = abs(p1 - p0);
            if (a1 <= t) { g_next++; continue; }            /* segment already over: skip (late/seek) */

            if (too_slow(dist, D)) {                        /* stream waypoints at the minimum speed */
                double L = onset_ms(12);
                if (t < a0 - L) break;
                if (t >= a1 - L) { g_next++; continue; }
                if (t >= g_stream_next) {
                    double tt = t + L + STREAM_MS;
                    if (tt < a0) tt = a0;
                    if (tt > a1) tt = a1;
                    int target = (int)((double)p0 + (double)(p1 - p0) * (tt - a0) / D + 0.5);
                    g_stream_next = t + STREAM_MS;
                    if (target != last_pos_value()) { pos = target; spd = 12; do_send = 1; }
                }
                break;
            }

            int b = keon2_speed_byte(dist, (uint32_t)D);
            double L = onset_ms(b);
            if (t < a0 - L) break;                          /* not yet */
            int last_pos = last_pos_value();
            if (t > a0 - L + 15.0 && last_pos >= 0) {     /* late: re-plan from where we last sent it */
                double remaining = a1 - (t + L);
                if (remaining < 1) remaining = 1;
                b = keon2_speed_byte(abs(p1 - last_pos), (uint32_t)remaining);
            }
            pos = p1; spd = b; do_send = 1; g_next++;
        }
    }
    LeaveCriticalSection(&g_cs);
    if (do_send) tx(pos, spd);
}

/* ---- calibration -------------------------------------------------------- */
static void hex_of(const uint8_t *d, size_t n, char *o, size_t on) {
    size_t k = 0; o[0] = 0;
    for (size_t i = 0; i < n && k + 3 < on; i++) k += (size_t)snprintf(o + k, on - k, "%02x", d[i]);
}

/* Status characteristic 00001601 (18 bytes): b9 = position in mm (0..95),
 * b10:b11 (big-endian) ~= 3*mm + 53. Decoded from calib.csv samples. */
static int read_pos(const BleChar *c, int *mm, double *fine, char *hx, size_t hn) {
    uint8_t b[32]; size_t got = 0; char err[120];
    if (ble_read(c->svc, c->chr, b, sizeof b, &got, err, sizeof err) || got < 12) return 0;
    unsigned u = ((unsigned)b[10] << 8) | b[11];
    *mm = b[9]; *fine = ((double)u - 53.0) / 3.0;
    hex_of(b, got, hx, hn);
    return 1;
}

typedef struct { double t, mm; } CalS;

static int sleep_run(int ms) { while (ms > 0 && g_run) { Sleep(ms > 20 ? 20 : ms); ms -= 20; } return g_run; }

static void run_calib(void) {
    static const int speeds[] = { 0x02, 0x04, 0x06, 0x08, 0x0C, 0x10, 0x18, 0x20, 0x30, 0x40, 0x63 };
    static const int dists[]  = { 99, 50, 25 };
    BleChar ch[BLE_MAX_CHARS]; int nc = ble_list_chars(ch, BLE_MAX_CHARS), si = -1;
    for (int i = 0; i < nc; i++)
        if (_strnicmp(ch[i].chr, "00001601", 8) == 0 && (ch[i].flags & BLE_READ)) { si = i; break; }
    if (si < 0) { snprintf(g_calib_msg, sizeof g_calib_msg, "calib: status char 00001601 not found"); return; }
    FILE *f = fopen("keon2_calib.csv", "w"), *g = fopen("keon2_calib_summary.csv", "w");
    if (!f || !g) { if (f) fclose(f); if (g) fclose(g); snprintf(g_calib_msg, sizeof g_calib_msg, "cannot open calib files"); return; }
    fprintf(f, "dist,speed_byte,t_before_ms,t_after_ms,mm,mm_fine,hex\n");
    fprintf(g, "dist,speed_byte,final_mm,t10_ms,t90_ms,avg_mm_per_s_10_90,samples\n");
    static CalS S[600];
    for (size_t d = 0; d < sizeof dists / sizeof *dists && g_run; d++)
    for (size_t s = 0; s < sizeof speeds / sizeof *speeds && g_run; s++) {
        int dist = dists[d], sp = speeds[s], mm; double fine; char hx[128];
        snprintf(g_calib_msg, sizeof g_calib_msg, "calib d=%d b=%02X: homing", dist, sp);
        tx(0, 0x40);
        for (int i = 0; i < 60 && g_run; i++) {                 /* wait until home (<=4 mm) */
            if (read_pos(&ch[si], &mm, &fine, hx, sizeof hx) && mm <= 4) break;
            Sleep(30);
        }
        if (!sleep_run(400)) break;
        snprintf(g_calib_msg, sizeof g_calib_msg, "calib d=%d b=%02X: stroke", dist, sp);
        LONGLONG t0 = qpc(); tx(dist, sp);
        int ns = 0; double last_change = 0, last_fine = -999;
        for (;;) {
            double tb = ms_since(t0);
            if (!read_pos(&ch[si], &mm, &fine, hx, sizeof hx)) { Sleep(10); if (tb > 14000) break; continue; }
            double ta = ms_since(t0);
            fprintf(f, "%d,%d,%.1f,%.1f,%d,%.1f,%s\n", dist, sp, tb, ta, mm, fine, hx);
            if (ns < 600) { S[ns].t = (tb + ta) / 2.0; S[ns].mm = fine; ns++; }
            if (fabs(fine - last_fine) > 1.0) { last_change = ta; last_fine = fine; }
            if (!g_run || ta > 14000.0) break;
            if (ta > 400.0 && ta - last_change > 700.0) break;   /* settled */
        }
        fflush(f);
        /* 10%..90% travel time by linear interpolation of the samples */
        double fin = ns ? S[ns - 1].mm : 0, a10 = fin * 0.1, a90 = fin * 0.9, t10 = -1, t90 = -1;
        for (int i = 1; i < ns && fin > 5.0; i++) {
            if (t10 < 0 && S[i - 1].mm < a10 && S[i].mm >= a10) t10 = S[i - 1].t + (a10 - S[i - 1].mm) * (S[i].t - S[i - 1].t) / (S[i].mm - S[i - 1].mm);
            if (t90 < 0 && S[i - 1].mm < a90 && S[i].mm >= a90) t90 = S[i - 1].t + (a90 - S[i - 1].mm) * (S[i].t - S[i - 1].t) / (S[i].mm - S[i - 1].mm);
        }
        if (t10 >= 0 && t90 > t10) fprintf(g, "%d,%d,%.1f,%.0f,%.0f,%.1f,%d\n", dist, sp, fin, t10, t90, (a90 - a10) * 1000.0 / (t90 - t10), ns);
        else                       fprintf(g, "%d,%d,%.1f,,,,%d\n", dist, sp, fin, ns);
        fflush(g);
    }
    tx(0, 0x40);
    fclose(f); fclose(g);
    snprintf(g_calib_msg, sizeof g_calib_msg, "calib done -> keon2_calib.csv, keon2_calib_summary.csv");
}

void keon2_calib_start(void) { InterlockedExchange(&g_calib_req, 1); SetEvent(g_evt); }
int  keon2_calib_running(char *st, size_t n) {
    if (st && n) { EnterCriticalSection(&g_cs); snprintf(st, n, "%s", g_calib_msg); LeaveCriticalSection(&g_cs); }
    return (int)g_calib_on || (int)g_calib_req;
}

/* ---- thread -------------------------------------------------------------- */
static DWORD WINAPI worker(LPVOID arg) {
    (void)arg;
    DWORD last_flush = GetTickCount();
    while (g_run) {
        WaitForSingleObject(g_evt, 1);
        if (InterlockedExchange(&g_disconnect_req, 0)) {
            ble_disconnect();
            InterlockedExchange(&g_battery_valid, 0);
            if (g_disconnect_done_evt) SetEvent(g_disconnect_done_evt);
            continue;
        }
        if (g_calib_req) {
            InterlockedExchange(&g_calib_on, 1); InterlockedExchange(&g_calib_req, 0);
            run_calib();
            InterlockedExchange(&g_calib_on, 0);
            continue;
        }
        int v, pos, spd;
        EnterCriticalSection(&g_cs);
        v = g_mb_valid; pos = g_mb_pos; spd = g_mb_spd; g_mb_valid = 0;
        LeaveCriticalSection(&g_cs);
        if (v) tx(pos, spd);
        const LONG halt_requested = InterlockedCompareExchange(&g_halt_req, 0, 0);
        const LONG halt_completed = InterlockedCompareExchange(&g_halt_done, 0, 0);
        if (halt_requested > halt_completed) {
            do_halt();
            InterlockedExchange(&g_halt_done, halt_requested);
            if (g_halt_done_evt) SetEvent(g_halt_done_evt);
        }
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

int keon2_start(void) {
    if (g_thread) return 0;
    if (!g_cs_init) { InitializeCriticalSection(&g_cs); g_cs_init = 1; }
    QueryPerformanceFrequency(&g_qpf);
    timeBeginPeriod(1);                                    /* ~1 ms Sleep/Wait granularity */
    g_evt = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_disconnect_done_evt = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_halt_done_evt = CreateEventA(NULL, TRUE, FALSE, NULL);
    if (!g_evt || !g_disconnect_done_evt || !g_halt_done_evt) {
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
    InterlockedExchange(&g_halt_done, 0);
    g_run = 1;
    g_thread = CreateThread(NULL, 0, worker, NULL, 0, NULL);
    if (!g_thread) {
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

void keon2_disconnect(void) {
    if (!g_thread) {
        ble_disconnect();
        return;
    }
    if (g_disconnect_done_evt) ResetEvent(g_disconnect_done_evt);
    InterlockedExchange(&g_disconnect_req, 1);
    if (g_evt) SetEvent(g_evt);
    if (g_disconnect_done_evt) WaitForSingleObject(g_disconnect_done_evt, 5000);
}

void keon2_stop(void) {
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

void keon2_log_chars(void) {
    ble_log_backend_notes("keon2");
    ble_log_characteristics("keon2");
}

void keon2_get_stats(Keon2Stats *s) {
    if (!s) return;
    s->last_us = g_w_last_us; s->max_us = g_w_max_us; s->writes = g_w_count; s->failures = g_w_fail;
    s->battery = (int)g_battery; s->battery_valid = (int)g_battery_valid;
}
