#include "media/video_format.h"
#include "core/log.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

// ---------------------------------------------------------------------------------------------
// Detection helpers (file name tokens, then frame size)
// ---------------------------------------------------------------------------------------------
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

// Lower-cases ASCII letters and splits on everything that is not a letter or digit (underscore,
// dash, dot, space, brackets, and any non-ASCII byte), so "Name_8K_LR_180.mp4" becomes
// {"name", "8k", "lr", "180", "mp4"}.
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

// True for the keyword itself or the keyword with a numeric prefix ("lr", "180lr", "360tb").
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

// Leading number of a combined token such as "180lr" or "360tb" (0 when there is none).
int leading_number(const std::string& token)
{

    size_t end = 0;
    while (end < token.size() && token[end] >= '0' && token[end] <= '9')
    {

        ++end;
    }
    return end > 0 && end < token.size() ? std::atoi(token.substr(0, end).c_str()) : 0;
}

// Number following a prefix ("fisheye190" -> 190), or 0 when there is none.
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

}

bool operator==(const VideoFormat& a, const VideoFormat& b)
{

    return a.projection == b.projection && a.stereo == b.stereo && a.aspect == b.aspect &&
           a.fov_degrees == b.fov_degrees;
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
            region.u1 = 0.5f;   // left eye
            break;
        case VrStereo::TopBottom:
            region.v1 = 0.5f;   // top half = left eye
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
                                          bool default_mono)
{

    VideoFormatDetection result;
    // The opt-in Mono preference describes ordinary flat videos, so it also selects
    // Perspective as the fallback projection. Without it, unknown videos default to
    // the more common immersive Equirectangular projection.
    result.format.projection = default_mono ? VrProjection::Perspective : VrProjection::Equirectangular;
    result.format.stereo = default_mono ? VrStereo::Mono : VrStereo::SideBySide;
    const std::vector<std::string> tokens = tokenize(file_name_utf8);

    bool side_by_side = false;
    bool top_bottom = false;
    bool mono = false;
    bool fisheye = false;
    bool equirectangular = false;
    bool cubemap = false;
    bool flat = false;
    bool explicit_2d = false;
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
        else if (token == "flat" || token == "2d")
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

    std::string hints;
    auto add_hint = [&hints](const char* text)
    {
        if (!hints.empty()) hints += ", ";
        hints += text;
    };

    const bool any_projection = fisheye || equirectangular || cubemap || fov != 0 || flat;
    const bool any_stereo = side_by_side || top_bottom || mono;
    if (any_projection || any_stereo)
    {

        if (cubemap)
        {

            result.format.projection = VrProjection::Cubemap;
            add_hint("cubemap");
        }
        else if (fisheye || fov == 190 || fov == 200 || fov == 220)
        {

            result.format.projection = VrProjection::Fisheye;
            add_hint("fisheye");
        }
        else if (equirectangular || fov == 180 || fov == 360)
        {

            result.format.projection = VrProjection::Equirectangular;
            add_hint("equirectangular");
        }
        else if (flat)
        {

            result.format.projection = VrProjection::Perspective;
            add_hint("flat / rectangular");
        }
        else
        {

            // No projection token is present. Use the projection coupled to the user's
            // opt-in Mono fallback: Perspective for assumed-flat Mono, Equirectangular otherwise.
            result.format.projection = default_mono ? VrProjection::Perspective : VrProjection::Equirectangular;
            add_hint(default_mono ? "perspective default" : "equirectangular default");
        }

        if (fov != 0)
        {

            result.format.fov_degrees = fov;
            add_hint((std::to_string(fov) + "\xC2\xB0").c_str());
        }

        if (side_by_side)
        {

            result.format.stereo = VrStereo::SideBySide;
            add_hint("side by side");
        }
        else if (top_bottom)
        {

            result.format.stereo = VrStereo::TopBottom;
            add_hint("top/bottom");
        }
        else if (mono || explicit_2d)
        {

            result.format.stereo = VrStereo::Mono;
            add_hint(mono ? "mono" : "2D mono");
        }
        else
        {

            result.format.stereo = default_mono ? VrStereo::Mono : VrStereo::SideBySide;
            add_hint(default_mono ? "mono default" : "side by side default");
        }

        result.source = VideoFormatSource::FileName;
        result.reason = "From file name: " + (hints.empty() ? std::string("flat") : hints);
        return result;
    }

    // Nothing in the name. Resolution is only a weak stereo-layout heuristic: when the user
    // chooses Mono as the default, do not override that choice based on dimensions alone.
    if (!default_mono && width > 0 && height > 0)
    {

        const double ratio = static_cast<double>(width) / static_cast<double>(height);
        char text[192];
        if (ratio >= 3.5)
        {

            result.format.projection = VrProjection::Equirectangular;
            result.format.stereo = VrStereo::SideBySide;
            result.source = VideoFormatSource::Resolution;
            std::snprintf(text, sizeof(text),
                          "Guessed from frame size (%dx%d, very wide): side-by-side layout; projection defaults to equirectangular",
                          width, height);
            result.reason = text;
            return result;
        }
        if (ratio >= 0.85 && ratio <= 0.93)
        {

            result.format.projection = VrProjection::Equirectangular;
            result.format.stereo = VrStereo::TopBottom;
            result.source = VideoFormatSource::Resolution;
            std::snprintf(text, sizeof(text),
                          "Guessed from frame size (%dx%d, tall): top/bottom layout; projection defaults to equirectangular",
                          width, height);
            result.reason = text;
            return result;
        }
    }

    result.source = VideoFormatSource::Default;
    if (default_mono)
    {
        result.format.projection = VrProjection::Perspective;
        result.format.stereo = VrStereo::Mono;
        result.reason = "No explicit format hint: Mono + Perspective assumed by preference";
    }
    else
    {
        result.format.projection = VrProjection::Equirectangular;
        result.format.stereo = VrStereo::SideBySide;
        result.reason = "No explicit format hint: Side-by-Side + Equirectangular assumed by default";
    }
    return result;
}

// ---------------------------------------------------------------------------------------------
// Current format (UI thread only)
// ---------------------------------------------------------------------------------------------
namespace
{

VideoFormat g_format;
bool g_vr_mode = false;
bool g_auto_detect = true;
bool g_default_mono = false; // Session-only; always starts off.
std::string g_status = "VR mode off: desktop video";
std::string g_file_name;          // UTF-8 file name of the current video
int g_width = 0;
int g_height = 0;
bool g_size_applied = false;      // detection with the real frame size has run for this file
bool g_touched = false;           // the user changed the format by hand for this file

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

void run_detection(const char* why)
{

    const VideoFormatDetection detection = video_format_detect(g_file_name, g_width, g_height, g_default_mono);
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

        // Outside VR mode every video is treated as flat, so analysis keeps looking at the whole frame.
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

    // Re-apply the new fallback immediately for an open file, but never overwrite a manual edit.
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
    g_width = 0;
    g_height = 0;
    g_size_applied = false;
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

void video_format_update(bool video_loaded, int width, int height)
{

    if (!video_loaded || width <= 0 || height <= 0)
    {

        return;
    }
    g_width = width;
    g_height = height;
    if (g_size_applied)
    {

        return;
    }
    g_size_applied = true;
    if (g_vr_mode && g_auto_detect && !g_touched)
    {

        run_detection("frame size");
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
