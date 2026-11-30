/*
 * Tri_Player - BLE diagnostic helpers.
 *
 * Provides small shared logging helpers for listing the connected device's
 * GATT characteristics and draining diagnostic notes from the BLE backend.
 *
 * Notes:
 * - This file contains diagnostics only; BLE scanning and transport live in
 *   the backend implementations.
 */
#include "ble/ble_util.h"
#include "ble/ble_backend.h"
#include "core/log.h"

void ble_log_characteristics(const char *tag) 
{

    BleChar ch[BLE_MAX_CHARS];
    
    int n = ble_list_chars(ch, BLE_MAX_CHARS);
    
    for (int i = 0; i < n; i++)
        app_log(tag, "CHAR %.8s/%.8s %s%s%s%s%s", ch[i].svc, ch[i].chr,
                (ch[i].flags & BLE_READ) ? "read " : "", (ch[i].flags & BLE_WRITE_REQ) ? "write " : "",
                (ch[i].flags & BLE_WRITE_CMD) ? "write-no-resp " : "", (ch[i].flags & BLE_NOTIFY) ? "notify " : "",
                (ch[i].flags & BLE_INDICATE) ? "indicate" : "");
}

void ble_log_backend_notes(const char *tag) 
{

    char note[200];
   
    while (ble_backend_note(note, sizeof note)) app_log(tag, "BLE: %s", note);
}
