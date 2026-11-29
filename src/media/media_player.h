#ifndef TRI_PLAYER_MEDIA_PLAYER_H
#define TRI_PLAYER_MEDIA_PLAYER_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct MediaPlayerState
{
    bool available = false;
    bool loaded = false;
    bool paused = true;
    bool muted = false;
    double position_seconds = 0.0;
    double duration_seconds = 0.0;
    double volume = 100.0;
    double fps = 0.0;
    int video_width = 0;
    int video_height = 0;
    unsigned int video_texture = 0;
    char video_codec[64] = {};
    char file_name[260] = {};
    char error[256] = {};
};

// An available libmpv audio output.
struct MediaAudioOutput
{
    std::string name;        // mpv audio-device identifier (pass back unchanged when selecting)
    std::string description; // Human-readable output name
};

// Metadata captured when an analysis readback is queued and handed back when it completes,
// so the analysis worker sees the video time the pixels actually came from.
struct MediaAnalysisFrameTag
{
    long long frame_index = -1;
    double media_seconds = 0.0;
    double fps = 30.0;
};

bool media_player_initialize(void);
void media_player_shutdown(void);
void media_player_set_logging_enabled(bool enabled);
void media_player_update(void);
void media_player_render(int width, int height);
// Returns the decoded source texture (not the desktop projection-preview texture) and its actual
// render-target size. Must be called on the OpenGL context thread.
unsigned int media_player_get_source_texture(int* width, int* height);
// Desktop VR preview: render the decoded video at native resolution, then project it into a
// side-by-side two-eye desktop view. GL work remains on the UI/render thread.
void media_player_set_vr_preview_enabled(bool enabled);
bool media_player_vr_preview_enabled(void);
// Suppress only the desktop projection pass while OpenXR is presenting to the headset.
// The native-resolution source texture remains enabled for headset rendering.
void media_player_set_vr_preview_suppressed(bool suppressed);
void media_player_set_vr_preview_view(float yaw_degrees, float pitch_degrees, float camera_fov_degrees);
// Synchronous readback (blocks on the GPU). Kept as the fallback when PBO/fence support is missing.
bool media_player_get_analysis_frame(unsigned char* rgba, int width, int height);

// Asynchronous readback. All of these must be called on the thread that owns the GL context.
// True when PBO + fence readback is available and has not failed at runtime.
bool media_player_analysis_readback_is_async(void);
// Queues a GPU->PBO transfer of the current video frame. Never waits; returns false when no
// slot is free or the readback is unavailable.
bool media_player_queue_analysis_readback(int width, int height, const MediaAnalysisFrameTag& tag);
// Non-blocking. If a queued transfer has finished, copies the newest finished frame (width*height*4
// RGBA bytes) into rgba and returns true; older finished frames are dropped.
bool media_player_take_analysis_frame(unsigned char* rgba, size_t capacity, MediaAnalysisFrameTag* tag_out);
// Drops all in-flight readbacks (pause, seek, video replacement, disconnected device).
void media_player_discard_analysis_readbacks(void);
void media_player_report_swap(void);

bool media_player_open(const std::filesystem::path& path);
void media_player_set_paused(bool paused);
// Stops and unloads the current media item; playback workers observe loaded=false and halt.
bool media_player_stop(void);
// Changes whenever an explicit pause/play command or video-open request is issued.
// Used by VR menu auto-pause so it never overrides a user action.
uint64_t media_player_get_control_revision(void);
void media_player_seek(double seconds);
void media_player_set_volume(double volume);
void media_player_set_muted(bool muted);

// Lists available audio outputs and gets/sets the selected mpv audio-device.
// The special device name "auto" selects the system default output.
std::vector<MediaAudioOutput> media_player_get_audio_outputs(void);
std::string media_player_get_audio_output(void);
bool media_player_set_audio_output(const std::string& device_name);

const MediaPlayerState& media_player_get_state(void);
MediaPlayerState media_player_get_state_snapshot(void);

#endif
