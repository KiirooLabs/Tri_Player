/*
 * core/funscript.h - Device-neutral funscript action model and sidecar loader.
 *
 * DESIGN / WHY THE SCRIPT MODEL IS SHARED
 * ---------------------------------------
 * A funscript is fundamentally a time-to-position curve, not a device protocol.
 * Parsing it once into a small C struct lets playback and multiple device drivers
 * consume the same ordered actions without each engine opening files, understanding
 * JSON, or choosing its own units/range. Device-specific timing and output mapping
 * belong in the respective engines, not in this parser.
 *
 * DATA TYPES
 * ----------
 * FunscriptAction contains `at` (milliseconds from media start) and `pos` (0..100).
 * Position 0 is the bottom and 100 is the top of the normalized stroke range.
 * Funscript owns a heap-allocated action array and stores its element count. The
 * actions are sorted by `at` after a successful load, even when the file's input
 * order was not chronological.
 *
 * funscript_load(path, out, err, err_len)
 *   Opens the UTF-8 path, finds the actions array, parses action timestamps and
 *   positions, validates the representable timestamp and 0..100 position range,
 *   and sorts by timestamp when needed. On success it returns 0 and transfers the
 *   allocated action array to `out`. On failure it returns nonzero, fills the
 *   optional error buffer, and leaves `out` empty. The loader rejects empty/oversized
 *   files and files with no valid actions. On Windows it converts UTF-8 paths to
 *   UTF-16 for file opening so non-ASCII filenames do not depend on the ANSI code page.
 *
 * funscript_free(fs)
 *   Frees the action array owned by the Funscript and resets its pointer/count.
 *   Call once for every successful load when the script is no longer needed.
 *
 * OWNERSHIP RULE
 * --------------
 * The caller owns the Funscript value, but the allocation inside it must be released
 * only with funscript_free(). Do not store `actions` after freeing the Funscript.
 * If a device needs the actions beyond this object's lifetime, it must copy them.
 */
#ifndef CORE_FUNSCRIPT_H
#define CORE_FUNSCRIPT_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct {
    uint32_t at;
    int      pos;
} FunscriptAction;

typedef struct {
    FunscriptAction *actions;
    size_t           count;
} Funscript;

int  funscript_load(const char *path, Funscript *out, char *err, size_t err_len);
void funscript_free(Funscript *fs);

#ifdef __cplusplus
}
#endif

#endif
