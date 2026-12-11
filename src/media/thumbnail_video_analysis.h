/*
 * media/thumbnail_video_analysis.h - Pixel-based stereo and projection analysis.
 *
 * DESIGN / ROLE IN VIDEO FORMAT DETECTION
 * ---------------------------------------
 * This module performs CPU-side analysis of decoded image pixels. It does not
 * depend on filenames, filesystem access, libmpv, OpenGL, or UI state. Callers
 * provide an RGBA image and receive visual evidence that can be combined with
 * decoder metadata, frame dimensions, filename hints, and evidence from other
 * frames by the video-format detection code.
 *
 * IMAGE INPUT CONTRACT
 * --------------------
 * Pixel-taking functions expect tightly packed, row-major 8-bit RGBA data with
 * `width * height * 4` bytes. There is no row-stride parameter. RGB contributes
 * to the calculated luma; alpha is ignored. Invalid pointers, unsafe dimensions,
 * or images that are too small produce a false/invalid or insufficient-detail
 * result rather than a usable classification.
 *
 * STEREO LAYOUT EVIDENCE
 * ---------------------
 * ThumbnailStereoHint describes whether image detail appears to repeat across
 * a candidate Side-by-side or Top-bottom split. The analyzer samples local image
 * patches on both sides of each split and searches for similar patches nearby.
 * ThumbnailAxisSimilarity reports the average best correlation, the number of
 * usable samples, and the number of sufficiently strong, distinctive matches.
 * The final hint is SideBySideLike, TopBottomLike, NoClearMatch, Ambiguous, or
 * InsufficientDetail. These are visual similarity results, not decoder tags.
 *
 * PROJECTION EVIDENCE
 * -------------------
 * ThumbnailProjectionEvidence records measurements for one image region:
 * - wrap_score and wrap_gradient_ratio describe continuity at the left/right
 *   image boundary, which can support an equirectangular 360-degree interpretation.
 * - fisheye_circle_score measures how often samples around a circular boundary
 *   are dark; center_detail and mask counts provide additional context.
 * - content_active_tiles and content_active_regions indicate whether enough
 *   non-uniform image content is present to make those measurements meaningful.
 * - wrap_samples, wrap_matches, mask_samples, and mask_dark_samples expose the
 *   sample counts behind the scores. valid indicates that the region was analyzed.
 *
 * ThumbnailProjectionHint classifies the evidence as Equirectangular360Like,
 * FisheyeLike, No360WrapEvidence, Ambiguous, or InsufficientDetail. The analysis
 * is run for the complete frame and, when large enough, for candidate left/right
 * and top/bottom eye regions. ThumbnailVideoAnalysis keeps those results separate
 * so callers can use the evidence for the stereo layout they have selected.
 *
 * FRAME FINGERPRINTS
 * ------------------
 * ThumbnailVideoFrameFingerprint stores a 32-by-18 grid of luma samples from an
 * RGBA frame. thumbnail_video_make_frame_fingerprint() creates this compact
 * representation; thumbnail_video_compare_frame_fingerprints() compares two
 * fingerprints and reports their mean absolute luma difference, the fraction of
 * changed samples, and whether the change is significant. This is intended to
 * distinguish new visual content from repeated or nearly identical frames when
 * accumulating multi-frame evidence.
 *
 * ANALYSIS API
 * ------------
 * thumbnail_video_analyze_rgba(pixels, width, height)
 *   Calculates image luma, per-eye aspect ratios, stereo patch similarity, and
 *   projection evidence for Mono, Side-by-side, and Top-bottom image regions.
 *   Returns an invalid result when the input cannot be analyzed safely.
 *
 * thumbnail_video_projection_content_sufficient(evidence)
 *   Reports whether a projection result contains enough active image tiles and
 *   regions to be considered for classification. This rejects low-content frames
 *   such as mostly black images or title cards from contributing projection votes.
 *
 * thumbnail_stereo_hint_name() / thumbnail_projection_hint_name()
 *   Return stable text labels for the corresponding hint values, for diagnostics.
 *
 * INTERPRETING RESULTS
 * -------------------
 * All layout and projection values in this module are heuristic visual evidence.
 * A No360WrapEvidence result means that 360-degree edge continuity was not found;
 * it does not prove that a video is Perspective. Fisheye-like dark borders and
 * repeated image detail can also occur in unrelated content. Ambiguous or
 * insufficient-detail results should not be forced into a format. Prefer combining
 * reliable visual evidence with decoder metadata, per-eye geometry, explicit user
 * choices, and consensus across distinct frames. Explicit filename hints and
 * manual selections are handled by the caller, not by this pixel-analysis module.
 */
