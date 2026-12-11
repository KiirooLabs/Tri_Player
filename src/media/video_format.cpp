/*
 * Tri_Player - Video layout detection and format state.
 *
 * Detects projection, stereo layout, and aspect settings from video filenames
 * and frame dimensions, exposes the current format to the UI/renderers, and
 * calculates the video region used by PowerShot analysis.
 *
 * Notes:
 * - Detection helpers are independent of rendering; the active format state
 *   is maintained on the UI thread.
 * - Explicit filename hints take precedence over resolution-based guesses.
 */
#include "media/video_format.h"
#include "media/thumbnail_video_analysis.h"
#include "core/log.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <vector>

namespace
{

    bool is_alnum_ascii(char c)
    {

        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z');
    }

    bool all_digits(const std::string& text)
    {

        if (text.empty())
        {

            return false;
        }

        for (char c : text)
        {

            if (c < '0' || c > '9')
            {

                return false;
            }
        }

        return true;
    }

    std::vector<std::string> tokenize(const std::string& text)
    {

        std::vector<std::string> tokens;
        std::string current;

        for (char raw : text)
        {

            const char c = (raw >= 'A' && raw <= 'Z') ? static_cast<char>(raw - 'A' + 'a') : raw;
            
            if (is_alnum_ascii(c))
            {

                current.push_back(c);
            }
            else if (!current.empty())
            {

                tokens.push_back(current);
                current.clear();
            }
        }
        
        if (!current.empty())
        {

            tokens.push_back(current);
        }

        return tokens;
    }

    bool token_is(const std::string& token, const char* keyword)
    {

        if (token == keyword)
        {

            return true;
        }
        const size_t length = std::strlen(keyword);
        return token.size() > length &&
            token.compare(token.size() - length, length, keyword) == 0 &&
            all_digits(token.substr(0, token.size() - length));
    }

    int leading_number(const std::string& token)
    {

        size_t end = 0;
        while (end < token.size() && token[end] >= '0' && token[end] <= '9')
        {

            ++end;
        }

        return end > 0 && end < token.size() ? std::atoi(token.substr(0, end).c_str()) : 0;
    }

    int number_after(const std::string& token, const char* prefix)
    {

        const size_t length = std::strlen(prefix);

        if (token.size() > length && token.compare(0, length, prefix) == 0 &&
            all_digits(token.substr(length)))
        {

            return std::atoi(token.c_str() + length);
        }

        return 0;
    }

    bool is_known_fov(int fov)
    {

        return fov == 180 || fov == 190 || fov == 200 || fov == 220 || fov == 360;
    }

    bool parse_source_stereo(const std::string& raw_mode, VrStereo* stereo)
    {

        if (!stereo || raw_mode.empty()) return false;

        std::string mode = raw_mode;
        for (char& c : mode)
        {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }

        if (mode == "mono" || mode == "2d")
        {
            *stereo = VrStereo::Mono;
            return true;
        }
        if (mode == "sbs2l" || mode == "sbs2r")
        {
            *stereo = VrStereo::SideBySide;
            return true;
        }
        if (mode == "ab2l" || mode == "ab2r")
        {
            *stereo = VrStereo::TopBottom;
            return true;
        }
        return false;
    }

    double normalized_pixel_aspect(double value)
    {

        return std::isfinite(value) && value > 0.0 ? std::clamp(value, 0.1, 10.0) : 1.0;
    }

    bool aspect_near(double value, double expected, double tolerance = 0.075)
    {

        return std::isfinite(value) && std::fabs(value - expected) <= tolerance;
    }

    VrProjection projection_for_eye_aspect(double eye_aspect, int* inferred_fov)
    {

        if (inferred_fov) *inferred_fov = 0;

        if (aspect_near(eye_aspect, 2.0, 0.16))
        {
            if (inferred_fov) *inferred_fov = 360;
            return VrProjection::Equirectangular;
        }
        if (aspect_near(eye_aspect, 1.0, 0.10))
        {
            if (inferred_fov) *inferred_fov = 180;
            return VrProjection::Equirectangular;
        }
        return VrProjection::Perspective;
    }

}

bool operator==(const VideoFormat& a, const VideoFormat& b)
{

    return a.projection == b.projection && a.stereo == b.stereo && a.aspect == b.aspect &&
           a.fov_degrees == b.fov_degrees &&
           std::fabs(a.pixel_aspect_ratio - b.pixel_aspect_ratio) < 0.0001 &&
           std::fabs(a.stereo_horizontal_offset - b.stereo_horizontal_offset) < 0.0001 &&
           a.stereo_swap_eyes == b.stereo_swap_eyes;
}

