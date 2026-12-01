#include "domain/tracking.hpp"

#include <array>
#include <cmath>
#include <utility>

namespace mosaic {
namespace {

constexpr int radius = 2;
constexpr int displacement = motion_search_radius;

struct Shift {
    int x, y;
};

Rect translated(Rect rect, Shift shift) {
    return {rect.left + shift.x, rect.top + shift.y, rect.right + shift.x, rect.bottom + shift.y};
}

double area(Rect rect) {
    if (rect.empty())
        return 0;
    return static_cast<double>(rect.right - rect.left) * (rect.bottom - rect.top);
}

int luma(const Raster& frame, int x, int y) {
    const auto* rgb = frame.pixels.data() + static_cast<std::size_t>(y) * frame.stride + 3ULL * x;
    return (54 * rgb[0] + 183 * rgb[1] + 19 * rgb[2] + 128) >> 8;
}

bool patch_fits(const Raster& frame, int x, int y) {
    return x >= radius && y >= radius && x < frame.width - radius && y < frame.height - radius;
}

bool close(Shift a, Shift b, int tolerance) {
    return std::abs(a.x - b.x) <= tolerance && std::abs(a.y - b.y) <= tolerance;
}

std::optional<Shift> match(const Raster& from, const Raster& to, int x, int y,
                           std::stop_token stop) {
    if (!patch_fits(from, x, y))
        return {};
    constexpr int width = 2 * radius + 1;
    std::array<int, width * width> patch{};
    for (int dy = -radius; dy <= radius; ++dy)
        for (int dx = -radius; dx <= radius; ++dx)
            patch[(dy + radius) * width + dx + radius] = luma(from, x + dx, y + dy);
    const auto [dark, bright] = std::ranges::minmax(patch);
    if (bright - dark < 24)
        return {};

    constexpr int side = 2 * displacement + 1;
    constexpr int invalid = 40 * width * width + 1;
    std::array<int, side * side> scores;
    scores.fill(invalid);
    Shift best{};
    int best_score = invalid;
    for (int dy = -displacement; dy <= displacement && !stop.stop_requested(); ++dy) {
        for (int dx = -displacement; dx <= displacement; ++dx) {
            if (!patch_fits(to, x + dx, y + dy))
                continue;
            int score = 0;
            for (int row = 0; row < width; ++row)
                for (int col = 0; col < width; ++col)
                    score += std::min(40, std::abs(patch[row * width + col] -
                        luma(to, x + dx + col - radius, y + dy + row - radius)));
            scores[(dy + displacement) * side + dx + displacement] = score;
            if (score < best_score) {
                best = {dx, dy};
                best_score = score;
            }
        }
    }
    if (stop.stop_requested() || best_score > 10 * width * width)
        return {};
    for (int dy = -displacement; dy <= displacement; ++dy)
        for (int dx = -displacement; dx <= displacement; ++dx)
            if (!close(best, {dx, dy}, 1) && scores[(dy + displacement) * side + dx + displacement]
                                               < best_score + 2 * width * width)
                return {};
    return best;
}

std::optional<Alignment> estimate_motion(const Raster& previous, const Raster& current,
                                         Rect rect, std::stop_token stop, const Rect* verified = nullptr,
                                         std::span<const Rect> obscured = {}) {
    std::vector<Shift> matches;
    const auto examine = [&](int x, int y) {
        const auto shift = match(previous, current, x, y, stop);
        if (!shift)
            return;
        if (verified) {
            const int sx = x + shift->x, sy = y + shift->y;
            const Rect patch{sx - radius, sy - radius, sx + radius + 1, sy + radius + 1};
            if (intersect(patch, *verified) != patch ||
                std::ranges::any_of(obscured, [&](Rect mask) { return !intersect(patch, mask).empty(); }))
                return;
        }
        const auto reverse = match(current, previous, x + shift->x, y + shift->y, stop);
        if (reverse && close(*shift, {-reverse->x, -reverse->y}, verified ? 0 : 1))
            matches.push_back(*shift);
    };
    constexpr int margin = radius + 4;
    for (int i = 1; i <= 4 && !stop.stop_requested(); ++i) {
        const auto x = rect.left + (rect.right - rect.left) * i / 5;
        const auto y = rect.top + (rect.bottom - rect.top) * i / 5;
        examine(x, rect.top - margin);
        examine(x, rect.bottom + margin - 1);
        examine(rect.left - margin, y);
        examine(rect.right + margin - 1, y);
    }
    Shift best{};
    std::size_t support = 0;
    for (const auto shift : matches) {
        const auto count = static_cast<std::size_t>(std::ranges::count_if(matches, [&](Shift other) {
            return close(shift, other, verified ? 0 : 2);
        }));
        if (count > support) {
            best = shift;
            support = count;
        }
    }
    if (support < (verified ? 3U : 2U) || support * 2 <= matches.size())
        return {};
    return Alignment{best.x, best.y, std::min(1.0F, 0.5F + support / 16.0F)};
}

std::array<int, 16> histogram(const Raster& frame) {
    std::array<int, 16> result{};
    const int step = std::max(1, std::min(frame.width, frame.height) / 48);
    for (int y = 0; y < frame.height; y += step)
        for (int x = 0; x < frame.width; x += step)
            ++result[luma(frame, x, y) / 16];
    return result;
}

bool scene_change(const Raster& previous, const Raster& current) {
    const auto a = histogram(previous), b = histogram(current);
    int difference = 0, samples = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        difference += std::abs(a[i] - b[i]);
        samples += a[i];
    }
    return difference > samples * 0.96;
}

std::optional<int> aligned_phase(int period, long long predicted, int observed_period, int observed_phase) {
    if (period == observed_period)
        return observed_phase;
    if (period <= 1 || observed_period <= 1)
        return {};
    // A local window can pick the first harmonic when some seams are faint.
    // Keep the accepted dimensions and use the detected seam to align their phase.
    if (observed_period == 2LL * period)
        return observed_phase % period;
    if (period != 2LL * observed_period)
        return {};
    const auto distance = [&](int phase) {
        const int delta = static_cast<int>(std::abs((predicted - phase) % period));
        return std::min(delta, period - delta);
    };
    const int alternative = observed_phase + observed_period;
    return distance(observed_phase) <= distance(alternative) ? observed_phase : alternative;
}

double appearance_error(const Raster& previous, const Raster& current, Rect old_bounds, Rect new_bounds) {
    int difference = 0;
    constexpr int samples = 8;
    for (int row = 0; row < samples; ++row) {
        for (int col = 0; col < samples; ++col) {
            const auto at = [=](const Raster& frame, Rect rect) {
                return luma(frame, rect.left + (rect.right - rect.left) * (2 * col + 1) / (2 * samples),
                            rect.top + (rect.bottom - rect.top) * (2 * row + 1) / (2 * samples));
            };
            difference += std::abs(at(previous, old_bounds) - at(current, new_bounds));
        }
    }
    return static_cast<double>(difference) / (samples * samples);
}

struct Search {
    Rect predicted;
    int recovery_radius;
    double max_error;
};

TrackMatch select_match(const Raster& reference, const Raster& current, const TrackRegion& region,
                        Rect old, Search search, std::span<const Candidate> candidates, std::stop_token stop) {
    const Candidate* best = nullptr;
    const Candidate* alternative = nullptr;
    Grid best_grid = region.grid;
    double best_score = 0, alternative_score = 0;
    for (const auto& candidate : candidates) {
        const auto observed = track_bounds(candidate.regions);
        const auto phase_x = aligned_phase(region.grid.width,
            static_cast<long long>(region.grid.phase_x) + observed.left - old.left,
            candidate.grid.width, candidate.grid.phase_x);
        const auto phase_y = aligned_phase(region.grid.height,
            static_cast<long long>(region.grid.phase_y) + observed.top - old.top,
            candidate.grid.height, candidate.grid.phase_y);
        if (!phase_x || !phase_y)
            continue;

        const auto overlap = area(intersect(search.predicted, observed));
        const auto combined = area(search.predicted) + area(observed) - overlap;
        double proximity = overlap / combined;
        if (search.recovery_radius > 0) {
            const double distance = std::max(
                std::abs((observed.left - search.predicted.left + observed.right - search.predicted.right) / 2.0),
                std::abs((observed.top - search.predicted.top + observed.bottom - search.predicted.bottom) / 2.0));
            if (distance > search.recovery_radius ||
                std::min(area(old), area(observed)) < 0.5 * std::max(area(old), area(observed)))
                continue;
            proximity = 1 - distance / search.recovery_radius;
        } else if (proximity < 0.42) {
            continue;
        }

        const double error = appearance_error(reference, current, old, observed);
        if (error > search.max_error)
            continue;
        const bool same_grid = candidate.grid.width == region.grid.width &&
                               candidate.grid.height == region.grid.height;
        const double score = (0.55 * (1 - error / (2 * search.max_error)) + 0.45 * proximity) *
                             (0.7 + 0.3 * candidate.evidence) * (same_grid ? 1.0 : 0.88);
        if (score > best_score) {
            alternative = best;
            alternative_score = best_score;
            best = &candidate;
            best_score = score;
            best_grid.phase_x = *phase_x;
            best_grid.phase_y = *phase_y;
        } else if (score > alternative_score) {
            alternative = &candidate;
            alternative_score = score;
        }
    }
    if (!best || stop.stop_requested())
        return {};
    TrackRegion region_match{best_grid, best->regions};
    bool ambiguous = false;
    if (alternative && alternative_score >= 0.9 * best_score) {
        const auto a = track_bounds(best->regions), b = track_bounds(alternative->regions);
        ambiguous = area(intersect(a, b)) < 0.6 * std::min(area(a), area(b));
    }
    return {std::move(region_match), ambiguous};
}

}

