#include "domain/temporal.hpp"
#include "domain/tracking.hpp"

#include <cmath>

namespace mosaic {
namespace {

using Color = std::array<std::uint8_t, 3>;

Color rgb(const Raster& raster, int x, int y) {
    const auto i = byte_index(raster, x, y);
    return {raster.pixels[i], raster.pixels[i + 1], raster.pixels[i + 2]};
}

bool agrees(Color a, Color b) {
    for (int channel = 0; channel < 3; ++channel)
        if (std::abs(a[channel] - b[channel]) > 12)
            return false;
    return true;
}

Rect moved(Rect block, Alignment shift) {
    return {block.left + shift.x, block.top + shift.y, block.right + shift.x, block.bottom + shift.y};
}

struct AlignedReference {
    const TemporalReference& source;
    Alignment shift;
};

std::array<long long, 3> total(const Raster& raster, Rect block) {
    std::array<long long, 3> sum{};
    for (int y = block.top; y < block.bottom; ++y)
        for (int x = block.left; x < block.right; ++x) {
            const auto color = rgb(raster, x, y);
            for (int channel = 0; channel < 3; ++channel)
                sum[channel] += color[channel];
        }
    return sum;
}

bool visible_block(const AlignedReference& ref, Rect target_block, std::array<long long, 3> expected) {
    const auto block = moved(target_block, ref.shift);
    if (intersect(block, ref.source.verified) != block ||
        std::ranges::any_of(ref.source.obscured, [&](Rect rect) { return !intersect(block, rect).empty(); }))
        return false;

    std::array<long long, 3> sum{};
    Color dark{255, 255, 255}, bright{};
    for (int y = block.top; y < block.bottom; ++y)
        for (int x = block.left; x < block.right; ++x) {
            const auto color = rgb(ref.source.raster, x, y);
            for (int channel = 0; channel < 3; ++channel) {
                sum[channel] += color[channel];
                dark[channel] = std::min(dark[channel], color[channel]);
                bright[channel] = std::max(bright[channel], color[channel]);
            }
        }
    const long long pixels = 1LL * (block.right - block.left) * (block.bottom - block.top);
    bool detail = false;
    for (int channel = 0; channel < 3; ++channel) {
        if (std::abs(sum[channel] - expected[channel]) > 14 * pixels)
            return false;
        detail |= bright[channel] - dark[channel] >= 16;
    }
    return detail;
}

DirectSample consensus(std::span<const DirectSample> samples) {
    if (samples.size() < 2)
        return {};
    std::size_t size = 0;
    float weight = 0;
    Color pivot{};
    for (const auto& a : samples) {
        std::size_t agreeing = 0;
        float sum = 0;
        for (const auto& b : samples) {
            if (agrees(a.rgb, b.rgb)) {
                ++agreeing;
                sum += b.confidence;
            }
        }
        if (agreeing > size || (agreeing == size && sum > weight)) {
            pivot = a.rgb;
            size = agreeing;
            weight = sum;
        }
    }
    if (size < 2 || size * 2 <= samples.size())
        return {};

    DirectSample result;
    for (int channel = 0; channel < 3; ++channel) {
        std::array<std::pair<std::uint8_t, float>, 2 * temporal_neighbors> ordered{};
        std::size_t count = 0;
        for (const auto& sample : samples)
            if (agrees(pivot, sample.rgb))
                ordered[count++] = {sample.rgb[channel], sample.confidence};
        auto candidates = std::span(ordered).first(count);
        std::ranges::sort(candidates);
        float cumulative = 0;
        for (const auto& [value, confidence] : candidates) {
            cumulative += confidence;
            if (cumulative >= weight / 2) {
                result.rgb[channel] = value;
                break;
            }
        }
    }
    result.confidence = weight / samples.size();
    return result;
}

}

DirectEvidence collect_evidence(const Raster& target, const Edit& edit,
                                std::span<const TemporalReference> neighbors, std::stop_token stop) {
    if (!edit.mask || neighbors.size() < 2)
        return {};
    validate(edit, target);
    const auto bounds = intersect(track_bounds(edit.mask->regions), edit.roi);
    if (bounds.empty())
        return {};

    std::vector<AlignedReference> aligned;
    for (const auto& neighbor : neighbors.first(std::min<std::size_t>(neighbors.size(), 2 * temporal_neighbors))) {
        if (const auto shift = align_visible(target, neighbor.raster, bounds,
                                             neighbor.verified, neighbor.obscured, stop))
            aligned.push_back({neighbor, *shift});
    }
    if (aligned.size() < 2 || stop.stop_requested())
        return {};

    const int width = bounds.right - bounds.left;
    const auto size = static_cast<std::size_t>(width) * (bounds.bottom - bounds.top);
    DirectEvidence evidence{bounds, std::vector<DirectSample>(size)};
    std::vector<std::uint8_t> mask(size);
    const auto index = [&](int x, int y) {
        return static_cast<std::size_t>(y - bounds.top) * width + x - bounds.left;
    };
    for (const auto rect : edit.mask->regions) {
        const auto clipped = intersect(rect, bounds);
        if (!clipped.empty())
            for (int y = clipped.top; y < clipped.bottom; ++y)
                std::fill_n(mask.data() + index(clipped.left, y), clipped.right - clipped.left, 1);
    }

    const auto grid = edit.grid;
    const auto left = cell_start(bounds.left, grid.phase_x, grid.width);
    const auto top = cell_start(bounds.top, grid.phase_y, grid.height);
    const Rect image{0, 0, target.width, target.height};
    bool any_observed = false;
    for (auto y = top; y < bounds.bottom; y += grid.height) {
        for (auto x = left; x < bounds.right; x += grid.width) {
            if (stop.stop_requested())
                return {};
            const Rect cell{static_cast<int>(std::max<std::int64_t>(x, 0)),
                            static_cast<int>(std::max<std::int64_t>(y, 0)),
                            static_cast<int>(std::min<std::int64_t>(x + grid.width, image.right)),
                            static_cast<int>(std::min<std::int64_t>(y + grid.height, image.bottom))};
            if (intersect(cell, bounds) != cell)
                continue;
            bool fully_masked = true;
            for (int row = cell.top; row < cell.bottom && fully_masked; ++row)
                fully_masked = std::all_of(mask.data() + index(cell.left, row),
                                          mask.data() + index(cell.right - 1, row) + 1,
                                          [](std::uint8_t value) { return value != 0; });
            if (!fully_masked)
                continue;

            const auto expected = total(target, cell);
            std::array<const AlignedReference*, 2 * temporal_neighbors> visible{};
            std::size_t count = 0;
            for (const auto& neighbor : aligned)
                if (visible_block(neighbor, cell, expected))
                    visible[count++] = &neighbor;
            if (count < 2)
                continue;

            for (int row = cell.top; row < cell.bottom; ++row)
                for (int col = cell.left; col < cell.right; ++col) {
                    std::array<DirectSample, 2 * temporal_neighbors> samples{};
                    for (std::size_t i = 0; i < count; ++i) {
                        const auto& ref = *visible[i];
                        samples[i] = {rgb(ref.source.raster, col + ref.shift.x, row + ref.shift.y),
                                      ref.shift.confidence};
                    }
                    const auto sample = consensus(std::span(samples).first(count));
                    any_observed |= sample.confidence > 0;
                    evidence.samples[index(col, row)] = sample;
                }
        }
    }
    if (!any_observed)
        return {};
    return evidence;
}

}
