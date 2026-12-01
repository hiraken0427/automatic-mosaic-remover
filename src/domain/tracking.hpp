#pragma once

#include "domain/detection.hpp"

#include <span>

namespace mosaic {

struct TrackRegion {
    Grid grid;
    std::vector<Rect> regions;
};

struct TrackMatch {
    std::optional<TrackRegion> region;
    bool ambiguous = false;
};

Rect track_bounds(std::span<const Rect> regions);
bool same_track_position(const TrackRegion& a, const TrackRegion& b);
struct Alignment {
    int x, y;
    float confidence;
};

constexpr int motion_search_radius = 24;

std::optional<Alignment> align_visible(const Raster& target, const Raster& source, Rect target_bounds,
                                       Rect verified, std::span<const Rect> obscured, std::stop_token stop);
bool scene_boundary(const Raster& previous, const Raster& current);

TrackMatch track_next(const Raster& previous, const Raster& current, const TrackRegion& region,
                      std::stop_token stop = {});
TrackMatch find_track(const Raster& reference, const Raster& current, const TrackRegion& region,
                      std::span<const Candidate> candidates, int dx, int dy, std::int64_t gap,
                      std::stop_token stop);
Rect recovery_area(const TrackRegion& region, Rect roi, int dx, int dy, std::int64_t gap);

}