bool operator!=(const VideoFormat& a, const VideoFormat& b)
{

    return !(a == b);
}

const char* video_format_projection_name(VrProjection projection)
{

    switch (projection)
    {

        case VrProjection::Perspective: return "Perspective";
        case VrProjection::Fisheye: return "Fisheye";
        case VrProjection::Equirectangular: return "Equirectangular";
        case VrProjection::Cubemap: return "Cubemap";
    }

    return "?";
}

const char* video_format_stereo_name(VrStereo stereo)
{

    switch (stereo)
    {

        case VrStereo::Mono: return "Mono";
        case VrStereo::SideBySide: return "Side by side";
        case VrStereo::TopBottom: return "Top / bottom";
    }

    return "?";
}

const char* video_format_aspect_name(VrAspect aspect)
{

    switch (aspect)
    {

        case VrAspect::Auto: return "Auto detect";
        case VrAspect::StandardHD: return "Standard HD (16:9)";
        case VrAspect::Wide: return "Wide (21:9)";
    }

    return "?";
}

std::string video_format_describe(const VideoFormat& format)
{

    std::string text = video_format_projection_name(format.projection);
    
    if (format.fov_degrees > 0)
    {

        text += " " + std::to_string(format.fov_degrees) + "\xC2\xB0";
    }

    text += ", ";
    text += video_format_stereo_name(format.stereo);
    text += ", aspect: ";
    text += video_format_aspect_name(format.aspect);

    return text;
}

VideoRegion video_format_analysis_region(const VideoFormat& format)
{

    VideoRegion region;
    switch (format.stereo)
    {

        case VrStereo::SideBySide:
            region.u1 = 0.5f;
            break;
        case VrStereo::TopBottom:
            region.v1 = 0.5f;
            break;
        case VrStereo::Mono:
            break;
    }

    return region;
}

PixelRect video_format_analysis_rect(const VideoFormat& format, int video_w, int video_h,
                                     int target_w, int target_h)
{

    PixelRect whole;

    whole.x1 = target_w;
    whole.y1 = target_h;

    if (format.stereo == VrStereo::Mono || video_w <= 0 || video_h <= 0 || target_w <= 0 || target_h <= 0)
    {

        return whole;
    }

    const double scale = std::min(static_cast<double>(target_w) / video_w,
                                  static_cast<double>(target_h) / video_h);
    const double rect_w = video_w * scale;
    const double rect_h = video_h * scale;
    const double rect_x = (target_w - rect_w) * 0.5;
    const double rect_y = (target_h - rect_h) * 0.5;

    const VideoRegion region = video_format_analysis_region(format);
    PixelRect eye;

    eye.x0 = std::clamp(static_cast<int>(rect_x + region.u0 * rect_w + 0.5), 0, target_w);
    eye.x1 = std::clamp(static_cast<int>(rect_x + region.u1 * rect_w + 0.5), 0, target_w);
    eye.y0 = std::clamp(static_cast<int>(rect_y + region.v0 * rect_h + 0.5), 0, target_h);
    eye.y1 = std::clamp(static_cast<int>(rect_y + region.v1 * rect_h + 0.5), 0, target_h);
    
    if (eye.x1 - eye.x0 < 2 || eye.y1 - eye.y0 < 2)
    {

        return whole;
    }

    return eye;
}

