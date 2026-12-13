/*
 * media/thumbnail_video_analysis.cpp - CPU-side stereo, projection, and frame analysis.
 *
 * Converts tightly packed RGBA input into a grayscale luma image, then measures
 * visual evidence that can help the video-format detector distinguish mono,
 * Side-by-side, Top-bottom, equirectangular, and fisheye-like content. It is a
 * heuristic analyzer only: it does not read files, query libmpv, inspect
 * filenames, access OpenGL, or choose the final application video format.
 *
 * STEREO MATCHING
 * ---------------
 * Candidate eye regions are sampled on a grid of image patches. Normalized
 * correlation searches nearby pixels in the opposite half of a candidate split;
 * match strength and uniqueness are accumulated separately for vertical and
 * horizontal splits so repeated texture does not automatically count as a
 * convincing stereo pair.
 *
 * PROJECTION AND FRAME EVIDENCE
 * ----------------------------
 * Projection measurements use edge continuity and circular-boundary/content
 * evidence to identify possible 360-degree layouts while rejecting regions
 * without enough active image detail. Compact luma fingerprints let callers
 * compare distinct frames and avoid treating repeated or nearly identical
 * images as independent evidence. All returned scores remain hints for the
 * caller to combine with metadata, explicit filename hints, and user choices.
 *
 * The public input, result, and validity contracts are documented in
 * thumbnail_video_analysis.h. Invalid dimensions or insufficient image detail
 * must remain non-classifying evidence rather than being promoted to a format.
 */

