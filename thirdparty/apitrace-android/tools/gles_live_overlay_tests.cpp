// Device-free contracts for the temporary Program ID overlay and the replacement evidence rules.
// Compiles the agent's own pure header, so it needs no GL, no device and no session.
#include "gles_live_rules.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace {
int g_failures = 0;
void Check(bool condition, const char* what) {
    if (condition) return;
    std::fprintf(stderr, "gles live overlay contract failed: %s\n", what);
    ++g_failures;
}

using namespace gfx::gles_live;
using namespace gfx::gles_live::rules;

constexpr const char* kSchema = "gles-live-diagnostics/1";
constexpr int kProtocol = 2;
constexpr const char* kIdentityA = "12ffdf:17:0123456789abcdef";
constexpr const char* kIdentityB = "12ffdf:23:fedcba9876543210";

Request ParseControl(const std::string& body) {
    return Parse(std::string("{\"schema\":\"") + kSchema + "\",\"protocol_version\":" + std::to_string(kProtocol) +
                 ",\"request_id\":\"r1\"," + body + "}", kSchema, kProtocol);
}

void OverlayParsing() {
    const auto valid = ParseControl(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"lease_ms\":12000,"
                                               "\"assignments\":[{\"identity\":\"") + kIdentityA +
                                       "\",\"color_slot\":3},{\"identity\":\"" + kIdentityB + "\",\"color_slot\":7}]");
    Check(valid.valid && valid.errorCode.empty(), "a well-formed overlay request parses");
    Check(valid.action == "program-id-overlay" && valid.leaseId == "gui-1" && valid.leaseMs == 12000, "the lease is read");
    Check(valid.assignments.size() == 2, "both assignments are kept");
    Check(valid.assignments.size() == 2 && valid.assignments[0].identity == kIdentityA &&
          valid.assignments[0].identityContext == 0x12ffdf && valid.assignments[0].identityProgram == 17 &&
          valid.assignments[0].identityDigest == "0123456789abcdef" && valid.assignments[0].colorSlot == 3,
          "an assignment carries the parsed identity and its slot");
    Check(valid.assignments.size() == 2 && valid.assignments[1].colorSlot == 7, "slots are one-based palette indices");

    // Renewal: the identity and slot pair is what the agent compares, order-insensitively.
    const auto reordered = ParseControl(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\","
                                                    "\"assignments\":[{\"identity\":\"") + kIdentityB +
                                          "\",\"color_slot\":7},{\"identity\":\"" + kIdentityA + "\",\"color_slot\":3}]");
    Check(reordered.valid && reordered.assignments.size() == 2, "a reordered renewal parses");
    Check(reordered.valid && reordered.assignments.size() == 2 &&
          reordered.assignments[0].Key() == valid.assignments[1].Key() &&
          reordered.assignments[1].Key() == valid.assignments[0].Key(),
          "renewal compares identity and slot pairs, not array order");

    // A lease beyond the agent's ceiling is clamped, never refused.
    const auto clamped = ParseControl(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"lease_ms\":999999999,") +
                                      "\"assignments\":[]");
    Check(clamped.valid && clamped.leaseMs == kMaxProgramIdLeaseMs, "an oversized lease is clamped to the agent ceiling");

    const auto defaulted = ParseControl("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[]");
    Check(defaulted.valid && defaulted.leaseMs == kDefaultProgramIdLeaseMs, "an absent lease_ms uses the default");
    Check(defaulted.valid && defaulted.assignments.empty(), "an empty assignment set releases the overlay");

    const auto released = ParseControl("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\"");
    Check(released.valid && released.assignments.empty(), "an absent assignment set also releases the overlay");

    const auto epoch = ParseControl("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"expected_lease_epoch\":41,"
                                    "\"assignments\":[]");
    Check(epoch.valid && epoch.expectedLeaseEpoch && *epoch.expectedLeaseEpoch == 41, "expected_lease_epoch is read");

    const auto noLease = ParseControl(std::string("\"action\":\"program-id-overlay\",\"assignments\":[{\"identity\":\"") +
                                      kIdentityA + "\",\"color_slot\":1}]");
    Check(!noLease.valid && noLease.errorCode == "program_id_invalid", "an overlay without a lease_id is refused");
    const auto badLease = ParseControl("\"action\":\"program-id-overlay\",\"lease_id\":\"has space\",\"assignments\":[]");
    Check(!badLease.valid && badLease.errorCode == "program_id_invalid", "an unsafe lease_id is refused");
    const auto badEpoch = ParseControl("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"expected_lease_epoch\":\"41\","
                                       "\"assignments\":[]");
    Check(!badEpoch.valid && badEpoch.errorCode == "program_id_invalid", "a quoted expected_lease_epoch is refused");
    const auto badSlot = ParseControl(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                                      kIdentityA + "\",\"color_slot\":33}]");
    Check(!badSlot.valid && badSlot.errorCode == "program_id_invalid", "a slot outside the palette is refused");
    const auto zeroSlot = ParseControl(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                                       kIdentityA + "\",\"color_slot\":0}]");
    Check(!zeroSlot.valid && zeroSlot.errorCode == "program_id_invalid", "slot 0 is refused");
    const auto shortIdentity = ParseControl("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\","
                                            "\"assignments\":[{\"identity\":\"12ffdf:17\",\"color_slot\":1}]");
    Check(!shortIdentity.valid && shortIdentity.errorCode == "program_id_invalid", "an unresolved identity is refused");
    const auto nullDigest = ParseControl("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\","
                                         "\"assignments\":[{\"identity\":\"12ffdf:17:0000000000000000\",\"color_slot\":1}]");
    Check(!nullDigest.valid && nullDigest.errorCode == "program_id_invalid", "a zero fragment digest is refused");

    const auto duplicateSlot = ParseControl(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                                            kIdentityA + "\",\"color_slot\":5},{\"identity\":\"" + kIdentityB + "\",\"color_slot\":5}]");
    Check(!duplicateSlot.valid && duplicateSlot.errorCode == "program_id_invalid", "a duplicate slot is refused");
    const auto duplicateIdentity = ParseControl(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[{\"identity\":\"") +
                                                kIdentityA + "\",\"color_slot\":5},{\"identity\":\"" + kIdentityA + "\",\"color_slot\":6}]");
    Check(!duplicateIdentity.valid && duplicateIdentity.errorCode == "program_id_invalid", "a duplicate identity is refused");

    std::string many = "\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\",\"assignments\":[";
    for (size_t i = 0; i <= kProgramIdColors; ++i) {
        if (i) many += ',';
        many += std::string("{\"identity\":\"12ffdf:") + std::to_string(100 + i) + ":0123456789abcdef\",\"color_slot\":" +
            std::to_string(i + 1) + "}";
    }
    many += ']';
    const auto tooMany = ParseControl(many);
    Check(!tooMany.valid && tooMany.errorCode == "program_id_invalid", "more than 32 assignments are refused");

    // The overlay must never be able to smuggle shader source.
    const auto withSource = ParseControl(std::string("\"action\":\"program-id-overlay\",\"lease_id\":\"gui-1\","
                                                     "\"assignments\":[{\"identity\":\"") + kIdentityA +
                                           "\",\"color_slot\":1}],\"fragment_source\":\"void main(){}\"}");
    Check(!withSource.valid && withSource.errorCode == "program_id_invalid", "an overlay cannot carry shader source");
}