VideoFormatDetection video_format_detect(const std::string& file_name_utf8, int width, int height,
                                          bool default_mono, double pixel_aspect_ratio,
                                          const std::string& stereo_mode,
                                          const ThumbnailVideoAnalysis* thumbnail_analysis)
{

    VideoFormatDetection result;
    const double pixel_aspect = normalized_pixel_aspect(pixel_aspect_ratio);
    result.format.pixel_aspect_ratio = pixel_aspect;

    const std::vector<std::string> tokens = tokenize(file_name_utf8);

    bool side_by_side = false;
    bool top_bottom = false;
    bool mono = false;
    bool fisheye = false;
    bool equirectangular = false;
    bool cubemap = false;
    bool flat = false;
    bool explicit_2d = false;
    bool selected_perspective = false;
    int fov = 0;

    for (const std::string& token : tokens)
    {

        if (token_is(token, "lr") || token_is(token, "sbs") || token == "3dh" ||
            token == "sidebyside" || token == "hsbs")
        {

            side_by_side = true;
            if (is_known_fov(leading_number(token))) fov = leading_number(token);
        }
        else if (token_is(token, "tb") || token_is(token, "ou") || token == "3dv" ||
                 token == "topbottom" || token == "overunder")
        {

            top_bottom = true;
            if (is_known_fov(leading_number(token))) fov = leading_number(token);
        }
        else if (token.compare(0, 4, "mono") == 0 &&
                 (token.size() == 4 || all_digits(token.substr(4))))
        {

            mono = true;
            const int value = number_after(token, "mono");
            if (is_known_fov(value)) fov = value;
        }
        else if (token.compare(0, 7, "fisheye") == 0 &&
                 (token.size() == 7 || all_digits(token.substr(7))))
        {

            fisheye = true;
            const int value = number_after(token, "fisheye");
            if (is_known_fov(value)) fov = value;
        }
        else if (number_after(token, "mkx") > 0 || number_after(token, "vrca") > 0)
        {

            fisheye = true;
            const int value = number_after(token, "mkx") > 0 ? number_after(token, "mkx")
                                                             : number_after(token, "vrca");
            if (is_known_fov(value)) fov = value;
        }
        else if (token == "equirect" || token == "equirectangular" || token == "erp")
        {

            equirectangular = true;
        }
        else if (token == "cubemap" || token == "cube")
        {

            cubemap = true;
        }
        else if (token == "flat" || token == "2d" || token == "perspective")
        {

            flat = true;
            explicit_2d = explicit_2d || token == "2d";
        }
        else if (token == "180x180")
        {

            fov = 180;
        }
        else if (is_known_fov(std::atoi(token.c_str())) && all_digits(token))
        {

            fov = std::atoi(token.c_str());
        }
    }

    const bool any_projection = fisheye || equirectangular || cubemap || fov != 0 || flat;
    const bool any_stereo = side_by_side || top_bottom || mono;
    const bool any_filename_hint = any_projection || any_stereo;
    result.projection_explicit = any_projection;

    const double frame_aspect = width > 0 && height > 0
        ? (static_cast<double>(width) * pixel_aspect) / static_cast<double>(height) : 0.0;

    VrStereo metadata_stereo = VrStereo::Mono;
    const bool has_stereo_metadata = parse_source_stereo(stereo_mode, &metadata_stereo);

    VrStereo geometry_stereo = VrStereo::Mono;
    bool geometry_has_layout = false;
    if (width > 0 && height > 0)
    {

        if (frame_aspect >= 3.5)
        {
            geometry_stereo = VrStereo::SideBySide;
            geometry_has_layout = true;
        }
        else if (frame_aspect >= 0.85 && frame_aspect <= 0.93)
        {
            geometry_stereo = VrStereo::TopBottom;
            geometry_has_layout = true;
        }
    }

    VrStereo thumbnail_stereo = VrStereo::Mono;
    bool thumbnail_has_layout = false;
    if (thumbnail_analysis && thumbnail_analysis->valid)
    {

        if (thumbnail_analysis->hint == ThumbnailStereoHint::SideBySideLike)
        {
            thumbnail_stereo = VrStereo::SideBySide;
            thumbnail_has_layout = true;
        }
        else if (thumbnail_analysis->hint == ThumbnailStereoHint::TopBottomLike)
        {
            thumbnail_stereo = VrStereo::TopBottom;
            thumbnail_has_layout = true;
        }
    }

    VrStereo projection_stereo = VrStereo::Mono;
    if (side_by_side) projection_stereo = VrStereo::SideBySide;
    else if (top_bottom) projection_stereo = VrStereo::TopBottom;
    else if (mono || explicit_2d) projection_stereo = VrStereo::Mono;
    else if (has_stereo_metadata) projection_stereo = metadata_stereo;
    else if (geometry_has_layout) projection_stereo = geometry_stereo;
    else projection_stereo = default_mono ? VrStereo::Mono : VrStereo::SideBySide;

    VrStereo selected_stereo = VrStereo::Mono;
    VideoFormatSource stereo_source = VideoFormatSource::Default;
    bool used_stereo_default = false;
    if (side_by_side)
    {
        selected_stereo = VrStereo::SideBySide;
        stereo_source = VideoFormatSource::FileName;
    }
    else if (top_bottom)
    {
        selected_stereo = VrStereo::TopBottom;
        stereo_source = VideoFormatSource::FileName;
    }
    else if (mono || explicit_2d)
    {
        selected_stereo = VrStereo::Mono;
        stereo_source = VideoFormatSource::FileName;
    }
    else if (has_stereo_metadata && metadata_stereo != VrStereo::Mono)
    {
        selected_stereo = metadata_stereo;
        stereo_source = VideoFormatSource::Metadata;
    }
    else if (thumbnail_has_layout)
    {
        selected_stereo = thumbnail_stereo;
        stereo_source = VideoFormatSource::Thumbnail;
    }
    else if (has_stereo_metadata)
    {
        selected_stereo = metadata_stereo;
        stereo_source = VideoFormatSource::Metadata;
    }
    else if (geometry_has_layout)
    {
        selected_stereo = geometry_stereo;
        stereo_source = VideoFormatSource::Resolution;
    }
    else
    {
        selected_stereo = default_mono ? VrStereo::Mono : VrStereo::SideBySide;
        stereo_source = VideoFormatSource::Default;
        used_stereo_default = true;
    }

    if (stereo_source == VideoFormatSource::Thumbnail)
    {
        projection_stereo = selected_stereo;
    }

    std::string stereo_reason;
    if (stereo_source == VideoFormatSource::Thumbnail && thumbnail_analysis)
    {
        char text[256] = {};
        std::snprintf(text, sizeof(text),
                      "Thumbnail matched %s (SBS %.3f, %u/%u; TB %.3f, %u/%u)",
                      video_format_stereo_name(selected_stereo),
                      thumbnail_analysis->side_by_side.score,
                      thumbnail_analysis->side_by_side.matches,
                      thumbnail_analysis->side_by_side.samples,
                      thumbnail_analysis->top_bottom.score,
                      thumbnail_analysis->top_bottom.matches,
                      thumbnail_analysis->top_bottom.samples);
        stereo_reason = text;
        if (selected_stereo == VrStereo::TopBottom)
        {
            stereo_reason += "; projection aspect calculated per Top / bottom eye";
        }
        else if (selected_stereo == VrStereo::SideBySide)
        {
            stereo_reason += "; projection aspect calculated per Side-by-side eye";
        }
    }

    double eye_aspect = frame_aspect;
    if (projection_stereo == VrStereo::SideBySide)
    {

        if (frame_aspect >= 3.0 ||
            (stereo_source != VideoFormatSource::Default &&
             aspect_near(frame_aspect, 2.0, 0.16)))
        {
            eye_aspect *= 0.5;
        }
    }
    else if (projection_stereo == VrStereo::TopBottom) eye_aspect *= 2.0;

    int inferred_fov = 0;
    const VrProjection geometry_projection =
        projection_for_eye_aspect(eye_aspect, &inferred_fov);

    if (any_filename_hint)
    {

        if (cubemap)
        {
            result.format.projection = VrProjection::Cubemap;
        }
        else if (fisheye || fov == 190 || fov == 200 || fov == 220)
        {
            result.format.projection = VrProjection::Fisheye;
        }
        else if (equirectangular || fov == 180 || fov == 360)
        {
            result.format.projection = VrProjection::Equirectangular;
        }
        else if (flat)
        {
            result.format.projection = VrProjection::Perspective;
            selected_perspective = true;
        }
        else
        {
            result.format.projection = (width > 0 && height > 0)
                ? geometry_projection
                : (default_mono ? VrProjection::Perspective : VrProjection::Equirectangular);
        }

        result.format.stereo = selected_stereo;
        result.format.fov_degrees = selected_perspective ? 0 : (fov != 0 ? fov : inferred_fov);
        result.source = VideoFormatSource::FileName;
        result.stereo_source = stereo_source;
        char frame_details[112] = {};
        std::snprintf(frame_details, sizeof(frame_details),
                      " (frame %dx%d, PAR %.3f, eye AR %.3f:1)",
                      width, height, pixel_aspect, eye_aspect);
        result.reason = "From file name: " + video_format_describe(result.format) + frame_details;
        if (!stereo_reason.empty())
        {
            result.reason += "; " + stereo_reason;
        }
        else if (has_stereo_metadata && !any_stereo)
        {
            result.reason += "; stereo layout confirmed by video metadata";
        }
        return result;
    }

    if (has_stereo_metadata && stereo_source != VideoFormatSource::Thumbnail)
    {

        result.format.stereo = metadata_stereo;
        result.format.projection = geometry_projection;
        result.format.fov_degrees = inferred_fov;
        result.source = VideoFormatSource::Metadata;
        result.stereo_source = stereo_source;
        result.reason = "From video stereo metadata (" + stereo_mode + "): " +
                        video_format_describe(result.format);
        return result;
    }

    if (width > 0 && height > 0)
    {

        result.format.stereo = selected_stereo;
        result.format.projection = used_stereo_default && default_mono
            ? VrProjection::Perspective : geometry_projection;
        result.format.fov_degrees = used_stereo_default && default_mono ? 0 : inferred_fov;
        result.stereo_source = stereo_source;
        result.source = stereo_source == VideoFormatSource::Thumbnail
            ? VideoFormatSource::Thumbnail
            : (has_stereo_metadata ? VideoFormatSource::Metadata : VideoFormatSource::Resolution);

        char text[320];
        if (stereo_source == VideoFormatSource::Thumbnail)
        {

            std::snprintf(text, sizeof(text),
                          "Stereo layout selected from thumbnail analysis; existing projection rules for frame %dx%d (%.3f:1, pixel aspect %.3f) produced: %s",
                          width, height, frame_aspect, pixel_aspect,
                          video_format_describe(result.format).c_str());
        }
        else if (used_stereo_default)
        {

            std::snprintf(text, sizeof(text),
                          "Ambiguous stereo layout (%dx%d, %.3f:1, pixel aspect %.3f); using %s: %s",
                          width, height, frame_aspect, pixel_aspect,
                          default_mono ? "Mono + Perspective preference" : "Side-by-Side default",
                          video_format_describe(result.format).c_str());
        }
        else if (has_stereo_metadata)
        {

            std::snprintf(text, sizeof(text),
                          "Using decoder stereo metadata (%s) with frame %dx%d (%.3f:1, pixel aspect %.3f): %s",
                          stereo_mode.c_str(), width, height, frame_aspect, pixel_aspect,
                          video_format_describe(result.format).c_str());
        }
        else
        {

            std::snprintf(text, sizeof(text),
                          "Detected from frame geometry (%dx%d, %.3f:1, pixel aspect %.3f): %s",
                          width, height, frame_aspect, pixel_aspect,
                          video_format_describe(result.format).c_str());
        }
        result.reason = text;
        if (!stereo_reason.empty())
        {
            result.reason += "; " + stereo_reason;
        }
        else if (has_stereo_metadata)
        {
            result.reason += "; stereo layout retained from decoder metadata";
        }
        return result;
    }

    result.stereo_source = stereo_source;
    result.source = thumbnail_has_layout ? VideoFormatSource::Thumbnail : VideoFormatSource::Default;
    if (thumbnail_has_layout)
    {
        result.format.projection = default_mono ? VrProjection::Perspective : VrProjection::Equirectangular;
        result.format.stereo = selected_stereo;
        result.reason = std::string("Thumbnail selected ") + video_format_stereo_name(selected_stereo) +
                        "; frame dimensions are not available, so projection uses the existing fallback";
        if (!stereo_reason.empty())
        {
            result.reason += "; " + stereo_reason;
        }
    }
    else if (default_mono)
    {
        result.format.projection = VrProjection::Perspective;
        result.format.stereo = VrStereo::Mono;
        result.reason = "No format metadata or frame dimensions: Mono + Perspective preference";
    }
    else
    {
        result.format.projection = VrProjection::Equirectangular;
        result.format.stereo = VrStereo::SideBySide;
        result.reason = "No format metadata or frame dimensions: Side-by-Side + Equirectangular fallback";
    }
    return result;
}

