#define SDL_MAIN_HANDLED
#include <SDL.h>
#include <imgui.h>
#include <backends/imgui_impl_sdl2.h>
#include <backends/imgui_impl_sdlrenderer2.h>

#include "application/session.hpp"
#include "infrastructure/ffmpeg_media.hpp"
#include "presentation/time_glyphs.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <thread>

namespace {

using namespace mosaic;
namespace fs = std::filesystem;

template<class T>
T* sdl(T* pointer) {
    if (!pointer)
        throw std::runtime_error(SDL_GetError());
    return pointer;
}

struct SDLSession {
    SDLSession() {
        SDL_SetMainReady();
        if (SDL_Init(SDL_INIT_VIDEO) != 0)
            throw std::runtime_error(SDL_GetError());
    }
    ~SDLSession() { SDL_Quit(); }
};

struct GUIContext {
    GUIContext() {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;
        ImGui::StyleColorsDark();
        auto& atlas = *ImGui::GetIO().Fonts;
        atlas.AddFontDefault();
        static constexpr ImWchar ranges[]{0x30d5, 0x30d5, 0x30e0, 0x30e0, 0x30ec, 0x30ec,
                                          0x30fc, 0x30fc, 0x5206, 0x5206, 0x79d2, 0x79d2, 0};
        ImFontConfig font;
        font.MergeMode = true;
        font.FontDataOwnedByAtlas = false;
        font.GlyphOffset.y = 1;
        atlas.AddFontFromMemoryTTF(mosaic_time_glyphs, sizeof mosaic_time_glyphs, 13.0F, &font, ranges);
    }
    ~GUIContext() { ImGui::DestroyContext(); }
};

struct GUIBackends {
    GUIBackends(SDL_Window* window, SDL_Renderer* renderer) {
        if (!ImGui_ImplSDL2_InitForSDLRenderer(window, renderer))
            throw std::runtime_error("Could not start the SDL input backend.");
        if (!ImGui_ImplSDLRenderer2_Init(renderer)) {
            ImGui_ImplSDL2_Shutdown();
            throw std::runtime_error("Could not start the SDL renderer backend.");
        }
    }
    ~GUIBackends() {
        ImGui_ImplSDLRenderer2_Shutdown();
        ImGui_ImplSDL2_Shutdown();
    }
};

using Texture = std::unique_ptr<SDL_Texture, decltype(&SDL_DestroyTexture)>;

Texture upload(SDL_Renderer* renderer, const Raster& raster) {
    Texture result(sdl(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB24, SDL_TEXTUREACCESS_STATIC,
                                        raster.width, raster.height)), SDL_DestroyTexture);
    if (SDL_UpdateTexture(result.get(), nullptr, raster.pixels.data(), raster.stride) != 0)
        throw std::runtime_error(SDL_GetError());
    return result;
}

fs::path path_from_input(const char* value) {
    const auto* utf8 = reinterpret_cast<const char8_t*>(value);
    return fs::path(std::u8string(utf8));
}

enum class Job { open, original, detect, scan, approve, track, restored, export_video };

struct Result {
    std::optional<VideoIndex> index;
    std::optional<Frame> frame;
    std::string error;
    std::vector<Candidate> candidates{};
    std::shared_ptr<const Track> track{};
    std::vector<Rect> observed{};
    std::vector<Rect> edited{};
    std::optional<ScannedFrames> scanned{};
    std::optional<FrameRegions> batch{};
};

struct PendingExport {
    ExportOptions options;
    std::shared_ptr<const ExportPlan> plan;
    std::vector<std::string> times;
};

constexpr ImU32 orange = IM_COL32(255, 155, 49, 125);
constexpr ImU32 green = IM_COL32(59, 213, 97, 155);
constexpr ImU32 pink = IM_COL32(255, 91, 184, 155);

ImVec4 color(ImU32 value) {
    auto rgba = ImGui::ColorConvertU32ToFloat4(value);
    rgba.w = 1;
    return rgba;
}

const char* track_reason(TrackReason reason) {
    switch (reason) {
    case TrackReason::competing_candidates: return "Competing candidates";
    case TrackReason::awaiting_confirmation: return "Awaiting another matching frame";
    case TrackReason::shot_boundary: return "Scene cut";
    case TrackReason::new_shot: return "Outside the accepted shot";
    case TrackReason::no_match: return "No reliable match";
    case TrackReason::none: return "";
    }
    return "";
}

ImVec2 orient(ImVec2 point, int turns) {
    for (int i = 0; i < turns; ++i)
        point = {point.y, 1 - point.x};
    return point;
}

class Editor {
public:
    explicit Editor(SDL_Renderer* renderer) : renderer_(renderer) {}

    void open(const fs::path& source) {
        if (busy() || pending_export_)
            return;
        start(Job::open, [this, source](std::stop_token stop) {
            auto index = index_video(media_, source, stop, [this](auto count) { progress_ = count; });
            preview_ = Preview{};
            auto frame = preview_.frame(media_, source, 0, stop);
            return Result{index, std::move(frame), {}};
        });
        pending_source_ = source;
        const auto name = source.u8string();
        if (name.size() < input_.size()) {
            std::copy_n(reinterpret_cast<const char*>(name.data()), name.size(), input_.data());
            input_[name.size()] = '\0';
        }
    }

