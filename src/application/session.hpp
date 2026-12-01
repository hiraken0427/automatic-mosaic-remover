#pragma once

#include "application/video.hpp"

#include <string>

namespace mosaic {

ScannedFrames scan_video(const Media& media, const std::filesystem::path& source,
                         const VideoIndex& index, std::stop_token stop, const Progress& progress);

using MosaicId = std::uint64_t;
using MosaicFrames = std::map<std::int64_t, TrackRegion>;
using FrameRegions = std::map<std::int64_t, std::vector<TrackRegion>>;

struct MosaicItem {
    bool saved = false;
    FrameRegions frames;
    bool batch = false;
};

struct EditInterval {
    MosaicId id;
    bool saved;
    std::int64_t first, last;
    bool batch = false;
};

struct ExportPlan {
    FrameRegions edits;
    std::vector<EditInterval> intervals;
    Track blockers;
    std::shared_ptr<const ScannedFrames> scanned;
};

class MosaicSession {
public:
    const auto& items() const { return items_; }
    std::size_t examined() const { return scanned_ ? scanned_->size() : 0; }
    bool has_scan_proposals() const { return has_scan_proposals_; }
    const std::vector<Candidate>* proposals(std::int64_t ordinal) const;
    void publish(ScannedFrames frames);

    MosaicId approve(MosaicFrames frames, Rect clip, const VideoIndex& index, MosaicId existing = 0);
    FrameRegions prepare_scan_approval(const VideoIndex& index, std::stop_token stop, const Progress& progress) const;
    FrameRegions prepare_frame_approval(std::int64_t ordinal, std::span<const Candidate> candidates,
                                       Rect clip, const VideoIndex& index) const;
    MosaicId add_batch(FrameRegions frames);
    void save(MosaicId id);
    void remove(MosaicId id) { items_.erase(id); }
    MosaicFrames matching_span(std::int64_t ordinal, const Candidate& seed) const;
    ExportPlan plan(const VideoIndex& index, std::optional<std::int64_t> preview = {}) const;

private:
    std::vector<TrackRegion> unapproved_regions(std::int64_t ordinal, std::span<const Candidate> candidates,
                                               Rect clip) const;
    std::shared_ptr<const ScannedFrames> scanned_;
    bool has_scan_proposals_ = false;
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
