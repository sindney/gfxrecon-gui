// D3D12 validation report parsing. Device-free: the tests feed log text to the
// parser and never start a replay, a debug layer or an info queue.
//
// Contract exercised here (declared in replay/replay.h):
//   Json ParseD3D12ValidationLog(const std::string& log, bool truncated = false);
// - The info queue is ready only when the log carries the marker
//   "D3D12 validation: info queue ready". A log that reports a failure to enable
//   the debug layer, a failure to retrieve the info queue, or no marker at all
//   is "unavailable", never a clean pass.
// - Queue messages arrive as "D3D12 ERROR: [ID <n>] <text>",
//   "D3D12 WARNING: [ID <n>] <text>" and "D3D12 CORRUPTION: [ID <n>] <text>";
//   corruption counts as an error.
// - "D3D12 validation: info queue dropped messages" (or a caller passing
//   truncated = true) means the collection was cut short: the report stays
//   enabled and its status is "incomplete".
// - Otherwise the status is "complete", with error and warning counts and the
//   messages as {id, severity, message}.
//
// The two markers are written as whole lines, without a log prefix, so that an
// implementation matching the line exactly and one searching for the substring
// are both satisfied.
#include "replay/replay.h"

#include <iostream>
#include <stdexcept>
#include <string>

#ifndef CHECK
#define CHECK(x)                                                                                   \
    do {                                                                                          \
        if (!(x))                                                                                 \
            throw std::runtime_error(std::string("Check failed: " #x " at ") + __FILE__ + ":" +    \
                                     std::to_string(__LINE__));                                   \
    } while (false)
#endif

namespace gfx::tests {
namespace {
const char* const kReady = "D3D12 validation: info queue ready";
const char* const kDropped = "D3D12 validation: info queue dropped messages";

void Group(const char* name) { std::cout << "  validation: " << name << std::endl; }

// The native message identifier as text, so that an integer and a string id of
// the same value are both accepted while the value itself is still checked.
std::string IdText(const Json& entry) {
    CHECK(entry.contains("id"));
    const auto& id = entry.at("id");
    if (id.is_string()) return id.get<std::string>();
    if (id.is_number_integer() || id.is_number_unsigned()) return std::to_string(id.get<long long>());
    throw std::runtime_error("Check failed: a validation message id is neither a string nor an integer");
}
std::string Text(const Json& value) {
    CHECK(value.is_string());
    return value.get<std::string>();
}
// The message the queue reported for a native identifier; the parser may keep
// the whole log line or only the description, so the description is searched for.
const Json& Message(const Json& messages, const std::string& id) {
    CHECK(messages.is_array());
    for (const auto& entry : messages) {
        if (entry.is_object() && entry.contains("id") && IdText(entry) == id) return entry;
    }
    throw std::runtime_error("Check failed: no validation message with ID " + id);
}
bool HasMessage(const Json& messages, const std::string& id) {
    if (!messages.is_array()) return false;
    for (const auto& entry : messages) {
        if (entry.contains("id") && IdText(entry) == id) return true;
    }
    return false;
}
// Corruption is an error; a report may name its severity "error" or keep
// "corruption", but must never soften it to a warning.
bool ErrorSeverity(const Json& entry) {
    const auto severity = Text(entry.at("severity"));
    return severity == "error" || severity == "corruption";
}
void CheckMessageShape(const Json& messages) {
    CHECK(messages.is_array());
    for (const auto& entry : messages) {
        CHECK(entry.is_object());
        CHECK(entry.contains("id") && entry.contains("severity") && entry.contains("message"));
        CHECK(entry.at("severity").is_string() && entry.at("message").is_string());
    }
}
void CheckCounts(const Json& report, int errors, int warnings) {
    CHECK(report.contains("errors") && report.at("errors").is_number());
    CHECK(report.contains("warnings") && report.at("warnings").is_number());
    CHECK(report.at("errors").get<int>() == errors);
    CHECK(report.at("warnings").get<int>() == warnings);
}
// The report may or may not carry an explicit truncation flag; when it does, it
// must agree with the status.
void CheckTruncatedFlag(const Json& report, bool truncated) {
    if (report.contains("truncated")) CHECK(report.at("truncated").get<bool>() == truncated);
}

// A queue that was collected in full and reported nothing.
void CleanCollection() {
    const std::string log = std::string("[gfxrecon] INFO - Replaying frame 89\n") + kReady +
                            "\n[gfxrecon] INFO - D3D12 INFO: [ID 3] the debug layer is attached\n"
                            "[gfxrecon] INFO - Replay finished\n";
    const Json report = gfx::ParseD3D12ValidationLog(log);
    CHECK(report.contains("enabled") && report.at("enabled").get<bool>());
    CHECK(report.at("status") == "complete");
    CheckCounts(report, 0, 0);
    CheckTruncatedFlag(report, false);
    const auto& messages = report.at("messages");
    CheckMessageShape(messages);
    for (const auto& entry : messages) CHECK(!ErrorSeverity(entry) && Text(entry.at("severity")) != "warning");
}

// Nothing proves that the debug layer's queue was ever collected.
void UnavailableCollection() {
    // The debug layer could not be enabled on the host.
    {
        const std::string log =
            "[gfxrecon] WARNING - Failed to enable D3D12 debug layer for replay option '--validate'.\n"
            "[gfxrecon] ERROR - Replay failed\n";
        const Json report = gfx::ParseD3D12ValidationLog(log);
        CHECK(report.contains("enabled") && !report.at("enabled").get<bool>());
        CHECK(report.at("status") == "unavailable");
        CHECK(report.at("status") != "complete"); // never a clean pass
        CheckCounts(report, 0, 0);
    }
    // The layer was enabled but its info queue could not be retrieved.
    {
        const std::string log =
            "[gfxrecon] WARNING - Failed to retrieve IDXGIInfoQueue for replay option '--validate' or trimming "
            "EnableDebugLayer.\n";
        const Json report = gfx::ParseD3D12ValidationLog(log);
        CHECK(report.contains("enabled") && !report.at("enabled").get<bool>());
        CHECK(report.at("status") == "unavailable");
        CHECK(report.at("status") != "complete");
    }
    // Diagnostics without the ready marker are not evidence of a collection.
    {
        const std::string log =
            "[gfxrecon] INFO - Replaying frame 89\n"
            "[gfxrecon] ERROR - D3D12 ERROR: [ID 7] an error line in a log that never reported a ready info queue\n";
        const Json report = gfx::ParseD3D12ValidationLog(log);
        CHECK(report.contains("enabled") && !report.at("enabled").get<bool>());
        CHECK(report.at("status") == "unavailable");
        CHECK(report.at("status") != "complete");
    }
    // An empty log is unavailable as well.
    {
        const Json report = gfx::ParseD3D12ValidationLog("");
        CHECK(report.contains("enabled") && !report.at("enabled").get<bool>());
        CHECK(report.at("status") == "unavailable");
    }
    // A reported failure outranks a ready marker: a log that announces both a
    // ready queue and a failure to enable the layer, or to retrieve the queue,
    // is unavailable rather than a clean or a complete collection.
    {
        const std::string log = std::string(kReady) +
                                "\n[gfxrecon] WARNING - Failed to enable D3D12 debug layer for replay option "
                                "'--validate'.\n";
        const Json report = gfx::ParseD3D12ValidationLog(log);
        CHECK(report.contains("enabled") && !report.at("enabled").get<bool>());
        CHECK(report.at("status") == "unavailable");
        CHECK(report.at("status") != "complete" && report.at("status") != "incomplete");
    }
    {
        const std::string log = std::string(kReady) +
                                "\n[gfxrecon] WARNING - Failed to retrieve IDXGIInfoQueue for replay option "
                                "'--validate' or trimming EnableDebugLayer.\n";
        const Json report = gfx::ParseD3D12ValidationLog(log);
        CHECK(report.contains("enabled") && !report.at("enabled").get<bool>());
        CHECK(report.at("status") == "unavailable");
        CHECK(report.at("status") != "complete" && report.at("status") != "incomplete");
    }
    // A dropped-message marker without a ready marker is still unavailable:
    // an incomplete collection is not a substitute for a missing one.
    {
        const std::string log = std::string("[gfxrecon] INFO - Replaying frame 89\n") + kDropped + "\n";
        const Json report = gfx::ParseD3D12ValidationLog(log, true);
        CHECK(report.contains("enabled") && !report.at("enabled").get<bool>());
        CHECK(report.at("status") == "unavailable");
        CHECK(report.at("status") != "incomplete");
    }
}

// The queue was collected but messages were dropped, so nothing is complete.
void IncompleteCollection() {
    // The log says so.
    {
        const std::string log = std::string(kReady) +
                                "\n[gfxrecon] ERROR - D3D12 ERROR: [ID 7] an error collected before the queue "
                                "overflowed\n" +
                                kDropped + "\n";
        const Json report = gfx::ParseD3D12ValidationLog(log);
        CHECK(report.contains("enabled") && report.at("enabled").get<bool>());
        CHECK(report.at("status") == "incomplete");
        CHECK(report.at("status") != "complete" && report.at("status") != "unavailable");
        CheckTruncatedFlag(report, true);
    }
    // The caller says so, because it only ever saw part of the log.
    {
        const std::string log = std::string(kReady) + "\n[gfxrecon] INFO - Replay finished\n";
        const Json report = gfx::ParseD3D12ValidationLog(log, true);
        CHECK(report.contains("enabled") && report.at("enabled").get<bool>());
        CHECK(report.at("status") == "incomplete");
        CHECK(report.at("status") != "complete");
        CheckTruncatedFlag(report, true);
        // The same log read in full is a complete collection.
        const Json whole = gfx::ParseD3D12ValidationLog(log, false);
        CHECK(whole.at("status") == "complete");
        CheckTruncatedFlag(whole, false);
    }
}

// Errors, a warning and a corruption from a queue that was collected in full.
void MixedDiagnostics() {
    const std::string log = std::string(kReady) +
                            "\n[gfxrecon] ERROR - D3D12 ERROR: [ID 7] RESOURCE_MANIPULATION ERROR: a resource "
                            "barrier is missing before the copy\n"
                            "[gfxrecon] WARNING - D3D12 WARNING: [ID 42] STATE_SETTING WARNING: a command list was "
                            "closed twice\n"
                            "[gfxrecon] ERROR - D3D12 CORRUPTION: [ID 9] DEVICE REMOVED: the device reported "
                            "corrupted command memory\n"
                            "[gfxrecon] INFO - D3D12 INFO: [ID 3] the debug layer is attached\n";
    const Json report = gfx::ParseD3D12ValidationLog(log);
    CHECK(report.contains("enabled") && report.at("enabled").get<bool>());
    CHECK(report.at("status") == "complete");
    CheckTruncatedFlag(report, false);
    // The error and the corruption are both errors; the informational line is neither.
    CheckCounts(report, 2, 1);

    const auto& messages = report.at("messages");
    CheckMessageShape(messages);
    CHECK(HasMessage(messages, "7") && HasMessage(messages, "42") && HasMessage(messages, "9"));

    const auto& error = Message(messages, "7");
    CHECK(Text(error.at("severity")) == "error");
    CHECK(Text(error.at("message")).find("a resource barrier is missing before the copy") != std::string::npos);

    const auto& warning = Message(messages, "42");
    CHECK(Text(warning.at("severity")) == "warning");
    CHECK(Text(warning.at("message")).find("a command list was closed twice") != std::string::npos);

    const auto& corruption = Message(messages, "9");
    CHECK(ErrorSeverity(corruption));
    CHECK(Text(corruption.at("severity")) != "warning");
    CHECK(Text(corruption.at("message")).find("corrupted command memory") != std::string::npos);

    // A warning is not an error, whatever the log prefix around it says.
    CHECK(!ErrorSeverity(warning));
}
} // namespace

void RunD3D12ValidationTests() {
    Group("clean collection");
    CleanCollection();
    Group("unavailable collection");
    UnavailableCollection();
    Group("incomplete collection");
    IncompleteCollection();
    Group("mixed diagnostics");
    MixedDiagnostics();
    std::cout << "D3D12 validation log checks passed\n";
}
} // namespace gfx::tests
