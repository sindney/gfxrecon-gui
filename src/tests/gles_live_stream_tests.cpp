#include "capture/gles_live_stream.h"
#include "platform/process.h"
#include <atomic>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

using namespace gfx;
using namespace std::chrono_literals;

namespace {
std::string Header(unsigned w, unsigned h) {
    std::string result = "GFX1";
    for (unsigned x : {w, h}) for (unsigned i = 0; i < 4; ++i) result += char(x >> (i * 8));
    return result;
}
std::string Frame(unsigned w, unsigned h, char byte) { return Header(w, h) + std::string(size_t(w) * h * 4, byte); }
void Check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
void TestFrames() {
    std::vector<GlesStreamFrame> images;
    GlesStreamFrameReader reader([&](GlesStreamFrame frame) { images.push_back(std::move(frame)); });
    const auto bytes = Frame(4, 3, '\r') + Frame(3, 4, '\n');
    for (const char c : bytes) Check(reader.Push({&c, 1}), "Valid stream failed on a short read");
    Check(images.size() == 2 && reader.AtFrameBoundary(), "Did not decode both consecutive frames");
    Check(images[0].image.width == 4 && images[1].image.width == 3 && images[1].image.height == 4, "Rotation lost the new dimensions");
    Check(images[0].image.rgba[1] == '\r' && images[1].image.rgba[47] == '\n', "Frame bytes were modified");
    for (const auto& invalid : {Header(0, 1), Header(1921, 1), Header(1920, 1920), std::string("miss") + Header(2, 2).substr(4)}) {
        GlesStreamFrameReader invalidReader([](GlesStreamFrame) { throw std::runtime_error("Invalid frame was published"); });
        Check(!invalidReader.Push(invalid), "Invalid header was accepted");
    }
    const auto partial = Frame(4, 3, 'x');
    Check(reader.Push(std::string_view(partial).substr(0, partial.size() - 1)) && !reader.AtFrameBoundary(), "Truncated frame looked complete");
    Check(images.size() == 2, "Published an incomplete frame");
}
void TestStreamingProcess(const std::string& self) {
    std::atomic_bool cancel{false};
    std::string received;
    ProcessRequest request{self, {"--fake-stream"}};
    request.stdinCloseGrace = 2s;
    request.timeout = 4s;
    request.onStdoutBytes = [&](std::string_view bytes) {
        received += bytes;
        if (received.size() >= 16) cancel = true;
    };
    const auto result = RunProcess(request, &cancel);
    Check(result.cancelled && !result.timedOut && result.exitCode == 0, "Child did not receive stdin EOF and cleanly stop");
    Check(result.output.empty() && received == Frame(1, 1, '\n') + "clean", "Binary stdout was retained, truncated, or contaminated by stderr");
}
void TestController(const std::filesystem::path& self) {
    const auto directory = std::filesystem::temp_directory_path() / ("gles-stream-tests-" +
        std::to_string(GlesStreamClock::now().time_since_epoch().count()));
    std::filesystem::create_directory(directory);
    struct Scratch { std::filesystem::path p; ~Scratch() { std::error_code ec; std::filesystem::remove_all(p, ec); } } cleanup{directory};
    const auto adapter = directory / (std::string("gfxrecon-scrcpy-frame-sink") + self.extension().u8string());
    std::filesystem::copy_file(self, adapter);
    std::ofstream(directory / "scrcpy-server") << "offline test";
    GlesLiveStream stream;
    stream.Start({directory, self.u8string(), "pinned-test-device"});
    const auto wait = [&](const auto& predicate) {
        const auto deadline = GlesStreamClock::now() + 3s;
        do {
            stream.Poll();
            if (predicate()) return true;
            std::this_thread::sleep_for(5ms);
        } while (GlesStreamClock::now() < deadline);
        return false;
    };
    Check(wait([&] { return stream.Status() == GlesLiveStream::State::Ready; }), "Pinned mock stream did not become ready");
    // Leave the preview unconsumed while the adapter produces both frames. When
    // shown again it must display the newest (rotated) frame, not an old queue.
    const auto marker = directory / "frames-ready";
    Check(wait([&] { return std::filesystem::is_regular_file(marker); }), "Mock stream did not finish sending frames");
    std::optional<GlesStreamFrame> frame;
    Check(wait([&] {
        if (auto next = stream.TakeLatest()) frame = std::move(next);
        return frame && frame->image.width == 2;
    }), "Hidden preview did not receive the newest rotated frame");
    Check(frame->image.height == 1 && frame->image.rgba[7] == 'b', "Rotated frame contents changed");
    Check(!stream.TakeLatest(), "An older video frame was still queued");
    stream.Stop();
    Check(wait([&] { return std::filesystem::is_regular_file(directory / "graceful-stop"); }), "Detach killed the adapter before it could clean up");
}
void TestMissingBundle(const std::filesystem::path& directory) {
    GlesLiveStream stream;
    stream.Start({directory / "nonexistent-test-scrcpy", "not required", "pinned"});
    const auto end = GlesStreamClock::now() + 3s;
    while (stream.Status() == GlesLiveStream::State::Starting && GlesStreamClock::now() < end) {
        stream.Poll();
        std::this_thread::sleep_for(5ms);
    }
    Check(stream.Status() == GlesLiveStream::State::Lost && stream.Error().find("missing") != std::string::npos,
          "Missing helper did not report an actionable error");
    Check(!stream.TakeLatest(), "Missing helper fabricated an image");
    stream.Stop();
    Check(stream.Status() == GlesLiveStream::State::Idle, "Stop left a stale controller state");
}
}

int main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--version") { std::puts("gfxrecon-frame-sink/1"); return 0; }
    if (argc == 2 && std::string_view(argv[1]) == "start-server") return 0;
    if (argc > 2) {
        if (std::string_view(argv[1]) != "--serial" || std::string_view(argv[2]) != "pinned-test-device") return 2;
#ifdef _WIN32
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        const auto frames = Frame(1, 2, 'a') + Frame(2, 1, 'b');
        std::fwrite(frames.data(), 1, frames.size(), stdout);
        std::fflush(stdout);
        std::ofstream("frames-ready") << "ready";
        const auto clean = std::getchar() == EOF;
        if (clean) std::ofstream("graceful-stop") << "done";
        return clean ? 0 : 1;
    }
    if (argc == 2) {
#ifdef _WIN32
        _setmode(_fileno(stdout), _O_BINARY);
#endif
        const auto frame = Frame(1, 1, '\n');
        std::fputs("this is stderr\n", stderr);
        std::fwrite(frame.data(), 1, frame.size(), stdout);
        std::fflush(stdout);
        if (std::getchar() != EOF) return 1;
        std::fputs("clean", stdout);
        return 0;
    }
    try {
        const auto exe = std::filesystem::absolute(std::filesystem::u8path(NativeArguments().at(0)));
        TestFrames();
        TestStreamingProcess(exe.u8string());
        TestController(exe);
        TestMissingBundle(exe.parent_path());
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    std::cout << "Stream frame, stdio, and lifecycle checks passed\n";
    return 0;
}
