#include "infrastructure/ffmpeg_media.hpp"

#include <iostream>
#include <stdexcept>
#include <string_view>

int main(int argc, char** argv) {
    using namespace mosaic;
    if (argc != 5)
        return 2;
    try {
        FFmpegMedia media;
        const std::filesystem::path input = argv[1], output = argv[2];
        const auto index = index_video(media, input, {}, [](auto) {});
        const std::string_view mode = argv[4];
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
            for (auto ordinal = edit.first; ordinal < edit.end; ++ordinal) {
                const bool visible = (3 <= ordinal && ordinal <= 8) ||
                                     (12 <= ordinal && ordinal <= 17) ||
                                     (24 <= ordinal && ordinal <= 34);
                if ((track->at(ordinal).status == TrackStatus::confirmed) != visible)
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
