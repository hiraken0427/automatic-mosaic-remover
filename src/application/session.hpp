#pragma once

#include "application/video.hpp"

#include <string>

namespace mosaic {

ScannedFrames scan_video(const Media& media, const std::filesystem::path& source,
                         const VideoIndex& index, std::stop_token stop, const Progress& progress);

using MosaicId = std::uint64_t;
using MosaicFrames = std::map<std::int64_t, TrackRegion>;

struct MosaicItem {
    bool saved = false;
    MosaicFrames frames;
};

struct EditInterval {
    MosaicId id;
    bool saved;
    std::int64_t first, last;
};

struct ExportPlan {
    std::map<std::int64_t, std::vector<TrackRegion>> edits;
    std::vector<EditInterval> intervals;
    Track blockers;
    std::shared_ptr<const ScannedFrames> scanned;
};

class MosaicSession {
public:
    const auto& items() const { return items_; }
    std::size_t examined() const { return scanned_ ? scanned_->size() : 0; }
    const std::vector<Candidate>* proposals(std::int64_t ordinal) const;
    void publish(ScannedFrames frames);

    MosaicId approve(MosaicFrames frames, Rect clip, const VideoIndex& index, MosaicId existing = 0);
    void save(MosaicId id);
    void remove(MosaicId id) { items_.erase(id); }
    MosaicFrames matching_span(std::int64_t ordinal, const Candidate& seed) const;
    ExportPlan plan(const VideoIndex& index, std::optional<std::int64_t> preview = {}) const;

private:
    std::shared_ptr<const ScannedFrames> scanned_;
    std::map<MosaicId, MosaicItem> items_;
    MosaicId next_id_ = 1;
};

std::string frame_time(const VideoIndex& index, std::int64_t ordinal);
void restore_plan_frame(Frame& frame, const ExportPlan& plan, int iterations, std::stop_token stop,
                        TemporalRestorer& temporal, std::vector<Rect>* edited = nullptr,
                        std::vector<Rect>* observed = nullptr);
void export_session(const Media& media, const std::filesystem::path& source, const VideoIndex& index,
                    const ExportPlan& plan, const ExportOptions& options, std::stop_token stop,
                    const Progress& progress);

}