#include "media/thumbnail_video_analysis.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace
{

    constexpr int kPatchRadius = 3;
    constexpr int kSearchRadius = 6;
    constexpr int kGridColumns = 7;
    constexpr int kGridRows = 5;

    constexpr unsigned int kMinimumSamples = 8;

    constexpr float kMinimumPatchVariance = 49.0f * 16.0f;
    constexpr float kMinimumMatchCorrelation = 0.68f;

    constexpr double kMinimumMatchUniqueness = 0.04;

    constexpr float kMinimumMeanGradient = 2.0f;
    constexpr float kMinimumScoreLead = 0.08f;

    constexpr unsigned int kMinimumProjectionContentTiles = 8;
    constexpr unsigned int kMinimumProjectionContentRegions = 4;

    struct PatchStatistics
    {

        double values[49] = {};
        double sum = 0.0;
        double sum_squared = 0.0;
    };

    float pixel_luma(const std::vector<std::uint8_t>& gray, unsigned int width, int x, int y)
    {

        return static_cast<float>(gray[static_cast<std::size_t>(y) * width + static_cast<unsigned int>(x)]);
    }

    PatchStatistics patch_statistics(const std::vector<std::uint8_t>& gray,
                                     unsigned int width, int center_x, int center_y)
    {

        PatchStatistics stats;
        std::size_t index = 0;

        for (int y = -kPatchRadius; y <= kPatchRadius; ++y)
        {

            for (int x = -kPatchRadius; x <= kPatchRadius; ++x)
            {

                const double value = pixel_luma(gray, width, center_x + x, center_y + y);

                stats.values[index++] = value;
                stats.sum += value;
                stats.sum_squared += value * value;
            }
        }

        return stats;
    }

    double normalized_correlation(const std::vector<std::uint8_t>& gray, unsigned int width,
                                  int target_x, int target_y, const PatchStatistics& source_stats)
    {

        constexpr double sample_count = 49.0;

        double target_sum = 0.0;
        double target_sum_squared = 0.0;
        double cross_sum = 0.0;

        std::size_t index = 0;

        for (int y = -kPatchRadius; y <= kPatchRadius; ++y)
        {

            for (int x = -kPatchRadius; x <= kPatchRadius; ++x)
            {

                const double source = source_stats.values[index++];
                const double target = pixel_luma(gray, width, target_x + x, target_y + y);

                target_sum += target;
                target_sum_squared += target * target;
                cross_sum += source * target;
            }
        }

        const double source_variance = source_stats.sum_squared -
            source_stats.sum * source_stats.sum / sample_count;
        const double target_variance = target_sum_squared - target_sum * target_sum / sample_count;
        if (source_variance < kMinimumPatchVariance || target_variance < kMinimumPatchVariance)
        {

            return -1.0;
        }

        const double covariance = cross_sum - source_stats.sum * target_sum / sample_count;
        return std::clamp(covariance / std::sqrt(source_variance * target_variance), -1.0, 1.0);
    }

    ThumbnailAxisSimilarity analyze_axis_direction(const std::vector<std::uint8_t>& gray,
                                                   unsigned int width, unsigned int height,
                                                   bool vertical_split, bool source_second_half)
    {

        ThumbnailAxisSimilarity result;

        const int half_width = static_cast<int>(width / 2);
        const int half_height = static_cast<int>(height / 2);
        const int split_span = vertical_split ? half_width : half_height;
        const int source_span = split_span;
        const int orthogonal_span = vertical_split ? static_cast<int>(height) : static_cast<int>(width);
        const int margin = kPatchRadius + kSearchRadius + 1;

        if (source_span <= margin * 2 || orthogonal_span <= margin * 2)
        {

            return result;
        }

        const int source_min = margin;
        const int source_max = source_span - margin - 1;
        const int orthogonal_min = margin;
        const int orthogonal_max = orthogonal_span - margin - 1;

        double score_sum = 0.0;

        for (int row = 0; row < kGridRows; ++row)
        {

            const int orthogonal = orthogonal_min +
                (orthogonal_max - orthogonal_min) * row / (kGridRows - 1);

            for (int column = 0; column < kGridColumns; ++column)
            {

                const int source = source_min +
                    (source_max - source_min) * column / (kGridColumns - 1);
                const int source_coordinate = source + (source_second_half ? split_span : 0);
                const int source_x = vertical_split ? source_coordinate : orthogonal;
                const int source_y = vertical_split ? orthogonal : source_coordinate;
                const PatchStatistics source_stats =
                    patch_statistics(gray, width, source_x, source_y);
                const double source_variance = source_stats.sum_squared -
                    source_stats.sum * source_stats.sum / 49.0;
                if (source_variance < kMinimumPatchVariance)
                {

                    continue;
                }

                double correlations[(kSearchRadius * 2 + 1) * (kSearchRadius * 2 + 1)] = {};
                double best_correlation = -1.0;

                int best_offset_x = 0;
                int best_offset_y = 0;
                int correlation_index = 0;

                for (int offset_y = -kSearchRadius; offset_y <= kSearchRadius; ++offset_y)
                {

                    for (int offset_x = -kSearchRadius; offset_x <= kSearchRadius; ++offset_x)
                    {

                        const int target_x = vertical_split
                            ? source + (source_second_half ? 0 : split_span) + offset_x
                            : source_x + offset_x;
                        const int target_y = vertical_split
                            ? source_y + offset_y
                            : source + (source_second_half ? 0 : split_span) + offset_y;
                        const double correlation = normalized_correlation(
                            gray, width, target_x, target_y, source_stats);
                        correlations[correlation_index++] = correlation;
                        if (correlation > best_correlation)
                        {

                            best_correlation = correlation;
                            best_offset_x = offset_x;
                            best_offset_y = offset_y;
                        }
                    }
                }

                if (best_correlation < 0.0)
                {

                    continue;
                }

                double second_best_correlation = -1.0;
                correlation_index = 0;

                for (int offset_y = -kSearchRadius; offset_y <= kSearchRadius; ++offset_y)
                {

                    for (int offset_x = -kSearchRadius; offset_x <= kSearchRadius; ++offset_x)
                    {

                        const bool near_best = std::abs(offset_x - best_offset_x) <= 2 &&
                                               std::abs(offset_y - best_offset_y) <= 2;
                        if (!near_best)
                        {

                            second_best_correlation = std::max(
                                second_best_correlation, correlations[correlation_index]);
                        }

                        ++correlation_index;
                    }
                }

                ++result.samples;
                score_sum += best_correlation;

                if (best_correlation >= kMinimumMatchCorrelation &&
                    best_correlation - second_best_correlation >= kMinimumMatchUniqueness)
                {

                    ++result.matches;
                }
            }
        }

        if (result.samples > 0)
        {

            result.score = static_cast<float>(score_sum / result.samples);
        }

        return result;
    }

    ThumbnailAxisSimilarity analyze_axis(const std::vector<std::uint8_t>& gray,
                                         unsigned int width, unsigned int height,
                                         bool vertical_split)
    {

        const ThumbnailAxisSimilarity first_half =
            analyze_axis_direction(gray, width, height, vertical_split, false);
        const ThumbnailAxisSimilarity second_half =
            analyze_axis_direction(gray, width, height, vertical_split, true);

        ThumbnailAxisSimilarity result;

        result.samples = first_half.samples + second_half.samples;
        result.matches = first_half.matches + second_half.matches;

        if (result.samples > 0)
        {

            result.score = (first_half.score * first_half.samples +
                            second_half.score * second_half.samples) / result.samples;
        }

        return result;
    }

    float calculate_mean_gradient(const std::vector<std::uint8_t>& gray,
                                  unsigned int width, unsigned int height)
    {

        if (width < 2 || height < 2)
        {

            return 0.0f;
        }

        double total = 0.0;

        std::size_t count = 0;

        for (unsigned int y = 0; y < height; ++y)
        {

            for (unsigned int x = 0; x < width; ++x)
            {

                const std::size_t index = static_cast<std::size_t>(y) * width + x;
                if (x + 1 < width)
                {

                    total += std::abs(static_cast<int>(gray[index]) -
                                      static_cast<int>(gray[index + 1]));
                    ++count;
                }
                if (y + 1 < height)
                {

                    total += std::abs(static_cast<int>(gray[index]) -
                                      static_cast<int>(gray[index + width]));
                    ++count;
                }
            }
        }

        return count > 0 ? static_cast<float>(total / count) : 0.0f;
    }

    float clamp_unit(float value)
    {

        return std::clamp(value, 0.0f, 1.0f);
    }

    float calculate_center_detail(const std::vector<std::uint8_t>& gray,
                                  unsigned int width, int x0, int y0,
                                  int crop_width, int crop_height)
    {

        const int left = x0 + crop_width * 3 / 10;
        const int right = x0 + crop_width * 7 / 10;
        const int top = y0 + crop_height * 3 / 10;
        const int bottom = y0 + crop_height * 7 / 10;

        if (right - left < 2 || bottom - top < 2)
        {

            return 0.0f;
        }

        double gradient_sum = 0.0;
        std::size_t gradient_count = 0;
        for (int y = top; y < bottom; ++y)
        {

            for (int x = left; x < right; ++x)
            {

                const float value = pixel_luma(gray, width, x, y);

                gradient_sum += std::abs(value - pixel_luma(gray, width, x + 1, y));
                gradient_sum += std::abs(value - pixel_luma(gray, width, x, y + 1));
                gradient_count += 2;
            }
        }

        return gradient_count > 0
            ? static_cast<float>(gradient_sum / gradient_count)
            : 0.0f;
    }

    struct ProjectionContentActivity
    {

        unsigned int active_tiles = 0;
        unsigned int active_regions = 0;
    };

    ProjectionContentActivity calculate_projection_content_activity(
        const std::vector<std::uint8_t>& gray, unsigned int width,
        int x0, int y0, int crop_width, int crop_height)
    {

        ProjectionContentActivity result;
        constexpr int tile_columns = 8;
        constexpr int tile_rows = 8;
        bool active_regions[3][3] = {};

        for (int row = 0; row < tile_rows; ++row)
        {

            const int tile_y0 = y0 + crop_height * row / tile_rows;
            const int tile_y1 = y0 + crop_height * (row + 1) / tile_rows;

            for (int column = 0; column < tile_columns; ++column)
            {

                const int tile_x0 = x0 + crop_width * column / tile_columns;
                const int tile_x1 = x0 + crop_width * (column + 1) / tile_columns;

                double luma_sum = 0.0;
                double luma_squared_sum = 0.0;
                double gradient_sum = 0.0;

                std::size_t pixel_count = 0;
                std::size_t gradient_count = 0;

                for (int y = tile_y0; y < tile_y1; ++y)
                {

                    for (int x = tile_x0; x < tile_x1; ++x)
                    {

                        const double value = pixel_luma(gray, width, x, y);

                        luma_sum += value;
                        luma_squared_sum += value * value;
                        ++pixel_count;
                        
                        if (x + 1 < tile_x1)
                        {

                            gradient_sum += std::abs(value - pixel_luma(gray, width, x + 1, y));
                            ++gradient_count;
                        }
                        if (y + 1 < tile_y1)
                        {

                            gradient_sum += std::abs(value - pixel_luma(gray, width, x, y + 1));
                            ++gradient_count;
                        }
                    }
                }

                if (pixel_count < 4 || gradient_count == 0)
                {

                    continue;
                }

                const double mean = luma_sum / pixel_count;
                const double variance = std::max(
                    0.0, luma_squared_sum / pixel_count - mean * mean);
                const double standard_deviation = std::sqrt(variance);
                const double mean_gradient = gradient_sum / gradient_count;
                if (standard_deviation >= 7.0 && mean_gradient >= 1.5)
                {

                    ++result.active_tiles;
                    active_regions[row * 3 / tile_rows][column * 3 / tile_columns] = true;
                }
            }
        }

        for (int row = 0; row < 3; ++row)
        {

            for (int column = 0; column < 3; ++column)
            {

                if (active_regions[row][column])
                {

                    ++result.active_regions;
                }
            }
        }

        return result;
    }

    ThumbnailProjectionEvidence analyze_projection_crop(const std::vector<std::uint8_t>& gray,
                                                          unsigned int full_width,
                                                          int x0, int y0,
                                                          int crop_width, int crop_height)
    {

        ThumbnailProjectionEvidence result;
        if (crop_width < 32 || crop_height < 24 || x0 < 0 || y0 < 0 ||
            x0 + crop_width > static_cast<int>(full_width))
        {

            return result;
        }

        result.valid = true;
        result.center_detail = calculate_center_detail(
            gray, full_width, x0, y0, crop_width, crop_height);
        const ProjectionContentActivity content = calculate_projection_content_activity(
            gray, full_width, x0, y0, crop_width, crop_height);
        result.content_active_tiles = content.active_tiles;
        result.content_active_regions = content.active_regions;

        const int first_row = y0 + crop_height / 10;
        const int last_row = y0 + crop_height * 9 / 10;
        const int row_step = std::max(1, crop_height / 48);
        double residual_sum = 0.0;
        double wrap_score_sum = 0.0;

        for (int y = first_row; y < last_row; y += row_step)
        {

            const float first = pixel_luma(gray, full_width, x0, y);
            const float second = pixel_luma(gray, full_width, x0 + 1, y);
            const float penultimate = pixel_luma(gray, full_width, x0 + crop_width - 2, y);
            const float last = pixel_luma(gray, full_width, x0 + crop_width - 1, y);
            const float entering_gradient = second - first;
            const float seam_gradient = first - last;
            const float leaving_gradient = last - penultimate;
            const float edge_detail = std::abs(entering_gradient) +
                                      std::abs(leaving_gradient);
            if (edge_detail < 3.0f)
            {

                continue;
            }

            const float expected_seam_gradient =
                (entering_gradient + leaving_gradient) * 0.5f;
            const float denominator = edge_detail + 4.0f;
            const float normalized_residual =
                std::abs(seam_gradient - expected_seam_gradient) / denominator;
            const bool direction_consistent =
                (std::abs(seam_gradient) < 2.0f || expected_seam_gradient == 0.0f ||
                 std::signbit(seam_gradient) == std::signbit(expected_seam_gradient));
            const float row_score = direction_consistent
                ? clamp_unit(1.0f - normalized_residual / 0.85f)
                : 0.0f;

            ++result.wrap_samples;
            residual_sum += normalized_residual;
            wrap_score_sum += row_score;
            if (row_score >= 0.52f)
            {

                ++result.wrap_matches;
            }
        }

        if (result.wrap_samples > 0)
        {

            result.wrap_score = static_cast<float>(wrap_score_sum / result.wrap_samples);
            result.wrap_gradient_ratio = static_cast<float>(residual_sum / result.wrap_samples);
        }

        const int center_x = x0 + crop_width / 2;
        const int center_y = y0 + crop_height / 2;
        const float radius = 0.52f * std::min(crop_width, crop_height);
        constexpr int ring_points = 16;
        for (int point = 0; point < ring_points; ++point)
        {

            const double angle = 6.28318530717958647692 * point / ring_points;
            const int sample_x = center_x + static_cast<int>(std::lround(radius * std::cos(angle)));
            const int sample_y = center_y + static_cast<int>(std::lround(radius * std::sin(angle)));
            if (sample_x < x0 + 1 || sample_x >= x0 + crop_width - 1 ||
                sample_y < y0 + 1 || sample_y >= y0 + crop_height - 1)
            {

                continue;
            }

            double neighborhood_sum = 0.0;
            for (int offset_y = -1; offset_y <= 1; ++offset_y)
            {

                for (int offset_x = -1; offset_x <= 1; ++offset_x)
                {

                    neighborhood_sum += pixel_luma(
                        gray, full_width, sample_x + offset_x, sample_y + offset_y);
                }
            }

            ++result.mask_samples;
            if (neighborhood_sum / 9.0 <= 24.0)
            {

                ++result.mask_dark_samples;
            }
        }

        if (result.mask_samples > 0)
        {

            result.fisheye_circle_score =
                static_cast<float>(result.mask_dark_samples) / result.mask_samples;
        }

        const float wrap_match_ratio = result.wrap_samples > 0
            ? static_cast<float>(result.wrap_matches) / result.wrap_samples
            : 0.0f;
        if (result.content_active_tiles < kMinimumProjectionContentTiles ||
            result.content_active_regions < kMinimumProjectionContentRegions)
        {

            result.hint = ThumbnailProjectionHint::InsufficientDetail;
        }
        else if (result.mask_samples >= 8 && result.mask_dark_samples >= 12 &&
            result.fisheye_circle_score >= 0.75f && result.center_detail >= 3.0f)
        {

            result.hint = ThumbnailProjectionHint::FisheyeLike;
        }
        else if (result.wrap_samples >= 12 && wrap_match_ratio >= 0.64f &&
                 result.wrap_score >= 0.58f)
        {

            result.hint = ThumbnailProjectionHint::Equirectangular360Like;
        }
        else if (result.wrap_samples >= 12 && wrap_match_ratio <= 0.34f)
        {

            result.hint = ThumbnailProjectionHint::No360WrapEvidence;
        }
        else if (result.wrap_samples >= 8 || result.mask_samples >= 8)
        {

            result.hint = ThumbnailProjectionHint::Ambiguous;
        }
        else
        {

            result.hint = ThumbnailProjectionHint::InsufficientDetail;
        }

        return result;
    }

    ThumbnailProjectionEvidence combine_projection_evidence(
        const ThumbnailProjectionEvidence& first,
        const ThumbnailProjectionEvidence& second)
    {

        ThumbnailProjectionEvidence result;
        result.valid = first.valid || second.valid;
        result.wrap_samples = first.wrap_samples + second.wrap_samples;
        result.wrap_matches = first.wrap_matches + second.wrap_matches;
        result.mask_samples = first.mask_samples + second.mask_samples;
        result.mask_dark_samples = first.mask_dark_samples + second.mask_dark_samples;
        result.content_active_tiles = first.content_active_tiles + second.content_active_tiles;
        result.content_active_regions = first.content_active_regions + second.content_active_regions;

        if (result.wrap_samples > 0)
        {

            const float first_weight = static_cast<float>(first.wrap_samples);
            const float second_weight = static_cast<float>(second.wrap_samples);
            result.wrap_score = (first.wrap_score * first_weight +
                                 second.wrap_score * second_weight) / result.wrap_samples;
            result.wrap_gradient_ratio = (first.wrap_gradient_ratio * first_weight +
                                          second.wrap_gradient_ratio * second_weight) /
                                         result.wrap_samples;
        }

        if (result.mask_samples > 0)
        {

            result.fisheye_circle_score =
                static_cast<float>(result.mask_dark_samples) / result.mask_samples;
        }

        if (first.valid && second.valid)
        {

            result.center_detail = (first.center_detail + second.center_detail) * 0.5f;
        }
        else
        {

            result.center_detail = first.valid ? first.center_detail : second.center_detail;
        }

        const float wrap_match_ratio = result.wrap_samples > 0
            ? static_cast<float>(result.wrap_matches) / result.wrap_samples
            : 0.0f;
        const bool both_eyes_have_content =
            first.content_active_tiles >= kMinimumProjectionContentTiles &&
            first.content_active_regions >= kMinimumProjectionContentRegions &&
            second.content_active_tiles >= kMinimumProjectionContentTiles &&
            second.content_active_regions >= kMinimumProjectionContentRegions;
        if (!both_eyes_have_content)
        {

            result.hint = ThumbnailProjectionHint::InsufficientDetail;
        }
        else if (result.mask_samples >= 12 && result.mask_dark_samples >= 18 &&
            result.fisheye_circle_score >= 0.75f && result.center_detail >= 3.0f)
        {

            result.hint = ThumbnailProjectionHint::FisheyeLike;
        }
        else if (result.wrap_samples >= 20 && wrap_match_ratio >= 0.64f &&
                 result.wrap_score >= 0.58f)
        {

            result.hint = ThumbnailProjectionHint::Equirectangular360Like;
        }
        else if (result.wrap_samples >= 20 && wrap_match_ratio <= 0.34f)
        {

            result.hint = ThumbnailProjectionHint::No360WrapEvidence;
        }
        else if (result.wrap_samples >= 12 || result.mask_samples >= 12)
        {

            result.hint = ThumbnailProjectionHint::Ambiguous;
        }
        else
        {

            result.hint = ThumbnailProjectionHint::InsufficientDetail;
        }

        return result;
    }

    float match_ratio(const ThumbnailAxisSimilarity& similarity)
    {

        return similarity.samples > 0
            ? static_cast<float>(similarity.matches) / similarity.samples
            : 0.0f;
    }

}