namespace
{

    VideoFormat g_format;
    bool g_vr_mode = false;
    bool g_auto_detect = true;
    bool g_default_mono = false;
    std::string g_status = "VR mode off: desktop video";
    std::string g_file_name;
    std::filesystem::path g_file_path;
    ThumbnailVideoAnalysis g_thumbnail_analysis;
    bool g_has_thumbnail_analysis = false;
    bool g_has_projection_sequence_hint = false;
    VrStereo g_projection_sequence_stereo = VrStereo::Mono;
    ThumbnailProjectionHint g_projection_sequence_hint = ThumbnailProjectionHint::InsufficientDetail;
    unsigned int g_projection_sequence_samples = 0;
    int g_width = 0;
    int g_height = 0;
    double g_pixel_aspect_ratio = 1.0;
    std::string g_stereo_mode;
    bool g_touched = false;

    void apply(const VideoFormat& format, const std::string& status, const char* why)
    {

        const bool changed = format != g_format;
        g_format = format;
        g_status = status;
        if (changed)
        {

            app_log("video", "format (%s): %s", why, video_format_describe(g_format).c_str());
        }
    }

    const char* detection_source_name(VideoFormatSource source)
    {

        switch (source)
        {

            case VideoFormatSource::Default: return "default";
            case VideoFormatSource::FileName: return "file-name";
            case VideoFormatSource::Metadata: return "decoder-metadata";
            case VideoFormatSource::Resolution: return "frame-geometry";
            case VideoFormatSource::Thumbnail: return "thumbnail-analysis";
            case VideoFormatSource::VisualAnalysis: return "multi-frame-visual-analysis";
        }

        return "unknown";
    }


