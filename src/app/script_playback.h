/*
 * app/script_playback.h - Media-clock script scheduling and video-driven analysis.
 *
 * DESIGN / WHY THIS LAYER EXISTS
 * -----------------------------
 * This module is the policy bridge between the media player and three different
 * device engines. The media player reports time; the funscript parser supplies a
 * device-neutral position curve; each driver translates that position into its
 * own protocol and safety behavior. Keeping scheduling here avoids teaching the
 * Keon, PowerBlow, or PowerShot driver about video-file paths, libmpv, or JSON.
 * PowerShot frame analysis also lives here because it is timed by the playing
 * video, but its BLE commands and motor mapping remain in the PowerShot engine.
 *
 * PUBLIC FUNCTIONS
 * ----------------
 * script_playback_initialize()
 *   Starts the media-clock playback worker and the separate PowerShot-analysis
 *   worker. It is safe to call once during app startup; failure means the worker
 *   threads could not be started.
 *
 * script_playback_load_for_video(video_path)
 *   Looks for a sibling file with the same base name and a .funscript extension.
 *   It loads and validates that sidecar, passes a copy of its actions to the Keon
 *   engine, and updates the visible status. A missing or invalid sidecar clears
 *   the prior script so an old video's movement is not left active.
 *
 * script_playback_update_analysis()
 *   Called from the render/UI frame while video is playing. It schedules low-
 *   resolution video-frame readback for PowerShot analysis, preferring the
 *   non-blocking PBO/fence path and using synchronous readback only as fallback.
 *   It is a producer/scheduler entry point; actual pixel analysis runs on the
 *   analysis worker so CPU detection does not sit in the render loop.
 *
 * script_playback_shutdown()
 *   Signals both workers to stop, wakes and joins them, releases the loaded
 *   funscript, and places outputs in their inactive state. Call before shutting
 *   down the media player or device engines they call into.
 *
 * script_playback_status()
 *   Returns the current human-readable load/status string for the UI. Treat it
 *   as a display value, not as an ownership handle or a mutable buffer.
 *
 * script_playback_set_live_input_active(active) / script_playback_live_input_active()
 *   Implements source arbitration with live Buttplug input. When live control is
 *   active, the media-clock worker stops publishing Keon clock updates and the
 *   associated PowerBlow/PowerShot reference positions. Releasing live control
 *   forces the next media update to resynchronize to the player's current time.
 * script_playback_set_manual_control_active(active)
 *   Gives VR manual mode exclusive priority over Funscript clock updates and
 *   PowerShot video-analysis output until manual mode is deselected. Grip release
 *   does not release this ownership; deselection resynchronizes to current media time.
 *
 * IMPORTANT BEHAVIOR
 * ------------------
 * The playback worker follows the player's current media timestamp rather than
 * running a separate wall-clock timer. That makes pause, seek, stop, and playback
 * rate changes follow the media timeline. PowerShot analysis uses frame tags so
 * a completed GPU readback is interpreted at the timestamp of the pixels, not
 * the timestamp at which the worker eventually processes them. Live input must
 * have exclusive control; do not allow this scheduler to compete with it.
 */
#ifndef TRI_PLAYER_SCRIPT_PLAYBACK_H
#define TRI_PLAYER_SCRIPT_PLAYBACK_H

#include <filesystem>

bool script_playback_initialize(void);
bool script_playback_load_for_video(const std::filesystem::path& video_path);
void script_playback_update_analysis(void);
void script_playback_shutdown(void);
const char* script_playback_status(void);

void script_playback_set_live_input_active(bool active);
bool script_playback_live_input_active(void);
void script_playback_set_manual_control_active(bool active);

#endif