bool thumbnail_video_make_frame_fingerprint(const std::uint8_t* pixels,
                                             unsigned int width,
                                             unsigned int height,
                                             ThumbnailVideoFrameFingerprint* result)
{

    if (!pixels || !result || width < 32 || height < 24 ||
        static_cast<std::size_t>(width) > static_cast<std::size_t>(-1) / height / 4)
    {

        return false;
    }

    *result = {};
    for (unsigned int sample_y = 0; sample_y < kThumbnailVideoFingerprintHeight; ++sample_y)
    {

        const unsigned int y0 = sample_y * height / kThumbnailVideoFingerprintHeight;
        const unsigned int y1 = std::max(y0 + 1, (sample_y + 1) * height / kThumbnailVideoFingerprintHeight);
        for (unsigned int sample_x = 0; sample_x < kThumbnailVideoFingerprintWidth; ++sample_x)
        {

            const unsigned int x0 = sample_x * width / kThumbnailVideoFingerprintWidth;
            const unsigned int x1 = std::max(x0 + 1, (sample_x + 1) * width / kThumbnailVideoFingerprintWidth);
            unsigned int luma_sum = 0;
            unsigned int sample_count = 0;
            for (unsigned int y = y0; y < std::min(y1, height); ++y)
            {

                for (unsigned int x = x0; x < std::min(x1, width); ++x)
                {

                    const std::size_t offset = (static_cast<std::size_t>(y) * width + x) * 4;
                    luma_sum += (static_cast<unsigned int>(pixels[offset]) * 77u +
                                 static_cast<unsigned int>(pixels[offset + 1]) * 150u +
                                 static_cast<unsigned int>(pixels[offset + 2]) * 29u) >> 8;
                    ++sample_count;
                }
            }

            if (sample_count == 0)
            {

                return false;
            }

            result->luma[sample_y * kThumbnailVideoFingerprintWidth + sample_x] =
                static_cast<std::uint8_t>(luma_sum / sample_count);
        }
    }

    result->valid = true;
    return true;
}

