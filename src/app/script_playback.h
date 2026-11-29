#ifndef TRI_PLAYER_SCRIPT_PLAYBACK_H
#define TRI_PLAYER_SCRIPT_PLAYBACK_H

#include <filesystem>

bool script_playback_initialize(void);
bool script_playback_load_for_video(const std::filesystem::path& video_path);
void script_playback_update_analysis(void);
void script_playback_shutdown(void);
const char* script_playback_status(void);

// Live Buttplug control takes exclusive ownership of the Keon clock and the
// auxiliary devices' Keon-position reference inputs while enabled.
void script_playback_set_live_input_active(bool active);
bool script_playback_live_input_active(void);

#endif
