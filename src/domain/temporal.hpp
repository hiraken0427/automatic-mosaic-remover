#pragma once

#include "domain/restoration.hpp"

#include <span>

namespace mosaic {

struct TemporalReference {
    const Raster& raster;
    Rect verified;
    std::span<const Rect> obscured;
};

constexpr int temporal_neighbors = 8;

DirectEvidence collect_evidence(const Raster& target, const Edit& edit,
                                std::span<const TemporalReference> neighbors, std::stop_token stop);

}
