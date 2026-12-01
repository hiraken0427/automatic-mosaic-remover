#include "application/session.hpp"
#include "infrastructure/ffmpeg_media.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace {

void verify_indexed(const mosaic::Media& media, const std::filesystem::path& input,
                    const mosaic::VideoIndex& index) {
    using namespace mosaic;
    if (!index.seek)
        throw std::runtime_error("The fixture did not produce an independent seek anchor.");
    auto reader = media.open(input);
    std::vector<Frame> sequential;
    while (auto frame = reader->next())
        sequential.push_back(std::move(*frame));
    const auto compare = [&](const Frame& frame, std::int64_t ordinal) {
        const auto& expected = sequential.at(static_cast<std::size_t>(ordinal));
        if (frame.ordinal != expected.ordinal || frame.pts != expected.pts ||
            frame.duration != expected.duration || frame.raster.pixels != expected.raster.pixels)
            throw std::runtime_error("Indexed and sequential decoding differ.");
    };

    const auto anchor = index.seek->anchors.back();
    IndexedReader indexed(media, input, index);
    for (auto ordinal = index.frames; ordinal-- > 0;)
        compare(indexed.read(ordinal, {}), ordinal);
    compare(indexed.read(anchor, {}), anchor);
    compare(indexed.read(index.frames - 1, {}), index.frames - 1);
    if (indexed.metrics().seek_successes < 2 || indexed.metrics().seek_fallbacks)
        throw std::runtime_error("Native seeking was not exercised.");

    auto invalid = index;
    auto timing = std::make_shared<SeekIndex>(*index.seek);
    timing->timeline.at(static_cast<std::size_t>(anchor)).duration++;
    invalid.seek = std::move(timing);
    IndexedReader fallback(media, input, invalid);
    compare(fallback.read(anchor, {}), anchor);
    if (fallback.metrics().seek_fallbacks != 1 || fallback.metrics().seek_successes)
        throw std::runtime_error("An inconsistent seek index did not use the sequential fallback.");
}

int temporal_left(std::string_view mode, int ordinal) {
    if (mode == "temporal")
        return ordinal < 4 ? 16 : ordinal > 5 ? 160 : 80;
    if (mode == "temporal-occlusion" || mode == "temporal-unrelated")
        return ordinal == 2 || ordinal == 6 ? 160 : 80;
    if (mode == "temporal-cut")
        return ordinal >= 6 ? 160 : 80;
    return 80;
}

void verify_temporal(const mosaic::Media& media, const std::filesystem::path& input,
                    const std::filesystem::path& output, const mosaic::VideoIndex& index,
                    std::string_view mode) {
    using namespace mosaic;
    if (index.frames != 9 || index.info.width != 240 || index.info.height != 192)
        throw std::runtime_error("Unexpected temporal fixture.");
    Track track;
    for (int i = 0; i < index.frames; ++i) {
        const int left = temporal_left(mode, i);
        track.emplace(i, TrackFrame{TrackStatus::confirmed, TrackReason::none, TrackSource::manual,
                                    TrackRegion{{8, 8, 0, 0}, {{left, 56, left + 64, 120}}}});
    }
    const Edit edit{0, index.frames, {0, 0, index.info.width, index.info.height}, {8, 8, 0, 0}};
    auto reader = IndexedReader(media, input, index);
    auto single = reader.read(4, {}), restored = single;
    restore_frame(single, edit, &track, 200, {});
    TemporalRestorer temporal(media, input, index, track);
    std::vector<Rect> observed;
    restore_frame(restored, edit, &track, 200, {}, &temporal, &observed);

    if (mode == "temporal") {
        const auto error = [](const Raster& raster) {
            double mae = 0, mse = 0;
            constexpr int samples = 64 * 64 * 3;
            for (int y = 56; y < 120; ++y)
                for (int x = 80; x < 144; ++x)
                    for (int channel = 0; channel < 3; ++channel) {
                        const int truth = (x * 87 + y * 59 + x * y * 13 + 8000 + 11 * channel) & 255;
                        const int difference = raster.pixels[byte_index(raster, x, y, channel)] - truth;
                        mae += std::abs(difference);
                        mse += difference * difference;
                    }
            return std::pair{mae / samples, 10 * std::log10(255.0 * 255.0 * samples / std::max(1.0, mse))};
        };
        const auto [baseline, baseline_psnr] = error(single.raster);
        const auto [with_neighbors, psnr] = error(restored.raster);
        std::size_t coverage = 0;
        for (const auto area : observed)
            coverage += static_cast<std::size_t>(area.right - area.left) * (area.bottom - area.top);
        std::cout << "Temporal masked MAE " << baseline << " -> " << with_neighbors
                  << ", PSNR " << baseline_psnr << " -> " << psnr << " dB, observed "
                  << coverage << "/4096 pixels.\n";
        if (coverage < 3072 || with_neighbors >= 0.35 * baseline || psnr <= baseline_psnr)
            throw std::runtime_error("Visible references did not improve reconstruction.");
        auto preview = reader.read(4, {});
        std::vector<Rect> preview_observed;
        restore_frame(preview, edit, &track, 60, {}, &temporal, &preview_observed);
        if (preview_observed != observed)
            throw std::runtime_error("Preview and export used different evidence.");
        export_video(media, input, index, edit, {output, Profile::lossless, false, false}, {},
                     [](auto) {}, &track);
        IndexedReader exported(media, output, index_video(media, output, {}, [](auto) {}));
        if (exported.read(4, {}).raster.pixels != restored.raster.pixels)
            throw std::runtime_error("Export did not use the temporal result.");
    } else if (!observed.empty() || restored.raster.pixels != single.raster.pixels) {
        throw std::runtime_error("Unreliable temporal evidence changed the single-frame fallback.");
    }
}