void FlashParsing() {
    const auto flash = ParseControl(std::string("\"action\":\"program-id-flash\",\"identity\":\"") + kIdentityA + "\"");
    Check(flash.valid && flash.flash && flash.programTarget.enabled && flash.programTarget.hasIdentity,
          "a flash needs only an exact identity");
    Check(flash.valid && flash.leaseId.empty(), "a flash outside an overlay carries no lease");

    const auto scoped = ParseControl(std::string("\"action\":\"program-id-flash\",\"identity\":\"") + kIdentityA +
                                     "\",\"draw_fbo\":7,\"lease_id\":\"gui-1\"");
    Check(scoped.valid && scoped.programTarget.drawFbo && *scoped.programTarget.drawFbo == 7 && scoped.leaseId == "gui-1",
          "an optional verified framebuffer scope and owner lease are read");

    const auto noIdentity = ParseControl("\"action\":\"program-id-flash\"");
    Check(!noIdentity.valid && noIdentity.errorCode == "invalid_request", "a flash without an identity is refused");
    const auto badFbo = ParseControl(std::string("\"action\":\"program-id-flash\",\"identity\":\"") + kIdentityA + "\",\"draw_fbo\":\"7\"}");
    Check(!badFbo.valid && badFbo.errorCode == "invalid_request", "a quoted framebuffer is refused");
    const auto withSource = ParseControl(std::string("\"action\":\"program-id-flash\",\"identity\":\"") + kIdentityA +
                                         "\",\"source\":\"void main(){}\"}");
    Check(!withSource.valid, "a flash cannot carry shader source");

    // The continuous Locate request keeps its original behavior and stays free of the flash flag.
    const auto continuous = ParseControl(std::string("\"action\":\"highlight\",\"identity\":\"") + kIdentityA + "\"");
    Check(continuous.valid && !continuous.flash, "the existing continuous highlight is not a flash");
    Check(continuous.valid && continuous.programTarget.color == kDefaultColor,
          "a continuous highlight keeps the default Locate color");
    Check(kFlashColor != kDefaultColor, "the flash color is distinct from the continuous Locate color");
    Check(kFlashPhaseMs * kFlashCyclesPerSecond <= 1000, "the flash rate stays within two cycles per second");
}

