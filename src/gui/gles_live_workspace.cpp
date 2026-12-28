#include "gui/workspace.h"
#include "core/settings.h"
#include "core/log.h"
#include "core/artifacts.h"
#include "platform/dialogs.h"
#include "platform/device_lock.h"
#include "shaders/syntax.h"
#include "gui/icons.h"
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>
#include <algorithm>
#include <cctype>
#include <fstream>
#include <random>
#include <thread>
#include <utility>
#include "capture/gles_live_evidence.h"
#include "capture/gles_live_scene_scope.h"
#include "../../thirdparty/apitrace-android/tools/gles_live_rules.hpp"

namespace gfx {
namespace {
using Lane = GlesLiveLane;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

bool SessionLost(const std::string& error) {
    for (const char* code : {"no_session:", "wrong_device:", "app_not_running:", "device_disconnected:", "agent_unresponsive:"})
        if (error.rfind(code, 0) == 0) return true;
    return false;
}
std::string Lower(std::string text) {
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    return text;
}
bool Eligible(const Json& row) {
    return row.value("identity_resolved", false) && !row.value("retired", false);
}
std::string ReadSource(const std::string& path) {
    std::ifstream input(std::filesystem::u8path(path), std::ios::binary);
    if (!input) throw std::runtime_error("Cannot read the sampled shader source");
    return {std::istreambuf_iterator<char>(input), {}};
}
template<class Live> bool Locating(const Live& live) {
    return live.mutation == "highlight" || !live.pulseId.empty();
}
bool OverlayMutation(const std::string& mutation) {
    return mutation == "overlay-set" || mutation == "overlay-renew" || mutation == "overlay-clear";
}
bool ProgramIdActive(const Json& status) {
    const auto overlay = status.find("program_id_overlay");
    return overlay != status.end() && overlay->is_object() && overlay->value("state", "") == "active";
}
void LiveMessage(std::string& last, std::string message, bool warning = false) {
    if (last == message) return;
    last = std::move(message);
    if (warning) { LOGW("live") << last; }
    else { LOGI("live") << last; }
}
template<class Live> void ForgetOverlay(Live& live) {
    live.overlayEpoch.reset();
    live.overlaySecret.clear();
    live.overlayAssignments.clear();
    live.overlayAssignmentFbos.clear();
}
std::string LiveRequestToken() {
    std::random_device random;
    std::string entropy;
    for (int i = 0; i < 8; ++i) entropy += std::to_string(random()) + ':';
    return Sha256Text(entropy).substr(0, 32);
}
Json SampledBinding(const Json& program, const std::string& name) {
    for (const auto& row : program.value("textures", Json::array()))
        if (row.value("uniform", "") == name) return row;
    return Json();
}
// "<context>:<program>:<digest>" without the digest, which stays available in Events.
std::string ShortIdentity(const std::string& identity) {
    const auto last = identity.rfind(':');
    return last == std::string::npos ? identity : identity.substr(0, last);
}
// The row ID: the GL program object number, then the last six characters of its fragment-source
// digest. The whole "<context>:<program>:<digest>" stays the row tooltip. The digest alone is not
// an ID (several program objects can share one source); the number alone is not one either when a
// program is relinked, so both parts are shown.
std::string ShortId(const std::string& identity) {
    const auto first = identity.find(':');
    const auto second = first == std::string::npos ? std::string::npos : identity.find(':', first + 1);
    if (second == std::string::npos) return identity;
    const auto digest = identity.substr(second + 1);
    return identity.substr(first + 1, second - first - 1) + " …" + (digest.size() > 6 ? digest.substr(digest.size() - 6) : digest);
}
// Built-in views and the GUI-owned custom stage use readable labels everywhere.
const char* ViewLabel(const std::string& view) {
    if (view == "solid") return "Solid";
    if (view == "tint") return "Tint";
    if (view == "uv") return "UV";
    if (view == "uv_density") return "UV Checker";
    if (view == "program_id") return "Program ID";
    if (view == "custom") return "Custom stage";
    return view.c_str();
}
}

void Workspace::DrawOpenGlesInspection() {
    // A session launched from the Live injection dialog opens the Live Inspection view by itself.
    if (openLaunchedLiveSession_) {
        openLaunchedLiveSession_ = false;
        if (glesSession_ && glesSession_->liveDiagnostics && !Busy()) OpenGlesInspection(glesSession_->journal, false);
    }
    if (openLiveSessionPicker_) {
        openLiveSessionPicker_ = false;
        liveInjectLaunch_ = false;
        liveInjectProbed_ = false;
        ImGui::OpenPopup("Live injection");
    }
    const auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetWorkCenter(), ImGuiCond_Appearing, ImVec2(.5f, .5f));
    ImGui::SetNextWindowSize(ImVec2(std::min(viewport->WorkSize.x * .9f, ImGui::GetFontSize() * 38), 0), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Live injection", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoDocking)) return;
    // Attach a session that already exists, or launch an app with the agent injected.
    if (ImGui::RadioButton("Attach to a running session", !liveInjectLaunch_)) liveInjectLaunch_ = false;
    ImGui::SameLine();
    if (ImGui::RadioButton("Launch an app with the agent", liveInjectLaunch_)) liveInjectLaunch_ = true;
    ImGui::Separator();
    if (!liveInjectLaunch_) {
        ImGui::TextUnformatted("Select an Android GLES job directory or device-journal.json.");
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 35);
        ImGui::InputText("##live-session-path", &liveSessionPath_);
        if (ImGui::Button("Browse journal...")) {
            if (auto path = tpl::OpenFileDialog("GLES session journal", "json")) liveSessionPath_ = *path;
        }
        ImGui::SameLine();
        if (ImGui::Button("Browse job folder...")) {
            if (auto path = tpl::PickFolderDialog()) liveSessionPath_ = *path;
        }
        ImGui::BeginDisabled(liveSessionPath_.empty());
        if (ImGui::Button("Attach")) {
            OpenGlesInspection(std::filesystem::u8path(liveSessionPath_), true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
    } else {
        // Launching is the capture session started with live diagnostics on; the app list comes
        // from the selected phone's installed packages. Ask for the phone list on the first
        // frame of this view, so a fresh dialog does not sit on "No device".
        if (!liveInjectProbed_) {
            liveInjectProbed_ = true;
            if (devices_.empty() && ToolAvailable("adb")) captureDiscoverPending_ = true;
        }
        PollCaptureSetup();
        ImGui::TextUnformatted("Device");
        ImGui::SameLine(ImGui::GetFontSize() * 8);
        DrawCaptureDevice();
        ImGui::TextUnformatted("App");
        ImGui::SameLine(ImGui::GetFontSize() * 8);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - ImGui::GetFrameHeight() - ImGui::GetStyle().ItemSpacing.x);
        ImGui::InputTextWithHint("##live-inject-package", "com.example.game", &capturePackage_);
        ImGui::SameLine();
        ImGui::BeginDisabled(!deviceInfo_);
        if (ImGui::BeginCombo("##live-inject-apps", nullptr, ImGuiComboFlags_NoPreview)) {
            for (const auto& package : deviceInfo_->packages)
                if (ImGui::Selectable(package.c_str(), capturePackage_ == package)) capturePackage_ = package;
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (!deviceInfo_) ImGui::TextDisabled("Probe the phone to list its apps, or type the package name.");
        ImGui::BeginDisabled(Busy() || capturePackage_.empty() || captureSerial_.empty() || captureMode_ != 0);
        if (ImGui::Button("Launch and inject")) {
            // A live session needs the full hook profile and live diagnostics.
            captureApi_ = 1;
            captureStyle_ = 0;
            glesLiveEnabled_ = true;
            glesLiveDraws_ = false;
            StartLiveCapture();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

void Workspace::OpenGlesInspection(const std::filesystem::path& path, bool borrowed) {
    DetachGlesInspection();
    auto& live = inspection_.emplace();
    live.path = path;
    live.borrowed = borrowed;
    live.editor.SetLanguageDefinition(GlslLanguage());
    try {
        live.session = ReadGlesLiveSession(path);
        if (glesSession_) {
            std::error_code ignored;
            if (std::filesystem::equivalent(live.session->journal, glesSession_->journal, ignored)) live.borrowed = false;
        }
        live.connection = "Connecting...";
        focusImage_ = true;
        RequestGlesInspection(Lane::Status, "status");
    } catch (const std::exception& error) { live.connection = error.what(); }
}

void Workspace::RequestDetachLiveInspection() {
    if (inspection_ && inspection_->connected && !inspection_->autoRevertFailed &&
        (inspection_->ownedAutoSolid || inspection_->mutation == "auto-prepend")) {
        inspection_->autoSolid = false;
        inspection_->autoSolidTarget.clear();
        inspection_->startOverlayAfterRevert = false;
        inspection_->detachAfterAutoSolid = true;
        for (const auto lane : {Lane::Inventory, Lane::Selection, Lane::Preview}) inspectionWorker_.Cancel(lane);
        inspection_->previewKey.clear();
    } else DetachGlesInspection();
}

void Workspace::ShutdownGlesInspection() {
    RequestDetachLiveInspection();
    // Give the same generation-checked cleanup used by the phone button a bounded
    // chance to finish when the window closes. Never clear the whole rule set.
    const auto deadline = Clock::now() + 3s;
    while (inspection_ && Clock::now() < deadline) {
        PollGlesInspection();
        if (inspection_) std::this_thread::sleep_for(10ms);
    }
    DetachGlesInspection();
}

void Workspace::DetachGlesInspection() {
    // Program ID ends when renewal stops. Auto Solid is reverted before a normal
    // interactive detach; if an edit cannot be confirmed, report that in Console.
    if (inspection_ && (inspection_->ownedAutoSolid || inspection_->mutation == "auto-prepend")) {
        LOGW("live") << "Auto Solid was not confirmed reverted before leaving Live Inspection.";
    }
    inspectionWorker_.Reset();
    screenStream_.Stop();
    if (inspection_) {
        inspection_->screen.Release();
        for (auto& entry : inspection_->thumbnails) entry.second.image.Release();
        inspection_.reset();
    }
}

void Workspace::RequestGlesInspection(Lane lane, std::string action, GlesLiveDiagnosticsOptions options) {
    const auto& live = *inspection_;
    if (!live.session) return;
    const auto session = *live.session;
    if (lane == Lane::User && live.mutation != "overlay-renew" && inspectionWorker_.Pending(Lane::Preview)) {
        inspectionWorker_.Cancel(Lane::Preview);
        inspection_->previewKey.clear();
    }
    options.thumbnailOnly = lane == Lane::Preview;
    options.session = session.journal;
    options.expectedJobId = session.jobId;
    options.expectedPid = session.pid;
    options.timeout = 8s;
    options.ackTimeout = 4s;
    const auto adb = tools_.count("adb") ? tools_.at("adb") : std::string{};
    const auto scratchRoot = sessionsDir_ / "live-inspection-scratch";
    inspectionWorker_.Submit(lane, [session, adb, scratchRoot, action = std::move(action), options = std::move(options)](const std::atomic_bool& cancel) mutable {
        if (adb.empty()) throw std::runtime_error("device_disconnected: Configure ADB in Settings > Tools and devices.");
        struct Scratch {
            std::filesystem::path path;
            ~Scratch() { if (!path.empty()) { std::error_code ignored; std::filesystem::remove_all(path, ignored); } }
        } scratch;
        if (action == "inspect" && !options.thumbnailOnly) {
            std::filesystem::create_directories(scratchRoot);
            const auto path = scratchRoot / Sha256Text(session.jobId + std::to_string(Clock::now().time_since_epoch().count())).substr(0, 20);
            if (!std::filesystem::create_directory(path)) throw std::runtime_error("Cannot create a live inspection scratch directory");
            scratch.path = path;
            options.inspectionArtifacts = path;
        }
        InspectionReply reply;
        try { reply.diagnostic = GlesLiveDiagnostics({adb, session.serial, &cancel}, options, action); }
        catch (const DeviceBusy& error) { throw std::runtime_error(std::string("device_busy: ") + error.what()); }
        if (action == "inspect" && !options.thumbnailOnly) {
            auto& program = reply.diagnostic.program;
            program["original"] = Json::object();
            for (auto& source : program.at("sources").items())
                program["original"][source.key()] = ReadSource(source.value().get<std::string>());
        }
        return reply;
    });
}

void Workspace::RefreshGlesInventory() {
    auto& live = *inspection_;
    if (!live.connected || !live.session->observedDraws) return;
    live.incoming = Json::array();
    live.snapshot.clear();
    live.matched = 0;
    live.loading = true;
    live.complete = false;
    live.inventoryError.clear();
    GlesLiveDiagnosticsOptions options;
    options.inventoryDrawn = true;
    options.inventoryLimit = 128;
    RequestGlesInspection(Lane::Inventory, "list", std::move(options));
}

void Workspace::SelectGlesProgram(const std::string& identity) {
    auto& live = *inspection_;
    inspectionWorker_.Select();
    live.selected = identity;
    live.program = Json();
    live.previewSampler.clear();
    live.previewKey.clear();
    live.scopeHighlight = false;
    live.editorKey.clear();
    live.selectionError.clear();
    live.autoSolidTarget.clear();
    if (identity.empty() || !live.connected) return;
    if (!live.session->programInspection) {
        live.selectionError = "This agent does not support program inspection.";
        return;
    }
    GlesLiveDiagnosticsOptions options;
    options.identity = identity;
    LOGI("live") << "Sampling original shaders for " << identity;
    RequestGlesInspection(Lane::Selection, "inspect", std::move(options));
}

void Workspace::RevertGlesAutoSolid() {
    auto& live = *inspection_;
    GlesLiveDiagnosticsOptions options;
    options.expectedGeneration = live.ownedGeneration;
    options.ruleEdit = "revert";
    live.mutation = "auto-revert";
    RequestGlesInspection(Lane::User, "apply", std::move(options));
}

void Workspace::UpdateGlesAutoSolid() {
    auto& live = *inspection_;
    if (ProgramIdActive(live.status)) {
        // Persistent rule edits would cancel another client's palette. Let that palette finish
        // before cleaning up, and never re-enable Auto Solid on its own.
        live.autoSolid = false;
        live.autoSolidTarget.clear();
        return;
    }
    if (!live.connected || live.autoRevertFailed || !live.mutation.empty() || Locating(live) ||
        inspectionWorker_.Pending(Lane::User) || !live.session->conditionalRules) return;
    if (live.ownedAutoSolid && (!live.autoSolid || live.ownedIdentity != live.selected || !live.selectionError.empty())) {
        RevertGlesAutoSolid();
    } else if (live.autoSolid && !live.ownedGeneration && !live.autoSolidTarget.empty()) {
        GlesLiveDiagnosticsOptions options;
        options.expectedGeneration = live.status.at("generation").get<uint64_t>();
        options.ruleEdit = "prepend";
        GlesLiveRule rule;
        rule.identity = std::exchange(live.autoSolidTarget, {});
        live.mutationIdentity = rule.identity;
        options.rules.push_back(std::move(rule));
        live.mutation = "auto-prepend";
        RequestGlesInspection(Lane::User, "apply", std::move(options));
    }
}

void Workspace::StartGlesLocate(const std::string& identity, std::optional<uint32_t> fbo) {
    auto& live = *inspection_;
    GlesLiveDiagnosticsOptions options;
    options.identity = identity;
    options.highlightFbo = fbo;
    options.requestId = LiveRequestToken();
    if (live.overlayEpoch) options.overlayLeaseId = live.overlaySecret;
    live.pulseId = options.requestId;
    live.pulseUncertain = false;
    live.pulseSamples = 0;
    live.pulseActiveAt = {};
    LiveMessage(live.pulseMessage, "Submitting Locate...");
    live.mutation = "highlight";
    RequestGlesInspection(Lane::User, live.session->flashHighlight ? "program-id-flash" : "highlight", std::move(options));
}

void Workspace::UpdateGlesProgramId(const char* operation) {
    auto& live = *inspection_;
    GlesLiveDiagnosticsOptions options;
    options.overlayLeaseId = live.overlaySecret;
    options.expectedOverlayEpoch = live.overlayEpoch;
    if (std::string_view(operation) != "overlay-clear") {
        // Agent owns expiry. Renew early enough to cover the pending + active Locate interval.
        options.overlayLeaseMs = 15000;
        options.overlayAssignments = live.overlayAssignments;
        options.overlayAssignmentFbos = live.overlayAssignmentFbos;
    }
    live.mutation = operation;
    RequestGlesInspection(Lane::User, "program-id-overlay", std::move(options));
}

void Workspace::RequestGlesThumbnail(const Json& binding, std::string key) {
    auto& live = *inspection_;
    live.previewKey = std::move(key);
    live.previewSampler = binding.value("uniform", "");
    GlesLiveDiagnosticsOptions options;
    options.identity = live.selected;
    options.textureSampler = live.previewSampler;
    RequestGlesInspection(Lane::Preview, "inspect", std::move(options));
}

void Workspace::FinishGlesThumbnail(Image image, std::string error) {
    auto& live = *inspection_;
    if (live.previewKey.empty()) return;
    if (!live.thumbnails.count(live.previewKey) && live.thumbnails.size() >= GlesInspection::kThumbnailLimit) {
        const auto leastUsed = std::min_element(live.thumbnails.begin(), live.thumbnails.end(),
            [](const auto& a, const auto& b) { return a.second.lastUsed < b.second.lastUsed; });
        leastUsed->second.image.Release();
        live.thumbnails.erase(leastUsed);
    }
    const auto now = Clock::now();
    auto& entry = live.thumbnails[live.previewKey];
    entry.lastUsed = now;
    if (!image.rgba.empty()) {
        entry.image.SetLiveImage(std::move(image));
        entry.retry = {};
        entry.error.clear();
    } else {
        entry.retry.Fail(now);
        entry.error = std::move(error);
    }
    live.previewKey.clear();
    live.nextThumbnail = now + 350ms;
}

void Workspace::PauseGlesInspectionReads() {
    if (!inspection_) return;
    for (const auto lane : {Lane::Status, Lane::Inventory, Lane::Selection, Lane::Preview}) inspectionWorker_.Cancel(lane);
    auto& live = *inspection_;
    if (live.loading) {
        live.loading = false;
        live.inventoryError = "Paused for a capture operation. Refresh to restart the snapshot.";
    }
    if (!live.selected.empty() && live.program.is_null()) live.selectionError = "Sampling was interrupted. Select the program again.";
    live.previewKey.clear();
    live.nextHealth = {};
}

void Workspace::PollGlesInspection() {
    const bool paused = Busy() && jobName_.find("GLES") != std::string::npos;
    auto reply = inspectionWorker_.Poll(paused || !inspection_);
    screenStream_.Poll();
    if (!inspection_) return;
    auto& live = *inspection_;
    const auto updateStatus = [&](Json status) {
        const auto generation = status.value("generation", uint64_t{0});
        if (live.status.is_object() && live.status.value("generation", uint64_t{0}) != generation)
            live.evidenceRefresh = true;
        if (live.ownedGeneration && *live.ownedGeneration != generation) {
            live.ownedGeneration.reset();
            live.ownedIdentity.clear();
            live.ownedAutoSolid = false;
            live.autoSolid = false;
            live.autoSolidTarget.clear();
            LiveMessage(live.actionMessage, "Rule conflict: an external client changed the rules. Your draft is unchanged.", true);
        }
        if (live.ownedGeneration) {
            const auto evidence = status.value("owned_edit", Json::object());
            if (evidence.value("generation", uint64_t{0}) == generation && evidence.value("identity", "") == live.ownedIdentity) {
                const auto failure = evidence.value("failure", "");
                if (!failure.empty()) LiveMessage(live.actionMessage, "Driver / compatibility error: " + failure, true);
                else if (evidence.value("replacement_draws", uint64_t{0}) > 0)
                    LiveMessage(live.actionMessage, "Active: replacement draws observed for " + live.ownedIdentity);
                else LiveMessage(live.actionMessage, "Accepted; no matching replacement draw yet.");
            }
        }
        if (!live.pulseId.empty()) {
            const auto pulse = status.value("highlight", Json::object());
            if (pulse.value("request_id", "") == live.pulseId) {
                const auto state = pulse.value("state", "");
                const auto reason = pulse.value("reason", "");
                if (state == "pending") LiveMessage(live.pulseMessage, "Locate: waiting for a matching draw.");
                else if (state == "active") {
                    if (live.pulseActiveAt == Clock::time_point{}) live.pulseActiveAt = Clock::now();
                    LiveMessage(live.pulseMessage, "Locate: active (three seconds from the first highlighted draw).");
                } else if (state == "expired" || state == "failed" || state == "cancelled") {
                    LiveMessage(live.pulseMessage, "Locate " + state + ": " + reason + " (" +
                        std::to_string(live.pulseSamples) + " video frames shown while locating)", state == "failed");
                    live.pulseTerminalAt = Clock::now();
                    live.pulseId.clear();
                }
                live.pulseUncertain = false;
            } else if (live.pulseUncertain || !pulse.empty()) {
                live.pulseId.clear();
                live.pulseUncertain = false;
                LiveMessage(live.pulseMessage, "Locate is no longer the current agent request.", true);
            }
        }
        // A page change or a renewal is in flight, so the agent's epoch is about to move: a status
        // poll that arrives in between must not mistake that for the lease ending.
        if (live.overlayEpoch && !OverlayMutation(live.mutation)) {
            const auto overlay = status.value("program_id_overlay", Json::object());
            if (overlay.value("lease_epoch", uint64_t{0}) != *live.overlayEpoch || overlay.value("state", "") != "active") {
                live.overlayMessage = "Program ID lease ended. " + overlay.value("reason", "");
                ForgetOverlay(live);
            }
        }
        live.status = std::move(status);
    };
    if (reply) {
        try {
            if (!reply->value) throw std::runtime_error(reply->error);
            auto& result = reply->value->diagnostic;
            if (reply->lane == Lane::Status) {
                const bool reconnect = !live.connected;
                live.connected = true;
                live.connection.clear();
                updateStatus(std::move(result.status));
                if (reconnect) { RefreshGlesInventory(); if (!live.selected.empty()) SelectGlesProgram(live.selected); }
            } else if (reply->lane == Lane::Inventory) {
                const auto& page = result.status.at("inventory_page");
                auto& rows = result.status.at("programs");
                if (!rows.is_array()) throw std::runtime_error("Invalid draw inventory rows");
                const auto snapshot = page.at("snapshot").get<std::string>();
                const auto matched = page.at("matched").get<uint64_t>();
                const auto offset = page.at("offset").get<uint64_t>();
                if (live.snapshot.empty() && offset == 0) {
                    live.snapshot = snapshot;
                    live.matched = matched;
                    live.incomingFrame = result.status.at("inventory_coverage").value("current_frame", uint64_t{0});
                }
                if (snapshot.empty() || snapshot != live.snapshot || offset != live.incoming.size() || matched != live.matched ||
                    offset + rows.size() > matched || matched > 1000000)
                    throw std::runtime_error("Inconsistent draw inventory snapshot. Refresh to restart.");
                for (auto& row : rows) live.incoming.push_back(std::move(row));
                if (!page.at("next_cursor").is_null()) {
                    if (rows.empty() || live.incoming.size() >= matched) throw std::runtime_error("Invalid next draw inventory page");
                    GlesLiveDiagnosticsOptions options;
                    options.inventoryCursor = page.at("next_cursor").get<std::string>();
                    RequestGlesInspection(Lane::Inventory, "list", std::move(options));
                } else {
                    if (live.incoming.size() != matched) throw std::runtime_error("Draw inventory ended before all programs arrived");
                    live.programs = std::move(live.incoming);
                    live.frame = live.incomingFrame;
                    live.complete = true;
                    live.loading = false;
                    if (!live.selected.empty()) {
                        const auto selected = std::find_if(live.programs.begin(), live.programs.end(), [&](const Json& row) {
                            return row.value("identity", "") == live.selected;
                        });
                        if (selected == live.programs.end() || !Eligible(*selected)) {
                            const auto identity = live.selected;
                            SelectGlesProgram({});
                            live.selected = identity;
                            live.selectionError = "The selected program is no longer available in this snapshot.";
                        }
                    }
                }
            } else if (reply->lane == Lane::Selection) {
                live.program = std::move(result.program);
                const auto& original = live.program.at("original");
                const bool hasSources = !original.value("vertex", "").empty() && !original.value("fragment", "").empty();
                if (!hasSources) { LOGW("live") << "Retained vertex or fragment source is unavailable for " << live.selected; }
                if (hasSources && live.autoSolid && !ProgramIdActive(live.status)) live.autoSolidTarget = live.selected;
            } else if (reply->lane == Lane::Preview) {
                const auto preview = result.program.value("texture_preview", Json::object());
                if (!live.previewKey.empty() && result.program.value("identity", "") == live.selected &&
                    preview.value("uniform", "") == live.previewSampler) {
                    const auto binding = SampledBinding(result.program, live.previewSampler);
                    live.program["textures"] = result.program.value("textures", Json::array());
                    if (binding.is_object() && GlesLiveThumbnailKey(live.selected, binding) == live.previewKey)
                        FinishGlesThumbnail(std::move(result.thumbnail), preview.value("unavailable", "Preview unavailable"));
                    else {
                        // Do not attribute readback to an outdated binding. The sampled metadata now
                        // describes the current binding, which can be requested on a later frame.
                        live.previewKey.clear();
                        live.nextThumbnail = Clock::now() + 1s;
                    }
                } else FinishGlesThumbnail({}, "Agent returned an unrelated texture preview");
            } else if (reply->lane == Lane::User) {
                if (live.mutation == "prepend" || live.mutation == "auto-prepend") {
                    live.ownedGeneration = result.status.at("generation").get<uint64_t>();
                    live.ownedIdentity = live.mutationIdentity;
                    live.ownedAutoSolid = live.mutation == "auto-prepend";
                    LiveMessage(live.actionMessage, "Accepted; no matching replacement draw yet.");
                } else if (live.mutation == "revert" || live.mutation == "auto-revert") {
                    live.ownedGeneration.reset();
                    live.ownedIdentity.clear();
                    live.ownedAutoSolid = false;
                    LiveMessage(live.actionMessage, "Restored the previous rule set.");
                }
                if (live.mutation == "overlay-set" || live.mutation == "overlay-renew") {
                    const auto& overlay = result.status.at("program_id_overlay");
                    const auto epoch = overlay.at("lease_epoch").get<uint64_t>();
                    if (!epoch || !overlay.value("owned", false) || overlay.value("state", "") != "active")
                        throw std::runtime_error("No owned Program ID lease was acknowledged.");
                    live.overlayEpoch = epoch;
                    live.nextOverlayRenewal = Clock::now() + 5s;
                    live.overlayMessage.clear();
                } else if (live.mutation == "overlay-clear") {
                    ForgetOverlay(live);
                    live.overlayMessage.clear();
                }
                live.mutation.clear();
                updateStatus(std::move(result.status));
                live.nextHealth = {};
            }
        } catch (const std::exception& error) {
            if (reply->lane == Lane::User) {
                if (live.mutation == "highlight") {
                    live.pulseUncertain = SessionLost(error.what());
                    if (!live.pulseUncertain) live.pulseId.clear();
                    LiveMessage(live.pulseMessage, error.what(), true);
                } else if (OverlayMutation(live.mutation)) {
                    ForgetOverlay(live);
                    live.overlayMessage = error.what();
                } else {
                    LiveMessage(live.actionMessage, error.what(), true);
                    if (live.mutation == "auto-prepend" || live.mutation == "auto-revert") {
                        live.autoSolid = false;
                        live.autoSolidTarget.clear();
                        live.autoRevertFailed = live.mutation == "auto-revert";
                        live.startOverlayAfterRevert = false;
                    }
                    if (std::string_view(error.what()).rfind("rule_conflict:", 0) == 0) live.nextHealth = {};
                }
                live.mutation.clear();
            }
            const bool deviceBusy = std::string_view(error.what()).rfind("device_busy:", 0) == 0;
            if ((reply->lane == Lane::Status && !deviceBusy) || SessionLost(error.what())) {
                live.connected = false;
                live.autoSolid = false;
                live.autoSolidTarget.clear();
                live.startOverlayAfterRevert = false;
                if (live.overlayEpoch) {
                    live.overlayMessage = "Connection lost. Program ID will end when its lease expires.";
                    ForgetOverlay(live);
                }
                live.connection = error.what();
                // Losing the session is reported once, as a dialog, at the moment it is noticed.
                ReportProblem("Live session lost", live.connection, "live-session-lost");
                live.loading = false;
                screenStream_.Stop();
                inspectionWorker_.Cancel(Lane::Inventory);
                inspectionWorker_.Cancel(Lane::Selection);
                inspectionWorker_.Cancel(Lane::Preview);
                live.previewKey.clear();
                inspectionWorker_.Cancel(Lane::User);
                if (!live.mutation.empty()) {
                    live.mutation.clear();
                    live.pulseId.clear();
                }
            } else if (reply->lane == Lane::Inventory) {
                live.loading = false;
                live.inventoryError = error.what();
            } else if (reply->lane == Lane::Selection) live.selectionError = error.what();
            else if (reply->lane == Lane::Preview) FinishGlesThumbnail({}, error.what());
        }
    }
    if (!paused) UpdateGlesAutoSolid();
    if (live.detachAfterAutoSolid && (!live.connected || live.autoRevertFailed || ProgramIdActive(live.status) ||
        (!live.ownedAutoSolid && live.mutation != "auto-prepend"))) {
        DetachGlesInspection();
        return;
    }
    if (!paused && live.startOverlayAfterRevert && !live.ownedAutoSolid && live.mutation.empty()) {
        live.startOverlayAfterRevert = false;
        if (live.connected && !ProgramIdActive(live.status)) {
            const auto targets = GlesLiveObservedDrawTargets(live.programs);
            const auto target = std::find_if(targets.begin(), targets.end(), [&](const auto& entry) {
                return live.overlaySceneChosen && entry.SameTarget(live.overlaySceneContext, live.overlaySceneFramebuffer);
            });
            if (target == targets.end() || !SendGlesProgramIdPage(live, *target))
                live.overlayMessage = "The selected framebuffer has no recent programs. Refresh the inventory.";
        }
    }
    const auto now = Clock::now();
    if (!paused && live.connected && live.session->replacementEvidence && live.evidenceRefresh && !live.loading && !Locating(live)) {
        live.evidenceRefresh = false;
        RefreshGlesInventory();
    }
    if (!paused && live.connected && live.overlayEpoch && now >= live.nextOverlayRenewal && live.mutation.empty())
        UpdateGlesProgramId("overlay-renew");
    if (!paused && live.session && now >= live.nextHealth && !inspectionWorker_.Pending(Lane::Status)) {
        live.nextHealth = now + (Locating(live) ? 220ms : 2s);
        RequestGlesInspection(Lane::Status, "status");
    }
    // The stream runs while the Image panel is shown, and also around a Locate pulse: the Shader
    // panel no longer draws a preview, but a pulse still needs fresh frames, and the Image panel
    // should show the restored frame as soon as the user looks at it. The window after a pulse is
    // bounded, so a finished Locate does not keep the stream alive for the rest of the session.
    const bool aroundPulse = Locating(live) ||
        (live.pulseTerminalAt != Clock::time_point{} && now - live.pulseTerminalAt < 5s);
    if (live.connected && (live.imageVisible || aroundPulse)) {
        if (screenStream_.Status() == GlesLiveStream::State::Idle) StartGlesScreenStream();
        if (auto screen = screenStream_.TakeLatest()) {
            live.screenAt = screen->acquiredAt;
            live.screen.SetLiveImage(std::move(screen->image));
            ++live.screenSamples;
            live.videoRetries = 0;
            if (!live.pulseId.empty() && live.pulseActiveAt != Clock::time_point{} && live.screenAt >= live.pulseActiveAt)
                ++live.pulseSamples;
        }
    }
    live.imageVisible = false;
}

void Workspace::StartGlesScreenStream() {
    if (!inspection_ || !inspection_->connected) return;
    const auto adb = tools_.find("adb");
    screenStream_.Start({std::filesystem::u8path(tpl::ResourceDirectory()) / "tools" / "scrcpy",
        adb == tools_.end() ? std::string{} : adb->second, inspection_->session->serial});
}

void Workspace::DrawGlesScreenStatus() {
    using State = GlesLiveStream::State;
    auto& live = *inspection_;
    // A stream problem is a dialog, but only after one retry: the mirror helper can fail on its
    // first attempt and succeed on the next, and a modal for that would be wrong. The panel
    // stays empty until frames arrive.
    if (live.connected && screenStream_.Status() == State::Lost) {
        if (live.videoRetries < 1) {
            ++live.videoRetries;
            screenStream_.Stop();
            StartGlesScreenStream();
            return;
        }
        ReportProblem("Live video", screenStream_.Error().empty() ? "The device screen stream ended." : screenStream_.Error(),
            "live-video-lost");
    }
}

// Sends one page of the ranked scene programs as the Program ID palette. Returns false when the
// scope has no candidate at all. The page replaces whatever palette was active, so paging through
// them covers every program in scope without ever showing more than the agent's palette size.
bool Workspace::SendGlesProgramIdPage(GlesInspection& live, const GlesLiveObservedTarget& target) {
    const auto ranked = GlesLiveSceneCandidates(live.programs, target.context, target.framebuffer, live.frame);
    if (ranked.empty()) return false;
    if (!live.overlayEpoch) {
        if (live.ownedAutoSolid && live.autoRevertFailed) {
            live.overlayMessage = "Restore the previous rules with Shader > Revert before starting Program ID.";
            return true;
        }
        live.autoSolid = false;
        live.autoSolidTarget.clear();
        if (live.ownedAutoSolid) {
            live.startOverlayAfterRevert = true;
            RevertGlesAutoSolid();
            return true;
        }
    }
    const auto pages = GlesLiveScenePageCount(ranked.size());
    if (live.overlayPage >= pages) live.overlayPage = pages - 1;
    const auto batch = GlesLiveSceneBatch(ranked, live.overlayPage);
    // Keep the lease this window already owns: a new lease on every page would make a renewal
    // that is already in flight look like another host to the agent. A first start has none.
    if (!live.overlayEpoch) live.overlaySecret = LiveRequestToken();
    live.overlayAssignments.clear();
    live.overlayAssignmentFbos.clear();
    for (const auto& item : batch) {
        live.overlayAssignments.emplace_back(item.identity, item.slot);
        // Every admitted candidate drew into this target, so each assignment is scoped to it and
        // the program's other passes keep their original shaders.
        live.overlayAssignmentFbos.push_back(target.framebuffer);
    }
    live.overlayPageCount = pages;
    UpdateGlesProgramId("overlay-set");
    return true;
}

void Workspace::DrawGlesLiveEvents() {
    if (!ImGui::Begin("Events")) { ImGui::End(); return; }
    auto& live = *inspection_;
    // Detach lives in File and the command palette; the toolbar keeps browsing passive.
    // One toolbar line: refresh, search, Program ID and the pass/FBO choice; the table headers
    // sit directly beneath it.
    const float iconSize = ImGui::GetFrameHeight();
    const auto& rows = live.programs.empty() && !live.complete ? live.incoming : live.programs;
    const bool supportsOverlay = live.session && live.session->programIdOverlay;
    const bool overlayBusy = live.detachAfterAutoSolid || Locating(live) || !live.mutation.empty() || inspectionWorker_.Pending(Lane::User) ||
        (Busy() && jobName_.find("GLES") != std::string::npos);
    const bool programIdOn = ProgramIdActive(live.status);
    const bool foreignOverlay = !live.overlayEpoch && programIdOn;
    std::map<std::string, const Json*> palette;
    if (programIdOn && live.overlayEpoch) {
        const auto& overlay = live.status.at("program_id_overlay");
        const auto found = overlay.find("assignments");
        if (found != overlay.end() && found->is_array())
            for (const auto& assignment : *found) palette.emplace(assignment.value("identity", ""), &assignment);
    }
    // The scope choice must be known before the combo is drawn, so it is computed first.
    const bool scopeCapable = supportsOverlay && live.session && live.session->programIdScope;
    const auto observedTargets = scopeCapable ? GlesLiveObservedDrawTargets(live.programs) : std::vector<GlesLiveObservedTarget>{};
    // The verified scope is stored as an exact context and framebuffer pair, so a refresh that
    // reorders or retires observed targets can never silently point the batch at another one.
    const auto verified = std::find_if(observedTargets.begin(), observedTargets.end(), [&](const GlesLiveObservedTarget& candidate) {
        return live.overlaySceneChosen && candidate.SameTarget(live.overlaySceneContext, live.overlaySceneFramebuffer);
    });
    if (live.overlaySceneChosen && verified == observedTargets.end()) live.overlaySceneChosen = false;
    const bool hasScope = scopeCapable && live.overlaySceneChosen && verified != observedTargets.end();

    ImGui::BeginDisabled(!live.connected || !live.session || !live.session->observedDraws || live.loading);
    ImVec2 iconMin;
    if (icons::Button("##live-refresh", iconSize, &iconMin)) RefreshGlesInventory();
    icons::Refresh(iconMin, iconSize);
    ImGui::SetItemTooltip("Refresh inventory");
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!live.connected || !live.session->conditionalRules || !live.session->programInspection ||
        programIdOn || OverlayMutation(live.mutation) || live.startOverlayAfterRevert || live.detachAfterAutoSolid ||
        (live.ownedGeneration && !live.ownedAutoSolid) || live.autoRevertFailed);
    const bool autoSolidWasOn = live.autoSolid;
    if (autoSolidWasOn) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
    if (icons::Button("##live-auto-solid", iconSize, &iconMin)) {
        live.autoSolid = !live.autoSolid;
        if (!live.autoSolid) live.autoSolidTarget.clear();
    }
    icons::AutoSolid(iconMin, iconSize);
    if (autoSolidWasOn) ImGui::PopStyleColor();
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (programIdOn) ImGui::SetTooltip("Auto Solid is off while Program ID is active.");
        else if (live.ownedGeneration && !live.ownedAutoSolid) ImGui::SetTooltip("Revert the manual shader edit before enabling Auto Solid.");
        else if (live.autoRevertFailed) ImGui::SetTooltip("Auto Solid could not restore the previous rules. Use Shader > Revert to retry.");
        else ImGui::SetTooltip(live.autoSolid ? "Auto Solid: on. Click to turn off and restore the previous rules."
            : "Auto Solid: off. Click to color the next program you select in Solid mode.");
    }
    ImGui::SameLine();
    if (supportsOverlay) {
        ImGui::BeginDisabled(!live.connected || overlayBusy || foreignOverlay || (!live.overlayEpoch && !live.complete));
        if (icons::Button("##live-program-id", iconSize, &iconMin)) {
            if (live.overlayEpoch) UpdateGlesProgramId("overlay-clear");
            else if (!hasScope) {
                live.overlayMessage = scopeCapable
                    ? "Choose the base-pass draw framebuffer first; Program ID colors the scene pass, not HUD or post-process passes."
                    : "This agent cannot scope Program ID by draw framebuffer. Update the GLES agent.";
            } else {
                const auto& target = *verified;
                if (target.IsDefaultFramebuffer()) {
                    // The default framebuffer carries the final composite and HUD, so a batch
                    // scoped to it would color the HUD. It is never an automatic choice.
                    live.overlayMessage = "Framebuffer 0 holds the composite and HUD, not the base-pass scene. "
                        "Choose the observed offscreen target you verified on the device.";
                } else {
                    // One page of the ranked programs. The color comes from the program's identity,
                    // so a program keeps its color when the page changes.
                    live.overlayPage = 0;
                    if (!SendGlesProgramIdPage(live, target)) {
                        live.overlayMessage = "No recent program was observed drawing into context " + target.context +
                            " framebuffer " + std::to_string(target.framebuffer) + ". Refresh the inventory.";
                    }
                }
            }
        }
        icons::Glasses(iconMin, iconSize);
        ImGui::SetItemTooltip(live.overlayEpoch ? "Stop Program ID" : "Start Program ID");
        ImGui::EndDisabled();
        ImGui::SameLine();
        // Paging through the ranked scene programs: each page is a fresh palette, so every
        // program in scope can be seen even though only one page is colored at a time.
        if (live.overlayEpoch && live.overlayPageCount > 1) {
            ImGui::BeginDisabled(overlayBusy || !hasScope);
            if (ImGui::ArrowButton("##live-program-id-prev", ImGuiDir_Left) && live.overlayPage > 0) {
                --live.overlayPage;
                SendGlesProgramIdPage(live, *verified);
            }
            ImGui::SetItemTooltip("Previous batch");
            ImGui::SameLine();
            ImGui::TextDisabled("%zu / %zu", live.overlayPage + 1, live.overlayPageCount);
            ImGui::SetItemTooltip("Batch %zu of %zu, up to %zu programs each. A program keeps its color from batch to batch.",
                live.overlayPage + 1, live.overlayPageCount, kGlesLivePaletteSlots);
            ImGui::SameLine();
            if (ImGui::ArrowButton("##live-program-id-next", ImGuiDir_Right) && live.overlayPage + 1 < live.overlayPageCount) {
                ++live.overlayPage;
                SendGlesProgramIdPage(live, *verified);
            }
            ImGui::SetItemTooltip("Next batch");
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
    }
    if (scopeCapable) {
        // The choice is only "which observed target is the base pass", so the closed combo shows
        // the id and its draw count; everything else that helps verify it lives in the tooltip.
        // It stretches to fill the space left on the toolbar line, as capture mode's selectors do.
        ImGui::SetNextItemWidth(-(iconSize + ImGui::GetStyle().ItemSpacing.x));
        ImGui::BeginDisabled(live.overlayEpoch.has_value() || overlayBusy || foreignOverlay || observedTargets.empty());
        const auto shortLabel = [&](int index) {
            if (index < 0 || index >= int(observedTargets.size())) return std::string("Pass / FBO...");
            const auto& target = observedTargets[size_t(index)];
            return std::string(target.IsDefaultFramebuffer() ? "FBO 0" : "FBO " + std::to_string(target.framebuffer)) +
                " · " + std::to_string(target.draws) + " draws";
        };
        const auto selectedIndex = verified == observedTargets.end() ? -1 : int(verified - observedTargets.begin());
        if (ImGui::BeginCombo("##live-program-id-scope", shortLabel(selectedIndex).c_str())) {
            for (int i = 0; i < int(observedTargets.size()); ++i) {
                ImGui::PushID(i);
                if (ImGui::Selectable(shortLabel(i).c_str(), i == selectedIndex)) {
                    // An explicit choice, including framebuffer 0: the composite/HUD target is
                    // offered so an unusual engine is not blocked, but it is never pre-selected
                    // and starting on it is refused below.
                    live.overlaySceneContext = observedTargets[size_t(i)].context;
                    live.overlaySceneFramebuffer = observedTargets[size_t(i)].framebuffer;
                    live.overlaySceneChosen = true;
                    live.overlayMessage.clear();
                }
                if (ImGui::IsItemHovered()) {
                    const auto& target = observedTargets[size_t(i)];
                    ImGui::SetTooltip("Context %s\nFramebuffer %u\n%llu draws from %u programs\nLast draw frame %llu\n%u programs with depth-tested, depth-writing color draws%s",
                        target.context.c_str(), target.framebuffer, static_cast<unsigned long long>(target.draws), target.programs,
                        static_cast<unsigned long long>(target.lastDrawFrame), target.geometryPrograms,
                        target.maxViewport[0] > 0 && target.maxViewport[1] > 0
                            ? ("\nLargest viewport " + std::to_string(target.maxViewport[0]) + "x" + std::to_string(target.maxViewport[1])).c_str()
                            : "");
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        ImGui::SetItemTooltip("Which observed draw framebuffer holds the base-pass scene. Only programs with observed draws into it are colored, and only on that framebuffer, so HUD and post-process passes keep their original shaders. The depth-test and depth-write evidence is a hint for verifying the choice, not an automatic scene decision.");
    }
    if (live.session) {
        // The Events phone button detaches the live view. It only releases the inspector's view; it
        // never stops the game. The same button exists in capture mode, where it picks the device.
        ImGui::SameLine();
        const bool phoneClicked = icons::Button("##live-phone", iconSize, &iconMin);
        icons::Phone(iconMin, iconSize);
        ImGui::SetItemTooltip("Connected phone: %s on %s (PID %s)\nClick to detach the live view. The game keeps running.",
            live.session->package.c_str(), live.session->serial.c_str(), live.session->pid.c_str());
        if (phoneClicked) RequestDetachLiveInspection();
        if (!inspection_) { ImGui::End(); return; }
    }
    // The search box gets its own full-width line under the toolbar.
    ImGui::SetNextItemWidth(-1);
    ImGui::InputTextWithHint("##live-program-search", "Find name or identity", &live.search);
    // Problems are modal dialogs, not status lines under the table. ReportProblem de-duplicates by
    // key, so a persistent condition is shown once instead of every frame.
    if (supportsOverlay) {
        if (foreignOverlay) ReportProblem("Program ID", "Program ID is owned by another client.", "live-foreign-overlay");
        else if (!live.overlayMessage.empty()) ReportProblem("Program ID", live.overlayMessage, "live-program-id");
        if (scopeCapable && observedTargets.empty() && live.complete)
            ReportProblem("Program ID", "No draw framebuffer was observed in this snapshot. Refresh the inventory.", "live-no-target");
    } else if (live.connected) ReportProblem("Program ID", "Program ID needs an updated GLES agent.", "live-old-agent");
    const auto query = Lower(live.search);
    const auto nameOf = [&](const std::string& identity) -> const std::string* {
        const auto name = live.programNames.find(identity);
        return name == live.programNames.end() ? nullptr : &name->second;
    };
    // Filter over the assembled snapshot, never a page, so a filtered view cannot look complete.
    std::vector<size_t> filtered;
    for (size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        if (!query.empty()) {
            const auto preview = row.value("preview", Json());
            const auto identity = row.value("identity", "");
            const auto* name = nameOf(identity);
            if ((!name || Lower(*name).find(query) == std::string::npos) &&
                Lower(identity + " " + (preview.is_string() ? preview.get<std::string>() : "")).find(query) == std::string::npos) continue;
        }
        filtered.push_back(i);
    }
    const auto stateOf = [](const Json& row) {
        return row.value("retired", false) ? "Retired" : !Eligible(row) ? "Unresolved" :
            row.value("evicted_from_entry_cache", false) ? "Evicted" : "Resolved";
    };
    const auto generation = live.status.is_object() ? live.status.value("generation", uint64_t{0}) : 0;
    const auto replacement = [&](const Json& row) {
        return GlesLiveReplacement(row, live.session && live.session->replacementEvidence, live.connected, generation);
    };
    // The State and Replacement columns are drawn icons, so both are sorted by a stable rank
    // rather than by the tooltip text.
    const auto stateRank = [](const Json& row) {
        return row.value("retired", false) ? 3 : !Eligible(row) ? 2 : row.value("evicted_from_entry_cache", false) ? 1 : 0;
    };
    const auto replacementRank = [&](const Json& row) {
        switch (replacement(row).icon) {
        case GlesLiveReplacementLabel::Icon::Observed: return 0;
        case GlesLiveReplacementLabel::Icon::Pending: return 1;
        case GlesLiveReplacementLabel::Icon::Failed: return 2;
        case GlesLiveReplacementLabel::Icon::Stale: return 3;
        case GlesLiveReplacementLabel::Icon::Unavailable: return 4;
        default: return 5;
        }
    };
    // Reserve exactly the footer lines that will be drawn so the table keeps the remaining height.
    // The footer is the separator and the program count; problems are dialogs, not lines.
    const int footerLines = 2;
    const float footer = ImGui::GetTextLineHeightWithSpacing() * (footerLines - 1) + 2 * ImGui::GetStyle().ItemSpacing.y;
    live.visible.clear();
    // Every column has a title. The long context:program:digest is not shown: the Colour column
    // carries the Program ID swatch, and the whole identity is the row tooltip.
    const float pad = ImGui::GetStyle().CellPadding.x * 2;
    uint64_t widestDraws = 0;
    for (const auto index : filtered)
        widestDraws = std::max(widestDraws, rows[index].value("draws", uint64_t{0}));
    // The sort indicator sits to the right of a header, so a sortable number column is as wide as its
    // header, its widest value and one glyph.
    const float drawsWidth = std::max(ImGui::CalcTextSize("Draws").x, ImGui::CalcTextSize(std::to_string(widestDraws).c_str()).x)
        + pad + ImGui::GetFontSize();
    const float idWidth = ImGui::CalcTextSize("Colour").x + pad;
    // Short titles: the sort indicator sits beside a header, and a long one would be clipped in a
    // narrow panel. The icons carry the meaning; the tooltip carries the words.
    const float replWidth = ImGui::CalcTextSize("Repl.").x + pad;
    const float stateWidth = ImGui::CalcTextSize("State").x + pad;
    // The panel may be narrower than the four computed widths. Scale them all by one factor so the
    // columns always fit: nothing slides off the right edge, and the titles clip gracefully rather
    // than a whole column disappearing. The engine finds a header by name, not by visible width.
    const float available = std::max(60.0f, ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ScrollbarSize);
    const float scale = std::min(1.0f, available / (drawsWidth + idWidth + stateWidth + replWidth));
    const float wDraws = drawsWidth * scale, wId = idWidth * scale, wState = stateWidth * scale, wRepl = replWidth * scale;
    const bool awaitingSelection = inspectionWorker_.Pending(Lane::Selection) ||
        (!live.autoSolidTarget.empty() && !live.ownedGeneration) ||
        live.mutation == "auto-prepend" || live.mutation == "auto-revert";
    const bool tableLocked = awaitingSelection || live.detachAfterAutoSolid;
    constexpr auto lockedFlags = ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoScrollWithMouse;
    if (ImGui::BeginChild("live-program-table", ImVec2(0, -footer), ImGuiChildFlags_None,
                         tableLocked ? lockedFlags : ImGuiWindowFlags_None)) {
        ImGui::BeginDisabled(tableLocked);
        if (tableLocked) {
            // ScrollY creates a nested child with its own mouse hit testing.
            GImGui->NextWindowData.HasFlags |= ImGuiNextWindowDataFlags_HasWindowFlags;
            GImGui->NextWindowData.WindowFlags = lockedFlags;
        }
        // The table ID carries its saved column widths in the layout file. The columns changed
        // (Last frame left, ID arrived), so a new ID makes the computed widths take effect instead
        // of the stale ones from an earlier layout.
        if (ImGui::BeginTable("live-programs-v3", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_Resizable | ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Draws", ImGuiTableColumnFlags_WidthFixed | ImGuiTableColumnFlags_PreferSortDescending, wDraws);
            ImGui::TableSetupColumn("Colour", ImGuiTableColumnFlags_WidthFixed, wId);
            ImGui::TableSetupColumn("State", ImGuiTableColumnFlags_WidthFixed, wState);
            ImGui::TableSetupColumn("Repl.", ImGuiTableColumnFlags_WidthFixed, wRepl);
            ImGui::TableHeadersRow();
            // The cell values are drawn with the draw list, so ImGui measures no content and an
            // auto-fitted fixed column collapses to its header width. The setup widths above
            // are the initial ones; a resize the user drags is kept, so they are only re-applied
            // when no drag has changed them.
            // Sort the assembled snapshot, not individual pages. Equal keys keep identity order so
            // a refresh with unchanged data cannot reshuffle rows or move the selected program.
            if (const auto* sort = ImGui::TableGetSortSpecs(); sort && sort->SpecsCount > 0) {
                const int column = sort->Specs[0].ColumnIndex;
                const bool descending = sort->Specs[0].SortDirection == ImGuiSortDirection_Descending;
                std::stable_sort(filtered.begin(), filtered.end(), [&](size_t a, size_t b) {
                    const auto& left = rows[a];
                    const auto& right = rows[b];
                    int comparison = 0;
                    if (column == 0) {
                        const auto x = left.value("draws", uint64_t{0}), y = right.value("draws", uint64_t{0});
                        comparison = x < y ? -1 : x > y ? 1 : 0;
                    } else if (column == 1) {
                        // By palette slot, so the rows sharing a colour sit together. Programs with
                        // no colour in the active batch sort last.
                        const auto slotOf = [&](const Json& row) {
                            const auto found = palette.find(row.value("identity", ""));
                            return found == palette.end() ? 1000u : found->second->value("color_slot", 0u);
                        };
                        const auto x = slotOf(left), y = slotOf(right);
                        comparison = x < y ? -1 : x > y ? 1 : 0;
                    } else if (column == 2) comparison = stateRank(left) - stateRank(right);
                    else if (column == 3) comparison = replacementRank(left) - replacementRank(right);
                    if (comparison == 0) return left.value("identity", "") < right.value("identity", "");
                    return descending ? comparison > 0 : comparison < 0;
                });
            }
            ImGuiListClipper clipper;
            clipper.Begin(int(filtered.size()));
            while (clipper.Step()) for (int index = clipper.DisplayStart; index < clipper.DisplayEnd; ++index) {
                const auto position = filtered[size_t(index)];
                const auto& row = rows[position];
                const auto identity = row.value("identity", "");
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::PushID(identity.c_str());
                const bool eligible = Eligible(row);
                const auto colorRow = palette.find(identity);
                const unsigned slot = colorRow == palette.end() ? 0 : colorRow->second->value("color_slot", 0u);
                const bool assigned = eligible && slot && slot <= gles_live::rules::kProgramIdColors;
                const bool paletteActive = assigned && colorRow->second->value("state", "") == "active";

                // A single selectable spans the row; draw the cells at the pre-widget Y so they
                // share its line without submitting a second line of layout items.
                const auto rowOrigin = ImGui::GetCursorScreenPos();
                const float cell = ImGui::GetTextLineHeight();
                const bool clicked = ImGui::Selectable("##live-program-row", live.selected == identity,
                    ImGuiSelectableFlags_SpanAllColumns, ImVec2(0, cell));
                // The identity is not drawn, but automation still addresses a row by it.
#ifdef IMGUI_ENABLE_TEST_ENGINE
                if (GImGui->TestEngineHookItems)
                    ImGuiTestEngineHook_ItemInfo(GImGui, ImGui::GetItemID(), identity.c_str(), ImGuiItemStatusFlags_None);
#endif
                const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_NoNavOverride);
                const int hoveredColumn = hovered ? ImGui::TableGetHoveredColumn() : -1;
                auto* draw = ImGui::GetWindowDrawList();
                const auto* name = nameOf(identity);
                if (clicked && !tableLocked && eligible && live.connected)
                    if (live.selected != identity || !live.selectionError.empty()) SelectGlesProgram(identity);
                if (hovered && hoveredColumn != 2 && hoveredColumn != 3 && !(hoveredColumn == 1 && assigned))
                    ImGui::SetTooltip("%s%s%s\nDraws %llu | last draw frame %llu", name ? name->c_str() : "",
                    name ? "\n" : "", identity.c_str(),
                    static_cast<unsigned long long>(row.value("draws", uint64_t{0})),
                    static_cast<unsigned long long>(row.value("last_draw_frame", uint64_t{0})));
                if (!tableLocked && ImGui::BeginPopupContextItem("live-program-actions")) {
                    if (ImGui::MenuItem("Rename…", nullptr, false, !identity.empty())) {
                        live.renameIdentity = identity;
                        live.renameDraft = name ? *name : std::string{};
                    }
                    if (ImGui::MenuItem("Copy identity")) ImGui::SetClipboardText(identity.c_str());
                    ImGui::EndPopup();
                }
                const auto textColor = ImGui::GetColorU32(!eligible || !live.connected ? ImGuiCol_TextDisabled : ImGuiCol_Text);
                // The row's one button already advanced the cursor past this row, so every value is
                // drawn at the button's own line and only the column's x is taken from the cell.
                // Reading the cell's y would place each value on the next row.
                const auto cellAt = [&](int column) {
                    ImGui::TableSetColumnIndex(column);
                    return ImVec2(ImGui::GetCursorScreenPos().x, rowOrigin.y);
                };
                const auto drawsCell = cellAt(0);
                if (name) {
                    const float right = drawsCell.x + ImGui::GetContentRegionAvail().x;
                    ImGui::PushStyleColor(ImGuiCol_Text, !eligible || !live.connected
                        ? ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled) : ImGui::GetStyleColorVec4(ImGuiCol_Text));
                    ImGui::RenderTextEllipsis(draw, drawsCell, ImVec2(right, drawsCell.y + cell), right,
                        name->data(), name->data() + name->size(), nullptr);
                    ImGui::PopStyleColor();
                } else draw->AddText(drawsCell, textColor, std::to_string(row.value("draws", uint64_t{0})).c_str());
                // The Colour column: the Program ID swatch for this row, or nothing when the active
                // batch does not include it. The tooltip says which color it is and where it applies.
                {
                    const auto colourCell = cellAt(1);
                    const float swatch = cell * .75f;
                    if (assigned) {
                        const auto rgb = gles_live::rules::kProgramIdPalette[slot - 1];
                        const auto color = IM_COL32((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, 255);
                        const ImVec2 min(colourCell.x, rowOrigin.y + 2), max(colourCell.x + swatch, rowOrigin.y + 2 + swatch);
                        if (paletteActive) draw->AddRectFilled(min, max, color, 2);
                        else draw->AddRect(min, max, color, 2);
                        if (hoveredColumn == 1) {
                            const auto failure = colorRow->second->value("failure", "");
                            const auto& scope = colorRow->second->find("draw_fbo");
                            const bool scoped = scope != colorRow->second->end() && scope->is_number_unsigned();
                            ImGui::SetTooltip("Color %u (%s): %s%s%s%s", slot, gles_live::rules::FormatColor(rgb).c_str(),
                                colorRow->second->value("state", "pending").c_str(), failure.empty() ? "" : " — ", failure.c_str(),
                                scoped ? (" — framebuffer " + std::to_string(scope->get<uint32_t>())).c_str() : " — every draw");
                        }
                    }
                }

                const auto replMin = cellAt(3);
                const auto label = replacement(row);
                // A replaced program gets its Repl. cell tinted, so "what is replaced" is readable
                // without the icon. The translucent tint layers over the row highlight.
                if (label.icon == GlesLiveReplacementLabel::Icon::Observed ||
                    label.icon == GlesLiveReplacementLabel::Icon::Pending ||
                    label.icon == GlesLiveReplacementLabel::Icon::Failed)
                    draw->AddRectFilled(ImVec2(replMin.x - ImGui::GetStyle().CellPadding.x, rowOrigin.y),
                                        ImVec2(replMin.x + ImGui::GetContentRegionAvail().x + ImGui::GetStyle().CellPadding.x, rowOrigin.y + cell), IM_COL32(75, 196, 116, 48));
                using Icon = GlesLiveReplacementLabel::Icon;
                switch (label.icon) {
                case Icon::Observed: icons::Check(replMin, cell, IM_COL32(75, 196, 116, 255)); break;
                case Icon::Failed: icons::Cross(replMin, cell, IM_COL32(237, 90, 90, 255)); break;
                case Icon::Unavailable: icons::NoEntry(replMin, cell, ImGui::GetColorU32(ImGuiCol_TextDisabled)); break;
                case Icon::Pending: icons::Dot(replMin, cell, IM_COL32(244, 192, 65, 255)); break;
                case Icon::Stale: icons::Dot(replMin, cell, ImGui::GetColorU32(ImGuiCol_TextDisabled)); break;
                case Icon::None: break;
                }
                if (hoveredColumn == 3) {
                    if (ImGui::BeginTooltip()) {
                        ImGui::TextUnformatted(label.text);
                        ImGui::TextUnformatted(label.detail);
                        if (row.contains("replacement") && row.at("replacement").is_object()) {
                            const auto& evidence = row.at("replacement");
                            if (const auto failure = evidence.value("failure", ""); !failure.empty()) ImGui::TextWrapped("%s", failure.c_str());
                            if (evidence.contains("draw_fbo") && evidence.at("draw_fbo").is_number_unsigned())
                                ImGui::Text("Draw framebuffer: %u", evidence.at("draw_fbo").get<uint32_t>());
                        }
                        ImGui::EndTooltip();
                    }
                }

                const auto dotMin = cellAt(2);
                {
                    // Resolved green, evicted amber, unresolved and retired red.
                    const ImU32 color = stateRank(row) == 0 ? IM_COL32(75, 196, 116, 255)
                        : stateRank(row) == 1 ? IM_COL32(244, 192, 65, 255) : IM_COL32(237, 90, 90, 255);
                    icons::Dot(dotMin, cell, color);
                    if (hoveredColumn == 2)
                        ImGui::SetTooltip("%s%s", stateOf(row), eligible ? "" : (" — " + row.value("preview_reason", "Program no longer available")).c_str());
                }
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        ImGui::EndDisabled();
    }
    ImGui::EndChild();
    // Open at the Events window's scope, not the clipped table row's ID scope.
    if (!live.renameIdentity.empty() && !ImGui::IsPopupOpen("Rename event")) ImGui::OpenPopup("Rename event");
    if (ImGui::BeginPopupModal("Rename event", nullptr, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings)) {
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 22);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const bool submit = ImGui::InputTextWithHint("##event-name", "Empty restores the draw count", &live.renameDraft,
            ImGuiInputTextFlags_AutoSelectAll | ImGuiInputTextFlags_EnterReturnsTrue);
        if (ImGui::Button("Save") || submit) {
            const auto start = live.renameDraft.find_first_not_of(" \t");
            if (start == std::string::npos) live.programNames.erase(live.renameIdentity);
            else live.programNames[live.renameIdentity] =
                live.renameDraft.substr(start, live.renameDraft.find_last_not_of(" \t") - start + 1);
            live.renameIdentity.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            live.renameIdentity.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::Separator();
    if (awaitingSelection) ImGui::TextDisabled("Updating selected program…");
    else if (live.loading) ImGui::TextDisabled("Loading %zu / %llu…", live.incoming.size(), static_cast<unsigned long long>(live.matched));
    else ImGui::TextDisabled("%zu programs", live.programs.size());
    if (live.complete && filtered.size() != rows.size()) ImGui::SetItemTooltip("Showing %zu of %zu; the filter does not change the snapshot or the selection.", filtered.size(), rows.size());
    // A lost connection is already reported as a dialog where the loss is noticed.
    if (live.connected && live.session && !live.session->observedDraws)
        ReportProblem("Live session", "A complete observed-draw inventory requires full hooks and paged coverage support.", "live-no-draws");
    else if (live.connected && !live.inventoryError.empty()) ReportProblem("Live session", "Incomplete snapshot: " + live.inventoryError, "live-inventory");
    for (size_t i = 0; i < filtered.size(); ++i) live.visible.push_back(rows[filtered[i]].value("identity", ""));
    ImGui::End();
}

void Workspace::DrawGlesLiveShaders() {
    if (!ImGui::Begin("Shader")) { ImGui::End(); return; }
    auto& live = *inspection_;
    if (!live.selectionError.empty()) ReportProblem("Shader", live.selectionError, "live-selection");
    const bool locked = Locating(live) || (!live.mutation.empty() && live.mutation != "overlay-renew");
    const bool programIdOn = ProgramIdActive(live.status);
    const bool canMutate = live.connected && !live.detachAfterAutoSolid && !(Busy() && jobName_.find("GLES") != std::string::npos) && !locked &&
        !inspectionWorker_.Pending(Lane::User);
    if (live.program.is_null()) {
        if (live.selected.empty()) ImGui::TextDisabled("Select a resolved program in Events.");
        ImGui::End(); return;
    }
    if (!live.session->conditionalRules) ReportProblem("Shader", "Shader Apply/Revert requires a generation-aware agent.", "live-old-agent");
    const bool canEditStage = live.session->conditionalRules && live.connected && !locked;
    // One toolbar line: stage, view, Apply, Revert. The program ID and every state that disables
    // a button are in the tooltips, not on the panel.
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
    ImGui::Combo("##live-stage", &live.stage, "Vertex\0Fragment\0");
    ImGui::SetItemTooltip("Shader stage to show and edit.");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10);
    if (ImGui::BeginCombo("##live-view", ViewLabel(live.view))) {
        auto views = GlesLiveViews();
        views.push_back("custom");
        for (const auto& view : views) {
            if (view == "program_id" || (view == "uv_density" && !live.session->uvChecker)) continue;
            if (ImGui::Selectable(ViewLabel(view), live.view == view)) live.view = view;
        }
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("Built-in views: Solid, Tint, UV, UV Checker. Custom stage edits the selected stage's GLSL.\nProgram %s", ShortIdentity(live.selected).c_str());
    const char* stage = live.stage == 0 ? "vertex" : "fragment";
    const auto original = live.program.at("original").value(stage, "");
    const bool custom = live.view == "custom";
    const auto key = live.selected + '/' + stage;
    const auto editorKey = key + (custom ? "/draft" : "/original");
    if (live.editorKey != editorKey) {
        const auto draft = live.drafts.find(key);
        live.editor.SetText(custom && draft != live.drafts.end() ? draft->second : original);
        live.editorKey = editorKey;
    }
    const bool hasVertex = !live.program.at("original").value("vertex", "").empty();
    const bool supported = live.session->conditionalRules && hasVertex && !live.program.at("original").value("fragment", "").empty();
    ImGui::SameLine();
    ImGui::BeginDisabled(!canMutate || programIdOn || !supported || live.ownedGeneration || live.autoSolid || (custom && original.empty()));
    if (ImGui::Button("Apply")) {
        GlesLiveDiagnosticsOptions options;
        options.expectedGeneration = live.status.at("generation").get<uint64_t>();
        options.ruleEdit = live.mutation = "prepend";
        live.mutationIdentity = live.selected;
        GlesLiveRule rule;
        rule.identity = live.selected;
        rule.view = live.view;
        if (custom) (live.stage == 0 ? rule.vertexSource : rule.fragmentSource) = live.editor.GetText();
        if (rule.view == "uv_density" && !live.session->agent.value("live_uv_density_auto_scale", false)) rule.scale = 8;
        options.rules.push_back(std::move(rule));
        LiveMessage(live.actionMessage, "Submitting shader rule...");
        RequestGlesInspection(Lane::User, "apply", std::move(options));
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (programIdOn) ImGui::SetTooltip("Program ID is on. Stop it to apply a shader edit.");
        else if (live.autoSolid) ImGui::SetTooltip("Turn off Auto Solid in Events to apply a manual shader edit.");
        else if (live.ownedGeneration) ImGui::SetTooltip("There is already an applied edit. Revert it first.");
        else if (!supported) ImGui::SetTooltip("The original vertex and fragment sources are required.");
        else if (custom && original.empty()) ImGui::SetTooltip("The retained source for this stage is unavailable.");
        else ImGui::SetTooltip("Apply the selected view to this program.");
    }
    ImGui::SameLine();
    ImGui::BeginDisabled(!canMutate || programIdOn || !live.ownedGeneration);
    if (ImGui::Button("Revert")) {
        if (live.ownedAutoSolid) {
            live.autoSolid = false;
            live.autoSolidTarget.clear();
            live.autoRevertFailed = false;
            RevertGlesAutoSolid();
        } else {
            GlesLiveDiagnosticsOptions options;
            options.expectedGeneration = live.ownedGeneration;
            options.ruleEdit = live.mutation = "revert";
            RequestGlesInspection(Lane::User, "apply", std::move(options));
        }
    }
    ImGui::EndDisabled();
    ImGui::SetItemTooltip("Restores the previous view for this program without clearing unrelated rules or texture overrides.");
    ImGui::SameLine();
    // Locate stays: it flashes this program's draws on the device for three seconds. The FBO scope
    // it used to offer is in the tooltip now.
    ImGui::BeginDisabled(!canMutate || !live.session->highlight || programIdOn);
    if (ImGui::Button("Locate")) {
        const auto fbo = live.program.contains("draw")
            ? std::optional<uint32_t>(live.program.at("draw").value("framebuffer", 0u)) : std::nullopt;
        StartGlesLocate(live.selected, fbo);
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        if (programIdOn) ImGui::SetTooltip("Stop Program ID to locate a single program.");
        else if (!live.session->highlight) ImGui::SetTooltip("Locate requires an updated agent with full draw hooks.");
        else if (!live.session->flashHighlight) ImGui::SetTooltip("This agent supports the continuous three-second highlight, not flashing Locate.");
        else if (live.program.contains("draw"))
            ImGui::SetTooltip("Highlights this program's draws on the device for three seconds, on framebuffer %u.",
                live.program.at("draw").value("framebuffer", 0u));
        else ImGui::SetTooltip("Highlights this program's draws on the device for three seconds.");
    }
    if (!original.empty()) {
        live.editor.SetReadOnly(!custom || !canEditStage || Locating(live) || !live.mutation.empty());
        if (editorFont_) ImGui::PushFont(editorFont_);
        live.editor.Render("live-source-editor", ImVec2(0, std::max(60.0f, ImGui::GetContentRegionAvail().y)));
        if (editorFont_) ImGui::PopFont();
        if (!live.editor.IsReadOnly() && live.editor.IsTextChanged()) live.drafts[key] = live.editor.GetText();
    }
    ImGui::End();
}

void Workspace::DrawGlesLiveImage() {
    auto& live = *inspection_;
    live.imageVisible = true;
    const float width = ImGui::GetContentRegionAvail().x;
    // The Inputs sidebar width is the user's choice, dragged at the splitter; 0 means the default.
    const float grip = icons::SplitterWidth();
    const float defaultSidebar = std::min(ImGui::GetFontSize() * 20, width * .42f);
    const float sidebar = std::clamp(live.inputsWidth > 0 ? live.inputsWidth : defaultSidebar, 120.0f, std::max(120.0f, width - 120.0f - grip));
    if (ImGui::BeginChild("live-screen", ImVec2(std::max(1.0f, width - sidebar - grip), 0))) {
        // Only the video feed; a stream problem is reported as a dialog.
        const auto state = screenStream_.Status();
        if (!live.connected || state == GlesLiveStream::State::Lost || state == GlesLiveStream::State::Idle ||
            state == GlesLiveStream::State::Starting) DrawGlesScreenStatus();
        else {
            ImVec2 frameMin, frameSize;
            live.screen.DrawLivePreview(ImGui::GetContentRegionAvail(), &frameMin, &frameSize);
            const auto mouse = ImGui::GetMousePos();
            if (frameSize.x > 0 && frameSize.y > 0 && ImGui::IsItemHovered(ImGuiHoveredFlags_NoNavOverride) &&
                mouse.x >= frameMin.x && mouse.x < frameMin.x + frameSize.x &&
                mouse.y >= frameMin.y && mouse.y < frameMin.y + frameSize.y) {
                const int x = std::min(live.screen.Width() - 1, int((mouse.x - frameMin.x) / frameSize.x * live.screen.Width()));
                const int y = std::min(live.screen.Height() - 1, int((mouse.y - frameMin.y) / frameSize.y * live.screen.Height()));
                const auto pixel = live.screen.Pixel(x, y);
                if (ImGui::BeginTooltip()) {
                    ImGui::Text("(%d, %d)  RGB %u, %u, %u   #%02x%02x%02x", x, y, pixel[0], pixel[1], pixel[2],
                        pixel[0], pixel[1], pixel[2]);
                    if (ProgramIdActive(live.status) && live.mutation != "overlay-clear") {
                        const auto match = GlesLiveClosestPaletteColor(live.status.at("program_id_overlay"), pixel);
                        if (match) {
                            ImGui::Text("Closest Program ID colour: %s (colour %u)  %s",
                                gles_live::rules::FormatColor(match->rgb).c_str(), match->slot, ShortId(match->identity).c_str());
                            ImGui::TextDisabled("Colour match is a clue, not proof of which program drew this pixel.");
                        } else ImGui::TextDisabled("No Program ID replacement draws observed yet.");
                    }
                    ImGui::EndTooltip();
                }
            }
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();
    // The same splitter the capture-mode Image panel uses: dragging left widens Inputs, a
    // double-click resets it.
    live.inputsWidth = icons::Splitter("##live-inputs-separator", ImGui::GetContentRegionAvail().y, sidebar, 120.0f,
        std::max(120.0f, width - 120.0f - grip));
    ImGui::SameLine();
    if (ImGui::BeginChild("live-inputs", ImVec2(sidebar, 0), ImGuiChildFlags_Borders)) {
        // Same item layout as the capture-mode Inputs sidebar: a full-width preview button, then the
        // binding label and a disabled detail line. A hint to select a program is not an error.
        if (live.program.is_null()) ImGui::TextDisabled("Select a resolved program.");
        else {
            const bool canPreview = live.connected && live.session->textureInspection && !Locating(live) &&
                live.mutation.empty() && !(Busy() && jobName_.find("GLES") != std::string::npos) &&
                !inspectionWorker_.Pending(Lane::User) && !inspectionWorker_.Pending(Lane::Selection);
            const auto why = live.program.value("textures_unavailable", "");
            const auto& bindings = live.program.value("textures", Json::array());
            if (!why.empty()) ImGui::TextWrapped("%s", why.c_str());
            else if (bindings.empty()) ImGui::TextDisabled("No sampled bindings.");
            if (live.program.value("textures_truncated", false)) ImGui::TextDisabled("Binding list truncated by the agent.");
            for (const auto& binding : bindings) {
                const auto sampler = binding.value("uniform", "");
                const auto key = GlesLiveThumbnailKey(live.selected, binding);
                const auto found = live.thumbnails.find(key);
                auto* entry = found == live.thumbnails.end() ? nullptr : &found->second;
                const char* unavailable = GlesLiveThumbnailUnavailable(binding);
                if (!unavailable && !live.session->textureInspection) unavailable = "This agent does not support thumbnail readback.";
                ImGui::PushID(sampler.c_str());
                // Capture-mode label shape: "<stage> unit <n> | <uniform>".
                const auto label = binding.value("sampler_type", "shader") + " unit " + std::to_string(binding.value("unit", 0)) + " | " + sampler;
                char formatHex[16] = "";
                if (binding.contains("internal_format")) std::snprintf(formatHex, sizeof(formatHex), "0x%X", binding.value("internal_format", 0u));
                const auto detail = "Texture " + std::to_string(binding.value("texture", 0u)) +
                    (formatHex[0] ? std::string(" | ") + formatHex : std::string()) +
                    (binding.contains("width") ? " | " + std::to_string(binding.value("width", 0)) + "x" +
                        std::to_string(binding.value("height", 0)) : std::string{});
                const ImVec2 size(std::max(100.0f, ImGui::GetContentRegionAvail().x), 112);
                // Capture-mode item: the same full-width preview button, then the label and a
                // disabled detail line. An empty slot keeps its height until the image arrives.
                static ImageViewer empty;
                (entry && entry->image.Width() ? entry->image : empty).DrawPreviewSlot((label + "##sampled-texture").c_str(), size, false);
                const bool visible = ImGui::IsItemVisible();
                const auto now = Clock::now();
                if (visible) {
                    if (entry) entry->lastUsed = now;
                    if (!unavailable && canPreview && !inspectionWorker_.Pending(Lane::Preview) && now >= live.nextThumbnail &&
                        (!entry || (!entry->image.Width() && entry->retry.Ready(now))))
                        RequestGlesThumbnail(binding, key);
                }
                if (ImGui::BeginItemTooltip()) {
                    ImGui::Text("%s | unit %d", binding.value("sampler_type", "unknown").c_str(), binding.value("unit", -1));
                    ImGui::Text("Texture %u | target 0x%X | sampler object %u", binding.value("texture", 0u),
                        binding.value("target", 0u), binding.value("sampler_object", 0u));
                    if (binding.contains("base_level")) {
                        ImGui::Text("Levels %d–%d | %d × %d × %d | format 0x%X%s", binding.value("base_level", 0),
                            binding.value("max_level", 0), binding.value("width", 0), binding.value("height", 0), binding.value("depth", 1),
                            binding.value("internal_format", 0u), binding.value("compressed", false) ? " (compressed)" : "");
                    }
                    if (binding.contains("sampling")) {
                        const auto& sampling = binding.at("sampling");
                        ImGui::Text("Filters 0x%X / 0x%X | wrap 0x%X / 0x%X / 0x%X | compare 0x%X",
                            sampling.value("min_filter", 0u), sampling.value("mag_filter", 0u), sampling.value("wrap_s", 0u),
                            sampling.value("wrap_t", 0u), sampling.value("wrap_r", 0u), sampling.value("compare_mode", 0u));
                    }
                    if (unavailable) ImGui::TextWrapped("%s", unavailable);
                    else if (live.previewKey == key) ImGui::TextDisabled("Sampling thumbnail…");
                    else if (entry && !entry->error.empty()) ImGui::TextWrapped("%s", entry->error.c_str());
                    ImGui::EndTooltip();
                }
                ImGui::TextWrapped("%s", label.c_str());
                ImGui::TextDisabled("%s", detail.c_str());
                ImGui::Spacing();
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
}
} // namespace gfx
