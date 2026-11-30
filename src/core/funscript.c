/*
 * Tri_Player - Funscript file loader.
 *
 * Reads the actions array from a .funscript JSON file and stores it in the
 * shared, device-independent Funscript representation used by playback and
 * the device engines.
 *
 * Notes:
 * - The returned action array is owned by the Funscript and must be released
 *   with funscript_free().
 * - File paths are treated as UTF-8, including on Windows.
 */
#include "core/funscript.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wchar.h>
#endif

#define MAX_FILE_BYTES (50L * 1024L * 1024L)

static int fail(char *err, size_t n, const char *fmt, const char *arg) 
{

    if (err && n) snprintf(err, n, fmt, arg ? arg : "");
    
    return 1;
}


static int parse_number(const char *begin, const char *end, const char *key, long long *value) 
{

    char pattern[32];
    snprintf(pattern, sizeof pattern, "\"%s\"", key);
    
    const char *p = strstr(begin, pattern);
    
    if (!p || p >= end) return 0;
    p = strchr(p, ':');
    if (!p || p >= end) return 0;
    p++;
    
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    
    char *num_end = NULL;
    long long v = strtoll(p, &num_end, 10);
    
    if (num_end == p || num_end > end) return 0;
    *value = v;
    
    return 1;
}

static int by_time(const void *a, const void *b) 
{

    const FunscriptAction *x = (const FunscriptAction *)a, *y = (const FunscriptAction *)b;
    
    return (x->at > y->at) - (x->at < y->at);
}

static FILE *open_utf8_for_read(const char *path) 
{

#ifdef _WIN32
    int n = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (n > 0) 
    {

        wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof *w);
        if (w) 
        {

            FILE *f = NULL;
            if (MultiByteToWideChar(CP_UTF8, 0, path, -1, w, n) > 0) f = _wfopen(w, L"rb");
            
            free(w);
            if (f) return f;
        }
    }

#endif

    return fopen(path, "rb");
}

int funscript_load(const char *path, Funscript *out, char *err, size_t err_len) 
{

    out->actions = NULL;
    out->count = 0;

    FILE *fp = open_utf8_for_read(path);
    if (!fp) return fail(err, err_len, "Cannot open %s", path);
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return fail(err, err_len, "Could not read %s", path); }

    long size = ftell(fp);
    rewind(fp);

    if (size <= 0 || size > MAX_FILE_BYTES) { fclose(fp); return fail(err, err_len, "%s is empty or too large", path); }

    char *json = (char *)malloc((size_t)size + 1);
    if (!json) { fclose(fp); return fail(err, err_len, "Out of memory loading %s", path); }

    size_t got = fread(json, 1, (size_t)size, fp);

    fclose(fp);
    json[got] = '\0';

    const char *key = strstr(json, "\"actions\"");
    const char *arr = key ? strchr(key, '[') : NULL;

    if (!arr) { free(json); return fail(err, err_len, "No actions array in %s", path); }

    size_t cap = 1024, n = 0;
    FunscriptAction *a = (FunscriptAction *)malloc(cap * sizeof *a);
    if (!a) { free(json); return fail(err, err_len, "Out of memory loading %s", path); }

    int sorted = 1;
    const char *p = arr + 1;
    while ((p = strchr(p, '{')) != NULL) 
    {

        const char *end = strchr(p, '}');
        if (!end) break;
        long long at = 0, pos = 0;

        if (parse_number(p, end, "at", &at) && parse_number(p, end, "pos", &pos)) 
        {

            if (at < 0 || at > 0xFFFFFFFFLL || pos < 0 || pos > 100) 
            {

                free(a); free(json);
                return fail(err, err_len, "Invalid action values in %s", path);
            }

            if (n == cap) 
            {

                cap *= 2;
                FunscriptAction *g = (FunscriptAction *)realloc(a, cap * sizeof *a);

                if (!g) { free(a); free(json); return fail(err, err_len, "Out of memory loading %s", path); }
                a = g;
            }

            if (n && (uint32_t)at < a[n - 1].at) sorted = 0;

            a[n].at = (uint32_t)at;
            a[n].pos = (int)pos;

            n++;
        }

        p = end + 1;
    }

    free(json);

    if (n == 0) { free(a); return fail(err, err_len, "No valid actions found in %s", path); }
    if (!sorted) qsort(a, n, sizeof *a, by_time);

    out->actions = a;
    out->count = n;

    return 0;
}

void funscript_free(Funscript *fs) 
{

    if (!fs) return;
    free(fs->actions);

    fs->actions = NULL;
    fs->count = 0;
}
