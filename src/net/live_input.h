/*
 * net/live_input.h - Buttplug LinearCmd arbitration, interpolation, and device dispatch.
 *
 * DESIGN / WHY LIVE INPUT HAS ITS OWN WORKER
 * -----------------------------------------
 * The WebSocket server receives commands on its networking threads, while the Keon
 * and auxiliary devices have their own BLE workers. This module is the adapter between
 * those domains: callbacks enqueue timestamped events, then one live-input worker
 * interpolates positions and publishes commands to the drivers. This avoids blocking
 * a socket callback or UI frame on BLE and gives live control one explicit owner.
 *
 * CONTROL MODEL
 * -------------
 * Status is a point-in-time snapshot: `connected` means the Buttplug handshake finished;
 * `active` means a LinearCmd is currently controlling output; `keon_connected` reports
 * the Keon link; `position` is the expected interpolated position; `target_position` is
 * the most recent command target; and `commands_received` is a diagnostic counter.
 *
 * initialize()
 *   Registers Buttplug callbacks and starts the live position worker. Call only after
 *   devices_window_init() has started the device engines, because the worker dispatches
 *   to those engines.
 *
 * shutdown()
 *   Stops accepting callbacks, unregisters them, wakes/joins the worker, and releases
 *   live-control ownership. Call before devices_window_shutdown() so the worker cannot
 *   race device teardown.
 *
 * get_status() / is_active()
 *   Read a copied status snapshot or the current live-control-active flag. These are
 *   queries only; they do not change command ownership.
 * set_manual_override_active(active)
 *   Gives VR manual mode priority over queued and incoming LinearCmd events while
 *   keeping the Buttplug connection alive. Commands are accepted again on release.
 *
 * set_latency_trim_ms(milliseconds) / get_latency_trim_ms()
 *   Adjust the live command timing trim. Positive trim shortens the requested segment
 *   duration so the Keon is asked to complete it sooner; negative trim gives it longer.
 *   The implementation clamps the supported adjustment range to -200..600 ms. This is
 *   separate from the Keon funscript lead trim because the two input sources have
 *   different timing paths.
 *
 * IMPORTANT CONTROL RULES
 * -----------------------
 * A live LinearCmd is normalized to 0..100 and interpolated over its requested duration
 * between commands. Live input takes exclusive ownership of the Keon scheduler; it
 * suspends media-clock script updates while active. The Keon 2 receives the website's
 * movement commands. PowerBlow and PowerShot receive the interpolated position only as
 * a reference input and retain their own driver-level intensity/safety/motor logic.
 *
 * A Stop, disconnect, lost Keon link, or command timeout deactivates live control. The
 * Keon is held at its measured position before script arbitration is released, avoiding
 * a jump caused by two sources writing at once. Do not bypass this deactivation path.
 */
#ifndef TRI_PLAYER_LIVE_INPUT_H
#define TRI_PLAYER_LIVE_INPUT_H

#include <cstdint>

namespace live_input
{

struct Status
{
    bool connected = false;
    bool active = false;
    bool keon_connected = false;
    int position = 100;
    int target_position = 100;
    std::uint64_t commands_received = 0;
};

bool initialize();

void shutdown();

Status get_status();
bool is_active();
void set_manual_override_active(bool active);
void set_latency_trim_ms(int milliseconds);
int get_latency_trim_ms();

}

#endif