Rect track_bounds(std::span<const Rect> regions) {
    if (regions.empty())
        return {};
    Rect result = regions.front();
    for (const auto rect : regions)
        result = {std::min(result.left, rect.left), std::min(result.top, rect.top),
                  std::max(result.right, rect.right), std::max(result.bottom, rect.bottom)};
    return result;
}

bool same_track_position(const TrackRegion& a, const TrackRegion& b) {
    const auto left = track_bounds(a.regions), right = track_bounds(b.regions);
    return !left.empty() && !right.empty() &&
           area(intersect(left, right)) >= 0.6 * std::min(area(left), area(right));
}

std::optional<Alignment> align_visible(const Raster& target, const Raster& source, Rect target_bounds,
                                       Rect verified, std::span<const Rect> obscured, std::stop_token stop) {
    if (target.width != source.width || target.height != source.height ||
        target_bounds.empty() || verified.empty() || stop.stop_requested())
        return {};
    const auto shift = estimate_motion(target, source, target_bounds, stop, &verified, obscured);
    if (!shift)
        return {};

    // Check the proposed integer shift on held-out RGB samples around the mask.
    // A repeated luma patch should not be enough to transfer hidden pixels.
    std::array<int, 4> tested{}, matched{};
    const auto check = [&](int side, int x, int y) {
        if (x < 0 || y < 0 || x >= target.width || y >= target.height)
            return;
        const int sx = x + shift->x, sy = y + shift->y;
        const Rect pixel{sx, sy, sx + 1, sy + 1};
        if (intersect(pixel, verified) != pixel ||
            std::ranges::any_of(obscured, [&](Rect block) { return !intersect(pixel, block).empty(); }))
            return;
        const auto a = byte_index(target, x, y), b = byte_index(source, sx, sy);
        ++tested[side];
        const bool agrees =
            std::abs(target.pixels[a] - source.pixels[b]) <= 12 &&
            std::abs(target.pixels[a + 1] - source.pixels[b + 1]) <= 12 &&
            std::abs(target.pixels[a + 2] - source.pixels[b + 2]) <= 12;
        matched[side] += agrees;
    };
    for (int i = 1; i <= 12; ++i) {
        const int x = target_bounds.left + (target_bounds.right - target_bounds.left) * i / 13;
        const int y = target_bounds.top + (target_bounds.bottom - target_bounds.top) * i / 13;
        check(0, x, target_bounds.top - 9);
        check(1, x, target_bounds.bottom + 8);
        check(2, target_bounds.left - 9, y);
        check(3, target_bounds.right + 8, y);
    }
    int total = 0, agreed = 0, sides = 0;
    for (std::size_t i = 0; i < tested.size(); ++i) {
        total += tested[i];
        agreed += matched[i];
        sides += tested[i] >= 4 && matched[i] * 4 >= tested[i] * 3;
    }
    if (total < 12 || sides < 2 || agreed * 4 < total * 3)
        return {};
    return shift;
}