    void apply_projection_sequence_hint(VideoFormatDetection* detection)
    {

        if (!detection || !g_has_projection_sequence_hint || detection->projection_explicit ||
            detection->format.stereo != g_projection_sequence_stereo ||
            g_projection_sequence_samples < 5)
        {

            return;
        }

        const char* classification = nullptr;
        switch (g_projection_sequence_hint)
        {

            case ThumbnailProjectionHint::Equirectangular360Like:
                detection->format.projection = VrProjection::Equirectangular;
                detection->format.fov_degrees = 360;
                classification = "Equirectangular 360 degrees";
                break;
            case ThumbnailProjectionHint::FisheyeLike:
                detection->format.projection = VrProjection::Fisheye;
                detection->format.fov_degrees = 0;
                classification = "Fisheye";
                break;
            case ThumbnailProjectionHint::No360WrapEvidence:
                if (detection->format.projection == VrProjection::Equirectangular &&
                    detection->format.fov_degrees == 360)
                {

                    detection->format.projection = VrProjection::Perspective;
                    detection->format.fov_degrees = 0;
                    classification = "Perspective (no 360-degree wrap evidence)";
                }
                break;
            case ThumbnailProjectionHint::InsufficientDetail:
            case ThumbnailProjectionHint::Ambiguous:
                break;
        }

        if (!classification)
        {

            return;
        }

        detection->source = VideoFormatSource::VisualAnalysis;
        char detail[192] = {};
        std::snprintf(detail, sizeof(detail),
                      "Multi-frame visual analysis selected %s from %u distinct frames using %s layout",
                      classification, g_projection_sequence_samples,
                      video_format_stereo_name(g_projection_sequence_stereo));
        if (!detection->reason.empty())
        {

            detection->reason += "; ";
        }
        detection->reason += detail;
    }

