/* ble/ble_util.h - small helpers shared by every device driver. */
#ifndef BLE_UTIL_H
#define BLE_UTIL_H

/* Logs every GATT characteristic of the connected device with its flags
 * (read/write/write-no-resp/notify/indicate). First thing to run on a new device. */
void ble_log_characteristics(const char *tag);

/* Moves any pending backend diagnostic notes (e.g. "write-without-response
 * accepted", connection-parameter result) into the log. */
void ble_log_backend_notes(const char *tag);

#endif
