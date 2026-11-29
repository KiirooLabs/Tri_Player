/* core/log.h - shared diagnostic logging.
 *
 * Logging is disabled by default. The app_log() macro checks the runtime state before
 * evaluating its message arguments, so disabled logging avoids formatting, temporary
 * string construction, buffer locking, and file I/O at call sites.
 */
#ifndef CORE_LOG_H
#define CORE_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

void app_log_init(const char *path);                 /* call once at startup */
void app_log_write(const char *tag, const char *fmt, ...);
void app_log_flush(void);
void app_log_shutdown(void);
void app_log_set_enabled(int enabled);
int app_log_is_enabled(void);

#ifdef __cplusplus
}
#endif

/* Keep expensive argument evaluation out of the disabled path. */
#define app_log(tag, ...) \
    do { \
        if (app_log_is_enabled()) \
            app_log_write((tag), __VA_ARGS__); \
    } while (0)

#endif