    void run_detection(const char* why)
    {

        VideoFormatDetection detection = video_format_detect(
            g_file_name, g_width, g_height, g_default_mono, g_pixel_aspect_ratio, g_stereo_mode,
            g_has_thumbnail_analysis ? &g_thumbnail_analysis : nullptr);
        apply_projection_sequence_hint(&detection);
        const std::string description = video_format_describe(detection.format);
        const char* thumbnail_hint = g_has_thumbnail_analysis
            ? thumbnail_stereo_hint_name(g_thumbnail_analysis.hint) : "unavailable";
        app_log("video-format-detect",
                "trigger=%s file=\"%s\" frame=%dx%d par=%.3f stereo_in=\"%s\" source=%s stereo_source=%s thumb_hint=%s sbs=%.3f(%u/%u) tb=%.3f(%u/%u) result=\"%s\" reason=\"%s\"",
                why ? why : "unknown", g_file_name.c_str(), g_width, g_height,
                g_pixel_aspect_ratio, g_stereo_mode.empty() ? "(empty)" : g_stereo_mode.c_str(),
                detection_source_name(detection.source), detection_source_name(detection.stereo_source),
                thumbnail_hint,
                g_has_thumbnail_analysis ? g_thumbnail_analysis.side_by_side.score : 0.0f,
                g_has_thumbnail_analysis ? g_thumbnail_analysis.side_by_side.matches : 0,
                g_has_thumbnail_analysis ? g_thumbnail_analysis.side_by_side.samples : 0,
                g_has_thumbnail_analysis ? g_thumbnail_analysis.top_bottom.score : 0.0f,
                g_has_thumbnail_analysis ? g_thumbnail_analysis.top_bottom.matches : 0,
                g_has_thumbnail_analysis ? g_thumbnail_analysis.top_bottom.samples : 0,
                description.c_str(), detection.reason.c_str());
        apply(detection.format, detection.reason, why);
    }

}

VideoFormat video_format_get(void)
{

    return g_format;
}

