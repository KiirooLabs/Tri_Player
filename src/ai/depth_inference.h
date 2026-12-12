/*
 * ai/depth_inference.h - Out-of-process Depth Anything V2 service state.
 *
 * The isolated Python service keeps the Small model resident only while the
 * Depth feature is enabled. Image inference requests are queued independently
 * from the render thread and the process is terminated when the feature is off.
 */
#ifndef TRI_PLAYER_DEPTH_INFERENCE_H
#define TRI_PLAYER_DEPTH_INFERENCE_H

#include <filesystem>
#include <string>

struct DepthInferenceSnapshot
{

    bool enabled = false;
    bool model_loading = false;
    bool model_ready = false;
    bool running = false;
    bool completed = false;
    bool failed = false;
    int exit_code = -1;
    std::string message;
    std::filesystem::path input_path;
    std::filesystem::path output_path;
    std::filesystem::path log_path;
};

bool depth_inference_set_enabled(bool enabled);
bool depth_inference_is_enabled(void);
bool depth_inference_request(const std::filesystem::path& input_path,
                             unsigned int source_width = 0,
                             unsigned int source_height = 0);
bool depth_inference_start(const std::filesystem::path& input_path);
DepthInferenceSnapshot depth_inference_get_snapshot(void);
void depth_inference_shutdown(void) noexcept;

#endif