void require(bool valid, const char* message) {
    if (!valid)
        throw std::runtime_error(message);
}

void verify_session(const mosaic::Media& media, const std::filesystem::path& input,
                    const std::filesystem::path& output, const mosaic::VideoIndex& index) {
    using namespace mosaic;
    const Rect image{0, 0, index.info.width, index.info.height};
    const TrackRegion left{{8, 12, 4, 10}, {{20, 22, 100, 106}}};
    const TrackRegion right{{10, 8, 4, 6}, {{134, 30, 214, 110}}};
    const Rect clipped{24, 24, 98, 102};

    std::stop_source stop;
    auto partial = scan_video(media, input, index, stop.get_token(), [&](auto count) {
        if (count == 3)
            stop.request_stop();
    });
    MosaicSession session;
    session.publish(std::move(partial));
    require(session.examined() == 3 && !session.proposals(3), "A cancelled scan exposed an unexamined frame.");
    const auto left_id = session.approve({{0, left}, {1, left}, {6, left}}, clipped, index);
    const auto right_id = session.approve({{1, right}, {4, right}, {5, right}}, image, index);
    session.save(left_id);
    auto results = scan_video(media, input, index, {}, [](auto) {});
    require(results.size() == 8 && results[2].empty() && results[3].empty(),
            "A full scan did not distinguish examined empty frames.");
    session.publish(std::move(results));
    const auto has = [&](int ordinal, const TrackRegion& target) {
        const auto expected = target.grid;
        const auto area = target.regions.front();
        return std::ranges::any_of(*session.proposals(ordinal), [&](const Candidate& candidate) {
            return candidate.grid.width == expected.width && candidate.grid.height == expected.height &&
                !intersect(area, track_bounds(candidate.regions)).empty();
        });
    };
    require(has(0, left) && has(1, left) && has(1, right) && has(5, right) && has(6, left),
            "The scan missed a mosaic on either side of a gap or a second mosaic on the same frame.");
    session.publish(ScannedFrames(3));
    require(session.examined() == 8 && session.proposals(0)->empty() && has(6, left),
            "A partial rescan did not replace only the examined prefix.");
    require(session.items().size() == 2 && session.items().at(left_id).saved &&
            session.items().at(left_id).frames.at(0).front().regions.front() == clipped &&
            !session.items().at(right_id).saved, "Rescanning changed approved or saved masks.");

    const auto plan = session.plan(index);
    require(plan.edits.size() == 5 && !plan.edits.contains(2) && !plan.edits.contains(3) &&
            !plan.edits.contains(7) && plan.edits.at(1).size() == 2,
            "Export did not retain simultaneous edits or exclude orange proposals and gaps.");
    require(plan.intervals.size() == 4 &&
            plan.intervals[0].saved && plan.intervals[0].first == 0 && plan.intervals[0].last == 1 &&
            !plan.intervals[1].saved && plan.intervals[1].first == 1 && plan.intervals[1].last == 1 &&
            plan.intervals[2].first == 4 && plan.intervals[2].last == 5 &&
            plan.intervals[3].saved && plan.intervals[3].first == 6 && plan.intervals[3].last == 6,
            "Export confirmation merged distinct intervals or lost a returning edit.");
    session.remove(left_id);
    require(plan.edits.at(1).size() == 2 && session.plan(index).edits.at(1).size() == 1,
            "An open export plan changed with the session.");
    auto overlapping = right;
    overlapping.grid.phase_x -= overlapping.grid.width;
    const auto equivalent_id = session.approve({{1, overlapping}}, image, index);
    require(session.plan(index).edits.at(1).size() == 1, "Equivalent grids were not combined.");
    session.remove(equivalent_id);
    overlapping.grid.phase_y++;
    session.approve({{1, overlapping}}, image, index);
    require(session.plan(index, 0).edits.empty(), "An unrelated overlap blocked the current preview.");
    bool conflict = false;
    try {
        session.plan(index);
    } catch (const std::invalid_argument& error) {
        conflict = std::string_view(error.what()).find("frame 2") != std::string_view::npos;
    }
    require(conflict, "An incompatible overlapping grid was allowed in the export.");

    export_session(media, input, index, plan, {output, Profile::lossless, false, false}, {}, [](auto) {});
    std::cout << "Full scan, cancellation prefix, saved and approved masks, gaps, and simultaneous edits passed.\n";
}

