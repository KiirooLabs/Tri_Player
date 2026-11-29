/* core/funscript.h - funscript data type and loader (device independent).
 *
 * A funscript is a list of (time, position) pairs: at = milliseconds from the
 * start of the media, pos = 0..100 (0 = bottom, 100 = top). Every device
 * driver consumes this same representation.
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
    uint32_t at;     /* ms from media start */
    int      pos;    /* 0..100 */
} FunscriptAction;

typedef struct {
    FunscriptAction *actions;   /* sorted by .at, owned by the Funscript */
    size_t           count;
} Funscript;

/* Returns 0 on success. On failure returns nonzero, fills err, leaves *out empty.
 * Actions are sorted by time if the file wasn't already. */
int  funscript_load(const char *path, Funscript *out, char *err, size_t err_len);
void funscript_free(Funscript *fs);

#ifdef __cplusplus
}
#endif

#endif
