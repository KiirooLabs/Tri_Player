/*
 * ui/devices_window.h - Device setup UI and orchestration for the three BLE engines.
 *
 * DESIGN / WHY THIS MODULE OWNS DEVICE SETUP
 * -----------------------------------------
 * The UI needs to coordinate scans, user selection, connection attempts, remembered
 * device identities, and automatic reconnection. Those are application-level workflows,
 * not responsibilities of the individual protocol drivers. This module owns the
 * workflow and presents status, while Keon/PowerBlow/PowerShot engines own their
 * device protocols and ongoing worker I/O.
 *
 * ui_load_device_image()
 *   Loads/returns the device illustration texture used by the setup window. The GL
 *   texture is owned by the UI resource layer; callers use the returned ID for drawing.
 *
 * devices_window_powershot_debug_overlay_enabled()
 *   Reports whether the PowerShot diagnostics overlay is enabled, allowing other UI
 *   drawing code to show the relevant debug panel without reaching into window state.
 *
 * devices_window_init()
 *   Loads remembered device name/address pairs, starts the device-operation worker,
 *   initializes the three driver engines and the primary Keon BLE backend, and begins
 *   staged automatic reconnection. The saved identity is matched by address when one
 *   is available, with the remembered name as a fallback.
 *
 * devices_window_shutdown()
 *   Stops scans and the operation worker, then stops each device engine while its BLE
 *   transport is still available. Only after driver workers have joined does it shut
 *   down the primary BLE backend. Preserve this order when changing teardown.
 *
 * devices_window_render(open, request_open)
 *   Updates pending scan/device-operation/auto-connect results and draws the modal
 *   device setup UI when requested. It presents scan results and status snapshots; it
 *   queues connect/disconnect work rather than blocking the render thread on GATT setup.
 *
 * IMPORTANT WORKFLOW NOTES
 * ------------------------
 * Each of the three devices has its own remembered identity. Auto-connect is staged
 * (PowerBlow, PowerShot, then Keon 2) rather than attempting all links simultaneously;
 * the two auxiliary devices share their scan backend, so the UI coordinates scanner
 * ownership. A scan index is temporary and must stay paired with its current result
 * list. Closing the modal does not disconnect devices-the engines remain active until
 * explicitly disconnected or application shutdown.
 */
#ifndef TRI_PLAYER_DEVICES_WINDOW_H
#define TRI_PLAYER_DEVICES_WINDOW_H

unsigned int ui_load_device_image(void);
bool devices_window_powershot_debug_overlay_enabled(void);
void devices_window_init(void);
void devices_window_shutdown(void);
void devices_window_render(bool* open, bool* request_open);

#endif
