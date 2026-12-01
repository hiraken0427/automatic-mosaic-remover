#include "application/video.hpp"

#include <cmath>
#include <cstdlib>
#include <stdexcept>

namespace mosaic {

void check_cancelled(std::stop_token stop) {
    if (stop.stop_requested())
        throw std::runtime_error("Cancelled.");
}

VideoIndex index_video(const Media& media, const std::filesystem::path& source,
                       std::stop_token stop, const Progress& progress) {
    check_cancelled(stop);
    auto reader = media.open(source);
    VideoIndex index{reader->info(), 0};
    auto seek = std::make_shared<SeekIndex>();
    bool native_timeline = true;
    while (auto frame = reader->next(false)) {
        check_cancelled(stop);
        native_timeline &= frame->native_timestamp;
        seek->timeline.push_back({frame->pts, frame->duration});
        if (native_timeline && frame->seek_anchor)
            seek->anchors.push_back(frame->ordinal);
        progress(++index.frames);
    }
    if (!index.frames)
        throw std::runtime_error("The video has no readable frames.");
    index.timing = {seek, &seek->timeline};
    if (native_timeline && !seek->anchors.empty() && seek->anchors.back() > 0)
        index.seek = std::move(seek);
    return index;
}

IndexedReader::IndexedReader(const Media& media, std::filesystem::path source,
                             const VideoIndex& index, bool allow_seek)
    : media_(media), source_(std::move(source)), index_(index), allow_seek_(allow_seek) {}

Frame IndexedReader::decode_to(std::int64_t ordinal, std::stop_token stop) {
    while (next_ <= ordinal) {
        check_cancelled(stop);
        auto frame = reader_->next(next_ == ordinal);
        if (!frame)
            throw std::runtime_error("The source frame count changed. Reopen the video.");
        ++metrics_.frames;
        if (frame->ordinal != next_)
            throw std::runtime_error("The decoder returned an unexpected frame.");
        if (verifying_) {
            const auto timing = index_.seek->timeline.at(static_cast<std::size_t>(next_));
            if (frame->pts != timing.pts || frame->duration != timing.duration || !frame->native_timestamp ||
                (expect_anchor_ && !frame->seek_anchor))
                throw std::runtime_error("The seek did not match the display index.");
            expect_anchor_ = false;
        }
        if (next_++ == ordinal)
            return std::move(*frame);
    }
    throw std::logic_error("The requested frame precedes the decoder.");
}

Frame IndexedReader::read(std::int64_t ordinal, std::stop_token stop) {
    if (ordinal < 0 || ordinal >= index_.frames)
        throw std::invalid_argument("Select a frame inside the video.");
    check_cancelled(stop);
    bool attempted = false;
    if (!reader_ || ordinal < next_) {
        reader_ = media_.open(source_);
        next_ = 0;
        verifying_ = false;
        if (allow_seek_ && index_.seek) {
            const auto& anchors = index_.seek->anchors;
            const auto after = std::ranges::upper_bound(anchors, ordinal);
            if (after != anchors.begin() && *(after - 1) > 0) {
                const auto anchor = *(after - 1);
                const auto timing = index_.seek->timeline.at(static_cast<std::size_t>(anchor));
                attempted = true;
                if (reader_->seek(anchor, timing.pts)) {
                    next_ = anchor;
                    verifying_ = expect_anchor_ = true;
                } else {
                    ++metrics_.seek_fallbacks;
                    allow_seek_ = false;
                    reader_ = media_.open(source_);
                }
            }
        }
    }

    try {
        auto frame = decode_to(ordinal, stop);
        if (attempted && verifying_)
            ++metrics_.seek_successes;
        return frame;
    } catch (const std::runtime_error&) {
        check_cancelled(stop);
        if (!verifying_)
            throw;
        ++metrics_.seek_fallbacks;
        verifying_ = allow_seek_ = false;
        reader_ = media_.open(source_);
        next_ = 0;
        return decode_to(ordinal, stop);
    }
}

Frame Preview::frame(const Media& media, const std::filesystem::path& source,
                     std::int64_t ordinal, std::stop_token stop) {
    if (ordinal < 0)
        throw std::invalid_argument("Select a valid frame.");
    if (!reader_ || source != source_ || !frame_ || ordinal < frame_->ordinal ||
        (ordinal == frame_->ordinal && frame_->raster.pixels.empty())) {
        reader_ = media.open(source);
        source_ = source;
        frame_.reset();
    }
    while (!frame_ || frame_->ordinal < ordinal) {
        check_cancelled(stop);
        frame_ = reader_->next(ordinal == (frame_ ? frame_->ordinal + 1 : 0));
        if (!frame_)
            throw std::runtime_error("The selected frame is unavailable.");
    }
    return *frame_;
}

std::vector<Candidate> Preview::candidates(const Media& media, const std::filesystem::path& source,
                                           std::int64_t ordinal, Rect roi, std::stop_token stop) {
    return detect(frame(media, source, ordinal, stop).raster, roi, stop);
}

namespace {

class TrackPass {
public:
    TrackPass(Track& result, std::shared_ptr<const Frame> seed, Rect roi, std::stop_token stop,
              const Progress& progress, TrackMetrics& metrics, ScanPolicy policy, double time_base)
        : result_(result), reference_(seed), previous_(std::move(seed)), roi_(roi), stop_(stop),
          progress_(progress), metrics_(metrics), policy_(policy), time_base_(time_base),
          last_wide_pts_(reference_->pts), last_wide_frame_(reference_->ordinal) {}

