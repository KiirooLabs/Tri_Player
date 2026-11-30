/*
 * ble/ble_util.h - Shared diagnostic helpers for BLE discovery and backend behavior.
 *
 * DESIGN / WHY THESE HELPERS ARE CENTRALIZED
 * -----------------------------------------
 * BLE service layout is often discovered experimentally and can differ between
 * devices or firmware revisions. Centralizing the characteristic/flag dump keeps
 * every driver using the same diagnostic format instead of maintaining slightly
 * different logging code that is harder to compare during device bring-up.
 *
 * ble_log_characteristics(tag)
 *   Queries the primary BLE backend's current characteristic list and logs each
 *   service/characteristic UUID with its read, write, write-without-response,
 *   notify, and indicate flags. Use after a successful connection when checking
 *   whether a device exposes the expected GATT surface. It reports capabilities;
 *   it does not probe or modify the device's protocol state.
 *
 * ble_log_backend_notes(tag)
 *   Drains all currently queued diagnostic notes from ble_backend_note() and writes
 *   them through the shared app logger. Call periodically from a device worker so
 *   backend observations are captured without logging directly inside WinRT events.
 *
 * These routines depend on the primary ble_backend.h path. They are diagnostics,
 * not an abstraction over the separate ble_aux.h connection pool.
 */
#ifndef BLE_UTIL_H
#define BLE_UTIL_H

void ble_log_characteristics(const char *tag);
void ble_log_backend_notes(const char *tag);

#endif