    void draw() {
        collect();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);
        ImGui::Begin("Mosaic Remover", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                               ImGuiWindowFlags_NoSavedSettings);
        const bool running = busy();
        ImGui::BeginDisabled(running);
        ImGui::SetNextItemWidth(-125);
        ImGui::InputTextWithHint("##input", "Video path or drop a video here", input_.data(), input_.size());
        ImGui::SameLine();
        if (ImGui::Button("Open video", {106, 0}))
            request([this] { open(path_from_input(input_.data())); });
        if (index_)
            controls();
        ImGui::EndDisabled();
        if (running) {
            if (ImGui::Button("Cancel"))
                worker_.request_stop();
            ImGui::SameLine();
        }

        if (running && job_ == Job::export_video)
            ImGui::ProgressBar(static_cast<float>(progress_.load()) / index_->frames);
        else if (running && job_ == Job::scan)
            ImGui::ProgressBar(static_cast<float>(progress_.load()) / index_->frames, {-1, 0},
                ("Scanning " + std::to_string(progress_.load()) + " / " +
                 std::to_string(index_->frames)).c_str());
        else if (running && job_ == Job::approve)
            ImGui::ProgressBar(static_cast<float>(progress_.load()) / session_.examined(), {-1, 0},
                              "Approving scan candidates...");
        else if (running && job_ == Job::track) {
            ImGui::TextUnformatted("Tracking selected range...");
            ImGui::ProgressBar(static_cast<float>(progress_.load()) / (last_ - first_ + 1));
        } else if (running && job_ == Job::open)
            ImGui::Text("Indexing video (%lld frames)", static_cast<long long>(progress_.load()));
        else if (running && job_ == Job::detect)
            ImGui::TextUnformatted("Detecting mosaic in this frame...");
        else if (running)
            ImGui::TextUnformatted("Preparing preview...");
        else if (!status_.empty())
            ImGui::TextWrapped("%s", status_.c_str());

        if (original_) {
            const auto available = ImGui::GetContentRegionAvail();
            if (available.x > 0 && available.y > 0)
                draw_preview(available, running);
        }
        ImGui::End();
    }

    bool busy() const { return running_.load() || worker_.joinable(); }

