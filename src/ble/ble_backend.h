/* ble/ble_backend.h - the only BLE interface the rest of the app sees.
 *
 * Everything the app needs from Bluetooth is these functions. The backend is
 * ble_backend_winrt.cpp (native Windows, C++/WinRT). A future Android / macOS
 * backend would implement this same header.
 *
 * Threading: scan control/results are called by the UI thread. Connection setup
 * runs on the device-operation worker; the Keon driver worker owns its ongoing
 * reads/writes and disconnect request. Notifications arrive on a library
 * thread and are queued; drain them with ble_poll_notify().
 */
#ifndef BLE_BACKEND_H
#define BLE_BACKEND_H
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif /* BLE_BACKEND_H */

#define BLE_MAX_DEVS  64
#define BLE_MAX_CHARS 160

typedef struct { char name[64]; char addr[48]; int rssi; } BleDev;

enum { BLE_READ = 1, BLE_WRITE_REQ = 2, BLE_WRITE_CMD = 4, BLE_NOTIFY = 8, BLE_INDICATE = 16 };
typedef struct { char svc[40]; char chr[40]; unsigned flags; } BleChar;

/* All int-returning functions: 0 = ok, nonzero = failure with text in err. */
int  ble_init(char *err, size_t en);
void ble_shutdown(void);

int  ble_scan_start(char *err, size_t en);          /* non-blocking */
int  ble_scan_stop(char *err, size_t en);
int  ble_scan_results(BleDev *out, int max);        /* returns count; index = handle for ble_connect */

int  ble_connect(int index, char *err, size_t en);  /* blocks ~1-3 s */
void ble_disconnect(void);
int  ble_is_connected(void);
int  ble_connected_addr(char *out, size_t n);        /* 0 = ok */
int  ble_list_chars(BleChar *out, int max);         /* returns count of characteristics */

int  ble_write(const char *svc, const char *chr, const uint8_t *data, size_t n,
               int with_response, char *err, size_t en);
int  ble_read(const char *svc, const char *chr, uint8_t *out, size_t max, size_t *got,
              char *err, size_t en);
int  ble_subscribe(const char *svc, const char *chr, char *err, size_t en);
int  ble_poll_notify(char *line, size_t n);         /* 1 = got a line, 0 = empty */
int  ble_backend_note(char *out, size_t n);         /* 1 = a new diagnostic note was written to out */

#ifdef __cplusplus
}
#endif /* BLE_BACKEND_H */

#endif /* BLE_BACKEND_H */