void video_format_set(const VideoFormat& format)
{

    g_touched = true;
    apply(format, "Set manually", "manual");
}

bool video_format_vr_mode(void)
{

    return g_vr_mode;
}

void video_format_set_vr_mode(bool enabled)
{

    if (enabled == g_vr_mode)
    {

        return;
    }

    g_vr_mode = enabled;
    app_log("video", "VR mode %s", enabled ? "on" : "off");
    
    if (enabled)
    {

        if (g_auto_detect && !g_file_name.empty())
        {

            g_touched = false;
            run_detection("auto-detect");
        }
        else
        {

            if (!g_touched)
            {

                VideoFormat vr_default = g_format;
                vr_default.projection = g_default_mono ? VrProjection::Perspective : VrProjection::Equirectangular;
                vr_default.stereo = g_default_mono ? VrStereo::Mono : VrStereo::SideBySide;
                apply(vr_default, g_default_mono ? "VR mode default: mono / perspective"
                                                 : "VR mode default: side-by-side / equirectangular",
                      "VR mode default");
            }
            g_status = g_auto_detect ? "VR mode on: open a video to detect its format"
                                     : "VR mode on: auto-detect is off, using the settings below";
        }
    }
    else
    {

        apply(VideoFormat(), "VR mode off: desktop video", "vr mode off");
    }
}

bool video_format_auto_detect(void)
{

    return g_auto_detect;
}

void video_format_set_auto_detect(bool enabled)
{

    g_auto_detect = enabled;
}

bool video_format_default_mono(void)
{

    return g_default_mono;
}

void video_format_set_default_mono(bool enabled)
{

    if (g_default_mono == enabled)
    {
        return;
    }

    g_default_mono = enabled;
    app_log("video", "Unknown-format Mono fallback is now %s",
            enabled ? "Mono + Perspective" : "Side-by-side + Equirectangular");

    if (g_vr_mode && g_auto_detect && !g_file_name.empty() && !g_touched)
    {

        run_detection("unknown-format Mono fallback changed");
    }
}

const std::string& video_format_status(void)
{

    return g_status;
}

void video_format_on_file_opened(const std::filesystem::path& path)
{

    const std::u8string name = path.filename().u8string();

    g_file_name.assign(reinterpret_cast<const char*>(name.data()), name.size());
    g_file_path = path.lexically_normal();
    g_thumbnail_analysis = ThumbnailVideoAnalysis();
    g_has_thumbnail_analysis = false;
    g_has_projection_sequence_hint = false;
    g_projection_sequence_stereo = VrStereo::Mono;
    g_projection_sequence_hint = ThumbnailProjectionHint::InsufficientDetail;
    g_projection_sequence_samples = 0;
    g_width = 0;
    g_height = 0;
    g_pixel_aspect_ratio = 1.0;
    g_stereo_mode.clear();
    g_touched = false;

    if (!g_vr_mode)
    {

        apply(VideoFormat(), "VR mode off: desktop video", "new file");
    }
    else if (g_auto_detect)
    {

        run_detection("file name");
    }
    else
    {

        g_status = "Auto-detect is off: keeping the current settings";
    }
}