void verify_bulk_approval(const mosaic::Media& media, const std::filesystem::path& input,
                          const std::filesystem::path& output, const mosaic::VideoIndex& index) {
    using namespace mosaic;
    const Rect image{0, 0, index.info.width, index.info.height};
    const Candidate left{{8, 12, 4, 10}, {{20, 22, 100, 106}}, 1.0F};
    const Candidate alternative{{6, 6, 2, 2}, {{14, 18, 110, 112}}, 0.85F};
    const Candidate right{{10, 8, 4, 6}, {{134, 30, 214, 110}}, 0.8F};

    MosaicSession session;
    require(!session.has_scan_proposals(), "An empty session offered bulk approval.");
    session.publish({{left, alternative}, {left, alternative, right}, {}, {}, {right}, {right}, {left}});
    require(session.has_scan_proposals(), "A partial scan with candidates did not enable bulk approval.");
    const auto saved = session.approve({{0, {{4, 4, 0, 0}, {{32, 40, 48, 60}}}}}, image, index);
    session.save(saved);
    std::stop_source stop;
    bool cancelled = false;
    try {
        session.prepare_scan_approval(index, stop.get_token(), [&](auto count) {
            if (count == 2)
                stop.request_stop();
        });
    } catch (const std::runtime_error& error) {
        cancelled = std::string_view(error.what()) == "Cancelled.";
    }
    require(cancelled && session.items().size() == 1, "Canceled bulk approval changed existing edits.");

    const auto id = session.add_batch(session.prepare_scan_approval(index, {}, [](auto) {}));
    require(id && session.items().at(id).batch && session.items().at(id).frames.size() == 5,
            "Bulk approval lost simultaneous or returning candidates.");
    require(session.prepare_scan_approval(index, {}, [](auto) {}).empty(),
            "Repeated bulk approval would duplicate the edit.");
    const auto manual = session.approve({{4, {right.grid, right.regions}}}, image, index);

    const auto plan = session.plan(index);
    require(plan.edits.size() == 5 && !plan.edits.contains(2) && !plan.edits.contains(3) && !plan.edits.contains(7),
            "Bulk export included gaps or an unexamined frame.");
    require(plan.intervals.size() == 4 &&
            plan.intervals[0].id == saved && plan.intervals[0].saved &&
            plan.intervals[1].id == id && plan.intervals[1].first == 0 && plan.intervals[1].last == 1 &&
            plan.intervals[2].id == manual && plan.intervals[2].first == 4 && plan.intervals[2].last == 4 &&
            plan.intervals[3].id == id && plan.intervals[3].first == 5 && plan.intervals[3].last == 6,
            "Bulk intervals did not reflect manual priority and gaps.");
    const auto contains = [](Rect rect, int x, int y) {
        return rect.left <= x && x < rect.right && rect.top <= y && y < rect.bottom;
    };
    const auto grid_at = [&](const std::vector<TrackRegion>& groups, int x, int y) {
        int width = 0;
        for (const auto& group : groups)
            if (std::ranges::any_of(group.regions, [&](Rect rect) { return contains(rect, x, y); })) {
                require(!width, "Two grids write the same pixel after bulk approval.");
                width = group.grid.width;
            }
        return width;
    };
    for (int y = 0; y < index.info.height; ++y)
        for (int x = 0; x < index.info.width; ++x) {
            const int expected = contains({32, 40, 48, 60}, x, y) ? 4 :
                                 contains(left.regions.front(), x, y) ? 8 :
                                 contains(alternative.regions.front(), x, y) ? 6 : 0;
            require(grid_at(plan.edits.at(0), x, y) == expected, "Bulk approval lost pixels or assigned the wrong grid.");
        }
    require(grid_at(plan.edits.at(1), 180, 70) == right.grid.width,
            "Bulk approval lost the disjoint candidate on a frame.");

    MosaicSession local;
    const Candidate candidates[]{left, alternative};
    const Rect roi{23, 20, 70, 90};
    const auto local_id = local.add_batch(local.prepare_frame_approval(1, candidates, roi, index));
    require(local.items().at(local_id).frames.size() == 1 &&
            local.items().at(local_id).frames.at(1).front().regions.front() == Rect{23, 22, 70, 90} &&
            !local.plan(index).edits.contains(0), "Local bulk approval did not honor the frame and ROI.");
    session.remove(id);
    require(session.plan(index).edits.size() == 2, "Removing a batch removed manual or saved edits.");

    export_session(media, input, index, plan, {output, Profile::lossless, false, false}, {}, [](auto) {});
    std::cout << "Bulk approval, overlap priority, cancellation, and removal passed.\n";
}