private:
    template<class Function>
    void request(Function work) {
        try {
            work();
        } catch (const std::exception& error) {
            status_ = error.what();
        }
    }

    template<class Function>
    void start(Job job, Function work) {
        if (busy())
            return;
        status_.clear();
        job_ = job;
        progress_ = 0;
        drag_.reset();
        running_ = true;
        try {
            worker_ = std::jthread([this, work = std::move(work)](std::stop_token stop) {
                result_ = {};
                try {
                    result_ = work(stop);
                    if (job_ != Job::export_video && job_ != Job::scan)
                        check_cancelled(stop);
                } catch (const std::exception& error) {
                    result_ = {{}, {}, error.what()};
                }
                running_ = false;
            });
        } catch (...) {
            running_ = false;
            throw;
        }
    }

    void collect() {
        if (running_ || !worker_.joinable())
            return;
        worker_.join();
        if (!result_.error.empty()) {
            status_ = std::move(result_.error);
            requested_ = shown_;
            return;
        }
        request([this] {
            if (result_.frame) {
                auto texture = upload(renderer_, result_.frame->raster);
                if (job_ == Job::restored) {
                    restored_ = std::move(texture);
                    observed_ = std::move(result_.observed);
                    edited_ = std::move(result_.edited);
                    show_restored_ = true;
                } else {
                    original_ = std::move(texture);
                    clear_preview();
                    shown_ = result_.frame->ordinal + 1;
                    requested_ = shown_;
                    shown_pts_ = result_.frame->pts;
                    show_scan_proposals();
                }
            }
            if (result_.index) {
                index_ = *result_.index;
                source_ = std::move(pending_source_);
                roi_ = {0, 0, index_->info.width, index_->info.height};
                first_ = 1;
                last_ = index_->frames;
                copy_audio_ = index_->info.has_audio;
                accepted_.reset();
                track_.reset();
                session_ = {};
                active_item_ = 0;
                show_scan_proposals();
            }
            if (job_ == Job::detect) {
                candidates_ = std::move(result_.candidates);
                selected_candidate_ = 0;
                scan_proposals_ = false;
                if (candidates_.empty())
                    status_ = "No mosaic candidate found in this region.";
            }
            if (result_.scanned) {
                const auto completed = result_.scanned->size();
                session_.publish(std::move(*result_.scanned));
                show_scan_proposals();
                status_ = completed == static_cast<std::uint64_t>(index_->frames) ? "Scan complete." :
                    "Scan stopped after " + std::to_string(completed) + " frames. Examined frames are available.";
            }
            if (result_.batch)
                apply_batch(std::move(*result_.batch));
            if (result_.track) {
                MosaicFrames confirmed;
                const auto& existing = session_.items().at(active_item_).frames;
                for (const auto& [ordinal, entry] : *result_.track)
                    if (entry.status == TrackStatus::confirmed && entry.region && !existing.contains(ordinal) &&
                        std::ranges::any_of(entry.region->regions, [this](Rect rect) {
                            return !intersect(rect, roi_).empty();
                        }))
                        confirmed.emplace(ordinal, *entry.region);
                if (!confirmed.empty())
                    session_.approve(std::move(confirmed), roi_, *index_, active_item_);
                set_track(std::move(result_.track));
            }
            if (job_ == Job::export_video)
                status_ = "Export complete.";
        });
        result_ = {};
    }

    Edit edit() const {
        if (first_ < 1 || last_ > index_->frames)
            throw std::invalid_argument("Select frames within the video.");
        Edit value{first_ - 1, last_, roi_, grid_, accepted_};
        if (value.mask && (value.mask->ordinal < value.first || value.mask->ordinal >= value.end))
            throw std::invalid_argument("Include the accepted frame in the selected range.");
        validate(value, {index_->info.width, index_->info.height, 0, {}});
        return value;
    }

    void load_frame() {
        requested_ = std::clamp<std::int64_t>(requested_, 1, index_->frames);
        start(Job::original, [this, source = source_, ordinal = requested_ - 1](std::stop_token stop) {
            return Result{{}, preview_.frame(media_, source, ordinal, stop), {}};
        });
    }

    void controls() {
        const std::int64_t one = 1;
        ImGui::SetNextItemWidth(-120);
        ImGui::SliderScalar("##frame", ImGuiDataType_S64, &requested_, &one, &index_->frames);
        if (ImGui::IsItemDeactivatedAfterEdit() && requested_ != shown_)
            request([this] { load_frame(); });
        ImGui::SameLine();
        ImGui::Text("Frame %lld", static_cast<long long>(shown_));
        if (ImGui::Button("Previous") && shown_ > 1) {
            requested_ = shown_ - 1;
            request([this] { load_frame(); });
        }
        ImGui::SameLine();
        if (ImGui::Button("Next") && shown_ < index_->frames) {
            requested_ = shown_ + 1;
            request([this] { load_frame(); });
        }
        ImGui::SameLine();
        ImGui::Text("%.3f s", static_cast<double>(shown_pts_) * index_->info.time_base_num /
                             index_->info.time_base_den);
        ImGui::SetNextItemWidth(110);
        bool changed = ImGui::InputScalar("First frame", ImGuiDataType_S64, &first_);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(110);
        changed |= ImGui::InputScalar("Last frame", ImGuiDataType_S64, &last_);
        int roi[] = {roi_.left, roi_.top, roi_.right, roi_.bottom};
        ImGui::SetNextItemWidth(360);
        if (ImGui::InputInt4("ROI edges (L, T, R, B)", roi)) {
            set_roi({roi[0], roi[1], roi[2], roi[3]});
        }
        ImGui::SameLine();
        if (ImGui::Button("Whole frame"))
            set_roi({0, 0, index_->info.width, index_->info.height});
        int grid[] = {grid_.width, grid_.height, grid_.phase_x, grid_.phase_y};
        ImGui::SetNextItemWidth(360);
        if (ImGui::InputInt4("Grid (W, H, X, Y)", grid)) {
            grid_ = {grid[0], grid[1], grid[2], grid[3]};
            changed = true;
        }
        if (changed) {
            track_.reset();
            clear_preview();
        }

        detection_controls();

        if (ImGui::Button("Preview restoration"))
            request([this] {
                auto plan = std::make_shared<const ExportPlan>(session_.plan(*index_, shown_ - 1));
                std::optional<Edit> manual;
                if (plan->edits.empty()) {
                    if (active_item_)
                        throw std::invalid_argument("There are no approved or saved masks on this frame.");
                    manual = edit();
                    if (shown_ < first_ || shown_ > last_)
                        throw std::invalid_argument("Include this frame in the selected range.");
                }
                start(Job::restored, [this, source = source_, index = *index_, ordinal = shown_ - 1,
                                      plan, manual](std::stop_token stop) {
                    auto frame = preview_.frame(media_, source, ordinal, stop);
                    Result result;
                    if (manual) {
                        restore_frame(frame, *manual, nullptr, 60, stop);
                        result.edited.push_back(manual->roi);
                    } else {
                        TemporalRestorer temporal(media_, source, index, plan->blockers, plan->scanned.get());
                        restore_plan_frame(frame, *plan, 60, stop, temporal, &result.edited, &result.observed);
                    }
                    result.frame = std::move(frame);
                    return result;
                });
            });
        ImGui::SameLine();
        ImGui::BeginDisabled(!restored_);
        ImGui::Checkbox("Show restored", &show_restored_);
        ImGui::EndDisabled();
        if (show_restored_ && restored_) {
            ImGui::SameLine();
            ImGui::Checkbox("Show evidence", &show_evidence_);
            if (show_evidence_)
                ImGui::TextUnformatted("Teal observed | Amber estimated");
        }

        ImGui::SetNextItemWidth(-100);
        ImGui::InputTextWithHint("##output", "Output video path", output_.data(), output_.size());
        ImGui::SameLine();
        if (ImGui::Button("Export", {81, 0}))
            request([this] { prepare_export(); });
        ImGui::Checkbox("Lossless FFV1 (MKV)", &lossless_);
        ImGui::SameLine();
        ImGui::BeginDisabled(!index_->info.has_audio);
        ImGui::Checkbox("Copy audio", &copy_audio_);
        ImGui::EndDisabled();
        export_confirmation();
    }

    void prepare_export() {
        const auto destination = path_from_input(output_.data());
        auto plan = std::make_shared<const ExportPlan>(session_.plan(*index_));
        if (!plan->intervals.empty() && destination.empty())
            throw std::invalid_argument("Enter an output video path.");
        PendingExport pending{{destination, lossless_ ? Profile::lossless : Profile::mp4,
                              copy_audio_, !destination.empty() && fs::exists(destination)}, plan, {}};
        pending.times.reserve(plan->intervals.size());
        for (const auto& interval : plan->intervals)
            pending.times.push_back(frame_time(*index_, interval.first) + "  -  " + frame_time(*index_, interval.last));
        pending_export_ = std::move(pending);
        ImGui::OpenPopup("Confirm export");
    }

    void export_confirmation() {
        const auto display = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowSizeConstraints({535, 0}, {display.x - 22, display.y - 22});
        if (!ImGui::BeginPopupModal("Confirm export", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
            return;
        const auto& pending = *pending_export_;
        const auto& rows = pending.plan->intervals;
        if (rows.empty()) {
            ImGui::TextWrapped("No restoration targets. Approve a candidate or the selected ROI.");
        } else {
            const auto destination = pending.options.destination.u8string();
            ImGui::TextWrapped("Output file  %s", reinterpret_cast<const char*>(destination.c_str()));
            if (pending.options.overwrite)
                ImGui::TextColored(color(orange), "This will replace the existing output file.");
            ImGui::TextUnformatted("The following intervals will be restored:");
            const auto lines = std::min<std::size_t>(rows.size() + 1, 18);
            const float height = std::min(lines * ImGui::GetTextLineHeightWithSpacing() + 2.0F, display.y * 0.42F);
            constexpr auto flags = ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
                                   ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingFixedFit;
            if (ImGui::BeginTable("##intervals", 3, flags, {0, height})) {
                ImGui::TableSetupColumn("Mosaic");
                ImGui::TableSetupColumn("Display time");
                ImGui::TableSetupColumn("Video frames", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableHeadersRow();
                ImGuiListClipper clipper;
                clipper.Begin(static_cast<int>(rows.size()));
                while (clipper.Step())
                    for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                        const auto& row = rows[i];
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        ImGui::TextColored(color(row.saved ? pink : green), "#%llu %s%s",
                                           static_cast<unsigned long long>(row.id), row.batch ? "Batch " : "",
                                           row.saved ? "Saved" : "Approved");
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(pending.times[i].c_str());
                        ImGui::TableNextColumn();
                        ImGui::Text("%lld - %lld", static_cast<long long>(row.first + 1),
                                   static_cast<long long>(row.last + 1));
                    }
                ImGui::EndTable();
            }
        }
        ImGui::BeginDisabled(rows.empty());
        const bool confirmed = ImGui::Button(pending.options.overwrite ? "Replace and export" : "Confirm and export");
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (confirmed || ImGui::Button("Cancel")) {
            if (confirmed)
                request([this] { save(pending_export_->plan, pending_export_->options); });
            ImGui::CloseCurrentPopup();
            pending_export_.reset();
        }
        ImGui::EndPopup();
    }

    Rect whole_frame() const {
        return {0, 0, index_->info.width, index_->info.height};
    }

    void show_scan_proposals() {
        const auto* proposals = session_.proposals(shown_ - 1);
        scan_proposals_ = proposals != nullptr;
        candidates_ = proposals ? *proposals : std::vector<Candidate>{};
        selected_candidate_ = 0;
    }

    void jump_to_detection(int direction) {
        for (auto frame = shown_ - 1 + direction; const auto* proposals = session_.proposals(frame);
             frame += direction) {
            if (!proposals->empty()) {
                requested_ = frame + 1;
                load_frame();
                return;
            }
        }
        status_ = "No more detections in that direction within the examined frames.";
    }

    void select_item(MosaicId id) {
        if (active_item_ != id)
            track_.reset();
        active_item_ = id;
        accepted_.reset();
        if (!id)
            return;
        const auto& item = session_.items().at(id);
        if (item.batch)
            return;
        const auto& frames = item.frames;
        auto anchor = frames.find(shown_ - 1);
        if (anchor == frames.end())
            anchor = frames.begin();
        const auto& region = anchor->second.front();
        accepted_ = FrameMask{anchor->first, region.regions};
        grid_ = region.grid;
    }

    MosaicId approved_candidate(std::int64_t ordinal, const TrackRegion& region) const {
        const auto grid = region.grid;
        for (const auto& [id, item] : session_.items()) {
            if (item.batch)
                continue;
            const auto frame = item.frames.find(ordinal);
            if (frame == item.frames.end() || frame->second.front().regions != region.regions)
                continue;
            const auto saved = frame->second.front().grid;
            if (grid.width == saved.width && grid.height == saved.height &&
                grid.phase_x == saved.phase_x && grid.phase_y == saved.phase_y)
                return id;
        }
        return 0;
    }

    void approve_candidate(bool span, MosaicId existing = 0) {
        const auto& candidate = candidates_.at(selected_candidate_);
        const auto ordinal = shown_ - 1;
        if (!scan_proposals_ && (shown_ < first_ || shown_ > last_))
            throw std::invalid_argument("Include this frame in the selected range.");
        const TrackRegion seed{candidate.grid, candidate.regions};
        const auto covered = approved_candidate(ordinal, seed);
        if (!existing)
            existing = covered;
        auto frames = span ? session_.matching_span(ordinal, candidate) : MosaicFrames{{ordinal, seed}};
        std::erase_if(frames, [&](const auto& entry) {
            return approved_candidate(entry.first, entry.second) ||
                   (existing && session_.items().at(existing).frames.contains(entry.first));
        });
        if (frames.empty()) {
            select_item(existing);
            status_ = "The selected proposal is already approved.";
            return;
        }
        const auto count = frames.size();
        select_item(session_.approve(std::move(frames), scan_proposals_ ? whole_frame() : roi_, *index_, existing));
        clear_preview();
        status_ = "Added " + std::to_string(count) + (count == 1 ? " frame to mosaic #" : " frames to mosaic #") +
                  std::to_string(active_item_) + ".";
    }

    void apply_batch(FrameRegions frames) {
        const auto count = frames.size();
        const auto id = session_.add_batch(std::move(frames));
        if (!id) {
            status_ = "All detected pixels are already approved.";
            return;
        }
        select_item(id);
        clear_preview();
        status_ = "Approved all candidates on " + std::to_string(count) +
                  (count == 1 ? " frame. Batch #" : " frames. Batch #") + std::to_string(id) + ".";
    }

    void detection_controls() {
        if (ImGui::Button("Scan all frames"))
            request([this] {
                start(Job::scan, [this, source = source_, index = *index_](std::stop_token stop) {
                    Result result;
                    result.scanned = scan_video(media_, source, index, stop, [this](auto count) { progress_ = count; });
                    return result;
                });
                clear_preview();
            });
        ImGui::SetItemTooltip("Inspect every frame across the full image.");
        ImGui::SameLine();
        ImGui::BeginDisabled(!session_.has_scan_proposals());
        if (ImGui::Button("Approve all candidates"))
            request([this] {
                start(Job::approve, [this, index = *index_](std::stop_token stop) {
                    Result result;
                    result.batch = session_.prepare_scan_approval(index, stop, [this](auto count) { progress_ = count; });
                    return result;
                });
            });
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Approve candidates from all examined frames. The highest-ranked grid owns overlapping pixels.");
        ImGui::SameLine();
        if (ImGui::Button("Detect mosaic"))
            request([this] {
                start(Job::detect, [this, source = source_, ordinal = shown_ - 1,
                                    roi = roi_](std::stop_token stop) {
                    Result result;
                    result.candidates = preview_.candidates(media_, source, ordinal, roi, stop);
                    return result;
                });
                clear_preview();
            });
        ImGui::SameLine();
        if (ImGui::Button("Approve ROI"))
            request([this] {
                if (first_ < 1 || last_ > index_->frames)
                    throw std::invalid_argument("Select frames within the video.");
                const Edit manual{first_ - 1, last_, roi_, grid_};
                validate(manual, {index_->info.width, index_->info.height, 0, {}});
                MosaicFrames frames;
                for (auto frame = manual.first; frame < manual.end; ++frame)
                    frames.emplace(frame, TrackRegion{grid_, {roi_}});
                select_item(session_.approve(std::move(frames), roi_, *index_));
                clear_preview();
                status_ = "Approved the selected ROI across the selected frame range.";
            });
        ImGui::SetItemTooltip("Apply the current grid to the selected ROI over the selected frame range.");
        if (accepted_) {
            ImGui::SameLine();
            if (ImGui::Button("Track range"))
                request([this] {
                    const auto plan = edit();
                    start(Job::track, [this, source = source_, index = *index_, plan](std::stop_token stop) {
                        Result result;
                        result.track = std::make_shared<Track>(track_video(media_, source, index, plan, stop,
                            [this](auto count) { progress_ = count; }));
                        return result;
                    });
                });
        }

        if (session_.examined()) {
            if (ImGui::Button("Previous detection"))
                request([this] { jump_to_detection(-1); });
            ImGui::SameLine();
            if (ImGui::Button("Next detection"))
                request([this] { jump_to_detection(1); });
            ImGui::SameLine();
            if (!scan_proposals_) {
                if (ImGui::Button("Show scan proposals")) {
                    show_scan_proposals();
                    show_restored_ = false;
                }
                ImGui::SameLine();
            }
            const auto* scanned = session_.proposals(shown_ - 1);
            ImGui::Text("%zu/%lld examined | %s", session_.examined(), static_cast<long long>(index_->frames),
                        !scanned ? "Unexamined frame" : scanned->empty() ? "No proposal" : "Proposals on this frame");
        }

        if (!candidates_.empty())
            candidate_controls();
        item_controls();
        if (track_)
            track_controls();
    }

    void candidate_controls() {
        std::array<char, 100> label{};
        const auto candidate_label = [&](std::size_t i) {
            const auto& candidate = candidates_[i];
            const auto grid = candidate.grid;
            std::snprintf(label.data(), label.size(), "%zu: %d x %d, offset %d, %d, evidence %.2f",
                          i + 1, grid.width, grid.height, grid.phase_x, grid.phase_y, candidate.evidence);
            return label.data();
        };
        ImGui::SetNextItemWidth(300);
        if (ImGui::BeginCombo("##candidate", candidate_label(selected_candidate_))) {
            for (std::size_t i = 0; i < candidates_.size(); ++i)
                if (ImGui::Selectable(candidate_label(i), i == selected_candidate_))
                    selected_candidate_ = i;
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Button("Approve"))
            request([this] { approve_candidate(false); });
        if (scan_proposals_) {
            ImGui::SameLine();
            if (ImGui::Button("Approve matching span"))
                request([this] { approve_candidate(true); });
            ImGui::SetItemTooltip("Approve unique nearby matches with the same grid up to a gap or ambiguity.");
        }
        const bool can_add_to_selected = accepted_ && !session_.items().at(active_item_).frames.contains(shown_ - 1);
        if (can_add_to_selected) {
            ImGui::SameLine();
            if (ImGui::Button("Add to selected"))
                request([this] { approve_candidate(false, active_item_); });
        }
        if (!scan_proposals_) {
            ImGui::SameLine();
            if (ImGui::Button("Dismiss candidate")) {
                candidates_.erase(candidates_.begin() + selected_candidate_);
                if (selected_candidate_ && selected_candidate_ >= candidates_.size())
                    --selected_candidate_;
            }
            if (!can_add_to_selected)
                ImGui::SameLine();
            if (ImGui::Button("Approve all here") && !candidates_.empty())
                request([this] {
                    if (shown_ < first_ || shown_ > last_)
                        throw std::invalid_argument("Include this frame in the selected range.");
                    apply_batch(session_.prepare_frame_approval(shown_ - 1, candidates_, roi_, *index_));
                });
            ImGui::SetItemTooltip("Approve every displayed candidate in the current frame and ROI.");
        }
    }

    void item_controls() {
        if (session_.items().empty())
            return;
        const auto item_label = [](MosaicId id, const MosaicItem& item) {
            return "#" + std::to_string(id) + (item.batch ? " Batch" : "") + (item.saved ? " Saved" : " Approved") +
                   " (" + std::to_string(item.frames.size()) + (item.frames.size() == 1 ? " frame)" : " frames)");
        };
        const auto& items = session_.items();
        const auto label = active_item_ ? item_label(active_item_, items.at(active_item_)) : "Select mosaic";
        ImGui::SetNextItemWidth(240);
        if (ImGui::BeginCombo("##mosaics", label.c_str())) {
            if (ImGui::Selectable("Use manual ROI", active_item_ == 0))
                select_item(0);
            for (const auto& [id, item] : items) {
                ImGui::PushStyleColor(ImGuiCol_Text, color(item.saved ? pink : green));
                const bool chosen = ImGui::Selectable(item_label(id, item).c_str(), id == active_item_);
                ImGui::PopStyleColor();
                if (chosen)
                    select_item(id);
            }
            ImGui::EndCombo();
        }
        if (!active_item_)
            return;
        ImGui::SameLine();
        ImGui::BeginDisabled(items.at(active_item_).saved);
        if (ImGui::Button("Save mosaic")) {
            session_.save(active_item_);
            status_ = "Saved this mosaic for the current video session.";
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Go to first mask")) {
            requested_ = items.at(active_item_).frames.begin()->first + 1;
            request([this] { load_frame(); });
        }
        ImGui::SameLine();
        if (ImGui::Button("Remove mosaic")) {
            session_.remove(active_item_);
            select_item(0);
            clear_preview();
            status_ = "Removed this mosaic from the session.";
        }
    }

    void set_track(std::shared_ptr<const Track> track) {
        confirmed_spans_.clear();
        confirmed_count_ = 0;
        for (const auto& [frame, entry] : *track) {
            if (entry.status != TrackStatus::confirmed)
                continue;
            ++confirmed_count_;
            if (!confirmed_spans_.empty() && confirmed_spans_.back().second + 1 == frame)
                confirmed_spans_.back().second = frame;
            else
                confirmed_spans_.emplace_back(frame, frame);
        }
        track_ = std::move(track);
        clear_preview();
    }

    void track_controls() {
        ImGui::Text("Track: %zu/%zu confirmed", confirmed_count_, track_->size());
        const auto frame = track_->find(shown_ - 1);
        if (frame != track_->end()) {
            const auto& entry = frame->second;
            ImGui::SameLine();
            if (entry.status == TrackStatus::confirmed) {
                const bool inside = std::ranges::any_of(entry.region->regions, [this](Rect region) {
                    return !intersect(region, roi_).empty();
                });
                ImGui::TextUnformatted(inside ? "Confirmed" : "Outside ROI");
            } else {
                ImGui::Text("%s | %s", entry.status == TrackStatus::review ? "Needs review" : "Undetected",
                            track_reason(entry.reason));
            }
        }
        ImGui::SetNextItemWidth(165);
        if (ImGui::BeginCombo("##confirmed_spans", "Confirmed spans")) {
            for (const auto& [first, last] : confirmed_spans_) {
                char label[64];
                std::snprintf(label, sizeof label, "%lld-%lld", static_cast<long long>(first + 1),
                              static_cast<long long>(last + 1));
                if (ImGui::Selectable(label) && shown_ != first + 1) {
                    requested_ = first + 1;
                    request([this] { load_frame(); });
                }
            }
            ImGui::EndCombo();
        }
        if (frame != track_->end() && frame->second.status == TrackStatus::review && frame->second.region &&
            !session_.items().at(active_item_).frames.contains(shown_ - 1)) {
            ImGui::SameLine();
            if (ImGui::Button("Confirm tracked candidate")) {
                request([this] {
                    auto updated = std::make_shared<Track>(*track_);
                    auto& entry = updated->at(shown_ - 1);
                    entry.status = TrackStatus::confirmed;
                    entry.reason = TrackReason::none;
                    entry.source = TrackSource::manual;
                    session_.approve({{shown_ - 1, *entry.region}}, roi_, *index_, active_item_);
                    set_track(std::move(updated));
                });
            }
        }
    }

    void save(std::shared_ptr<const ExportPlan> plan, ExportOptions options) {
        start(Job::export_video, [this, plan = std::move(plan), options = std::move(options),
                                  source = source_, index = *index_](std::stop_token stop) {
            export_session(media_, source, index, *plan, options, stop, [this](auto count) { progress_ = count; });
            return Result{};
        });
    }

    void set_roi(Rect roi) {
        if (roi_ == roi)
            return;
        roi_ = roi;
        track_.reset();
        if (!scan_proposals_)
            show_scan_proposals();
        clear_preview();
    }

    void clear_preview() {
        restored_.reset();
        observed_.clear();
        edited_.clear();
        show_restored_ = false;
    }

    void draw_preview(ImVec2 available, bool running) {
        const auto info = index_->info;
        ImVec2 size{static_cast<float>(info.width * info.pixel_aspect), static_cast<float>(info.height)};
        if (info.quarter_turns % 2)
            std::swap(size.x, size.y);
        const float scale = std::min(available.x / size.x, available.y / size.y);
        size = {size.x * scale, size.y * scale};
        const auto cursor = ImGui::GetCursorScreenPos();
        const ImVec2 origin{cursor.x + (available.x - size.x) * 0.5F, cursor.y};
        ImGui::SetCursorScreenPos(origin);
        ImGui::InvisibleButton("Draw region", size);
        const auto position = [&](float x, float y) {
            const auto p = orient({x / info.width, y / info.height}, info.quarter_turns);
            return ImVec2{origin.x + p.x * size.x, origin.y + p.y * size.y};
        };
        const auto pixel = [&](ImVec2 point) {
            const auto p = orient({(point.x - origin.x) / size.x, (point.y - origin.y) / size.y},
                                  (4 - info.quarter_turns) % 4);
            return std::array{static_cast<int>(std::clamp(p.x * info.width, 0.0F, float(info.width - 1))),
                              static_cast<int>(std::clamp(p.y * info.height, 0.0F, float(info.height - 1)))};
        };
        if (!running && ImGui::IsItemActivated())
            drag_ = pixel(ImGui::GetIO().MousePos);
        if (drag_) {
            const auto current = pixel(ImGui::GetIO().MousePos);
            set_roi({std::min((*drag_)[0], current[0]), std::min((*drag_)[1], current[1]),
                     std::max((*drag_)[0], current[0]) + 1, std::max((*drag_)[1], current[1]) + 1});
            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
                drag_.reset();
        }
        auto* draw = ImGui::GetWindowDrawList();
        auto* texture = show_restored_ && restored_ ? restored_.get() : original_.get();
        draw->AddImageQuad(reinterpret_cast<ImTextureID>(texture), position(0, 0), position(info.width, 0),
                           position(info.width, info.height), position(0, info.height));
        const auto corners = [&](Rect rect) {
            const auto a = position(rect.left, rect.top);
            const auto b = position(rect.right, rect.bottom);
            return std::array<ImVec2, 2>{{{std::min(a.x, b.x), std::min(a.y, b.y)},
                                          {std::max(a.x, b.x), std::max(a.y, b.y)}}};
        };
        const auto fill = [&](Rect region, ImU32 color) {
            region = intersect(region, whole_frame());
            if (!region.empty()) {
                const auto [a, b] = corners(region);
                draw->AddRectFilled(a, b, color);
            }
        };
        const auto fill_mask = [&](const std::vector<Rect>& regions, ImU32 color) {
            for (auto region : regions)
                fill(region, color);
        };
        if (!show_restored_) {
            for (std::size_t i = 0; i < candidates_.size(); ++i)
                fill_mask(candidates_[i].regions, i == selected_candidate_ ? orange : IM_COL32(255, 155, 49, 70));
            if (track_) {
                const auto frame = track_->find(shown_ - 1);
                if (frame != track_->end() && frame->second.status == TrackStatus::review && frame->second.region)
                    fill_mask(frame->second.region->regions, orange);
            }
            for (const bool saved : {false, true})
                for (const auto& [id, item] : session_.items()) {
                    const auto mask = item.frames.find(shown_ - 1);
                    if (item.saved != saved || mask == item.frames.end())
                        continue;
                    for (const auto& region : mask->second) {
                        fill_mask(region.regions, saved ? pink : green);
                        if (id == active_item_) {
                            const auto [a, b] = corners(track_bounds(region.regions));
                            draw->AddRect(a, b, (saved ? pink : green) | IM_COL32_A_MASK);
                        }
                    }
                }
        } else if (show_evidence_) {
            fill_mask(edited_, IM_COL32(255, 177, 62, 105));
            fill_mask(observed_, IM_COL32(30, 240, 210, 190));
        }
        const auto clipped = intersect(roi_, {0, 0, info.width, info.height});
        if (!clipped.empty()) {
            const auto [a, b] = corners(clipped);
            draw->AddRect(a, b, IM_COL32(60, 220, 190, 255));
        }
    }

    SDL_Renderer* renderer_;
    FFmpegMedia media_;
    Preview preview_;
    Job job_ = Job::open;
    std::atomic<bool> running_ = false;
    std::atomic<std::int64_t> progress_ = 0;
    Result result_;
    std::optional<VideoIndex> index_;
    fs::path source_, pending_source_;
    std::array<char, 4096> input_{}, output_{};
    std::string status_;
    std::int64_t first_ = 1, last_ = 1, shown_ = 1, requested_ = 1, shown_pts_ = 0;
    Rect roi_{};
    Grid grid_{8, 8, 0, 0};
    MosaicSession session_;
    MosaicId active_item_ = 0;
    std::optional<FrameMask> accepted_;
    std::shared_ptr<const Track> track_;
    std::size_t confirmed_count_ = 0;
    std::vector<std::pair<std::int64_t, std::int64_t>> confirmed_spans_;
    std::vector<Candidate> candidates_;
    std::size_t selected_candidate_ = 0;
    bool scan_proposals_ = false;
    Texture original_{nullptr, SDL_DestroyTexture}, restored_{nullptr, SDL_DestroyTexture};
    std::vector<Rect> observed_, edited_;
    bool show_restored_ = false, show_evidence_ = false, lossless_ = false, copy_audio_ = false;
    std::optional<std::array<int, 2>> drag_;
    std::optional<PendingExport> pending_export_;
    std::jthread worker_;
};

int run(int argc, char** argv) {
    SDLSession sdl_session;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
        sdl(SDL_CreateWindow("Mosaic Remover", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                             1050, 750, SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI)), SDL_DestroyWindow);
    SDL_SetWindowMinimumSize(window.get(), 650, 410);
    std::unique_ptr<SDL_Renderer, decltype(&SDL_DestroyRenderer)> renderer(
        sdl(SDL_CreateRenderer(window.get(), -1, SDL_RENDERER_PRESENTVSYNC)), SDL_DestroyRenderer);
    GUIContext context;
    GUIBackends backends(window.get(), renderer.get());
    Editor editor(renderer.get());
    if (argc > 1)
        editor.open(path_from_input(argv[1]));

    bool done = false;
    while (!done) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL2_ProcessEvent(&event);
            if (event.type == SDL_QUIT)
                done = true;
            if (event.type == SDL_DROPFILE) {
                std::unique_ptr<char, decltype(&SDL_free)> path(event.drop.file, SDL_free);
                if (!editor.busy())
                    editor.open(path_from_input(path.get()));
            }
        }
        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        editor.draw();
        ImGui::Render();
        SDL_SetRenderDrawColor(renderer.get(), 16, 17, 21, 255);
        SDL_RenderClear(renderer.get());
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData());
        SDL_RenderPresent(renderer.get());
    }
    return 0;
}

}

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Mosaic Remover", error.what(), nullptr);
        return 1;
    }
}