ThumbnailVideoFrameDifference thumbnail_video_compare_frame_fingerprints(
    const ThumbnailVideoFrameFingerprint& previous,
    const ThumbnailVideoFrameFingerprint& current)
{

    ThumbnailVideoFrameDifference result;
    if (!previous.valid || !current.valid)
    {

        return result;
    }

    unsigned int changed_samples = 0;
    unsigned int difference_sum = 0;
    for (std::size_t index = 0; index < previous.luma.size(); ++index)
    {

        const unsigned int difference = static_cast<unsigned int>(std::abs(
            static_cast<int>(previous.luma[index]) - static_cast<int>(current.luma[index])));
        difference_sum += difference;
        if (difference >= 20)
        {

            ++changed_samples;
        }
    }

    result.mean_absolute_difference = static_cast<float>(difference_sum) / previous.luma.size();
    result.changed_fraction = static_cast<float>(changed_samples) / previous.luma.size();
    result.significant = result.mean_absolute_difference >= 6.5f &&
                         result.changed_fraction >= 0.15f;
    return result;
}

ThumbnailVideoAnalysis thumbnail_video_analyze_rgba(const std::uint8_t* pixels,
                                                     unsigned int width,
                                                     unsigned int height)
{

    ThumbnailVideoAnalysis result;
    if (!pixels || width < 40 || height < 40 ||
        static_cast<std::size_t>(width) > static_cast<std::size_t>(-1) / height / 4)
    {

        return result;
    }

    std::vector<std::uint8_t> gray(static_cast<std::size_t>(width) * height);
    for (std::size_t pixel = 0; pixel < gray.size(); ++pixel)
    {

        const std::size_t offset = pixel * 4;
        gray[pixel] = static_cast<std::uint8_t>(
            (static_cast<unsigned int>(pixels[offset]) * 77u +
             static_cast<unsigned int>(pixels[offset + 1]) * 150u +
             static_cast<unsigned int>(pixels[offset + 2]) * 29u) >> 8);
    }

    result.mean_gradient = calculate_mean_gradient(gray, width, height);
    result.side_by_side_eye_aspect = static_cast<float>(width) / (2.0f * height);
    result.top_bottom_eye_aspect = (2.0f * width) / height;
    result.side_by_side = analyze_axis(gray, width, height, true);
    result.top_bottom = analyze_axis(gray, width, height, false);
    result.mono_projection = analyze_projection_crop(
        gray, width, 0, 0, static_cast<int>(width), static_cast<int>(height));

    const unsigned int half_width = width / 2;
    const unsigned int half_height = height / 2;
    if (half_width >= 32)
    {

        const ThumbnailProjectionEvidence left_eye = analyze_projection_crop(
            gray, width, 0, 0, static_cast<int>(half_width), static_cast<int>(height));
        const ThumbnailProjectionEvidence right_eye = analyze_projection_crop(
            gray, width, static_cast<int>(half_width), 0,
            static_cast<int>(width - half_width), static_cast<int>(height));
        result.side_by_side_projection = combine_projection_evidence(left_eye, right_eye);
    }

    if (half_height >= 24)
    {

        const ThumbnailProjectionEvidence top_eye = analyze_projection_crop(
            gray, width, 0, 0, static_cast<int>(width), static_cast<int>(half_height));
        const ThumbnailProjectionEvidence bottom_eye = analyze_projection_crop(
            gray, width, 0, static_cast<int>(half_height), static_cast<int>(width),
            static_cast<int>(height - half_height));
        result.top_bottom_projection = combine_projection_evidence(top_eye, bottom_eye);
    }

    result.valid = true;

    const bool enough_samples = result.side_by_side.samples >= kMinimumSamples ||
                                result.top_bottom.samples >= kMinimumSamples;
    if (!enough_samples || result.mean_gradient < kMinimumMeanGradient)
    {

        result.hint = ThumbnailStereoHint::InsufficientDetail;
        return result;
    }

    const bool sbs_match = result.side_by_side.samples >= kMinimumSamples &&
        result.side_by_side.score >= kMinimumMatchCorrelation &&
        match_ratio(result.side_by_side) >= 0.40f;
    const bool top_bottom_match = result.top_bottom.samples >= kMinimumSamples &&
        result.top_bottom.score >= kMinimumMatchCorrelation &&
        match_ratio(result.top_bottom) >= 0.40f;

    if (sbs_match && (!top_bottom_match ||
        result.side_by_side.score >= result.top_bottom.score + kMinimumScoreLead))
    {

        result.hint = ThumbnailStereoHint::SideBySideLike;
    }
    else if (top_bottom_match && (!sbs_match ||
        result.top_bottom.score >= result.side_by_side.score + kMinimumScoreLead))
    {

        result.hint = ThumbnailStereoHint::TopBottomLike;
    }
    else if (sbs_match || top_bottom_match)
    {

        result.hint = ThumbnailStereoHint::Ambiguous;
    }
    else
    {

        result.hint = ThumbnailStereoHint::NoClearMatch;
    }

    return result;
}