void verify_long_session() {
    using namespace mosaic;
    const Rect image{0, 0, 240, 160};
    const Candidate a{{8, 12, 0, 0}, {{16, 12, 80, 84}}, 1.0F};
    const Candidate b{{10, 8, 0, 0}, {{140, 24, 200, 104}}, 1.0F};
    constexpr int count = 1208;
    auto timings = std::make_shared<std::vector<FrameTiming>>();
    ScannedFrames scanned(count);
    for (int ordinal = 0; ordinal < count; ++ordinal) {
        timings->push_back({-129 + 33 * ordinal + ordinal / 3, 33});
        if (ordinal < 600 || ordinal == 1207)
            scanned[ordinal].push_back(a);
        if ((ordinal >= 599 && ordinal < 1200) || ordinal == 1207)
            scanned[ordinal].push_back(b);
    }
    const VideoIndex index{{240, 160, 1, 1000, 1, 0, false}, count, {}, timings};
    MosaicSession session;
    session.publish(std::move(scanned));
    auto first_span = session.matching_span(0, a);
    require(first_span.size() == 600 && first_span.rbegin()->first == 599,
            "The first span crossed into a different mosaic.");
    auto second_span = session.matching_span(600, b);
    require(second_span.size() == 601 && second_span.begin()->first == 599 && second_span.rbegin()->first == 1199,
            "The second span crossed an empty frame.");
    const auto id = session.approve(std::move(first_span), image, index);
    session.save(id);
    session.approve(std::move(second_span), image, index);
    session.approve({{1207, {a.grid, a.regions}}}, image, index, id);
    const auto plan = session.plan(index);
    require(plan.intervals.size() == 3 && plan.edits.at(599).size() == 2 &&
            plan.edits.at(1207).size() == 1 && !plan.edits.contains(1200),
            "The 1,208-frame plan lost a later or overlapping edit.");
    require(frame_time(index, 0) == "00分00秒01フレーム" &&
            frame_time(index, 29) == "00分00秒30フレーム" && frame_time(index, 30) == "00分01秒01フレーム",
            "Variable frame-rate display labels used an incorrect time origin or second boundary.");
    const VideoIndex long_video{{240, 160, 2, 25, 1, 0, false}, 3, {},
        std::make_shared<const std::vector<FrameTiming>>(
            std::vector<FrameTiming>{{73, 10}, {46961, 2}, {46963, 2}})};
    require(frame_time(long_video, 2) == "62分31秒02フレーム",
            "Time labels did not retain total minutes or the frame order within the second.");
}

}

