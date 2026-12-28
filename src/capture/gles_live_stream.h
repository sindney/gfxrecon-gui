#pragma once

#include "core/image_io.h"
#include <array>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace gfx {
using GlesStreamClock = std::chrono::steady_clock;
struct GlesStreamFrame {
    GlesStreamClock::time_point acquiredAt;
    Image image;
};

// Owned adapter protocol; the adapter, not the GUI, speaks scrcpy's device protocol.
class GlesStreamFrameReader {
public:
    using Output = std::function<void(GlesStreamFrame)>;
    explicit GlesStreamFrameReader(Output output) : output_(std::move(output)) {}
    bool Push(std::string_view bytes);
    bool AtFrameBoundary() const { return !headerBytes_; }
private:
    Output output_;
    std::array<char, 12> header_{};
    size_t headerBytes_ = 0, received_ = 0;
    Image frame_;
};

// GUI-thread controller. One worker owns the helper; publishing replaces any
// unconsumed frame. Hiding the preview stops GPU uploads without reconnect churn.
class GlesLiveStream {
public:
    enum class State { Idle, Starting, Ready, Stale, Lost };
    struct Source {
        std::filesystem::path directory;
        std::string adb, serial;
    };
    ~GlesLiveStream();
    void Start(Source source);
    void Stop();
    void Poll();
    State Status() const;
    const std::string& Error() const { return error_; }
    std::optional<GlesStreamFrame> TakeLatest();
private:
    struct Shared;
    std::shared_ptr<Shared> shared_;
    std::future<std::string> worker_;
    std::optional<Source> next_;
    State state_ = State::Idle;
    std::string error_;
};
} // namespace gfx
