/*
 * browser/steamvr_keyboard_client.h - IPC client for the separate SteamVR/OpenVR keyboard helper.
 *
 * DESIGN / WHY THIS IS A SEPARATE PROCESS
 * --------------------------------------
 * The main Tri_Player headset renderer uses OpenXR. SteamVR's system keyboard is
 * exposed through the OpenVR path, so initializing both runtimes in the main app
 * would couple two tracking/runtime lifecycles in one process. The helper process
 * owns OpenVR keyboard integration; this client sends requests and receives text
 * asynchronously so the Browser UI never waits for SteamVR to open its keyboard.
 *
 * KeyboardAnchor
 *   Captures the Browser quad pose and headset pose at the time the address/input
 *   field is selected. The helper uses the panel-to-head relationship to place the
 *   OpenVR keyboard consistently without assuming OpenXR and OpenVR share the same
 *   tracking-space origin. The struct is a packed 14-float IPC payload; keep field
 *   order and static_assert size synchronized with the helper's message format.
 *
 * PUBLIC FUNCTIONS
 * ----------------
 * request(initial_text, anchor, multiline, password, selection_start_utf8,
 * selection_end_utf8)
 *   Queues an asynchronous keyboard request. anchor may be null when no valid
 *   tracked Browser pose is available. Multiline/password flags control the input
 *   mode. Selection indices are UTF-8 byte offsets; 0xFFFFFFFF means no explicit
 *   selection/caret value was supplied.
 *
 * take_update(text, caret_utf8_bytes)
 *   Retrieves the newest in-progress text update so the Browser address/input field
 *   can mirror typing before the user presses Done.
 *
 * take_result(text, caret_utf8_bytes)
 *   Retrieves one completed entry. A returned empty string is meaningful: it can
 *   mean the user intentionally cleared the field and pressed Done.
 *
 * take_error(error)
 *   Retrieves one helper/runtime error that should be surfaced to the user/log.
 *
 * take_warning(warning)
 *   Retrieves a non-fatal warning without treating the current keyboard target as
 *   cancelled. Keep warnings distinct from errors/results.
 *
 * shutdown()
 *   Stops the helper process and the IPC worker during application teardown.
 *
 * IMPORTANT CONTRACTS
 * -------------------
 * - Calls queue/read IPC state; they do not synchronously show the SteamVR keyboard.
 * - Drain updates/results/errors from the app's normal UI update path.
 * - Keep the 14-float KeyboardAnchor layout synchronized with the helper executable.
 * - All text caret/selection positions at this boundary are UTF-8 byte offsets.
 */
#ifndef TRI_PLAYER_STEAMVR_KEYBOARD_CLIENT_H
#define TRI_PLAYER_STEAMVR_KEYBOARD_CLIENT_H

#include <cstdint>
#include <string>

namespace steamvr_keyboard
{

struct KeyboardAnchor
{
    float panel_position[3];
    float panel_orientation_xyzw[4];
    float head_position[3];
    float head_orientation_xyzw[4];
    float panel_scale = 1.0f;
};
static_assert(sizeof(KeyboardAnchor) == sizeof(float) * 15,
              "KeyboardAnchor must remain a tightly packed IPC payload");


bool request(const std::string& initial_text,
             const KeyboardAnchor* anchor = nullptr,
             bool multiline = false,
             bool password = false,
             std::uint32_t selection_start_utf8 = 0xFFFFFFFFu,
             std::uint32_t selection_end_utf8 = 0xFFFFFFFFu);

bool take_update(std::string& text, std::uint32_t* caret_utf8_bytes = nullptr);
bool take_result(std::string& text, std::uint32_t* caret_utf8_bytes = nullptr);
bool take_error(std::string& error);
bool take_warning(std::string& warning);
void shutdown();
}

#endif
