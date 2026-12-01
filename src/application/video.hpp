#pragma once

#include "domain/tracking.hpp"
#include "domain/temporal.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>

namespace mosaic {

struct VideoInfo {
    int width;
    int height;
    int time_base_num;
    int time_base_den;
    double pixel_aspect;
    int quarter_turns;
    bool has_audio;
};

struct Frame {
    Raster raster;
    std::int64_t ordinal;
    std::int64_t pts;
    std::int64_t duration;
    bool native_timestamp = true;
    bool seek_anchor = false;
};

enum class Profile { mp4, lossless };

struct ExportOptions {
    std::filesystem::path destination;
    Profile profile;
    bool copy_audio;
    bool overwrite;
};

class Reader {
public:
    virtual ~Reader() = default;
    virtual VideoInfo info() const = 0;
    virtual std::optional<Frame> next(bool pixels = true) = 0;
    virtual bool seek(std::int64_t, std::int64_t) { return false; }
};

class Writer {
public:
    virtual ~Writer() = default;
    virtual void write(const Frame& frame, std::stop_token stop) = 0;
    virtual void finish(std::stop_token stop) = 0;
};

class Media {
public:
    virtual ~Media() = default;
    virtual std::unique_ptr<Reader> open(const std::filesystem::path& path) const = 0;
    virtual std::unique_ptr<Writer> create(const std::filesystem::path& source,
                                           const ExportOptions& options) const = 0;
};

struct FrameTiming {
    std::int64_t pts, duration;
};

struct SeekIndex {
    std::vector<FrameTiming> timeline;
    std::vector<std::int64_t> anchors;
};

struct VideoIndex {
    VideoInfo info;
    std::int64_t frames;
    std::shared_ptr<const SeekIndex> seek{};
    std::shared_ptr<const std::vector<FrameTiming>> timing{};
};

using ScannedFrames = std::vector<std::vector<Candidate>>;
using Progress = std::function<void(std::int64_t)>;
VideoIndex index_video(const Media& media, const std::filesystem::path& source,
                       std::stop_token stop, const Progress& progress);

struct DecodeMetrics {
    std::uint64_t frames = 0;
    std::uint64_t seek_successes = 0;
    std::uint64_t seek_fallbacks = 0;
};

class IndexedReader {
public:
    IndexedReader(const Media& media, std::filesystem::path source,
                  const VideoIndex& index, bool allow_seek = true);
    Frame read(std::int64_t ordinal, std::stop_token stop);
    const DecodeMetrics& metrics() const { return metrics_; }

private:
    Frame decode_to(std::int64_t ordinal, std::stop_token stop);
    const Media& media_;
    std::filesystem::path source_;
    VideoIndex index_;
    std::unique_ptr<Reader> reader_;
    std::int64_t next_ = 0;
    bool allow_seek_, verifying_ = false, expect_anchor_ = false;
    DecodeMetrics metrics_;
};

class Preview {
public:
    Frame frame(const Media& media, const std::filesystem::path& source,
                std::int64_t ordinal, std::stop_token stop);
    std::vector<Candidate> candidates(const Media& media, const std::filesystem::path& source,
                                      std::int64_t ordinal, Rect roi, std::stop_token stop);
private:
    std::filesystem::path source_;
    std::unique_ptr<Reader> reader_;
    std::optional<Frame> frame_;
};

enum class TrackStatus { confirmed, review, undetected };
enum class TrackReason { none, no_match, competing_candidates, awaiting_confirmation, shot_boundary, new_shot };
enum class TrackSource { none, seed, local, wide, manual };

struct TrackFrame {
    TrackStatus status;
    TrackReason reason;
    TrackSource source;
    std::optional<TrackRegion> region;
};

using Track = std::map<std::int64_t, TrackFrame>;

enum class ScanPolicy { recovery, hybrid, full };

struct TrackOptions {
    ScanPolicy policy = ScanPolicy::hybrid;
    bool seek = true;
};

struct TrackMetrics {
    DecodeMetrics decode;
    std::chrono::nanoseconds decode_time{}, local_time{}, wide_time{};
    std::uint64_t local_searches = 0, wide_searches = 0;
    std::size_t peak_raster_bytes = 0;
};

Track track_video(const Media& media, const std::filesystem::path& source,
                  const VideoIndex& index, const Edit& edit, std::stop_token stop,
                  const Progress& progress, TrackOptions options = {}, TrackMetrics* metrics = nullptr);
class TemporalRestorer {
public:
    TemporalRestorer(const Media& media, const std::filesystem::path& source,
                     const VideoIndex& index, const Track& track, const ScannedFrames* scanned = nullptr);
    DirectEvidence evidence(const Frame& target, const Edit& edit, std::stop_token stop);

private:
    struct CachedFrame {
        Frame frame;
        std::optional<Rect> verified{};
        std::vector<Rect> obscured{};
    };

    void screen(CachedFrame& source, const TrackRegion& region, std::stop_token stop);
    IndexedReader reader_;
    VideoIndex index_;
    const Track& track_;
    const ScannedFrames* scanned_;
    std::map<std::int64_t, CachedFrame> cache_;
};

void restore_frame(Frame& frame, const Edit& edit, const Track* track,
                   int iterations, std::stop_token stop, TemporalRestorer* temporal = nullptr,
                   std::vector<Rect>* observed = nullptr);

void restore_edit_frame(Frame& frame, const Edit& edit, int iterations, std::stop_token stop,
                        TemporalRestorer* temporal, std::vector<Rect>* observed);
void write_video(const Media& media, const std::filesystem::path& source, const VideoIndex& index,
                 const ExportOptions& options, std::stop_token stop, const Progress& progress,
                 const std::function<void(Frame&)>& process);

void export_video(const Media& media, const std::filesystem::path& source,
                  const VideoIndex& index, const Edit& edit, const ExportOptions& options,
                  std::stop_token stop, const Progress& progress, const Track* track = nullptr);
void check_cancelled(std::stop_token stop);

}