    void advance(Frame frame) {
        auto current = std::make_shared<const Frame>(std::move(frame));
        auto entry = inspect(current);
        check_cancelled(stop_);
        if (entry.status == TrackStatus::confirmed)
            update_reference(current, *entry.region);
        result_.emplace(current->ordinal, std::move(entry));
        previous_ = std::move(current);
        progress_(static_cast<std::int64_t>(result_.size()));
    }

private:
    std::vector<Candidate> scan(const Frame& frame, Rect area) {
        if (area.empty())
            return {};
        const auto start = std::chrono::steady_clock::now();
        auto candidates = detect(frame.raster, area, stop_);
        const auto elapsed = std::chrono::steady_clock::now() - start;
        if (area == roi_) {
            ++metrics_.wide_searches;
            metrics_.wide_time += elapsed;
            last_wide_pts_ = frame.pts;
            last_wide_frame_ = frame.ordinal;
        } else {
            ++metrics_.local_searches;
            metrics_.local_time += elapsed;
        }
        return candidates;
    }

    TrackMatch local_match(const Frame& previous, const Frame& current, const TrackRegion& region) {
        const auto start = std::chrono::steady_clock::now();
        auto result = track_next(previous.raster, current.raster, region, stop_);
        ++metrics_.local_searches;
        metrics_.local_time += std::chrono::steady_clock::now() - start;
        return result;
    }

