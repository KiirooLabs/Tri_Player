#ifndef TRI_PLAYER_STEAMVR_KEYBOARD_CLIENT_H
#define TRI_PLAYER_STEAMVR_KEYBOARD_CLIENT_H

#include <cstdint>
#include <string>

namespace steamvr_keyboard
{
// Spatial information captured from the OpenXR Browser quad at the moment the
// user clicks its address field. The helper uses the head-relative transform to
// place the OpenVR keyboard in the same world-space plane without mixing the
// OpenXR and OpenVR tracking-space origins.
struct KeyboardAnchor
{
    float panel_position[3];
    float panel_orientation_xyzw[4];
    float head_position[3];
    float head_orientation_xyzw[4];
};
static_assert(sizeof(KeyboardAnchor) == sizeof(float) * 14,
              "KeyboardAnchor must remain a tightly packed IPC payload");

// Queue a request for the separate OpenVR helper. The request is asynchronous;
// the UI thread never waits for SteamVR to open or close the keyboard.
// anchor may be null when no tracked Browser pose is available.
bool request(const std::string& initial_text,
             const KeyboardAnchor* anchor = nullptr,
             bool multiline = false,
             bool password = false,
             std::uint32_t selection_start_utf8 = 0xFFFFFFFFu,
             std::uint32_t selection_end_utf8 = 0xFFFFFFFFu);

// Returns the most recent in-progress keyboard text, if available.
// This lets the VR address field mirror the SteamVR keyboard while typing.
bool take_update(std::string& text, std::uint32_t* caret_utf8_bytes = nullptr);

// Returns one completed keyboard entry, if available. A completed empty string
// is valid and means the user pressed Done after clearing the field.
bool take_result(std::string& text, std::uint32_t* caret_utf8_bytes = nullptr);

// Returns one helper/runtime error, if available.
bool take_error(std::string& error);

// Returns a non-fatal helper/UI warning without cancelling the active keyboard target.
bool take_warning(std::string& warning);

// Stops the helper process and its worker thread during application shutdown.
void shutdown();
}

#endif