int main(int argc, char** argv) {
    using namespace mosaic;
    if (argc != 5)
        return 2;
    try {
        FFmpegMedia media;
        const std::filesystem::path input = argv[1], output = argv[2];
        const std::string_view mode = argv[4];
        if (mode == "duplicate-presentation-time") {
            try {
                index_video(media, input, {}, [](auto) {});
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()).find("non-increasing display timestamps") != std::string_view::npos)
                    return 0;
                throw;
            }
            throw std::runtime_error("Duplicate timestamps unexpectedly produced a display index.");
        }
        const auto index = index_video(media, input, {}, [](auto) {});
        if (mode == "session") {
            verify_long_session();
            verify_session(media, input, output, index);
            return 0;
        }
        if (mode == "bulk") {
            verify_bulk_approval(media, input, output, index);
            return 0;
        }
        if (mode.starts_with("temporal")) {
            verify_temporal(media, input, output, index, mode);
            return 0;
        }
        if (mode == "indexed") {
            verify_indexed(media, input, index);
            return 0;
        }
        if (mode == "open-gop") {
            if (index.seek)
                throw std::runtime_error("An open-GOP recovery point was indexed as an independent anchor.");
            IndexedReader reader(media, input, index);
            const auto last = reader.read(index.frames - 1, {});
            if (last.ordinal != index.frames - 1 || last.raster.pixels.empty() || reader.metrics().seek_successes)
                throw std::runtime_error("The open-GOP fixture did not use sequential decoding.");
            return 0;
        }
        const bool recovery = mode == "recovery";
        if (index.frames != (recovery ? 40 : 8) ||
            (!index.info.has_audio && mode != "tracked" && !recovery))
            throw std::runtime_error("Unexpected fixture frame count or audio.");
        Preview preview;
        for (const auto ordinal : {0, 7, 2, 3, 3}) {
            const auto frame = preview.frame(media, input, ordinal, {});
            if (frame.ordinal != ordinal || frame.raster.pixels.empty())
                throw std::runtime_error("Preview returned the wrong frame.");
        }
        Edit edit{2, 6, {5, 4, 17, 16}, {4, 3, -3, 1}};
        std::optional<Track> track;
        if (mode == "tracked") {
            edit = {1, 7, {0, 0, 142, index.info.height}, {8, 12, 4, 11}};
            auto candidates = preview.candidates(media, input, 3, edit.roi, {});
            if (candidates.empty())
                throw std::runtime_error("No tracking seed found.");
            const auto& seed = candidates.front();
            if (seed.grid.width != 8 || seed.grid.height != 12)
                throw std::runtime_error("Unexpected tracking seed grid.");
            edit.grid = seed.grid;
            edit.mask = FrameMask{3, seed.regions};
            track = track_video(media, input, index, edit, {}, [](auto) {});
            if (track->size() != 6 || track->begin()->first != 1 || track->rbegin()->first != 6 ||
                track->at(6).reason != TrackReason::shot_boundary)
                throw std::runtime_error("Tracking did not cover the range or recognize the scene cut.");
            for (int ordinal = 1; ordinal <= 5; ++ordinal)
                if (track->at(ordinal).status != TrackStatus::confirmed)
                    throw std::runtime_error("A visible frame was left unconfirmed.");
            auto frame = preview.frame(media, input, 2, {});
            const auto before = frame.raster.pixels;
            restore_frame(frame, edit, &*track, 200, {});
            if (before == frame.raster.pixels)
                throw std::runtime_error("The tracked frame was not applied to the preview.");
        }
        if (recovery) {
            edit = {1, 39, {0, 0, index.info.width, index.info.height}, {8, 12, 2, 5}};
            const Rect seed_bounds{122, 29, 210, 125};
            edit.mask = FrameMask{16, {seed_bounds}};
            std::int64_t checked = 0;
            track = track_video(media, input, index, edit, {}, [&](auto count) { checked = count; });
            if (checked != 38 || track->size() != 38)
                throw std::runtime_error("Tracking did not examine every requested frame.");
            const auto baseline = track_video(media, input, index, edit, {}, [](auto) {},
                                              {ScanPolicy::recovery, false});
            for (auto ordinal = edit.first; ordinal < edit.end; ++ordinal) {
                const bool visible = (3 <= ordinal && ordinal <= 8) ||
                                     (12 <= ordinal && ordinal <= 17) ||
                                     (24 <= ordinal && ordinal <= 34);
                const auto& actual = track->at(ordinal);
                const auto& expected = baseline.at(ordinal);
                if ((actual.status == TrackStatus::confirmed) != visible || actual.status != expected.status ||
                    actual.reason != expected.reason || (visible && actual.region->regions != expected.region->regions))
                    throw std::runtime_error("Unexpected confirmation for frame " + std::to_string(ordinal));
            }
            if (track->at(8).source != TrackSource::wide || track->at(24).source != TrackSource::wide)
                throw std::runtime_error("The returning masks did not come from reacquisition.");
            if (track->at(22).reason != TrackReason::competing_candidates ||
                track->at(22).status != TrackStatus::review || !track->at(22).region)
                throw std::runtime_error("Competing mosaics were not held for review.");
            if (track->at(2).reason != TrackReason::shot_boundary ||
                track->at(35).reason != TrackReason::shot_boundary ||
                track->at(36).reason != TrackReason::new_shot)
                throw std::runtime_error("The track crossed a scene cut.");
            auto uncertain = preview.frame(media, input, 22, {});
            const auto original = uncertain.raster.pixels;
            restore_frame(uncertain, edit, &*track, 200, {});
            if (uncertain.raster.pixels != original)
                throw std::runtime_error("Preview restored an unconfirmed frame.");

            std::stop_source tracking_stop;
            bool cancelled = false;
            try {
                track_video(media, input, index, edit, tracking_stop.get_token(), [&](auto count) {
                    if (count == 4)
                        tracking_stop.request_stop();
                });
            } catch (const std::runtime_error& error) {
                if (std::string_view(error.what()) != "Cancelled.")
                    throw;
                cancelled = true;
            }
            if (!cancelled)
                throw std::runtime_error("Tracking returned a result after cancellation.");
        }
        if (mode == "detected") {
            auto candidates = preview.candidates(media, input, 3, edit.roi, {});
            if (candidates.empty())
                throw std::runtime_error("No mosaic candidate found in the lossless fixture.");
            const auto& candidate = candidates.front();
            const auto grid = candidate.grid;
            if (grid.width != 4 || grid.height != 3 || grid.phase_x != 1 || grid.phase_y != 1)
                throw std::runtime_error("Unexpected grid in the lossless fixture.");
            edit.grid = grid;
            edit.mask = FrameMask{3, candidate.regions};
        }
        const auto profile = std::string_view(argv[3]) == "lossless" ? Profile::lossless : Profile::mp4;
        const bool cancel = mode == "cancel";
        std::stop_source stop;
        std::int64_t progress = 0;
        try {
            export_video(media, input, index, edit, {output, profile, true, cancel},
                         stop.get_token(), [&](auto written) {
                progress = written;
                if (cancel)
                    stop.request_stop();
            }, track ? &*track : nullptr);
        } catch (const std::runtime_error&) {
            if (cancel && stop.stop_requested() && progress == 1)
                return 0;
            throw;
        }
        if (cancel || progress != index.frames)
            throw std::runtime_error("Unexpected export completion.");
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