bool scene_boundary(const Raster& previous, const Raster& current) {
    return previous.width != current.width || previous.height != current.height ||
           scene_change(previous, current);
}

TrackMatch track_next(const Raster& previous, const Raster& current, const TrackRegion& region,
                      std::stop_token stop) {
    if (previous.width != current.width || previous.height != current.height || stop.stop_requested())
        return {};
    const Rect image{0, 0, current.width, current.height};
    const auto old = intersect(track_bounds(region.regions), image);
    if (old.empty())
        return {};
    const auto motion = estimate_motion(previous, current, old, stop);
    if (stop.stop_requested() || (!motion && scene_boundary(previous, current)))
        return {};
    const auto predicted = intersect(translated(old, motion ? Shift{motion->x, motion->y} : Shift{}), image);
    if (predicted.empty())
        return {};
    const int margin = std::clamp(std::max(region.grid.width, region.grid.height), displacement, 64);
    const auto search = intersect({predicted.left - margin, predicted.top - margin,
                                   predicted.right + margin, predicted.bottom + margin}, image);
    const auto candidates = detect(current, search, stop);
    return select_match(previous, current, region, old, {predicted, 0, motion ? 42.0 : 24.0}, candidates, stop);
}

namespace {

int recovery_radius(std::int64_t gap) {
    return displacement + 8 * static_cast<int>(std::clamp<std::int64_t>(gap, 1, 12));
}

}

TrackMatch find_track(const Raster& reference, const Raster& current, const TrackRegion& region,
                      std::span<const Candidate> candidates, int dx, int dy, std::int64_t gap,
                      std::stop_token stop) {
    const Rect image{0, 0, current.width, current.height};
    const auto old = intersect(track_bounds(region.regions), image);
    if (old.empty() || stop.stop_requested())
        return {};
    const auto predicted = translated(old, {dx, dy});
    return select_match(reference, current, region, old, {predicted, recovery_radius(gap), 22}, candidates, stop);
}

Rect recovery_area(const TrackRegion& region, Rect roi, int dx, int dy, std::int64_t gap) {
    const auto predicted = translated(track_bounds(region.regions), {dx, dy});
    // Include space for the candidate footprint and for detector windows near its edges.
    const int margin = recovery_radius(gap) +
        std::max(predicted.right - predicted.left, predicted.bottom - predicted.top) / 2 + 32;
    return intersect({predicted.left - margin, predicted.top - margin,
                      predicted.right + margin, predicted.bottom + margin}, roi);
}

}
