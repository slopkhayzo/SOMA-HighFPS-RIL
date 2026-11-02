#include "agent_mapping.h"

#include "signature_scan.h"

#include <array>

namespace soma::mapping {
namespace {

// cLuxAgent::OnUpdate(float). The method runs native agent update helpers,
// invokes the script OnUpdate callback, then completes native post-update work.
constexpr std::string_view kAgentOnUpdateEntry =
    "40 53 48 83 EC 60 F3 0F 10 81 34 09 00 00 "
    "0F 29 74 24 50 48 8B D9 0F 2F 05 ?? ?? ?? ?? "
    "0F 28 F1 76 0C F3 0F 5C C6 F3 0F 11 81 34 09 00 00 "
    "E8 ?? ?? ?? ?? 0F 28 CE 48 8B CB E8 ?? ?? ?? ?? 48 8B";

// Steam Soma.exe, RVA 0x13340 (cLuxAgent vtable slot 30 in both builds): /GS
// and EH prologue, then the same 0x934 timer update and first two calls.
constexpr std::string_view kAgentOnUpdateSteamEntry =
    "40 57 48 83 EC 70 48 C7 44 24 20 FE FF FF FF 48 89 9C 24 90 00 00 00 "
    "0F 29 74 24 60 48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 44 24 50 "
    "0F 28 F1 48 8B D9 F3 0F 10 81 34 09 00 00 0F 2F 05 ?? ?? ?? ?? "
    "76 0C F3 0F 5C C6 F3 0F 11 81 34 09 00 00 "
    "E8 ?? ?? ?? ?? 0F 28 CE 48 8B CB E8 ?? ?? ?? ??";

constexpr std::array<std::string_view, kCodeBuildCount> kAgentOnUpdateEntries{
    kAgentOnUpdateEntry, kAgentOnUpdateSteamEntry};

} // namespace

std::span<const std::string_view, kCodeBuildCount>
AgentOnUpdateEntryPatterns() noexcept {
    return kAgentOnUpdateEntries;
}

AgentValidationStatus ValidateAgentOnUpdate(
    const std::span<const std::uint8_t> code) noexcept {
    if (code.size() < kAgentOnUpdateInspectionBytes) {
        return AgentValidationStatus::windowTooSmall;
    }
    switch (signature::MatchEntry(code.first(kAgentOnUpdateInspectionBytes),
                                  kAgentOnUpdateEntries).status) {
    case signature::EntryStatus::matched: return AgentValidationStatus::valid;
    case signature::EntryStatus::malformed:
        return AgentValidationStatus::malformedPattern;
    case signature::EntryStatus::mismatch: break;
    }
    return AgentValidationStatus::entryMismatch;
}

std::string_view Describe(const AgentValidationStatus status) noexcept {
    switch (status) {
    case AgentValidationStatus::valid: return "valid";
    case AgentValidationStatus::windowTooSmall:
        return "inspection window is too small";
    case AgentValidationStatus::malformedPattern:
        return "internal pattern is malformed";
    case AgentValidationStatus::entryMismatch:
        return "cLuxAgent::OnUpdate entry does not match";
    }
    return "unknown agent mapping validation status";
}

} // namespace soma::mapping
