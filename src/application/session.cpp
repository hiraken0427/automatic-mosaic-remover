#include "application/session.hpp"

#include <cstdio>
#include <limits>
#include <stdexcept>

namespace mosaic {
namespace {

Rect image_bounds(const VideoIndex& index) {
    return {0, 0, index.info.width, index.info.height};
}

bool equivalent(Grid a, Grid b) {
    return a.width == b.width && a.height == b.height &&
           (static_cast<std::int64_t>(a.phase_x) - b.phase_x) % a.width == 0 &&
           (static_cast<std::int64_t>(a.phase_y) - b.phase_y) % a.height == 0;
}

bool overlaps(const TrackRegion& a, const TrackRegion& b) {
    if (intersect(track_bounds(a.regions), track_bounds(b.regions)).empty())
        return false;
    return std::ranges::any_of(a.regions, [&](Rect left) {
        return std::ranges::any_of(b.regions, [&](Rect right) { return !intersect(left, right).empty(); });
    });
}

std::uint64_t elapsed_seconds(const VideoIndex& index, std::int64_t pts) {
    const auto ticks = static_cast<std::uint64_t>(pts) - static_cast<std::uint64_t>(index.timing->front().pts);
    const auto num = static_cast<std::uint64_t>(index.info.time_base_num);
    const auto den = static_cast<std::uint64_t>(index.info.time_base_den);
    const auto remainder = (ticks % den) * num / den;
    if (ticks / den > (std::numeric_limits<std::uint64_t>::max() - remainder) / num)
        throw std::overflow_error("The presentation time is too large.");
    return (ticks / den) * num + remainder;
}

}

ScannedFrames scan_video(const Media& media, const std::filesystem::path& source,
                         const VideoIndex& index, std::stop_token stop, const Progress& progress) {
    ScannedFrames frames;
    if (stop.stop_requested())
        return frames;
    auto reader = media.open(source);
    while (!stop.stop_requested()) {
        auto frame = reader->next();
        if (!frame)
            break;
        if (frame->ordinal != static_cast<std::int64_t>(frames.size()) || frame->ordinal >= index.frames ||
            frame->raster.width != index.info.width || frame->raster.height != index.info.height ||
            (index.timing && frame->pts != index.timing->at(frames.size()).pts))
            throw std::runtime_error("The source video changed. Reopen the video.");
        auto candidates = detect(frame->raster, image_bounds(index), stop);
        if (stop.stop_requested())
            break;
        frames.push_back(std::move(candidates));
        progress(static_cast<std::int64_t>(frames.size()));
    }
    if (!stop.stop_requested() && static_cast<std::int64_t>(frames.size()) != index.frames)
        throw std::runtime_error("The source frame count changed. Reopen the video.");
    return frames;
}

const std::vector<Candidate>* MosaicSession::proposals(std::int64_t ordinal) const {
    if (ordinal < 0 || static_cast<std::uint64_t>(ordinal) >= examined())
        return nullptr;
    return &(*scanned_)[static_cast<std::size_t>(ordinal)];
}

void MosaicSession::publish(ScannedFrames frames) {
    if (frames.empty())
        return;
    if (frames.size() < examined())
        frames.insert(frames.end(), scanned_->begin() + frames.size(), scanned_->end());
    scanned_ = std::make_shared<ScannedFrames>(std::move(frames));
}

MosaicId MosaicSession::approve(MosaicFrames frames, Rect clip, const VideoIndex& index, MosaicId existing) {
    clip = intersect(clip, image_bounds(index));
    for (auto& [ordinal, region] : frames) {
        if (ordinal < 0 || ordinal >= index.frames || region.grid.width < 1 || region.grid.height < 1 ||
            (region.grid.width == 1 && region.grid.height == 1))
            throw std::invalid_argument("Select a valid frame and mosaic grid.");
        for (auto& rect : region.regions)
            rect = intersect(rect, clip);
        std::erase_if(region.regions, [](Rect rect) { return rect.empty(); });
    }
    std::erase_if(frames, [](const auto& entry) { return entry.second.regions.empty(); });
    if (frames.empty())
        throw std::invalid_argument("There are no mosaic pixels in the selected region.");
    if (existing) {
        auto& current = items_.at(existing).frames;
        if (std::ranges::any_of(frames, [&](const auto& entry) { return current.contains(entry.first); }))
            throw std::invalid_argument("The selected mosaic already has a mask on that frame.");
        current.merge(frames);
        return existing;
    }
    const auto id = next_id_++;
    items_.emplace(id, MosaicItem{false, std::move(frames)});
    return id;
}

void MosaicSession::save(MosaicId id) {
    items_.at(id).saved = true;
}

MosaicFrames MosaicSession::matching_span(std::int64_t ordinal, const Candidate& seed) const {
    MosaicFrames frames{{ordinal, {seed.grid, seed.regions}}};
    for (const int direction : {-1, 1}) {
        auto nearby = frames.at(ordinal);
        for (auto next = ordinal + direction; const auto* candidates = proposals(next); next += direction) {
            std::optional<TrackRegion> match;
            for (const auto& candidate : *candidates) {
                if (!equivalent(candidate.grid, nearby.grid))
                    continue;
                TrackRegion region{candidate.grid, candidate.regions};
                if (!same_track_position(nearby, region) || !overlaps(nearby, region))
                    continue;
                if (match) {
                    match.reset();
                    break;
                }
                match = std::move(region);
            }
            if (!match)
                break;
            nearby = *match;
            frames.emplace(next, std::move(*match));
        }
    }
    return frames;
}

ExportPlan MosaicSession::plan(const VideoIndex& index, std::optional<std::int64_t> preview) const {
    ExportPlan plan;
    plan.scanned = scanned_;
    const auto needed_first = preview ? std::max<std::int64_t>(0, *preview - temporal_neighbors) : 0;
    const auto needed_end = preview ? std::min<std::int64_t>(index.frames, *preview + temporal_neighbors + 1)
                                    : index.frames;
    for (const auto& [id, item] : items_) {
        std::optional<EditInterval> interval;
        auto entry = item.frames.lower_bound(needed_first);
        for (; entry != item.frames.end() && entry->first < needed_end; ++entry) {
            const auto& [ordinal, region] = *entry;
            auto blocker = plan.blockers.try_emplace(
                ordinal, TrackFrame{TrackStatus::confirmed, TrackReason::none, TrackSource::manual,
                                    TrackRegion{region.grid, {}}}).first;
            auto& blocked = blocker->second.region->regions;
            blocked.insert(blocked.end(), region.regions.begin(), region.regions.end());
            if (preview && ordinal != *preview)
                continue;
            auto& groups = plan.edits[ordinal];
            auto same = groups.end();
            for (auto group = groups.begin(); group != groups.end(); ++group) {
                if (equivalent(group->grid, region.grid))
                    same = group;
                else if (overlaps(*group, region))
                    throw std::invalid_argument("Incompatible grids overlap on frame " +
                        std::to_string(ordinal + 1) + ". Review the approved or saved mosaics.");
            }
            if (same == groups.end())
                groups.push_back(region);
            else
                same->regions.insert(same->regions.end(), region.regions.begin(), region.regions.end());
            if (interval && interval->last + 1 == ordinal)
                interval->last = ordinal;
            else {
                if (interval)
                    plan.intervals.push_back(*interval);
                interval = EditInterval{id, item.saved, ordinal, ordinal};
            }
        }
        if (interval)
            plan.intervals.push_back(*interval);
    }
    std::ranges::stable_sort(plan.intervals, {}, &EditInterval::first);
    return plan;
}

std::string frame_time(const VideoIndex& index, std::int64_t ordinal) {
    if (!index.timing || ordinal < 0 || static_cast<std::uint64_t>(ordinal) >= index.timing->size() ||
        index.info.time_base_num <= 0 || index.info.time_base_den <= 0)
        throw std::invalid_argument("Display timing is unavailable for this frame.");
    const auto& timings = *index.timing;
    const auto second = elapsed_seconds(index, timings[ordinal].pts);
    const auto first = std::ranges::lower_bound(timings, second, {}, [&](FrameTiming timing) {
        return elapsed_seconds(index, timing.pts);
    });
    const auto within_second = ordinal - (first - timings.begin()) + 1;
    char text[96];
    std::snprintf(text, sizeof text, "%02llu分%02llu秒%02lluフレーム",
                  static_cast<unsigned long long>(second / 60), static_cast<unsigned long long>(second % 60),
                  static_cast<unsigned long long>(within_second));
    return text;
}

void restore_plan_frame(Frame& frame, const ExportPlan& plan, int iterations, std::stop_token stop,
                        TemporalRestorer& temporal, std::vector<Rect>* edited, std::vector<Rect>* observed) {
    const auto found = plan.edits.find(frame.ordinal);
    if (found == plan.edits.end())
        return;
    const auto& groups = found->second;
    std::optional<Frame> original;
    if (groups.size() > 1)
        original = frame;
    for (const auto& group : groups) {
        check_cancelled(stop);
        const Edit edit{frame.ordinal, frame.ordinal + 1, track_bounds(group.regions), group.grid,
                        FrameMask{frame.ordinal, group.regions}};
        std::vector<Rect> visible;
        if (!original) {
            restore_edit_frame(frame, edit, iterations, stop, &temporal, observed);
        } else {
            Frame restored = *original;
            restore_edit_frame(restored, edit, iterations, stop, &temporal, observed ? &visible : nullptr);
            for (const auto region : group.regions)
                for (int y = region.top; y < region.bottom; ++y) {
                    const auto offset = byte_index(frame.raster, region.left, y);
                    std::copy_n(restored.raster.pixels.data() + offset, (region.right - region.left) * std::size_t{3},
                                frame.raster.pixels.data() + offset);
                }
            if (observed)
                observed->insert(observed->end(), visible.begin(), visible.end());
        }
        if (edited)
            edited->insert(edited->end(), group.regions.begin(), group.regions.end());
    }
}

void export_session(const Media& media, const std::filesystem::path& source, const VideoIndex& index,
                    const ExportPlan& plan, const ExportOptions& options, std::stop_token stop,
                    const Progress& progress) {
    TemporalRestorer temporal(media, source, index, plan.blockers, plan.scanned.get());
    write_video(media, source, index, options, stop, progress, [&](Frame& frame) {
        restore_plan_frame(frame, plan, 200, stop, temporal);
    });
}

}