#ifndef TRI_PLAYER_THUMBNAIL_VIDEO_ANALYSIS_H
#define TRI_PLAYER_THUMBNAIL_VIDEO_ANALYSIS_H

#include <array>
#include <cstdint>

enum class ThumbnailStereoHint
{

    InsufficientDetail = 0,
    NoClearMatch,
    SideBySideLike,
    TopBottomLike,
    Ambiguous,
};

enum class ThumbnailProjectionHint
{

    InsufficientDetail = 0,
    No360WrapEvidence,
    Equirectangular360Like,
    FisheyeLike,
    Ambiguous,
};

struct ThumbnailAxisSimilarity
{

    float score = 0.0f;

    unsigned int samples = 0;
    unsigned int matches = 0;
};

struct ThumbnailProjectionEvidence
{

    float wrap_score = 0.0f;
    float wrap_gradient_ratio = 0.0f;
    float fisheye_circle_score = 0.0f;
    float center_detail = 0.0f;

    unsigned int content_active_tiles = 0;
    unsigned int content_active_regions = 0;
    unsigned int wrap_samples = 0;
    unsigned int wrap_matches = 0;
    unsigned int mask_samples = 0;
    unsigned int mask_dark_samples = 0;

    ThumbnailProjectionHint hint = ThumbnailProjectionHint::InsufficientDetail;

    bool valid = false;
};


constexpr unsigned int kThumbnailVideoFingerprintWidth = 32;
constexpr unsigned int kThumbnailVideoFingerprintHeight = 18;

struct ThumbnailVideoFrameFingerprint
{

    std::array<std::uint8_t, kThumbnailVideoFingerprintWidth * kThumbnailVideoFingerprintHeight> luma = {};

    bool valid = false;
};

struct ThumbnailVideoFrameDifference
{

    float mean_absolute_difference = 0.0f;
    float changed_fraction = 0.0f;

    bool significant = false;
};

struct ThumbnailVideoAnalysis
{

    ThumbnailAxisSimilarity side_by_side;
    ThumbnailAxisSimilarity top_bottom;
    ThumbnailProjectionEvidence mono_projection;
    ThumbnailProjectionEvidence side_by_side_projection;
    ThumbnailProjectionEvidence top_bottom_projection;

    float mean_gradient = 0.0f;
    float side_by_side_eye_aspect = 0.0f;
    float top_bottom_eye_aspect = 0.0f;

    ThumbnailStereoHint hint = ThumbnailStereoHint::InsufficientDetail;
    
    bool valid = false;
};


bool thumbnail_video_make_frame_fingerprint(const std::uint8_t* pixels,
                                             unsigned int width,
                                             unsigned int height,
                                             ThumbnailVideoFrameFingerprint* result);
ThumbnailVideoFrameDifference thumbnail_video_compare_frame_fingerprints(
    const ThumbnailVideoFrameFingerprint& previous,
    const ThumbnailVideoFrameFingerprint& current);

ThumbnailVideoAnalysis thumbnail_video_analyze_rgba(const std::uint8_t* pixels,
                                                     unsigned int width,
                                                     unsigned int height);
bool thumbnail_video_projection_content_sufficient(const ThumbnailProjectionEvidence& evidence);
const char* thumbnail_stereo_hint_name(ThumbnailStereoHint hint);
const char* thumbnail_projection_hint_name(ThumbnailProjectionHint hint);

#endif
