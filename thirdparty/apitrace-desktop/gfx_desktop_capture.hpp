// Included by the Inspector's staged desktop apitrace writer.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

namespace trace {
class DesktopCapture {
public:
    DesktopCapture() {
#ifdef _WIN32
        const auto* path = _wgetenv(L"GFXRECON_DESKTOP_CAPTURE_DIR");
#else
        const auto* path = std::getenv("GFXRECON_DESKTOP_CAPTURE_DIR");
#endif
        if (path && *path) {
            directory_ = path;
            std::error_code error;
            stopped_ = !std::filesystem::create_directory(directory_ / "writer", error);
        }
    }

    bool Active() const { return !directory_.empty(); }
    bool Stopped() const { return stopped_; }
    auto Spool() const { return directory_ / "history.trace"; }

    void Fail(const char* reason) {
        Publish("error", reason);
        stopped_ = true;
    }

    // Called with the local writer mutex held, after the swap response is serialized.
    // The flushed Snappy chunks are independently readable as a trace prefix.
    void Present(unsigned call, OutStream& stream) {
        if (!Active() || stopped_) return;
        std::error_code error;
        const auto heartbeat = std::filesystem::last_write_time(directory_ / "heartbeat", error);
        if (error || std::filesystem::file_time_type::clock::now() - heartbeat > std::chrono::seconds(120) ||
            std::filesystem::exists(directory_ / "end", error)) {
            stopped_ = true;
            return;
        }

        ++frame_;
        if (frame_ == 1 && !Publish("ready", "1")) return Fail("Cannot publish OpenGL readiness");
        const auto request = std::to_string(sequence_);
        if (remaining_) {
            if (--remaining_ == 0) {
                stream.flush();
                const auto bytes = std::filesystem::file_size(Spool(), error);
                if (error || !bytes || bytes > 4ull * 1024 * 1024 * 1024)
                    return Fail("OpenGL history exceeded 4 GiB or could not be finalized");
                if (!Publish(request + ".complete", std::to_string(frame_) + " " + std::to_string(call) +
                             " " + std::to_string(bytes)))
                    return Fail("Cannot publish OpenGL capture completion");
                ++sequence_;
            }
        } else {
            std::ifstream trigger(directory_ / (request + ".request"));
            unsigned frames = 0;
            if (trigger >> frames) {
                if (!frames || frames > 1000000) return Fail("Invalid OpenGL capture length");
                remaining_ = frames;
                if (!Publish(request + ".recording", std::to_string(frame_ + 1) + " " +
                             std::to_string(static_cast<uint64_t>(call) + 1)))
                    return Fail("Cannot publish OpenGL recording start");
            }
        }
    }

    void Closed() {
        std::error_code ignored;
        std::filesystem::remove(Spool(), ignored);
        Publish("closed", "1");
    }

private:
    bool Publish(const std::string& name, const std::string& content) {
        auto pending = directory_ / (name + ".partial");
        {
            std::ofstream output(pending);
            output << content << '\n';
            output.close();
            if (!output) return false;
        }
        std::error_code error;
        std::filesystem::rename(pending, directory_ / name, error);
        return !error;
    }

    std::filesystem::path directory_;
    bool stopped_ = false;
    unsigned remaining_ = 0;
    uint64_t frame_ = 0;
    uint64_t sequence_ = 1;
};
} // namespace trace
