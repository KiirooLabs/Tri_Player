/*
 * core/log.h - Shared runtime-gated diagnostic logging API.
 *
 * DESIGN / WHY LOGGING IS CENTRALIZED AND OFF BY DEFAULT
 * -----------------------------------------------------
 * A shared logger gives the app, browser, BLE, media, VR, and device workers one
 * consistent diagnostic stream. It is disabled by default so normal use does not
 * pay repeated formatting, string-building, locking, or file-I/O costs. The
 * app_log() macro checks the runtime flag before evaluating formatting arguments;
 * call sites should use the macro rather than calling app_log_write() directly.
 *
 * PUBLIC FUNCTIONS
 * ----------------
 * app_log_init(path)
 *   Initializes the logger once, interprets the supplied path as UTF-8, selects
 *   the output path (defaulting to tri_player.log when no path is supplied),
 *   creates its synchronization state,
 *   and starts with logging disabled.
 *
 * app_log_set_enabled(enabled) / app_log_is_enabled()
 *   Enable or query runtime logging. Disabling logging discards queued in-memory
 *   messages so they are not written later as if logging were still active.
 *
 * app_log_write(tag, fmt, ...)
 *   Formats one message and appends it to the bounded in-memory ring buffer. It is
 *   the underlying implementation used by app_log(); direct use bypasses the
 *   macro's call-site argument guard and should be reserved for deliberate cases.
 *
 * app_log_flush()
 *   Appends queued lines to the configured log file and empties the pending range.
 *
 * app_log_shutdown()
 *   Flushes pending output, disables the logger, and releases its critical section.
 *   Call only after worker threads that can log have been stopped.
 *
 * IMPORTANT CONTRACTS
 * -------------------
 * - app_log_init() must precede worker startup; shutdown follows worker teardown.
 * - The ring is bounded; it is diagnostic buffering, not a durable event store.
 * - Use app_log(tag, ...) at normal call sites so disabled logs avoid evaluating
 *   expensive format arguments.
 */
#ifndef CORE_LOG_H
#define CORE_LOG_H

#ifdef __cplusplus
extern "C" {
#endif

void app_log_init(const char *path);
void app_log_write(const char *tag, const char *fmt, ...);
void app_log_flush(void);
void app_log_shutdown(void);
void app_log_set_enabled(int enabled);
int app_log_is_enabled(void);

#ifdef __cplusplus
}
#endif

#define app_log(tag, ...) \
    do { \
        if (app_log_is_enabled()) \
            app_log_write((tag), __VA_ARGS__); \
    } while (0)

#endif