    TrackFrame inspect(const std::shared_ptr<const Frame>& current) {
        const bool cut = scene_boundary(previous_->raster, current->raster);
        const bool full = policy_ == ScanPolicy::full;
        std::vector<Candidate> wide;
        if (full || cut)
            wide = scan(*current, roi_);
        if (cut) {
            seed_shot_ = false;
            if (!wide.empty()) {
                auto& first = wide.front();
                return {TrackStatus::review, TrackReason::shot_boundary, TrackSource::wide,
                        TrackRegion{first.grid, std::move(first.regions)}};
            }
        }
        if (!seed_shot_)
            return {TrackStatus::undetected, cut ? TrackReason::shot_boundary : TrackReason::new_shot,
                    TrackSource::none, {}};

        const auto& last = *result_.at(reference_->ordinal).region;
        const auto& previous = result_.at(previous_->ordinal);
        const auto gap = std::abs(current->ordinal - reference_->ordinal);
        const bool hybrid = policy_ == ScanPolicy::hybrid;
        const bool periodic = hybrid &&
            std::abs(static_cast<long double>(current->pts) - last_wide_pts_) * time_base_ >= 0.5;
        TrackMatch local;
        if (!full && gap == 1) {
            local = local_match(*reference_, *current, last);
            if (local.region && !local.ambiguous) {
                // A stable local mask already supplies this frame's grid confirmation.
                const auto before = track_bounds(last.regions), after = track_bounds(local.region->regions);
                const bool stable = same_track_position(last, *local.region) &&
                    std::abs((after.right - after.left) - (before.right - before.left)) <= last.grid.width &&
                    std::abs((after.bottom - after.top) - (before.bottom - before.top)) <= last.grid.height;
                if (!periodic || stable)
                    return {TrackStatus::confirmed, TrackReason::none, TrackSource::local, std::move(local.region)};
            }
        }

        const auto& raster = current->raster;
        const auto reach = static_cast<double>(std::min<std::int64_t>(gap, 12));
        const double width = raster.width, height = raster.height;
        const int dx = static_cast<int>(std::clamp(velocity_x_ * reach, -width, width));
        const int dy = static_cast<int>(std::clamp(velocity_y_ * reach, -height, height));
        const auto associate = [&](const std::vector<Candidate>& candidates) {
            return find_track(reference_->raster, raster, last, candidates, dx, dy, gap, stop_);
        };

        TrackMatch match;
        const bool bounded = hybrid && !periodic && gap >= 8 &&
            previous.status == TrackStatus::undetected &&
            std::abs(current->ordinal - last_wide_frame_) < 4;
        if (bounded) {
            const auto search = recovery_area(last, roi_, dx, dy, gap);
            auto candidates = scan(*current, search);
            match = associate(candidates);
            if (match.region && search != roi_)
                match = associate(scan(*current, roi_));
        } else {
            if (!full)
                wide = scan(*current, roi_);
            match = associate(wide);
        }

        if (local.region && !local.ambiguous) {
            if (match.region && !same_track_position(*local.region, *match.region))
                return {TrackStatus::review, TrackReason::competing_candidates, TrackSource::wide,
                        std::move(match.region)};
            return {TrackStatus::confirmed, TrackReason::none, TrackSource::local, std::move(local.region)};
        }
        if (full && gap == 1 && match.region && !match.ambiguous &&
            same_track_position(last, *match.region))
            return {TrackStatus::confirmed, TrackReason::none, TrackSource::wide, std::move(match.region)};
        if (!match.region) {
            if (local.ambiguous)
                return {TrackStatus::review, TrackReason::competing_candidates, TrackSource::local,
                        std::move(local.region)};
            return {TrackStatus::undetected, TrackReason::no_match, TrackSource::none, {}};
        }
        if (match.ambiguous)
            return {TrackStatus::review, TrackReason::competing_candidates, TrackSource::wide,
                    std::move(match.region)};

        if (previous.reason == TrackReason::awaiting_confirmation) {
            auto follows = local_match(*previous_, *current, *previous.region);
            if (follows.region && !follows.ambiguous && same_track_position(*follows.region, *match.region)) {
                auto& confirmed = result_.at(previous_->ordinal);
                confirmed.status = TrackStatus::confirmed;
                confirmed.reason = TrackReason::none;
                update_reference(previous_, *confirmed.region);
                return {TrackStatus::confirmed, TrackReason::none, TrackSource::wide, std::move(match.region)};
            }
        }
        return {TrackStatus::review, TrackReason::awaiting_confirmation, TrackSource::wide,
                std::move(match.region)};
    }

    void update_reference(const std::shared_ptr<const Frame>& frame, const TrackRegion& region) {
        const auto from = track_bounds(result_.at(reference_->ordinal).region->regions);
        const auto to = track_bounds(region.regions);
        const auto frames = static_cast<double>(std::abs(frame->ordinal - reference_->ordinal));
        velocity_x_ = (to.left - from.left + to.right - from.right) / (2 * frames);
        velocity_y_ = (to.top - from.top + to.bottom - from.bottom) / (2 * frames);
        reference_ = frame;
    }

