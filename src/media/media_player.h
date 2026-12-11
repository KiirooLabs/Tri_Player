/*
 * media/media_player.h - libmpv playback, OpenGL source texture, and analysis readback API.
 *
 * DESIGN / WHY libmpv IS WRAPPED HERE
 * ----------------------------------
 * The UI and VR renderer need playback state and a decoded video texture, not direct
 * ownership of mpv handles, render contexts, event queues, audio-device properties,
 * or GPU readback objects. This wrapper concentrates those details behind one API
 * and keeps libmpv-specific synchronization out of UI/device code. The native source
 * texture is also kept separate from the optional desktop VR projection preview so
 * OpenXR can consume the original frame at the correct resolution.
 *
 * DATA TYPES
 * ----------
 * MediaPlayerState is the playback/status view (availability, load/pause/mute state,
 * time/duration, volume/FPS, dimensions, source texture, codec, filename, and error).
 * `media_player_get_state()` returns a reference to the live state; use it only in
 * the context/thread where the live state is valid. `media_player_get_state_snapshot()`
 * returns a copy intended for worker-thread polling.
 *
 * MediaAudioOutput carries the mpv device identifier and a display description. Pass
 * the identifier back unchanged when selecting an output.
 *
 * MediaAnalysisFrameTag records frame index, media timestamp, and FPS at the instant
 * a GPU readback is queued. It ensures the analysis result is associated with the
 * pixels' original media time rather than the later time when transfer completes.
 *
 * INITIALIZATION / FRAME INTEGRATION
 * ----------------------------------
 * media_player_initialize() creates the mpv instance and GL render/readback resources.
 * It must run with the intended OpenGL context current. media_player_shutdown() releases
 * mpv and GPU resources and must follow the final use of its texture/readback interface.
 *
 * media_player_update() processes mpv events and refreshes published playback state.
 * media_player_render(width, height) drives the mpv render context for the current
 * frame and updates the video render target. media_player_report_swap() tells mpv the
 * application has presented/swapped the frame; keep this tied to the actual swap path.
 *
 * media_player_get_source_texture(width, height) returns the native-resolution decoded
 * source texture and its current render-target size. The texture is owned by this
 * module and must not be deleted by the UI or OpenXR caller.
 *
 * DESKTOP VR PREVIEW CONTROLS
 * --------------------------
 * media_player_set_vr_preview_enabled() / media_player_vr_preview_enabled() control
 * the desktop side-by-side projection preview. media_player_set_vr_preview_suppressed()
 * hides only that desktop projection pass while OpenXR is presenting to the headset;
 * the native source texture remains available to the headset renderer.
 * media_player_set_vr_preview_view() forwards yaw, pitch, and camera FOV to the preview.
 *
 * GPU READBACK FOR POWERSHOT ANALYSIS
 * ----------------------------------
 * media_player_get_analysis_frame() performs a synchronous RGBA readback and may block
 * on the GPU. It is the compatibility fallback when asynchronous PBO/fence support is
 * not available or has failed.
 *
 * media_player_analysis_readback_is_async() reports whether PBO/fence readback is usable.
 * media_player_queue_analysis_readback(width, height, tag) queues a GPU-to-PBO transfer
 * without waiting; it can return false when no slot is free or readback is unavailable.
 * media_player_take_analysis_frame(rgba, capacity, tag_out) non-blockingly collects a
 * finished transfer and returns the newest completed frame, dropping older completions.
 * media_player_discard_analysis_readbacks() invalidates in-flight frames after pause,
 * seek, media replacement, or a disconnected analysis device.
 *
 * PLAYBACK / AUDIO CONTROLS
 * -------------------------
 * media_player_open(path) loads a media file; set_paused() changes pause state; stop()
 * stops and unloads; seek() changes media time; set_volume() and set_muted() update audio.
 * media_player_get_control_revision() increments on explicit user/app play-state commands
 * and is used by VR menu auto-pause logic to avoid overriding a newer user action.
 *
 * media_player_get_audio_outputs() enumerates available mpv outputs;
 * media_player_get_audio_output() reads the selected identifier; and
 * media_player_set_audio_output() selects an identifier (with "auto" for system default).
 *
 * THREAD / GPU CONTRACTS
 * ----------------------
 * OpenGL render-target creation, texture access, and all PBO/fence readback operations
 * belong to the thread that owns the GL context. Do not move these calls to a device or
 * analysis worker. Prefer the snapshot API when another thread needs playback state.
 */
#ifndef TRI_PLAYER_MEDIA_PLAYER_H
#define TRI_PLAYER_MEDIA_PLAYER_H

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

struct MediaTrack
{
    int id = -1;
    std::string language;
    std::string title;
    std::string codec;
    std::string codec_description;
    std::string channel_layout;
    int channel_count = 0;
    int sample_rate = 0;
    bool selected = false;
    bool default_track = false;
    bool forced = false;
    bool hearing_impaired = false;
    bool external = false;
};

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
    double video_pixel_aspect = 1.0;
    // MPV's display geometry after applying the source aspect metadata.
    int video_display_width = 0;
    int video_display_height = 0;
    double video_display_aspect = 0.0;
    char video_stereo_mode[32] = {};
    unsigned int video_texture = 0;
    char video_codec[64] = {};
    std::vector<MediaTrack> audio_tracks;
    std::vector<MediaTrack> subtitle_tracks;
    char file_name[260] = {};
    char error[256] = {};
};

struct MediaAudioOutput
{
    std::string name;
    std::string description;
};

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

unsigned int media_player_get_source_texture(int* width, int* height);
void media_player_set_vr_preview_enabled(bool enabled);
bool media_player_vr_preview_enabled(void);
void media_player_set_vr_preview_suppressed(bool suppressed);
void media_player_set_vr_preview_view(float yaw_degrees, float pitch_degrees, float camera_fov_degrees);
bool media_player_get_analysis_frame(unsigned char* rgba, int width, int height);
bool media_player_get_projection_frame(unsigned char* rgba, int width, int height);
bool media_player_analysis_readback_is_async(void);
bool media_player_queue_analysis_readback(int width, int height, const MediaAnalysisFrameTag& tag);
bool media_player_take_analysis_frame(unsigned char* rgba, size_t capacity, MediaAnalysisFrameTag* tag_out);
void media_player_discard_analysis_readbacks(void);
void media_player_report_swap(void);

bool media_player_open(const std::filesystem::path& path);
void media_player_set_paused(bool paused);
bool media_player_stop(void);

uint64_t media_player_get_control_revision(void);

void media_player_seek(double seconds);
void media_player_set_volume(double volume);
void media_player_set_muted(bool muted);

std::vector<MediaAudioOutput> media_player_get_audio_outputs(void);
std::string media_player_get_audio_output(void);
bool media_player_set_audio_output(const std::string& device_name);
bool media_player_set_audio_track(int track_id);
bool media_player_set_subtitle_track(int track_id);

const MediaPlayerState& media_player_get_state(void);
MediaPlayerState media_player_get_state_snapshot(void);

#endif