void PersistentRulesUnchanged() {
    // The overlay must not change how a persistent program_id rule is parsed.
    const auto rule = ParseControl(std::string("\"action\":\"apply\",\"rules\":[{\"enabled\":true,\"view\":\"program_id\","
                                               "\"identity\":\"") + kIdentityA + "\",\"color_slot\":4}]");
    Check(rule.valid && rule.rules.size() == 1 && rule.rules[0].view == "program_id" && rule.rules[0].colorSlot == 4,
          "a persistent program_id rule still parses as before");
    Check(rule.valid && rule.expectedGeneration == std::nullopt && rule.leaseId.empty() && rule.assignments.empty(),
          "a persistent rule set carries no lease and no assignments");

    const auto unknown = ParseControl("\"action\":\"program-id-overlayx\",\"lease_id\":\"gui-1\"");
    Check(!unknown.valid && unknown.errorCode == "invalid_request", "an unknown action is still refused");
}

void LeaseHelpers() {
    Check(SafeLeaseId("gui-1") && SafeLeaseId("A_b-9"), "ordinary lease IDs are safe");
    Check(!SafeLeaseId("") && !SafeLeaseId("has space") && !SafeLeaseId("semi;colon") && !SafeLeaseId(std::string(kMaxLeaseIdBytes + 1, 'a')),
          "empty, unsafe and oversized lease IDs are refused");
    Check(kMaxProgramIdLeaseMs == 300000 && kMaxLeaseIdBytes == 96, "the documented lease bounds hold");
    Check(kProgramIdColors == 32, "the palette still exposes 32 slots");
    Check(kHighlightArmingMs == 5000 && kHighlightPulseMs == 3000, "the bounded arming and pulse windows hold");
}
} // namespace

int main() {
    OverlayParsing();
    FlashParsing();
    PersistentRulesUnchanged();
    LeaseHelpers();
    if (g_failures) {
        std::fprintf(stderr, "%d contract(s) failed\n", g_failures);
        return 1;
    }
    std::puts("GLES live Program ID overlay contracts passed");
    return 0;
}