    Track& result_;
    std::shared_ptr<const Frame> reference_, previous_;
    Rect roi_;
    std::stop_token stop_;
    const Progress& progress_;
    TrackMetrics& metrics_;
    ScanPolicy policy_;
    double time_base_;
    std::int64_t last_wide_pts_, last_wide_frame_;
    double velocity_x_ = 0, velocity_y_ = 0;
    bool seed_shot_ = true;
};

}

Track track_video(const Media& media, const std::filesystem::path& source,
                  const VideoIndex& index, const Edit& edit, std::stop_token stop,
                  const Progress& progress, TrackOptions options, TrackMetrics* output_metrics) {
    validate(edit, {index.info.width, index.info.height, 0, {}});
    if (edit.end > index.frames || !edit.mask || edit.mask->ordinal < edit.first ||
        edit.mask->ordinal >= edit.end)
        throw std::invalid_argument("Include the accepted frame in the selected range.");

    TrackRegion initial{edit.grid, {}};
    for (const auto region : edit.mask->regions) {
        const auto clipped = intersect(region, edit.roi);
        if (!clipped.empty())
            initial.regions.push_back(clipped);
    }
    if (initial.regions.empty())
        throw std::invalid_argument("Include the accepted mask in the ROI.");

    const auto seed_ordinal = edit.mask->ordinal;
    TrackMetrics metrics;
    IndexedReader reader(media, source, index, options.seek);
    const auto read = [&](std::int64_t ordinal) {
        const auto start = std::chrono::steady_clock::now();
        auto frame = reader.read(ordinal, stop);
        metrics.decode_time += std::chrono::steady_clock::now() - start;
        return frame;
    };
    const auto seed = std::make_shared<const Frame>(read(seed_ordinal));
    if (seed->raster.width != index.info.width || seed->raster.height != index.info.height)
        throw std::runtime_error("The source dimensions changed. Reopen the video.");
    Track result;
    result.emplace(seed_ordinal,
                   TrackFrame{TrackStatus::confirmed, TrackReason::none, TrackSource::seed, std::move(initial)});
    progress(1);
    const auto frame_bytes = seed->raster.pixels.size();
    const double time_base = static_cast<double>(index.info.time_base_num) / index.info.time_base_den;
    metrics.peak_raster_bytes = frame_bytes *
        static_cast<std::size_t>(std::min<std::int64_t>(4, edit.end - edit.first));
    {
        TrackPass pass(result, seed, edit.roi, stop, progress, metrics, options.policy, time_base);
        for (auto ordinal = seed_ordinal + 1; ordinal < edit.end; ++ordinal)
            pass.advance(read(ordinal));
    }

    // Decode backward-tracking batches in presentation order and reuse their buffers.
    constexpr std::size_t cache_bytes = 64 * 1024 * 1024;
    const auto batch_size = static_cast<std::int64_t>(
        std::clamp<std::size_t>(cache_bytes / std::max<std::size_t>(1, frame_bytes), 1, 128));
    TrackPass pass(result, seed, edit.roi, stop, progress, metrics, options.policy, time_base);
    for (auto end = seed_ordinal; end > edit.first;) {
        const auto first = std::max(edit.first, end - batch_size);
        std::vector<Frame> batch;
        batch.reserve(static_cast<std::size_t>(end - first));
        // The seed and up to two frames from the previous batch can remain live.
        const auto live_frames = std::min<std::int64_t>(edit.end - edit.first, end - first + 3);
        metrics.peak_raster_bytes = std::max(metrics.peak_raster_bytes,
                                             frame_bytes * static_cast<std::size_t>(live_frames));
        for (auto ordinal = first; ordinal < end; ++ordinal)
            batch.push_back(read(ordinal));

        for (auto it = batch.rbegin(); it != batch.rend(); ++it)
            pass.advance(std::move(*it));
        end = first;
    }
    check_cancelled(stop);
    metrics.decode = reader.metrics();
    if (output_metrics)
        *output_metrics = metrics;
    return result;
}

TemporalRestorer::TemporalRestorer(const Media& media, const std::filesystem::path& source,
                                   const VideoIndex& index, const Track& track, const ScannedFrames* scanned)
    : reader_(media, source, index), index_(index), track_(track), scanned_(scanned) {}

void TemporalRestorer::screen(CachedFrame& source, const TrackRegion& region, std::stop_token stop) {
    if (source.verified)
        return;
    const auto& raster = source.frame.raster;
    const Rect image{0, 0, raster.width, raster.height};
    const auto expand = [&](Rect rect, int margin) {
        return intersect({rect.left - margin, rect.top - margin,
                          rect.right + margin, rect.bottom + margin}, image);
    };
    const auto bounds = track_bounds(region.regions);
    const auto verified = expand(bounds, 2 * motion_search_radius + 64);
    for (const auto rect : region.regions)
        source.obscured.push_back(expand(rect, 2));
    const auto ordinal = static_cast<std::size_t>(source.frame.ordinal);
    if (scanned_ && ordinal < scanned_->size())
        for (const auto& candidate : (*scanned_)[ordinal])
            for (const auto rect : candidate.regions)
                source.obscured.push_back(expand(rect, 2));
    for (const auto& candidate : detect(raster, verified, stop))
        for (const auto rect : candidate.regions)
            source.obscured.push_back(expand(rect, 2));
    check_cancelled(stop);
    source.verified = verified;
}

DirectEvidence TemporalRestorer::evidence(const Frame& target, const Edit& edit, std::stop_token stop) {
    constexpr std::size_t budget = 256 * 1024 * 1024;
    const auto capacity = budget / std::max<std::size_t>(1, target.raster.pixels.size());
    if (capacity < 5 || track_.size() < 3)
        return {};
    // Reserve the other buffers used by the export decoder and the edited frame.
    const auto radius = static_cast<std::int64_t>(
        std::min<std::size_t>(temporal_neighbors, (capacity - 3) / 2));
    const auto first = std::max(track_.begin()->first, target.ordinal - radius);
    const auto last = std::min(track_.rbegin()->first, target.ordinal + radius);
    cache_.erase(cache_.begin(), cache_.lower_bound(first));
    cache_.erase(cache_.upper_bound(last), cache_.end());
    for (auto ordinal = first; ordinal <= last; ++ordinal) {
        if (!cache_.contains(ordinal))
            cache_.emplace(ordinal, CachedFrame{ordinal == target.ordinal ? target : reader_.read(ordinal, stop)});
    }

    std::vector<TemporalReference> references;
    const long double time_base = static_cast<long double>(index_.info.time_base_num) / index_.info.time_base_den;
    for (const int direction : {-1, 1}) {
        const auto* previous = &target;
        for (auto ordinal = target.ordinal + direction; ordinal >= first && ordinal <= last; ordinal += direction) {
            check_cancelled(stop);
            auto& source = cache_.at(ordinal);
            const auto dt = std::abs(static_cast<long double>(source.frame.pts) - target.pts) * time_base;
            if (dt > 0.5 || scene_boundary(previous->raster, source.frame.raster))
                break;
            previous = &source.frame;
            const auto entry = track_.find(ordinal);
            if (entry == track_.end() || entry->second.status != TrackStatus::confirmed ||
                !entry->second.region || entry->second.region->regions.empty())
                continue;
            screen(source, *entry->second.region, stop);
            references.push_back({source.frame.raster, *source.verified, source.obscured});
        }
    }
    return collect_evidence(target.raster, edit, references, stop);
}

void restore_frame(Frame& frame, const Edit& edit, const Track* track, int iterations,
                   std::stop_token stop, TemporalRestorer* temporal, std::vector<Rect>* observed) {
    if (observed)
        observed->clear();
    if (!track) {
        restore(frame.raster, frame.ordinal, edit, iterations, stop);
        return;
    }
    const auto found = track->find(frame.ordinal);
    if (found == track->end() || found->second.status != TrackStatus::confirmed || !found->second.region ||
        frame.ordinal < edit.first || frame.ordinal >= edit.end)
        return;

    const auto& region = *found->second.region;
    const Edit tracked{edit.first, edit.end, edit.roi, region.grid, FrameMask{frame.ordinal, region.regions}};
    restore_edit_frame(frame, tracked, iterations, stop, temporal, observed);
}

void restore_edit_frame(Frame& frame, const Edit& edit, int iterations, std::stop_token stop,
                        TemporalRestorer* temporal, std::vector<Rect>* observed) {
    if (observed)
        observed->clear();
    if (!temporal) {
        restore(frame.raster, frame.ordinal, edit, iterations, stop);
        return;
    }
    const auto evidence = temporal->evidence(frame, edit, stop);
    restore(frame.raster, frame.ordinal, edit, iterations, stop, evidence.samples.empty() ? nullptr : &evidence);
    if (!observed || stop.stop_requested())
        return;
    const auto bounds = evidence.bounds;
    std::vector<std::size_t> above, row;
    for (int y = bounds.top; y < bounds.bottom; ++y) {
        std::size_t previous = 0;
        const auto add_run = [&](int left, int right) {
            if (left == right)
                return;
            while (previous < above.size() && (*observed)[above[previous]].left < left)
                ++previous;
            if (previous < above.size()) {
                const auto index = above[previous];
                auto& rect = (*observed)[index];
                if (rect.left == left && rect.right == right) {
                    rect.bottom = y + 1;
                    row.push_back(index);
                    return;
                }
            }
            row.push_back(observed->size());
            observed->push_back({left, y, right, y + 1});
        };
        int start = bounds.left;
        for (int x = bounds.left; x < bounds.right; ++x) {
            if (evidence.at(x, y)->confidence > 0)
                continue;
            add_run(start, x);
            start = x + 1;
        }
        add_run(start, bounds.right);
        above.swap(row);
        row.clear();
    }
}

void export_video(const Media& media, const std::filesystem::path& source,
                  const VideoIndex& index, const Edit& edit, const ExportOptions& options,
                  std::stop_token stop, const Progress& progress, const Track* track) {
    validate(edit, {index.info.width, index.info.height, 0, {}});
    if (edit.end > index.frames)
        throw std::invalid_argument("The selected range extends past the end of the video.");

    std::optional<TemporalRestorer> temporal;
    if (track)
        temporal.emplace(media, source, index, *track);
    write_video(media, source, index, options, stop, progress, [&](Frame& frame) {
        restore_frame(frame, edit, track, 200, stop, temporal ? &*temporal : nullptr);
    });
}

void write_video(const Media& media, const std::filesystem::path& source, const VideoIndex& index,
                 const ExportOptions& options, std::stop_token stop, const Progress& progress,
                 const std::function<void(Frame&)>& process) {
    auto reader = media.open(source);
    auto current = reader->next();
    if (!current)
        throw std::runtime_error("The source video has no readable frames.");
    auto writer = media.create(source, options);
    std::int64_t written = 0;
    while (current) {
        check_cancelled(stop);
        if (written >= index.frames || current->ordinal != written ||
            (index.timing && current->pts != index.timing->at(static_cast<std::size_t>(written)).pts))
            throw std::runtime_error("The source video changed. Reopen the video.");
        auto next = reader->next();
        if (next)
            current->duration = next->pts - current->pts;
        process(*current);
        check_cancelled(stop);
        writer->write(*current, stop);
        progress(++written);
        current = std::move(next);
    }
    if (written != index.frames)
        throw std::runtime_error("The source frame count changed. Reopen the video.");
    writer->finish(stop);
}

}
