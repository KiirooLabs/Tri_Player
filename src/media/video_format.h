/*
 * media/video_format.h - Shared video projection, stereo layout, and analysis geometry model.
 *
 * DESIGN / WHY FORMAT RULES ARE CENTRALIZED
 * -----------------------------------------
 * Video layout affects both how the headset renders a frame and which pixels the
 * PowerShot analyzer should inspect. Keeping projection/stereo/aspect metadata and
 * crop calculations in one small, GL-independent module prevents the renderer and
 * analyzer from implementing different interpretations of the same file. Detection
 * helpers are pure functions so they can be reasoned about without an OpenGL context.
 *
 * FORMAT TYPES
 * ------------
 * VrProjection selects Perspective/flat, Fisheye, Equirectangular, or Cubemap mapping.
 * VrStereo describes Mono, SideBySide, or TopBottom eye packing. VrAspect chooses the
 * source/per-eye aspect policy. VideoFormat combines these with an optional FOV value;
 * zero means use the projection's automatic/default FOV behavior.
 *
 * VideoRegion is a normalized top-left-origin crop inside the source frame.
 * PixelRect is an integer top-left-origin rectangle with exclusive x1/y1 bounds.
 * VideoFormatSource and VideoFormatDetection report whether the result came from a
 * filename hint, source metadata, frame geometry, or the fallback default, plus a UI reason.
 *
 * PURE FORMAT / ANALYSIS HELPERS
 * -----------------------------
 * operator== / operator!= compare complete VideoFormat values.
 * video_format_projection_name(), stereo_name(), and aspect_name() provide UI labels.
 * video_format_describe() builds a human-readable description of the selected format.
 *
 * video_format_detect(file_name_utf8, width, height, default_mono, pixel_aspect_ratio, stereo_mode)
 *   Detects explicit filename hints and positive decoder stereo tags first. Strong
 *   thumbnail evidence can override ambiguous decoder Mono metadata; otherwise Mono
 *   metadata, conservative frame geometry, and the user fallback are used in order.
 *   Thumbnail evidence can select stereo packing. Multi-frame visual consensus can
 *   refine projection when no explicit projection filename hint or manual override exists.
 *   The decoder pixel aspect ratio is retained for rendering.
 *
 * video_format_analysis_region(format)
 *   Returns the normalized region to inspect for analysis: the left eye in a stereo
 *   layout, or the whole frame for Mono.
 *
 * video_format_analysis_rect(format, video_w, video_h, target_w, target_h)
 *   Converts that region into pixels inside the actual centered aspect-fit render target.
 *   This matters because the analyzer reads a texture/target, not an abstract source crop;
 *   using the target rectangle keeps the selected eye aligned with the rendered picture.
 *
 * CURRENT FORMAT / UI STATE
 * -------------------------
 * video_format_get() / video_format_set() read/write the current VideoFormat.
 * video_format_vr_mode() / set_vr_mode() expose whether VR-specific format behavior is on.
 * video_format_auto_detect() / set_auto_detect() toggle automatic per-file detection.
 * video_format_default_mono() / set_default_mono() control the session-only fallback for
 * files without explicit layout hints. It starts disabled each launch; explicit filename
 * hints still take precedence. video_format_status() returns the last detection reason.
 *
 * video_format_on_file_opened(path) begins format handling for a new file;
 * video_format_update(video_loaded, width, height, pixel_aspect_ratio, stereo_mode) applies
 * decoder dimensions and metadata as they arrive and reruns detection when they change;
 * video_format_redetect() reruns detection on demand.
 *
 * THREADING RULE
 * --------------
 * Current-format globals and UI controls are UI-thread-only. Background analysis should
 * use a copied VideoFormat and the pure geometry helpers; do not read or mutate the global
 * format from a worker.
 */
#ifndef TRI_PLAYER_VIDEO_FORMAT_H
#define TRI_PLAYER_VIDEO_FORMAT_H

#include <filesystem>
#include <string>

struct ThumbnailVideoAnalysis;
enum class ThumbnailProjectionHint;

enum class VrProjection
{
    Perspective = 0,
    Fisheye,
    Equirectangular,
    Cubemap,
};

enum class VrStereo
{
    Mono = 0,
    SideBySide,
    TopBottom,
};

enum class VrAspect
{
    Auto = 0,
    StandardHD,
    Wide,
};

struct VideoFormat
{
    VrProjection projection = VrProjection::Equirectangular;
    VrStereo stereo = VrStereo::Mono;
    VrAspect aspect = VrAspect::Auto;
    int fov_degrees = 0;
    double pixel_aspect_ratio = 1.0;
    double stereo_horizontal_offset = 0.0;
    bool stereo_swap_eyes = false;
};

bool operator==(const VideoFormat& a, const VideoFormat& b);
bool operator!=(const VideoFormat& a, const VideoFormat& b);

struct VideoRegion
{
    float u0 = 0.0f;
    float v0 = 0.0f;
    float u1 = 1.0f;
    float v1 = 1.0f;
};

struct PixelRect
{
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
};

enum class VideoFormatSource
{
    Default = 0,
    FileName,
    Metadata,
    Resolution,
    Thumbnail,
    VisualAnalysis,
};

struct VideoFormatDetection
{
    VideoFormat format;
    VideoFormatSource source = VideoFormatSource::Default;
    VideoFormatSource stereo_source = VideoFormatSource::Default;
    bool projection_explicit = false;
    std::string reason;
};

VideoFormatDetection video_format_detect(const std::string& file_name_utf8, int width, int height,
                                          bool default_mono = false,
                                          double pixel_aspect_ratio = 1.0,
                                          const std::string& stereo_mode = {},
                                          const ThumbnailVideoAnalysis* thumbnail_analysis = nullptr);
VideoRegion video_format_analysis_region(const VideoFormat& format);
PixelRect video_format_analysis_rect(const VideoFormat& format, int video_w, int video_h,
                                     int target_w, int target_h);

const char* video_format_projection_name(VrProjection projection);
const char* video_format_stereo_name(VrStereo stereo);
const char* video_format_aspect_name(VrAspect aspect);
std::string video_format_describe(const VideoFormat& format);
VideoFormat video_format_get(void);

void video_format_set(const VideoFormat& format);
bool video_format_vr_mode(void);
void video_format_set_vr_mode(bool enabled);
bool video_format_auto_detect(void);
void video_format_set_auto_detect(bool enabled);
bool video_format_default_mono(void);
void video_format_set_default_mono(bool enabled);
const std::string& video_format_status(void);

void video_format_on_file_opened(const std::filesystem::path& path);
void video_format_set_thumbnail_analysis(const std::filesystem::path& path,
                                         const ThumbnailVideoAnalysis* analysis);
/* Applies a consensus projection hint from distinct frames to the current file. */
void video_format_set_projection_sequence_hint(const char* file_name_utf8, VrStereo stereo,
                                               ThumbnailProjectionHint hint,
                                               unsigned int distinct_samples);
void video_format_update(bool video_loaded, int width, int height,
                         double pixel_aspect_ratio = 1.0,
                         const char* stereo_mode = nullptr);
void video_format_redetect(void);

#endif