bool thumbnail_video_projection_content_sufficient(const ThumbnailProjectionEvidence& evidence)
{

    return evidence.valid &&
           evidence.content_active_tiles >= kMinimumProjectionContentTiles &&
           evidence.content_active_regions >= kMinimumProjectionContentRegions;
}

const char* thumbnail_stereo_hint_name(ThumbnailStereoHint hint)
{

    switch (hint)
    {

        case ThumbnailStereoHint::InsufficientDetail: return "insufficient-detail";
        case ThumbnailStereoHint::NoClearMatch: return "no-clear-match";
        case ThumbnailStereoHint::SideBySideLike: return "sbs-like";
        case ThumbnailStereoHint::TopBottomLike: return "top-bottom-like";
        case ThumbnailStereoHint::Ambiguous: return "ambiguous";
    }

    return "unknown";
}

const char* thumbnail_projection_hint_name(ThumbnailProjectionHint hint)
{

    switch (hint)
    {

        case ThumbnailProjectionHint::InsufficientDetail: return "insufficient-detail";
        case ThumbnailProjectionHint::No360WrapEvidence: return "no-360-wrap-evidence";
        case ThumbnailProjectionHint::Equirectangular360Like: return "equirectangular-360-like";
        case ThumbnailProjectionHint::FisheyeLike: return "fisheye-like";
        case ThumbnailProjectionHint::Ambiguous: return "ambiguous";
    }

    return "unknown";
}
