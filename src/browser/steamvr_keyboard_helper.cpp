#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <openvr.h>

#include "steamvr_keyboard_client.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

namespace
{
constexpr uint32_t kMaxRequestBytes = 4096;
constexpr uint32_t kMaxKeyboardChars = 2047;
constexpr uint32_t kDragHandleTextureWidth = 1024;
constexpr uint32_t kDragHandleTextureHeight = 40;
// Keep the visible grip thin, but give its vertical mouse axis more precision.
// OpenVR allows the input mouse scale to differ from the backing texture size.
constexpr uint32_t kDragHandleMouseScaleHeight = 256;
constexpr float kDragHandleWidthMeters = 0.62f;
constexpr float kDragHandleHeightMeters = 0.0242f;
// The keyboard transform is its visual center. Keep the grip just beneath it
// and slightly toward the viewer so it is not occluded by the system keyboard.
constexpr float kDragHandleOffsetY = -0.16f;
constexpr float kDragHandleOffsetZ = 0.015f;
// The fully transparent input surface sits just in front of the visible grip.
// It receives controller mouse input while the visible copy follows the keyboard.
constexpr float kDragHandleInputOffsetZ = 0.017f;
constexpr float kDragHandleInputAlpha = 0.0f;

constexpr uint32_t kResponseReady = 0;
constexpr uint32_t kResponseAccepted = 1;
constexpr uint32_t kResponseError = 2;
constexpr uint32_t kResponseCancelled = 3;
constexpr uint32_t kResponseTextChanged = 4;
constexpr uint32_t kResponseWarning = 5;

HANDLE g_input = INVALID_HANDLE_VALUE;
HANDLE g_output = INVALID_HANDLE_VALUE;
// Keep the backing pixels alive for the entire overlay lifetime. Some OpenVR
// runtimes defer raw-texture upload instead of copying synchronously.
std::vector<std::uint8_t> g_drag_handle_pixels;

bool read_all(void* data, DWORD bytes)
{
    auto* cursor = static_cast<uint8_t*>(data);
    DWORD remaining = bytes;
    while (remaining > 0)
    {
        DWORD received = 0;
        if (!ReadFile(g_input, cursor, remaining, &received, nullptr) || received == 0)
        {
            return false;
        }
        cursor += received;
        remaining -= received;
    }
    return true;
}

bool write_all(const void* data, DWORD bytes)
{
    const auto* cursor = static_cast<const uint8_t*>(data);
    DWORD remaining = bytes;
    while (remaining > 0)
    {
        DWORD written = 0;
        if (!WriteFile(g_output, cursor, remaining, &written, nullptr) || written == 0)
        {
            return false;
        }
        cursor += written;
        remaining -= written;
    }
    return true;
}

bool write_response(uint32_t status, const std::string& payload = {})
{
    const uint32_t payload_size = static_cast<uint32_t>(payload.size());
    return write_all(&status, sizeof(status)) &&
           write_all(&payload_size, sizeof(payload_size)) &&
           (payload_size == 0 || write_all(payload.data(), payload_size));
}

bool write_text_state_response(uint32_t status, const std::string& text,
                               std::size_t caret_utf8_bytes)
{
    const std::uint32_t caret = static_cast<std::uint32_t>(
        std::min<std::size_t>(caret_utf8_bytes, text.size()));
    std::string payload(sizeof(caret), '\0');
    std::memcpy(payload.data(), &caret, sizeof(caret));
    payload.append(text);
    return write_response(status, payload);
}

bool input_was_closed(void)
{
    DWORD available = 0;
    if (!PeekNamedPipe(g_input, nullptr, 0, nullptr, &available, nullptr))
    {
        const DWORD error = GetLastError();
        return error == ERROR_BROKEN_PIPE || error == ERROR_INVALID_HANDLE;
    }
    return false;
}

enum class KeyboardResult
{
    Accepted,
    Cancelled,
    Shutdown
};

bool is_utf8_continuation(unsigned char value)
{
    return (value & 0xC0u) == 0x80u;
}

std::size_t clamp_utf8_boundary(const std::string& text, std::size_t offset)
{
    offset = std::min(offset, text.size());
    while (offset > 0 && offset < text.size() &&
           is_utf8_continuation(static_cast<unsigned char>(text[offset])))
    {
        --offset;
    }
    return offset;
}

void normalize_edit_state(const std::string& text, std::size_t& caret,
                          std::size_t& selection_start,
                          std::size_t& selection_end)
{
    selection_start = clamp_utf8_boundary(text, selection_start);
    selection_end = clamp_utf8_boundary(text, selection_end);
    if (selection_start > selection_end)
    {
        std::swap(selection_start, selection_end);
    }
    caret = selection_end;
    if (selection_start == selection_end)
    {
        caret = selection_start;
    }
}

void erase_utf8_range(std::string& text, std::size_t& caret,
                      std::size_t& selection_start, std::size_t& selection_end)
{
    if (selection_start != selection_end)
    {
        text.erase(selection_start, selection_end - selection_start);
        caret = selection_start;
    }
    else if (caret > 0)
    {
        std::size_t first = caret - 1;
        while (first > 0 &&
               is_utf8_continuation(static_cast<unsigned char>(text[first])))
        {
            --first;
        }
        text.erase(first, caret - first);
        caret = first;
    }
    selection_start = selection_end = caret;
}

bool starts_with(const std::string& value, const std::string& prefix)
{
    return value.size() >= prefix.size() &&
           value.compare(0, prefix.size(), prefix) == 0;
}

bool contains_submit_key(const char* input, std::size_t capacity)
{
    for (std::size_t i = 0; i < capacity && input[i] != '\0'; ++i)
    {
        if (input[i] == '\r' || input[i] == '\n')
        {
            return true;
        }
    }
    return false;
}

bool is_valid_utf8_text(const std::string& value, bool allow_newlines = false)
{
    std::size_t i = 0;
    while (i < value.size())
    {
        const unsigned char first = static_cast<unsigned char>(value[i]);
        uint32_t codepoint = 0;
        std::size_t count = 0;

        if (first <= 0x7Fu)
        {
            codepoint = first;
            count = 1;
        }
        else if (first >= 0xC2u && first <= 0xDFu)
        {
            codepoint = first & 0x1Fu;
            count = 2;
        }
        else if (first >= 0xE0u && first <= 0xEFu)
        {
            codepoint = first & 0x0Fu;
            count = 3;
        }
        else if (first >= 0xF0u && first <= 0xF4u)
        {
            codepoint = first & 0x07u;
            count = 4;
        }
        else
        {
            return false;
        }

        if (i + count > value.size())
        {
            return false;
        }
        for (std::size_t j = 1; j < count; ++j)
        {
            const unsigned char continuation = static_cast<unsigned char>(value[i + j]);
            if ((continuation & 0xC0u) != 0x80u)
            {
                return false;
            }
            codepoint = (codepoint << 6) | (continuation & 0x3Fu);
        }

        if ((count == 2 && codepoint < 0x80u) ||
            (count == 3 && codepoint < 0x800u) ||
            (count == 4 && codepoint < 0x10000u) ||
            (codepoint >= 0xD800u && codepoint <= 0xDFFFu) ||
            codepoint > 0x10FFFFu ||
            (codepoint < 0x20u &&
             !(allow_newlines && (codepoint == '\n' || codepoint == '\r'))) ||
            (codepoint >= 0x7Fu && codepoint <= 0x9Fu) ||
            codepoint == 0xFFFDu)
        {
            return false;
        }
        i += count;
    }
    return true;
}

bool is_backspace_input(const std::string& input)
{
    // Minimal SteamVR keyboard mode normally reports Backspace as an ASCII
    // control byte, but some SteamVR keyboard builds send the visible erase
    // glyph instead. Check these before UTF-8 printable-text validation so the
    // glyph is handled as an edit command and never inserted into the URL.
    if (input.size() == 1)
    {
        const unsigned char value = static_cast<unsigned char>(input[0]);
        if (value == 0x08u || value == 0x7Fu)
        {
            return true;
        }
    }

    return input == "\x1B[3~" ||                 // ANSI Delete
           input == "\xE2\x8C\xAB" ||           // U+232B ERASE TO THE LEFT (⌫)
           input == "\xE2\x8C\xA6" ||           // U+2326 DELETE (⌦)
           input == "\xE2\x8C\xAB\xEF\xB8\x8F" || // ⌫ + variation selector
           input == "\xE2\x8C\xA6\xEF\xB8\x8F";   // ⌦ + variation selector
}

void drain_pending_events(vr::IVRSystem* system)
{
    // The companion process owns the system keyboard and opens only one request
    // at a time. Discard events queued by the previous keyboard session.
    vr::VREvent_t event{};
    while (system->PollNextEvent(&event, static_cast<uint32_t>(sizeof(event))))
    {
    }
}

std::string read_event_input(const char* input, std::size_t capacity)
{
    std::size_t length = 0;
    while (length < capacity && input[length] != '\0')
    {
        ++length;
    }
    return std::string(input, length);
}

bool apply_keyboard_input(std::string& current_text,
                          std::size_t& caret_utf8_bytes,
                          std::size_t& selection_start_utf8,
                          std::size_t& selection_end_utf8,
                          const char* input,
                          std::size_t input_capacity,
                          bool multiline)
{
    const std::string incoming = read_event_input(input, input_capacity);
    if (incoming.empty())
    {
        return false;
    }

    normalize_edit_state(current_text, caret_utf8_bytes,
                         selection_start_utf8, selection_end_utf8);

    if (is_backspace_input(incoming))
    {
        const std::string previous = current_text;
        erase_utf8_range(current_text, caret_utf8_bytes,
                         selection_start_utf8, selection_end_utf8);
        return current_text != previous;
    }

    // In a textarea, Return is text and becomes a newline. In a single-line
    // field it is handled by the caller as a submit/Done action.
    if (contains_submit_key(incoming.c_str(), incoming.size()) && !multiline)
    {
        return false; // caller handles submission separately
    }

    std::string normalized = incoming;
    if (multiline)
    {
        std::string line_normalized;
        line_normalized.reserve(normalized.size());
        for (std::size_t i = 0; i < normalized.size(); ++i)
        {
            if (normalized[i] == '\r')
            {
                if (i + 1 < normalized.size() && normalized[i + 1] == '\n')
                {
                    ++i;
                }
                line_normalized.push_back('\n');
            }
            else
            {
                line_normalized.push_back(normalized[i]);
            }
        }
        normalized.swap(line_normalized);
    }

    if (!is_valid_utf8_text(normalized, multiline))
    {
        // Ignore non-text key/control sequences. This prevents editing commands
        // from leaking into the visible text as replacement/question-mark glyphs.
        return false;
    }

    // Minimal mode emits immediate deltas. Some runtimes provide a cumulative
    // full value instead; recognize that only when editing at the end with no
    // active selection. Otherwise treat the event as inserted text.
    if (selection_start_utf8 == selection_end_utf8 &&
        caret_utf8_bytes == current_text.size() &&
        normalized.size() > current_text.size() &&
        starts_with(normalized, current_text))
    {
        current_text = normalized;
        caret_utf8_bytes = current_text.size();
    }
    else
    {
        const std::size_t replace_start = selection_start_utf8;
        const std::size_t replace_length = selection_end_utf8 - selection_start_utf8;
        current_text.replace(replace_start, replace_length, normalized);
        caret_utf8_bytes = replace_start + normalized.size();
    }

    selection_start_utf8 = selection_end_utf8 = caret_utf8_bytes;
    return true;
}

void commit_keyboard_text(vr::IVROverlay* overlay, const std::string& current_text,
                         std::size_t caret_utf8_bytes, std::string& result,
                         std::size_t& result_caret_utf8_bytes)
{
    // Minimal mode is event-driven rather than buffered. Return the complete
    // helper-owned edit buffer together with its UTF-8 caret offset.
    result = current_text;
    result_caret_utf8_bytes = caret_utf8_bytes;
    overlay->HideKeyboard();
}


void normalize_quaternion(float q[4])
{
    const float length_squared = q[0] * q[0] + q[1] * q[1] +
                                 q[2] * q[2] + q[3] * q[3];
    if (length_squared < 1.0e-8f)
    {
        q[0] = q[1] = q[2] = 0.0f;
        q[3] = 1.0f;
        return;
    }
    const float inverse_length = 1.0f / std::sqrt(length_squared);
    for (int i = 0; i < 4; ++i) q[i] *= inverse_length;
}

void quaternion_multiply(const float a[4], const float b[4], float out[4])
{
    out[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    out[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    out[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    out[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

void rotate_vector(const float q[4], const float vector[3], float out[3])
{
    const float qv[3] = {q[0], q[1], q[2]};
    const float cross1[3] = {
        qv[1] * vector[2] - qv[2] * vector[1],
        qv[2] * vector[0] - qv[0] * vector[2],
        qv[0] * vector[1] - qv[1] * vector[0]
    };
    const float twice_cross1[3] = {2.0f * cross1[0], 2.0f * cross1[1], 2.0f * cross1[2]};
    const float cross2[3] = {
        qv[1] * twice_cross1[2] - qv[2] * twice_cross1[1],
        qv[2] * twice_cross1[0] - qv[0] * twice_cross1[2],
        qv[0] * twice_cross1[1] - qv[1] * twice_cross1[0]
    };
    out[0] = vector[0] + q[3] * twice_cross1[0] + cross2[0];
    out[1] = vector[1] + q[3] * twice_cross1[1] + cross2[1];
    out[2] = vector[2] + q[3] * twice_cross1[2] + cross2[2];
}

void matrix_to_pose(const vr::HmdMatrix34_t& matrix, float position[3], float orientation[4])
{
    position[0] = matrix.m[0][3];
    position[1] = matrix.m[1][3];
    position[2] = matrix.m[2][3];

    const float m00 = matrix.m[0][0];
    const float m01 = matrix.m[0][1];
    const float m02 = matrix.m[0][2];
    const float m10 = matrix.m[1][0];
    const float m11 = matrix.m[1][1];
    const float m12 = matrix.m[1][2];
    const float m20 = matrix.m[2][0];
    const float m21 = matrix.m[2][1];
    const float m22 = matrix.m[2][2];
    const float trace = m00 + m11 + m22;

    if (trace > 0.0f)
    {
        const float scale = std::sqrt(trace + 1.0f) * 2.0f;
        orientation[3] = 0.25f * scale;
        orientation[0] = (m21 - m12) / scale;
        orientation[1] = (m02 - m20) / scale;
        orientation[2] = (m10 - m01) / scale;
    }
    else if (m00 > m11 && m00 > m22)
    {
        const float scale = std::sqrt(1.0f + m00 - m11 - m22) * 2.0f;
        orientation[3] = (m21 - m12) / scale;
        orientation[0] = 0.25f * scale;
        orientation[1] = (m01 + m10) / scale;
        orientation[2] = (m02 + m20) / scale;
    }
    else if (m11 > m22)
    {
        const float scale = std::sqrt(1.0f + m11 - m00 - m22) * 2.0f;
        orientation[3] = (m02 - m20) / scale;
        orientation[0] = (m01 + m10) / scale;
        orientation[1] = 0.25f * scale;
        orientation[2] = (m12 + m21) / scale;
    }
    else
    {
        const float scale = std::sqrt(1.0f + m22 - m00 - m11) * 2.0f;
        orientation[3] = (m10 - m01) / scale;
        orientation[0] = (m02 + m20) / scale;
        orientation[1] = (m12 + m21) / scale;
        orientation[2] = 0.25f * scale;
    }
    normalize_quaternion(orientation);
}

void pose_to_matrix(const float position[3], const float q_in[4], vr::HmdMatrix34_t& matrix)
{
    float q[4] = {q_in[0], q_in[1], q_in[2], q_in[3]};
    normalize_quaternion(q);
    const float x = q[0], y = q[1], z = q[2], w = q[3];

    matrix.m[0][0] = 1.0f - 2.0f * (y * y + z * z);
    matrix.m[0][1] = 2.0f * (x * y - z * w);
    matrix.m[0][2] = 2.0f * (x * z + y * w);
    matrix.m[1][0] = 2.0f * (x * y + z * w);
    matrix.m[1][1] = 1.0f - 2.0f * (x * x + z * z);
    matrix.m[1][2] = 2.0f * (y * z - x * w);
    matrix.m[2][0] = 2.0f * (x * z - y * w);
    matrix.m[2][1] = 2.0f * (y * z + x * w);
    matrix.m[2][2] = 1.0f - 2.0f * (x * x + y * y);
    matrix.m[0][3] = position[0];
    matrix.m[1][3] = position[1];
    matrix.m[2][3] = position[2];
}

bool build_keyboard_transform(vr::IVRSystem* system,
                              const steamvr_keyboard::KeyboardAnchor& anchor,
                              vr::HmdMatrix34_t& transform)
{
    for (float value : anchor.panel_position) if (!std::isfinite(value)) return false;
    for (float value : anchor.panel_orientation_xyzw) if (!std::isfinite(value)) return false;
    for (float value : anchor.head_position) if (!std::isfinite(value)) return false;
    for (float value : anchor.head_orientation_xyzw) if (!std::isfinite(value)) return false;

    vr::TrackedDevicePose_t tracked_poses[vr::k_unMaxTrackedDeviceCount] = {};
    system->GetDeviceToAbsoluteTrackingPose(vr::TrackingUniverseStanding, 0.0f,
        tracked_poses, vr::k_unMaxTrackedDeviceCount);
    const vr::TrackedDevicePose_t& hmd_pose = tracked_poses[vr::k_unTrackedDeviceIndex_Hmd];
    if (!hmd_pose.bPoseIsValid)
    {
        return false;
    }

    float openvr_head_position[3] = {};
    float openvr_head_orientation[4] = {};
    matrix_to_pose(hmd_pose.mDeviceToAbsoluteTracking,
                   openvr_head_position, openvr_head_orientation);

    float openxr_head_orientation[4] = {
        anchor.head_orientation_xyzw[0], anchor.head_orientation_xyzw[1],
        anchor.head_orientation_xyzw[2], anchor.head_orientation_xyzw[3]
    };
    float openxr_panel_orientation[4] = {
        anchor.panel_orientation_xyzw[0], anchor.panel_orientation_xyzw[1],
        anchor.panel_orientation_xyzw[2], anchor.panel_orientation_xyzw[3]
    };
    normalize_quaternion(openxr_head_orientation);
    normalize_quaternion(openxr_panel_orientation);

    const float inverse_openxr_head[4] = {
        -openxr_head_orientation[0], -openxr_head_orientation[1],
        -openxr_head_orientation[2], openxr_head_orientation[3]
    };
    float relative_orientation[4] = {};
    quaternion_multiply(inverse_openxr_head, openxr_panel_orientation, relative_orientation);
    normalize_quaternion(relative_orientation);

    const float panel_from_head[3] = {
        anchor.panel_position[0] - anchor.head_position[0],
        anchor.panel_position[1] - anchor.head_position[1],
        anchor.panel_position[2] - anchor.head_position[2]
    };
    float relative_position[3] = {};
    rotate_vector(inverse_openxr_head, panel_from_head, relative_position);

    float world_orientation[4] = {};
    quaternion_multiply(openvr_head_orientation, relative_orientation, world_orientation);
    normalize_quaternion(world_orientation);

    float rotated_relative_position[3] = {};
    rotate_vector(openvr_head_orientation, relative_position, rotated_relative_position);
    float world_position[3] = {
        openvr_head_position[0] + rotated_relative_position[0],
        openvr_head_position[1] + rotated_relative_position[1],
        openvr_head_position[2] + rotated_relative_position[2]
    };

    // Position the keyboard just below the Browser toolbar, in the Browser
    // quad's own coordinate frame. Positive Z moves it slightly toward the user
    // so it remains visually in front of the browser page.
    const float local_keyboard_offset[3] = {0.0f, 0.14f, 0.07f};
    float world_keyboard_offset[3] = {};
    rotate_vector(world_orientation, local_keyboard_offset, world_keyboard_offset);
    for (int axis = 0; axis < 3; ++axis)
    {
        world_position[axis] += world_keyboard_offset[axis];
    }

    pose_to_matrix(world_position, world_orientation, transform);
    return true;
}

void offset_transform_in_local_plane(vr::HmdMatrix34_t& transform,
                                     float local_x, float local_y, float local_z)
{
    const float offset[3] = {
        transform.m[0][0] * local_x + transform.m[0][1] * local_y + transform.m[0][2] * local_z,
        transform.m[1][0] * local_x + transform.m[1][1] * local_y + transform.m[1][2] * local_z,
        transform.m[2][0] * local_x + transform.m[2][1] * local_y + transform.m[2][2] * local_z
    };
    for (int axis = 0; axis < 3; ++axis)
    {
        transform.m[axis][3] += offset[axis];
    }
}

bool create_drag_handle(vr::IVROverlay* overlay,
                        vr::VROverlayHandle_t& handle)
{
    handle = vr::k_ulOverlayHandleInvalid;
    // A process may be restarted after a crash before SteamVR has reclaimed an
    // old overlay key. Include the process start tick so CreateOverlay never
    // collides with a stale handle from a previous helper instance.
    const std::string overlay_key = "tri_player.keyboard.drag_handle." +
        std::to_string(GetCurrentProcessId()) + "." +
        std::to_string(GetTickCount64());
    const vr::EVROverlayError create_error = overlay->CreateOverlay(
        overlay_key.c_str(), "Tri_Player Keyboard Position", &handle);
    if (create_error != vr::VROverlayError_None)
    {
        handle = vr::k_ulOverlayHandleInvalid;
        return false;
    }

    const auto fail_overlay_setup = [&]()
    {
        overlay->DestroyOverlay(handle);
        handle = vr::k_ulOverlayHandleInvalid;
        g_drag_handle_pixels.clear();
        return false;
    };

    // Sorting is a presentation hint and varies between SteamVR runtimes;
    // don't let a rejected optional sort setting prevent the grab bar itself
    // from being created and shown. OpenVR 2.x generates tracked-controller
    // mouse events automatically for Mouse input overlays. This flag activates
    // the system-wide laser mouse while this overlay is visible.
    overlay->SetOverlayFlag(handle, vr::VROverlayFlags_SortWithNonSceneOverlays, true);
    overlay->SetOverlaySortOrder(handle, 100000);
    if (overlay->SetOverlayInputMethod(handle, vr::VROverlayInputMethod_Mouse) !=
            vr::VROverlayError_None ||
        overlay->SetOverlayFlag(
            handle, vr::VROverlayFlags_MakeOverlaysInteractiveIfVisible, true) !=
            vr::VROverlayError_None ||
        overlay->SetOverlayWidthInMeters(handle, kDragHandleWidthMeters) !=
            vr::VROverlayError_None)
    {
        return fail_overlay_setup();
    }

    const vr::HmdVector2_t mouse_scale = {
        {static_cast<float>(kDragHandleTextureWidth),
         static_cast<float>(kDragHandleMouseScaleHeight)}
    };
    if (overlay->SetOverlayMouseScale(handle, &mouse_scale) != vr::VROverlayError_None)
    {
        return fail_overlay_setup();
    }

    g_drag_handle_pixels.assign(
        static_cast<std::size_t>(kDragHandleTextureWidth) *
        kDragHandleTextureHeight * 4u, 0u);
    const int left = 4;
    const int right = static_cast<int>(kDragHandleTextureWidth) - 4;
    const int top = 4;
    const int bottom = static_cast<int>(kDragHandleTextureHeight) - 4;
    const float radius = 16.0f;
    for (int y = top; y < bottom; ++y)
    {
        for (int x = left; x < right; ++x)
        {
            const float cx = (x < left + radius) ? static_cast<float>(left) + radius
                : (x >= right - radius ? static_cast<float>(right) - radius : static_cast<float>(x));
            const float cy = (y < top + radius) ? static_cast<float>(top) + radius
                : (y >= bottom - radius ? static_cast<float>(bottom) - radius : static_cast<float>(y));
            const float dx = static_cast<float>(x) - cx;
            const float dy = static_cast<float>(y) - cy;
            if (dx * dx + dy * dy > radius * radius)
            {
                continue;
            }

            const std::size_t index =
                (static_cast<std::size_t>(y) * kDragHandleTextureWidth +
                 static_cast<std::size_t>(x)) * 4u;
            g_drag_handle_pixels[index + 0] = 226;
            g_drag_handle_pixels[index + 1] = 233;
            g_drag_handle_pixels[index + 2] = 246;
            g_drag_handle_pixels[index + 3] = 255;
        }
    }
    // Dark center grip gives the bar a clear latch target against bright and
    // dark browser content.
    for (int y = 16; y < 24; ++y)
    {
        for (int x = 480; x < 544; ++x)
        {
            const std::size_t index =
                (static_cast<std::size_t>(y) * kDragHandleTextureWidth +
                 static_cast<std::size_t>(x)) * 4u;
            g_drag_handle_pixels[index + 0] = 74;
            g_drag_handle_pixels[index + 1] = 88;
            g_drag_handle_pixels[index + 2] = 110;
            g_drag_handle_pixels[index + 3] = 255;
        }
    }

    if (overlay->SetOverlayRaw(handle, g_drag_handle_pixels.data(),
                               kDragHandleTextureWidth,
                               kDragHandleTextureHeight, 4) != vr::VROverlayError_None ||
        overlay->SetOverlayColor(handle, 0.96f, 0.98f, 1.0f) != vr::VROverlayError_None ||
        overlay->SetOverlayAlpha(handle, kDragHandleInputAlpha) != vr::VROverlayError_None)
    {
        return fail_overlay_setup();
    }
    return true;
}

bool create_drag_handle_visual(vr::IVROverlay* overlay,
                               vr::VROverlayHandle_t& handle)
{
    handle = vr::k_ulOverlayHandleInvalid;
    const std::string overlay_key = "tri_player.keyboard.drag_handle_visual." +
        std::to_string(GetCurrentProcessId()) + "." +
        std::to_string(GetTickCount64());
    if (overlay->CreateOverlay(overlay_key.c_str(),
                               "Tri_Player Keyboard Position Visual",
                               &handle) != vr::VROverlayError_None)
    {
        handle = vr::k_ulOverlayHandleInvalid;
        return false;
    }

    const auto fail_overlay_setup = [&]()
    {
        overlay->DestroyOverlay(handle);
        handle = vr::k_ulOverlayHandleInvalid;
        return false;
    };

    overlay->SetOverlayFlag(handle, vr::VROverlayFlags_SortWithNonSceneOverlays, true);
    overlay->SetOverlaySortOrder(handle, 100000);
    if (overlay->SetOverlayInputMethod(handle, vr::VROverlayInputMethod_None) !=
            vr::VROverlayError_None ||
        overlay->SetOverlayWidthInMeters(handle, kDragHandleWidthMeters) !=
            vr::VROverlayError_None ||
        overlay->SetOverlayRaw(handle, g_drag_handle_pixels.data(),
                               kDragHandleTextureWidth,
                               kDragHandleTextureHeight, 4) != vr::VROverlayError_None ||
        overlay->SetOverlayColor(handle, 0.96f, 0.98f, 1.0f) != vr::VROverlayError_None ||
        overlay->SetOverlayAlpha(handle, 1.0f) != vr::VROverlayError_None)
    {
        return fail_overlay_setup();
    }
    return true;
}

bool place_drag_handle(vr::IVROverlay* overlay,
                       vr::VROverlayHandle_t handle,
                       const vr::HmdMatrix34_t& keyboard_transform,
                       bool show)
{
    if (handle == vr::k_ulOverlayHandleInvalid)
    {
        return false;
    }
    vr::HmdMatrix34_t handle_transform = keyboard_transform;
    offset_transform_in_local_plane(handle_transform, 0.0f,
                                    kDragHandleOffsetY, kDragHandleInputOffsetZ);
    if (overlay->SetOverlayTransformAbsolute(
            handle, vr::TrackingUniverseStanding, &handle_transform) !=
        vr::VROverlayError_None)
    {
        return false;
    }
    if (show && overlay->ShowOverlay(handle) != vr::VROverlayError_None)
    {
        return false;
    }
    // IsOverlayVisible may remain false for a frame while SteamVR processes the
    // show request. Treat a successful ShowOverlay call as success here.
    return true;
}

bool place_drag_handle_visual(vr::IVROverlay* overlay,
                              vr::VROverlayHandle_t handle,
                              const vr::HmdMatrix34_t& keyboard_transform,
                              bool show)
{
    if (handle == vr::k_ulOverlayHandleInvalid)
    {
        return false;
    }
    vr::HmdMatrix34_t visual_transform = keyboard_transform;
    offset_transform_in_local_plane(visual_transform, 0.0f,
                                    kDragHandleOffsetY, kDragHandleOffsetZ);
    if (overlay->SetOverlayTransformAbsolute(
            handle, vr::TrackingUniverseStanding, &visual_transform) !=
        vr::VROverlayError_None)
    {
        return false;
    }
    if (show && overlay->ShowOverlay(handle) != vr::VROverlayError_None)
    {
        return false;
    }
    return true;
}

void move_keyboard_in_local_plane(vr::IVROverlay* overlay,
                                  vr::VROverlayHandle_t drag_handle,
                                  vr::HmdMatrix34_t& keyboard_transform,
                                  float delta_x_meters, float delta_y_meters,
                                  bool update_drag_handle = true)
{
    offset_transform_in_local_plane(keyboard_transform,
                                    delta_x_meters, delta_y_meters, 0.0f);
    overlay->SetKeyboardTransformAbsolute(
        vr::TrackingUniverseStanding, &keyboard_transform);
    if (update_drag_handle)
    {
        place_drag_handle(overlay, drag_handle, keyboard_transform, false);
    }
}

// The mouse-only fallback reports cursor coordinates relative to its input
// overlay. Keep that (fully transparent) interaction plane fixed at the grab
// origin on both axes, otherwise horizontal movement feeds back into the next
// mouse coordinate just as vertical movement did earlier. The single visible
// grip follows the keyboard independently, so the user sees one attached bar.
void place_fallback_drag_handle(vr::IVROverlay* overlay,
                                vr::VROverlayHandle_t drag_handle,
                                vr::VROverlayHandle_t visual_handle,
                                const vr::HmdMatrix34_t& keyboard_transform,
                                const vr::HmdMatrix34_t& drag_start_transform)
{
    place_drag_handle(overlay, drag_handle, drag_start_transform, false);
    place_drag_handle_visual(overlay, visual_handle, keyboard_transform, false);
}

struct DragMotionState
{
    bool dragging = false;
    vr::TrackedDeviceIndex_t controller_index = vr::k_unTrackedDeviceIndexInvalid;
    bool have_controller_pose = false;
    float last_controller_position[3] = {};
    float drag_start_controller_position[3] = {};
    vr::HmdMatrix34_t drag_start_keyboard_transform{};
    float filtered_target_local_x = 0.0f;
    float filtered_target_local_y = 0.0f;
    // Horizontal motion also uses a hysteretic follower so controller pose
    // shimmer cannot make the keyboard vibrate while the grab is held still.
    bool horizontal_following = false;
    float applied_target_local_x = 0.0f;
    // Vertical motion uses a hysteretic follower. It must see a deliberate
    // offset before moving, then settles without following millimetre-scale
    // pose shimmer while the controller is held still.
    bool vertical_following = false;
    float applied_target_local_y = 0.0f;

    // Fallback state for runtimes that do not identify the tracked cursor in
    // their overlay mouse events.
    float target_mouse_x = 0.0f;
    float target_mouse_y = 0.0f;
    float filtered_mouse_x = 0.0f;
    float filtered_mouse_y = 0.0f;
    float applied_mouse_x = 0.0f;
    float drag_start_mouse_y = 0.0f;
    float applied_fallback_y_meters = 0.0f;
    bool fallback_cursor_vertical_active = false;
    bool fallback_vertical_following = false;
};

bool get_tracked_device_position(vr::IVRSystem* system,
                                 vr::TrackedDeviceIndex_t device_index,
                                 float position[3])
{
    if (!system || device_index == vr::k_unTrackedDeviceIndexInvalid ||
        device_index >= vr::k_unMaxTrackedDeviceCount ||
        system->GetTrackedDeviceClass(device_index) != vr::TrackedDeviceClass_Controller)
    {
        return false;
    }

    vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount]{};
    system->GetDeviceToAbsoluteTrackingPose(
        vr::TrackingUniverseStanding, 0.0f, poses, vr::k_unMaxTrackedDeviceCount);
    const vr::TrackedDevicePose_t& pose = poses[device_index];
    if (!pose.bPoseIsValid)
    {
        return false;
    }

    position[0] = pose.mDeviceToAbsoluteTracking.m[0][3];
    position[1] = pose.mDeviceToAbsoluteTracking.m[1][3];
    position[2] = pose.mDeviceToAbsoluteTracking.m[2][3];
    return true;
}

void process_drag_handle_events(vr::IVRSystem* system,
                                vr::IVROverlay* overlay,
                                vr::VROverlayHandle_t drag_handle,
                                vr::VROverlayHandle_t visual_handle,
                                vr::HmdMatrix34_t& keyboard_transform,
                                DragMotionState& motion)
{
    if (drag_handle == vr::k_ulOverlayHandleInvalid)
    {
        return;
    }

    // Keep the grab bar visible for the duration of the text session.
    if (!overlay->IsOverlayVisible(drag_handle))
    {
        overlay->ShowOverlay(drag_handle);
    }
    if (visual_handle != vr::k_ulOverlayHandleInvalid &&
        !overlay->IsOverlayVisible(visual_handle))
    {
        overlay->ShowOverlay(visual_handle);
    }

    vr::VREvent_t event{};
    while (overlay->PollNextOverlayEvent(
        drag_handle, &event, static_cast<std::uint32_t>(sizeof(event))))
    {
        if (event.eventType == vr::VREvent_MouseButtonDown &&
            event.data.mouse.button == vr::VRMouseButton_Left)
        {
            motion.dragging = true;
            motion.drag_start_keyboard_transform = keyboard_transform;
            motion.controller_index = event.trackedDeviceIndex;
            motion.have_controller_pose = get_tracked_device_position(
                system, motion.controller_index, motion.last_controller_position);
            if (!motion.have_controller_pose)
            {
                // Some runtimes mark overlay mouse events as coming from the
                // invalid device index. Use the smoothed mouse fallback there.
                motion.controller_index = vr::k_unTrackedDeviceIndexInvalid;
            }
            else
            {
                motion.drag_start_controller_position[0] = motion.last_controller_position[0];
                motion.drag_start_controller_position[1] = motion.last_controller_position[1];
                motion.drag_start_controller_position[2] = motion.last_controller_position[2];
                motion.drag_start_keyboard_transform = keyboard_transform;
            }
            motion.filtered_target_local_x = 0.0f;
            motion.filtered_target_local_y = 0.0f;
            motion.horizontal_following = false;
            motion.applied_target_local_x = 0.0f;
            motion.vertical_following = false;
            motion.applied_target_local_y = 0.0f;
            motion.fallback_cursor_vertical_active = false;
            motion.fallback_vertical_following = false;
            motion.target_mouse_x = motion.filtered_mouse_x = motion.applied_mouse_x =
                std::clamp(event.data.mouse.x, 0.0f,
                           static_cast<float>(kDragHandleTextureWidth));
            motion.target_mouse_y = motion.filtered_mouse_y =
                std::clamp(event.data.mouse.y, 0.0f,
                           static_cast<float>(kDragHandleMouseScaleHeight));
            motion.drag_start_mouse_y = motion.filtered_mouse_y;
            motion.applied_fallback_y_meters = 0.0f;
            continue;
        }

        if (event.eventType == vr::VREvent_MouseButtonUp &&
            event.data.mouse.button == vr::VRMouseButton_Left)
        {
            // Reattach the grab bar directly beneath the final keyboard pose.
            place_drag_handle(overlay, drag_handle, keyboard_transform, false);
            place_drag_handle_visual(overlay, visual_handle, keyboard_transform, false);
            motion.dragging = false;
            motion.controller_index = vr::k_unTrackedDeviceIndexInvalid;
            motion.have_controller_pose = false;
            motion.filtered_target_local_x = 0.0f;
            motion.filtered_target_local_y = 0.0f;
            motion.horizontal_following = false;
            motion.applied_target_local_x = 0.0f;
            motion.vertical_following = false;
            motion.applied_target_local_y = 0.0f;
            motion.fallback_cursor_vertical_active = false;
            motion.fallback_vertical_following = false;
            continue;
        }

        if (event.eventType == vr::VREvent_MouseMove && motion.dragging)
        {
            motion.target_mouse_x = std::clamp(
                event.data.mouse.x, 0.0f, static_cast<float>(kDragHandleTextureWidth));
            motion.target_mouse_y = std::clamp(
                event.data.mouse.y, 0.0f, static_cast<float>(kDragHandleMouseScaleHeight));
        }
    }

    if (!motion.dragging)
    {
        return;
    }

    float delta_x_meters = 0.0f;
    float delta_y_meters = 0.0f;
    float controller_position[3] = {};
    const bool have_current_controller_pose = get_tracked_device_position(
        system, motion.controller_index, controller_position);

    if (have_current_controller_pose)
    {
        // The first valid sample after grabbing (or after a tracking dropout)
        // is an anchor only. Rebase from the keyboard's current transform so
        // tracking recovery cannot introduce a sudden position jump.
        if (!motion.have_controller_pose)
        {
            motion.last_controller_position[0] = controller_position[0];
            motion.last_controller_position[1] = controller_position[1];
            motion.last_controller_position[2] = controller_position[2];
            motion.drag_start_controller_position[0] = controller_position[0];
            motion.drag_start_controller_position[1] = controller_position[1];
            motion.drag_start_controller_position[2] = controller_position[2];
            motion.drag_start_keyboard_transform = keyboard_transform;
            motion.filtered_target_local_x = 0.0f;
            motion.filtered_target_local_y = 0.0f;
            motion.horizontal_following = false;
            motion.applied_target_local_x = 0.0f;
            motion.vertical_following = false;
            motion.applied_target_local_y = 0.0f;
            motion.have_controller_pose = true;
            return;
        }

        const float step_x = controller_position[0] - motion.last_controller_position[0];
        const float step_y = controller_position[1] - motion.last_controller_position[1];
        const float step_z = controller_position[2] - motion.last_controller_position[2];
        motion.last_controller_position[0] = controller_position[0];
        motion.last_controller_position[1] = controller_position[1];
        motion.last_controller_position[2] = controller_position[2];

        // Treat an implausibly large one-frame jump as a tracking-origin
        // correction, not user movement. Re-anchor at the current pose.
        constexpr float kMaxTrackingStepMeters = 0.12f;
        if (step_x * step_x + step_y * step_y + step_z * step_z >
            kMaxTrackingStepMeters * kMaxTrackingStepMeters)
        {
            motion.drag_start_controller_position[0] = controller_position[0];
            motion.drag_start_controller_position[1] = controller_position[1];
            motion.drag_start_controller_position[2] = controller_position[2];
            motion.drag_start_keyboard_transform = keyboard_transform;
            motion.filtered_target_local_x = 0.0f;
            motion.filtered_target_local_y = 0.0f;
            motion.horizontal_following = false;
            motion.applied_target_local_x = 0.0f;
            motion.vertical_following = false;
            motion.applied_target_local_y = 0.0f;
            return;
        }

        // Calculate the desired offset from the original grab pose instead of
        // accumulating per-frame deltas. This prevents small pose noise from
        // drifting the keyboard and avoids feedback from the moving overlay.
        // Apply a modest gain so the keyboard can travel farther than the
        // controller hand without requiring exaggerated arm movement.
        constexpr float kControllerMovementGain = 2.0f;
        const float world_offset[3] = {
            (controller_position[0] - motion.drag_start_controller_position[0]) * kControllerMovementGain,
            (controller_position[1] - motion.drag_start_controller_position[1]) * kControllerMovementGain,
            (controller_position[2] - motion.drag_start_controller_position[2]) * kControllerMovementGain
        };
        const float local_x_axis[3] = {
            motion.drag_start_keyboard_transform.m[0][0],
            motion.drag_start_keyboard_transform.m[1][0],
            motion.drag_start_keyboard_transform.m[2][0]
        };
        const float local_y_axis[3] = {
            motion.drag_start_keyboard_transform.m[0][1],
            motion.drag_start_keyboard_transform.m[1][1],
            motion.drag_start_keyboard_transform.m[2][1]
        };
        float target_local_x = world_offset[0] * local_x_axis[0] +
                               world_offset[1] * local_x_axis[1] +
                               world_offset[2] * local_x_axis[2];
        float target_local_y = world_offset[0] * local_y_axis[0] +
                               world_offset[1] * local_y_axis[1] +
                               world_offset[2] * local_y_axis[2];

        // Use a small horizontal dead zone plus a hysteretic output follower.
        // This rejects controller-pose shimmer without making deliberate X
        // movement feel sluggish. Vertical keeps its separately tuned follower.
        constexpr float kControllerDeadZoneXMeters = 0.0025f;
        const auto remove_dead_zone = [](float value, float dead_zone)
        {
            const float magnitude = std::fabs(value);
            if (magnitude <= dead_zone)
            {
                return 0.0f;
            }
            return std::copysign(magnitude - dead_zone, value);
        };
        target_local_x = remove_dead_zone(target_local_x, kControllerDeadZoneXMeters);
        target_local_y = std::clamp(target_local_y, -1.20f, 1.20f);
        target_local_x = std::clamp(target_local_x, -1.50f, 1.50f);

        constexpr float kHorizontalTargetSmoothing = 0.16f;
        constexpr float kVerticalTargetSmoothing = 0.12f;
        motion.filtered_target_local_x +=
            (target_local_x - motion.filtered_target_local_x) * kHorizontalTargetSmoothing;
        motion.filtered_target_local_y +=
            (target_local_y - motion.filtered_target_local_y) * kVerticalTargetSmoothing;
        if (std::fabs(target_local_x) < 0.0010f &&
            std::fabs(motion.filtered_target_local_x) < 0.0010f)
        {
            motion.filtered_target_local_x = 0.0f;
        }
        if (std::fabs(target_local_y) < 0.0015f &&
            std::fabs(motion.filtered_target_local_y) < 0.0015f)
        {
            motion.filtered_target_local_y = 0.0f;
        }

        // Do not chase tiny horizontal errors around a stationary controller
        // pose. The engage/release gap prevents the follower switching rapidly
        // as the controller fluctuates around the threshold.
        const float horizontal_error = motion.filtered_target_local_x -
                                      motion.applied_target_local_x;
        constexpr float kHorizontalFollowEngageMeters = 0.0050f;
        constexpr float kHorizontalFollowReleaseMeters = 0.0018f;
        if (!motion.horizontal_following &&
            std::fabs(horizontal_error) >= kHorizontalFollowEngageMeters)
        {
            motion.horizontal_following = true;
        }
        else if (motion.horizontal_following &&
                 std::fabs(horizontal_error) <= kHorizontalFollowReleaseMeters)
        {
            motion.horizontal_following = false;
        }
        if (motion.horizontal_following)
        {
            motion.applied_target_local_x += horizontal_error * 0.18f;
        }

        // Do not chase tiny vertical errors around a stationary controller
        // pose. Start following only after a deliberate 10 mm offset, then
        // stop once within 3.5 mm. The gap between these thresholds prevents
        // rapid engage/disengage cycling caused by tracking noise.
        const float vertical_error = motion.filtered_target_local_y -
                                     motion.applied_target_local_y;
        constexpr float kVerticalFollowEngageMeters = 0.010f;
        constexpr float kVerticalFollowReleaseMeters = 0.0035f;
        if (!motion.vertical_following &&
            std::fabs(vertical_error) >= kVerticalFollowEngageMeters)
        {
            motion.vertical_following = true;
        }
        else if (motion.vertical_following &&
                 std::fabs(vertical_error) <= kVerticalFollowReleaseMeters)
        {
            motion.vertical_following = false;
        }
        if (motion.vertical_following)
        {
            motion.applied_target_local_y += vertical_error * 0.12f;
        }

        vr::HmdMatrix34_t smoothed_transform = motion.drag_start_keyboard_transform;
        offset_transform_in_local_plane(smoothed_transform,
                                        motion.applied_target_local_x,
                                        motion.applied_target_local_y, 0.0f);
        keyboard_transform = smoothed_transform;
        overlay->SetKeyboardTransformAbsolute(
            vr::TrackingUniverseStanding, &keyboard_transform);
        place_drag_handle(overlay, drag_handle, keyboard_transform, false);
        place_drag_handle_visual(overlay, visual_handle, keyboard_transform, false);
        return;
    }

    if (motion.controller_index != vr::k_unTrackedDeviceIndexInvalid)
    {
        // A known controller is temporarily untracked. Do not fall back to
        // overlay cursor coordinates, which would reintroduce drag feedback.
        motion.have_controller_pose = false;
        return;
    }

    // Fallback for runtimes that omit the controller identity in mouse events.
    // The grab surface is intentionally very thin, so map its small vertical
    // mouse-coordinate range to a useful world-space movement range rather
    // than limiting vertical travel to the physical 2.4 cm overlay height.
    constexpr float kFallbackDragRangeXMeters = 1.25f;
    constexpr float kFollowFactorX = 0.18f;
    constexpr float kFollowFactorY = 0.14f;
    constexpr float kMaxStepXMeters = 0.018f;
    constexpr float kMaxStepYMeters = 0.0075f;
    constexpr float kMinStepMeters = 0.00008f;
    motion.filtered_mouse_x +=
        (motion.target_mouse_x - motion.filtered_mouse_x) * kFollowFactorX;
    motion.filtered_mouse_y +=
        (motion.target_mouse_y - motion.filtered_mouse_y) * kFollowFactorY;

    float step_x_pixels = motion.filtered_mouse_x - motion.applied_mouse_x;
    constexpr float kFallbackXDeadbandPixels = 2.5f;
    const float abs_step_x_pixels = std::fabs(step_x_pixels);
    if (abs_step_x_pixels <= kFallbackXDeadbandPixels)
    {
        step_x_pixels = 0.0f;
    }
    else
    {
        step_x_pixels = std::copysign(
            abs_step_x_pixels - kFallbackXDeadbandPixels, step_x_pixels);
    }
    delta_x_meters = step_x_pixels /
        static_cast<float>(kDragHandleTextureWidth) * kFallbackDragRangeXMeters;
    delta_x_meters = std::clamp(delta_x_meters, -kMaxStepXMeters, kMaxStepXMeters);
    if (std::fabs(delta_x_meters) < kMinStepMeters) delta_x_meters = 0.0f;

    if (delta_x_meters != 0.0f)
    {
        motion.applied_mouse_x += delta_x_meters /
            kDragHandleWidthMeters * static_cast<float>(kDragHandleTextureWidth);
    }

    // The mouse-only fallback reports cursor coordinates in the grab surface's
    // local space. The input plane remains fixed at the original grab pose, so
    // moving the keyboard cannot feed back into either cursor axis. The visible
    // grip follows the keyboard continuously.
    constexpr float kFallbackDragRangeYMeters = 0.90f;
    constexpr float kFallbackYEngageUnits = 6.0f;
    constexpr float kFallbackYReleaseUnits = 3.0f;
    const float mouse_delta_y = motion.filtered_mouse_y - motion.drag_start_mouse_y;
    const float abs_mouse_delta_y = std::fabs(mouse_delta_y);
    if (!motion.fallback_cursor_vertical_active &&
        abs_mouse_delta_y >= kFallbackYEngageUnits)
    {
        motion.fallback_cursor_vertical_active = true;
    }
    else if (motion.fallback_cursor_vertical_active &&
             abs_mouse_delta_y <= kFallbackYReleaseUnits)
    {
        motion.fallback_cursor_vertical_active = false;
    }

    float effective_mouse_delta_y = 0.0f;
    if (motion.fallback_cursor_vertical_active)
    {
        effective_mouse_delta_y = std::copysign(
            std::max(0.0f, abs_mouse_delta_y - kFallbackYReleaseUnits),
            mouse_delta_y);
    }
    const float target_y_meters = std::clamp(
        effective_mouse_delta_y / static_cast<float>(kDragHandleMouseScaleHeight) *
            kFallbackDragRangeYMeters,
        -0.45f, 0.45f);

    // A second hysteresis threshold prevents tiny cursor-coordinate changes
    // from repeatedly nudging an otherwise stationary keyboard.
    const float remaining_y_meters = target_y_meters - motion.applied_fallback_y_meters;
    constexpr float kFallbackYFollowEngageMeters = 0.014f;
    constexpr float kFallbackYFollowReleaseMeters = 0.0045f;
    if (!motion.fallback_vertical_following &&
        std::fabs(remaining_y_meters) >= kFallbackYFollowEngageMeters)
    {
        motion.fallback_vertical_following = true;
    }
    else if (motion.fallback_vertical_following &&
             std::fabs(remaining_y_meters) <= kFallbackYFollowReleaseMeters)
    {
        motion.fallback_vertical_following = false;
    }

    if (motion.fallback_vertical_following)
    {
        delta_y_meters = std::clamp(
            remaining_y_meters * 0.12f, -kMaxStepYMeters, kMaxStepYMeters);
        if (std::fabs(delta_y_meters) < kMinStepMeters) delta_y_meters = 0.0f;
        motion.applied_fallback_y_meters += delta_y_meters;
    }

    if (std::fabs(delta_x_meters) > 0.00001f ||
        std::fabs(delta_y_meters) > 0.00001f)
    {
        // Translate only along the keyboard's local X/Y axes. Its orientation
        // is never changed, so it remains parallel to the Browser window.
        // Keep the fallback input surface anchored to the original grab plane
        // on both axes, avoiding cursor feedback; the visible grip follows the
        // keyboard separately.
        move_keyboard_in_local_plane(overlay, drag_handle, keyboard_transform,
                                     delta_x_meters, delta_y_meters, false);
        place_fallback_drag_handle(overlay, drag_handle, visual_handle,
                                   keyboard_transform,
                                   motion.drag_start_keyboard_transform);
    }
}
KeyboardResult wait_for_keyboard(vr::IVRSystem* system, vr::IVROverlay* overlay,
                                 vr::VROverlayHandle_t drag_handle,
                                 vr::VROverlayHandle_t visual_handle,
                                 vr::HmdMatrix34_t& keyboard_transform,
                                 const std::string& initial_text,
                                 std::size_t initial_selection_start,
                                 std::size_t initial_selection_end,
                                 bool multiline,
                                 std::string& result,
                                 std::size_t& result_caret_utf8_bytes)
{
    std::string current_text = initial_text;
    std::size_t caret_utf8_bytes = initial_selection_end;
    std::size_t selection_start_utf8 = initial_selection_start;
    std::size_t selection_end_utf8 = initial_selection_end;
    normalize_edit_state(current_text, caret_utf8_bytes,
                         selection_start_utf8, selection_end_utf8);
    DragMotionState drag_motion;
    const uint64_t wait_started = GetTickCount64();
    bool keyboard_opened_seen = false;

    for (;;)
    {
        process_drag_handle_events(system, overlay, drag_handle, visual_handle,
                                   keyboard_transform, drag_motion);
        if (input_was_closed())
        {
            overlay->HideKeyboard();
            return KeyboardResult::Shutdown;
        }

        vr::VREvent_t event{};
        while (system->PollNextEvent(&event, static_cast<uint32_t>(sizeof(event))))
        {
            if (event.eventType == vr::VREvent_KeyboardOpened_Global)
            {
                keyboard_opened_seen = true;
                continue;
            }

            if (event.eventType == vr::VREvent_KeyboardCharInput)
            {
                const std::string incoming = read_event_input(
                    event.data.keyboard.cNewInput,
                    sizeof(event.data.keyboard.cNewInput));
                if (!multiline && contains_submit_key(incoming.c_str(), incoming.size()))
                {
                    commit_keyboard_text(overlay, current_text, caret_utf8_bytes,
                                         result, result_caret_utf8_bytes);
                    return KeyboardResult::Accepted;
                }

                if (apply_keyboard_input(current_text, caret_utf8_bytes,
                                         selection_start_utf8, selection_end_utf8,
                                         event.data.keyboard.cNewInput,
                                         sizeof(event.data.keyboard.cNewInput),
                                         multiline))
                {
                    if (!write_text_state_response(kResponseTextChanged, current_text,
                                                    caret_utf8_bytes))
                    {
                        overlay->HideKeyboard();
                        return KeyboardResult::Shutdown;
                    }
                }
                continue;
            }

            if (event.eventType == vr::VREvent_KeyboardDone)
            {
                commit_keyboard_text(overlay, current_text, caret_utf8_bytes,
                                     result, result_caret_utf8_bytes);
                return KeyboardResult::Accepted;
            }

            if (event.eventType == vr::VREvent_KeyboardClosed ||
                event.eventType == vr::VREvent_KeyboardClosed_Global)
            {
                // Ignore a delayed close from the previous session. We drain
                // the queue before ShowKeyboard, then accept close once the new
                // keyboard has opened (or the startup grace has elapsed).
                const bool startup_grace_elapsed =
                    GetTickCount64() - wait_started >= 250;
                if (keyboard_opened_seen || startup_grace_elapsed)
                {
                    overlay->HideKeyboard();
                    return KeyboardResult::Cancelled;
                }
            }
        }

        Sleep(8);
    }
}

}

int main()
{
    g_input = GetStdHandle(STD_INPUT_HANDLE);
    g_output = GetStdHandle(STD_OUTPUT_HANDLE);
    if (g_input == INVALID_HANDLE_VALUE || g_output == INVALID_HANDLE_VALUE ||
        g_input == nullptr || g_output == nullptr)
    {
        return 2;
    }

    // This is a separate VRApplication_Overlay process. Tri_Player itself stays
    // entirely on OpenXR, avoiding the unsupported in-process OpenVR/OpenXR mix.
    vr::EVRInitError init_error = vr::VRInitError_None;
    vr::IVRSystem* system = vr::VR_Init(&init_error, vr::VRApplication_Overlay);
    if (!system)
    {
        const char* description = vr::VR_GetVRInitErrorAsEnglishDescription(init_error);
        write_response(kResponseError, description ? description : "OpenVR initialization failed.");
        return 3;
    }

    vr::IVROverlay* overlay = vr::VROverlay();
    if (!overlay)
    {
        write_response(kResponseError, "SteamVR did not provide the IVROverlay interface.");
        vr::VR_Shutdown();
        return 4;
    }

    vr::VROverlayHandle_t drag_handle = vr::k_ulOverlayHandleInvalid;
    vr::VROverlayHandle_t visual_drag_handle = vr::k_ulOverlayHandleInvalid;
    const bool drag_handle_created = create_drag_handle(overlay, drag_handle);
    const bool visual_drag_handle_created = drag_handle_created &&
        create_drag_handle_visual(overlay, visual_drag_handle);

    if (!write_response(kResponseReady, drag_handle_created ? std::string{} :
        std::string("The keyboard grab-bar overlay could not be created.")))
    {
        if (visual_drag_handle != vr::k_ulOverlayHandleInvalid)
        {
            overlay->DestroyOverlay(visual_drag_handle);
        }
        if (drag_handle != vr::k_ulOverlayHandleInvalid)
        {
            overlay->DestroyOverlay(drag_handle);
        }
        vr::VR_Shutdown();
        return 5;
    }

    // Keep event correlation unique enough to avoid matching keyboard events
    // produced by another OpenVR client in the same SteamVR session.
    uint64_t next_request_id =
        (static_cast<uint64_t>(GetCurrentProcessId()) << 32) ^ GetTickCount64();
    if (next_request_id == 0) next_request_id = 1;
    for (;;)
    {
        uint32_t has_anchor = 0;
        if (!read_all(&has_anchor, sizeof(has_anchor)))
        {
            break;
        }
        if (has_anchor > 1u)
        {
            break;
        }

        steamvr_keyboard::KeyboardAnchor anchor{};
        if (has_anchor != 0 && !read_all(&anchor, sizeof(anchor)))
        {
            break;
        }

        uint32_t multiline_value = 0;
        uint32_t password_value = 0;
        uint32_t selection_start = 0;
        uint32_t selection_end = 0;
        if (!read_all(&multiline_value, sizeof(multiline_value)) ||
            !read_all(&password_value, sizeof(password_value)) ||
            !read_all(&selection_start, sizeof(selection_start)) ||
            !read_all(&selection_end, sizeof(selection_end)) ||
            multiline_value > 1u || password_value > 1u)
        {
            break;
        }

        uint32_t request_size = 0;
        if (!read_all(&request_size, sizeof(request_size)))
        {
            break;
        }
        if (request_size > kMaxRequestBytes)
        {
            break;
        }

        std::string initial_text(request_size, '\0');
        if (!read_all(initial_text.data(), request_size))
        {
            break;
        }

        selection_start = std::min<std::uint32_t>(selection_start,
            static_cast<std::uint32_t>(initial_text.size()));
        selection_end = std::min<std::uint32_t>(selection_end,
            static_cast<std::uint32_t>(initial_text.size()));
        const uint64_t request_id = next_request_id++;
        drain_pending_events(system);
        const vr::EVROverlayError show_error = overlay->ShowKeyboard(
            password_value != 0 ? vr::k_EGamepadTextInputModePassword
                                : vr::k_EGamepadTextInputModeNormal,
            multiline_value != 0 ? vr::k_EGamepadTextInputLineModeMultipleLines
                                 : vr::k_EGamepadTextInputLineModeSingleLine,
            // Non-modal is required so the adjacent drag handle can receive
            // controller mouse events while the system keyboard remains open.
            vr::KeyboardFlag_Minimal,
            "Search or enter URL",
            kMaxKeyboardChars,
            initial_text.c_str(),
            request_id);

        if (show_error != vr::VROverlayError_None)
        {
            const char* error_name = overlay->GetOverlayErrorNameFromEnum(show_error);
            if (!write_response(kResponseError,
                error_name ? error_name : "SteamVR rejected ShowKeyboard."))
            {
                break;
            }
            continue;
        }

        vr::HmdMatrix34_t keyboard_transform{};
        bool have_keyboard_transform = false;
        if (has_anchor != 0)
        {
            have_keyboard_transform = build_keyboard_transform(
                system, anchor, keyboard_transform);
            if (have_keyboard_transform)
            {
                // Set the transform after ShowKeyboard so it applies to the
                // active keyboard, not just the next keyboard instance.
                overlay->SetKeyboardTransformAbsolute(
                    vr::TrackingUniverseStanding, &keyboard_transform);
                const bool input_handle_shown =
                    drag_handle != vr::k_ulOverlayHandleInvalid &&
                    place_drag_handle(overlay, drag_handle, keyboard_transform, true);
                const bool visual_handle_shown = visual_drag_handle_created &&
                    place_drag_handle_visual(overlay, visual_drag_handle,
                                             keyboard_transform, true);
                if (!input_handle_shown || !visual_handle_shown)
                {
                    write_response(kResponseWarning,
                        "The SteamVR keyboard opened, but one of the grab-bar overlays could not be shown; movement may use the fallback grip.");
                }
            }
            else
            {
                write_response(kResponseWarning,
                    "The SteamVR keyboard opened, but the Browser pose could not be converted to SteamVR tracking space; the grab bar was not positioned.");
            }
        }
        else
        {
            write_response(kResponseWarning,
                "The SteamVR keyboard opened without a Browser pose; the grab bar cannot be aligned to the Browser.");
        }

        std::string entered_text;
        std::size_t entered_caret_utf8_bytes = 0;
        const KeyboardResult result = wait_for_keyboard(
            system, overlay, drag_handle, visual_drag_handle, keyboard_transform,
            initial_text, selection_start, selection_end,
            multiline_value != 0, entered_text, entered_caret_utf8_bytes);
        if (visual_drag_handle != vr::k_ulOverlayHandleInvalid)
        {
            overlay->HideOverlay(visual_drag_handle);
        }
        if (drag_handle != vr::k_ulOverlayHandleInvalid)
        {
            overlay->HideOverlay(drag_handle);
        }
        if (result == KeyboardResult::Shutdown)
        {
            break;
        }
        if (result == KeyboardResult::Accepted)
        {
            if (!write_text_state_response(kResponseAccepted, entered_text,
                                           entered_caret_utf8_bytes))
            {
                break;
            }
        }
        else if (!write_response(kResponseCancelled))
        {
            break;
        }
    }

    if (visual_drag_handle != vr::k_ulOverlayHandleInvalid)
    {
        overlay->DestroyOverlay(visual_drag_handle);
    }
    if (drag_handle != vr::k_ulOverlayHandleInvalid)
    {
        overlay->DestroyOverlay(drag_handle);
    }
    vr::VR_Shutdown();
    return 0;
}