void video_format_set_thumbnail_analysis(const std::filesystem::path& path,
                                         const ThumbnailVideoAnalysis* analysis)
{

    if (!analysis || path.lexically_normal() != g_file_path)
    {

        return;
    }

    g_thumbnail_analysis = *analysis;
    g_has_thumbnail_analysis = true;
    app_log("video-format-evidence",
            "file=\"%s\" thumbnail_hint=%s sbs=%.3f(%u/%u) tb=%.3f(%u/%u) valid=%d proj_mono=%s wrap=%.3f(%u/%u) seam_err=%.3f fish=%.3f(%u/%u) detail=%.2f proj_sbs=%s wrap=%.3f(%u/%u) seam_err=%.3f fish=%.3f(%u/%u) detail=%.2f proj_tb=%s wrap=%.3f(%u/%u) seam_err=%.3f fish=%.3f(%u/%u) detail=%.2f",
            g_file_name.c_str(), thumbnail_stereo_hint_name(analysis->hint),
            analysis->side_by_side.score, analysis->side_by_side.matches,
            analysis->side_by_side.samples, analysis->top_bottom.score,
            analysis->top_bottom.matches, analysis->top_bottom.samples,
            analysis->valid ? 1 : 0,
            thumbnail_projection_hint_name(analysis->mono_projection.hint),
            analysis->mono_projection.wrap_score, analysis->mono_projection.wrap_matches,
            analysis->mono_projection.wrap_samples, analysis->mono_projection.wrap_gradient_ratio,
            analysis->mono_projection.fisheye_circle_score,
            analysis->mono_projection.mask_dark_samples, analysis->mono_projection.mask_samples,
            analysis->mono_projection.center_detail,
            thumbnail_projection_hint_name(analysis->side_by_side_projection.hint),
            analysis->side_by_side_projection.wrap_score,
            analysis->side_by_side_projection.wrap_matches,
            analysis->side_by_side_projection.wrap_samples,
            analysis->side_by_side_projection.wrap_gradient_ratio,
            analysis->side_by_side_projection.fisheye_circle_score,
            analysis->side_by_side_projection.mask_dark_samples,
            analysis->side_by_side_projection.mask_samples,
            analysis->side_by_side_projection.center_detail,
            thumbnail_projection_hint_name(analysis->top_bottom_projection.hint),
            analysis->top_bottom_projection.wrap_score,
            analysis->top_bottom_projection.wrap_matches,
            analysis->top_bottom_projection.wrap_samples,
            analysis->top_bottom_projection.wrap_gradient_ratio,
            analysis->top_bottom_projection.fisheye_circle_score,
            analysis->top_bottom_projection.mask_dark_samples,
            analysis->top_bottom_projection.mask_samples,
            analysis->top_bottom_projection.center_detail);

    if (g_vr_mode && g_auto_detect && !g_file_name.empty() && !g_touched)
    {

        run_detection("thumbnail analysis");
    }
}


void video_format_set_projection_sequence_hint(const char* file_name_utf8, VrStereo stereo,
                                               ThumbnailProjectionHint hint,
                                               unsigned int distinct_samples)
{

    if (!file_name_utf8 || g_file_name != file_name_utf8 || !g_vr_mode || !g_auto_detect ||
        g_touched || distinct_samples < 5 || g_format.stereo != stereo)
    {

        return;
    }

    bool changed = false;
    if (g_has_projection_sequence_hint && g_projection_sequence_stereo != stereo)
    {

        g_has_projection_sequence_hint = false;
        g_projection_sequence_hint = ThumbnailProjectionHint::InsufficientDetail;
        g_projection_sequence_samples = 0;
        changed = true;
    }

    const bool actionable = hint == ThumbnailProjectionHint::Equirectangular360Like ||
        hint == ThumbnailProjectionHint::FisheyeLike ||
        hint == ThumbnailProjectionHint::No360WrapEvidence;
    if (!actionable)
    {

        if (g_has_projection_sequence_hint && g_projection_sequence_stereo == stereo)
        {

            g_has_projection_sequence_hint = false;
            g_projection_sequence_hint = ThumbnailProjectionHint::InsufficientDetail;
            g_projection_sequence_samples = 0;
            changed = true;
        }
        if (changed)
        {

            run_detection("multi-frame projection analysis became ambiguous");
        }
        return;
    }

    changed = changed || !g_has_projection_sequence_hint ||
        g_projection_sequence_stereo != stereo || g_projection_sequence_hint != hint ||
        g_projection_sequence_samples != distinct_samples;
    g_has_projection_sequence_hint = true;
    g_projection_sequence_stereo = stereo;
    g_projection_sequence_hint = hint;
    g_projection_sequence_samples = distinct_samples;

    if (changed)
    {

        run_detection("multi-frame projection analysis");
    }
}

void video_format_update(bool video_loaded, int width, int height,
                         double pixel_aspect_ratio, const char* stereo_mode)
{

    if (!video_loaded || width <= 0 || height <= 0)
    {

        return;
    }

    const double normalized_aspect = normalized_pixel_aspect(pixel_aspect_ratio);
    const std::string normalized_stereo = stereo_mode ? stereo_mode : "";
    const bool changed = width != g_width || height != g_height ||
        std::fabs(normalized_aspect - g_pixel_aspect_ratio) >= 0.0001 ||
        normalized_stereo != g_stereo_mode;

    if (!changed)
    {
        return;
    }

    g_width = width;
    g_height = height;
    g_pixel_aspect_ratio = normalized_aspect;
    g_stereo_mode = normalized_stereo;

    if (g_vr_mode && g_auto_detect && !g_touched)
    {

        run_detection("video dimensions / metadata");
    }
}

void video_format_redetect(void)
{

    if (g_file_name.empty())
    {

        return;
    }

    g_touched = false;
    run_detection("re-detect");
}
