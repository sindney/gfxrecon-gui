#pragma once
// Bounded, cancellable, in-memory acquisition of the Android device screen for the live GLES
// inspection feed. One call is one finite `adb exec-out screencap -p` against the pinned device:
// nothing is written to disk, so a latest-only feed cannot leave per-update artifacts behind.
// A sample is accepted only when the whole PNG validates (signature, chunk order, every chunk
// checksum, a final IEND that ends the stream) and stays inside the byte/extent bounds below;
// a partial, oversized or undecodable sample is rejected instead of truncated or guessed at.
// This is the device screen of the running game, never a replayed frame.
#include "core/image_io.h"
#include "platform/adb.h"
#include <chrono>
#include <cstdint>
#include <string>

namespace gfx {
// Hard bounds for one screen sample. A sample outside any bound is rejected, never truncated.
constexpr size_t kGlesDeviceScreenMaxPngBytes = 16u * 1024 * 1024;
constexpr uint32_t kGlesDeviceScreenMaxDimension = 8192;
constexpr uint64_t kGlesDeviceScreenMaxPixels = 16ull * 1024 * 1024;
// Longest wait for one screencap; a caller may ask for less, never for more.
constexpr std::chrono::milliseconds kGlesDeviceScreenTimeout{5000};
constexpr std::chrono::milliseconds kGlesDeviceScreenTimeoutLimit{30000};

struct GlesDeviceScreenOptions {
    // Bounded wait for one screencap. The process is killed when it expires.
    std::chrono::milliseconds timeout = kGlesDeviceScreenTimeout;
};

struct GlesDeviceScreen {
    Image image;      // decoded 8-bit RGBA, top-down rows; width/height/rgba always consistent
    std::string png;  // the exact validated PNG bytes the image was decoded from
};

// One bounded device-screen sample from the ADB-pinned device (`-s <serial> exec-out screencap -p`).
// Throws std::runtime_error with a stable code prefix and never returns a partial image:
//   device_screen_cancelled  the caller's cancel flag was set before, during or after the capture
//   device_screen_timeout    screencap did not finish inside the bounded timeout
//   device_screen_failed     screencap itself failed
//   device_screen_oversized  more than kGlesDeviceScreenMaxPngBytes, or an extent/pixel count over the caps
//   device_screen_empty      the device returned no bytes
//   device_screen_truncated  the stream ends inside a chunk or before its final IEND
//   device_screen_invalid    not a PNG, a bad chunk checksum, a bad chunk order, or trailing data
//   device_screen_decode     the complete PNG could not be decoded to RGBA
// Cancellation and the timeout are enforced by the process layer through adb.cancel and the request
// timeout, so a stalled device cannot block the caller.
GlesDeviceScreen ReadGlesDeviceScreen(const AdbConnection& adb, const GlesDeviceScreenOptions& options);
GlesDeviceScreen ReadGlesDeviceScreen(const AdbConnection& adb);

// Pure validation and decode of bytes that were already acquired; the same bounds and codes apply,
// without contacting a device. Callers that hold a sample from elsewhere can reject it the same way.
GlesDeviceScreen DecodeGlesDeviceScreen(const std::string& png);
} // namespace gfx
