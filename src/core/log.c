/*
 * Tri_Player - Shared diagnostic logging implementation.
 *
 * Provides thread-safe, buffered application logging and writes queued log
 * lines to the configured file when logging is enabled.
 *
 * Notes:
 * - Logging starts disabled and must be explicitly enabled at runtime.
 * - Initialize once during startup and shut down after other logging users
 *   have stopped.
 */
#include "core/log.h"
#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

#define LOG_LINES    512
#define LOG_LINE_LEN 480

static CRITICAL_SECTION g_cs;
static volatile LONG g_ready;
static volatile LONG g_enabled;
static wchar_t  g_path[32768];
static char     g_ring[LOG_LINES][LOG_LINE_LEN];
static unsigned g_head, g_tail;

void app_log_init(const char *path) 
{

    if (InterlockedCompareExchange(&g_ready, 0, 0)) return;

    InitializeCriticalSection(&g_cs);
    const char *selected_path = path ? path : "tri_player.log";
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, selected_path, -1,
                            g_path, (int)(sizeof g_path / sizeof g_path[0])) == 0)
    {

        wcscpy_s(g_path, sizeof g_path / sizeof g_path[0], L"tri_player.log");
    }

    FILE *f = _wfopen(g_path, L"w");
    if (f) fclose(f);

    g_head = g_tail = 0;

    InterlockedExchange(&g_enabled, 0);
    InterlockedExchange(&g_ready, 1);
}

int app_log_is_enabled(void) 
{

    return InterlockedCompareExchange(&g_ready, 0, 0) &&
           InterlockedCompareExchange(&g_enabled, 0, 0);
}

void app_log_set_enabled(int enabled) 
{

    if (!InterlockedCompareExchange(&g_ready, 0, 0)) return;

    EnterCriticalSection(&g_cs);
    InterlockedExchange(&g_enabled, enabled ? 1 : 0);

    if (!enabled) 
    {

        g_tail = g_head;
    }

    LeaveCriticalSection(&g_cs);
}

void app_log_write(const char *tag, const char *fmt, ...) 
{

    if (!app_log_is_enabled()) return;

    char msg[400];
    va_list ap;
    va_start(ap, fmt);

    vsnprintf(msg, sizeof msg, fmt, ap);

    va_end(ap);

    EnterCriticalSection(&g_cs);

    if (InterlockedCompareExchange(&g_enabled, 0, 0) && g_head - g_tail < LOG_LINES) 
    {

        snprintf(g_ring[g_head % LOG_LINES], LOG_LINE_LEN, "[%lu] [%s] %s",
                 (unsigned long)GetTickCount(), tag ? tag : "app", msg);
        g_head++;
    }

    LeaveCriticalSection(&g_cs);
}

void app_log_flush(void) 
{

    if (!app_log_is_enabled()) return;

    EnterCriticalSection(&g_cs);

    if (InterlockedCompareExchange(&g_enabled, 0, 0) && g_tail != g_head) 
    {

        FILE *f = _wfopen(g_path, L"a");

        if (f) 
        {

            while (g_tail != g_head) 
            {

                fprintf(f, "%s\n", g_ring[g_tail % LOG_LINES]);

                g_tail++;
            }

            fclose(f);
        }
    }

    LeaveCriticalSection(&g_cs);
}

void app_log_shutdown(void) 
{

    if (!InterlockedCompareExchange(&g_ready, 0, 0)) return;

    app_log_flush();
    EnterCriticalSection(&g_cs);

    InterlockedExchange(&g_enabled, 0);

    g_tail = g_head;

    InterlockedExchange(&g_ready, 0);

    LeaveCriticalSection(&g_cs);
    DeleteCriticalSection(&g_cs);
}
