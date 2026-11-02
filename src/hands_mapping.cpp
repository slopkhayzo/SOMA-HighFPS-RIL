#include "hands_mapping.h"

#include "signature_scan.h"

#include <array>

namespace soma::mapping {
namespace {

constexpr std::string_view kHandsSetMatrixEntry =
    "40 53 48 81 EC A0 00 00 00 48 8B 01 48 8B D9 "
    "C6 81 62 04 00 00 01 FF 90 40 01 00 00 48 8B CB "
    "E8 ?? ?? ?? ?? 48 8D 05 ?? ?? ?? ?? 48 8D 8B 20 07 00 00";

// Steam Soma.exe, RVA 0xBF080: the same dirty flag, virtual slot 0x140 and
// children update, then the transform message (type 0xE, as GOG builds
// inline) is sent through an outlined helper.
constexpr std::string_view kHandsSetMatrixSteamEntry =
    "40 53 48 83 EC 40 48 8B 01 48 8B D9 "
    "C6 81 62 04 00 00 01 FF 90 40 01 00 00 48 8B CB "
    "E8 ?? ?? ?? ?? 45 33 C0 4C 8D 4C 24 30 0F 57 ED "
    "F3 0F 11 6C 24 30 F3 0F 11 6C 24 34 F3 0F 11 6C 24 38 "
    "41 8D 50 0E 48 8B CB C7 44 24 20 00 00 00 00 E8 ?? ?? ?? ??";

constexpr std::string_view kAttachmentUpdateEntry =
    "40 55 56 48 8D AC 24 88 FD FF FF 48 81 EC 78 03 00 00 "
    "48 8B F1 48 8B 89 40 07 00 00 48 85 C9 0F 84 ?? ?? ?? ?? "
    "0F B6 05 ?? ?? ?? ?? 38 81 88 00 00 00";

// Steam Soma.exe, RVA 0xC0DD0: /GS and EH prologue, then the same attached
// parent read and attachment-state comparison.
constexpr std::string_view kAttachmentUpdateSteamEntry =
    "48 8B C4 55 41 54 41 55 41 56 41 57 48 8D A8 38 FD FF FF "
    "48 81 EC A0 03 00 00 48 C7 85 30 01 00 00 FE FF FF FF "
    "48 89 58 10 48 89 70 18 48 89 78 20 "
    "0F 29 70 C8 0F 29 78 B8 44 0F 29 40 A8 "
    "48 8B 05 ?? ?? ?? ?? 48 33 C4 48 89 85 60 02 00 00 "
    "48 8B F1 48 8B 89 40 07 00 00 48 85 C9 0F 84 ?? ?? ?? ?? "
    "0F B6 05 ?? ?? ?? ?? 38 81 88 00 00 00";

constexpr std::string_view kMeshUpdateGraphicsEntry =
    "40 56 48 81 EC C0 00 00 00 80 B9 99 01 00 00 00 "
    "48 8B F1 75 11 E8 ?? ?? ?? ?? 39 86 9C 01 00 00 "
    "0F 84 ?? ?? ?? ?? 48 8B CE 4C 89 A4 24 B8 00 00 00 "
    "E8 ?? ?? ?? ?? 48 8B 8E 18 04 00 00";

constexpr std::string_view kSkinningConvertEntry =
    "48 89 5C 24 08 57 48 83 EC 50 0F 29 74 24 40 "
    "F3 0F 10 71 0C 48 8B DA 0F 29 7C 24 30 "
    "F3 0F 10 79 2C 48 8B D1 49 8B F8";

// The thunk shape is shared by many subclasses, so each build keeps its exact
// jump displacement (GOG target RVA 0x3C4030, Steam 0x2129F0; same body).
constexpr std::string_view kSubMeshGetModelMatrixEntry =
    "48 83 C1 70 E9 D7 59 11 00 CC CC CC CC CC CC CC";

constexpr std::string_view kSubMeshGetModelMatrixSteamEntry =
    "48 83 C1 70 E9 E7 0E ED FF CC CC CC CC CC CC CC";

constexpr std::array<std::string_view, kCodeBuildCount> kHandsSetMatrixEntries{
    kHandsSetMatrixEntry, kHandsSetMatrixSteamEntry};
constexpr std::array<std::string_view, kCodeBuildCount> kAttachmentUpdateEntries{
    kAttachmentUpdateEntry, kAttachmentUpdateSteamEntry};
constexpr std::array<std::string_view, kCodeBuildCount>
    kSubMeshGetModelMatrixEntries{kSubMeshGetModelMatrixEntry,
                                  kSubMeshGetModelMatrixSteamEntry};

HandsValidationStatus ValidateEntry(
    const std::span<const std::uint8_t> code, const std::size_t window,
    const std::span<const std::string_view> entries) {
    if (code.size() < window) return HandsValidationStatus::windowTooSmall;
    switch (signature::MatchEntry(code.first(window), entries).status) {
    case signature::EntryStatus::matched: return HandsValidationStatus::valid;
    case signature::EntryStatus::malformed:
        return HandsValidationStatus::malformedPattern;
    case signature::EntryStatus::mismatch: break;
    }
    return HandsValidationStatus::entryMismatch;
}

} // namespace

std::span<const std::string_view, kCodeBuildCount>
HandsSetMatrixEntryPatterns() noexcept {
    return kHandsSetMatrixEntries;
}

std::span<const std::string_view, kCodeBuildCount>
AttachmentUpdateEntryPatterns() noexcept {
    return kAttachmentUpdateEntries;
}

std::string_view MeshUpdateGraphicsEntryPattern() noexcept {
    return kMeshUpdateGraphicsEntry;
}

std::string_view SkinningConvertEntryPattern() noexcept {
    return kSkinningConvertEntry;
}

std::span<const std::string_view, kCodeBuildCount>
SubMeshGetModelMatrixEntryPatterns() noexcept {
    return kSubMeshGetModelMatrixEntries;
}

HandsValidationStatus ValidateHandsSetMatrix(
    const std::span<const std::uint8_t> code) noexcept {
    return ValidateEntry(code, kHandsSetMatrixInspectionBytes,
                         kHandsSetMatrixEntries);
}

HandsValidationStatus ValidateAttachmentUpdate(
    const std::span<const std::uint8_t> code) noexcept {
    return ValidateEntry(code, kAttachmentUpdateInspectionBytes,
                         kAttachmentUpdateEntries);
}

HandsValidationStatus ValidateMeshUpdateGraphics(
    const std::span<const std::uint8_t> code) noexcept {
    if (code.size() < kMeshUpdateGraphicsInspectionBytes) {
        return HandsValidationStatus::windowTooSmall;
    }
    const auto pattern = signature::Parse(kMeshUpdateGraphicsEntry);
    if (pattern.status != signature::ParseStatus::valid) {
        return HandsValidationStatus::malformedPattern;
    }
    const auto match = signature::FindUnique(
        code.first(kMeshUpdateGraphicsInspectionBytes), pattern.pattern);
    if (match.status != signature::MatchStatus::unique || match.offset != 0) {
        return HandsValidationStatus::entryMismatch;
    }
    return HandsValidationStatus::valid;
}

HandsValidationStatus ValidateSkinningConvert(
    const std::span<const std::uint8_t> code) noexcept {
    if (code.size() < kSkinningConvertInspectionBytes) {
        return HandsValidationStatus::windowTooSmall;
    }
    const auto pattern = signature::Parse(kSkinningConvertEntry);
    if (pattern.status != signature::ParseStatus::valid) {
        return HandsValidationStatus::malformedPattern;
    }
    const auto match = signature::FindUnique(
        code.first(kSkinningConvertInspectionBytes), pattern.pattern);
    if (match.status != signature::MatchStatus::unique || match.offset != 0) {
        return HandsValidationStatus::entryMismatch;
    }
    return HandsValidationStatus::valid;
}

HandsValidationStatus ValidateSubMeshGetModelMatrix(
    const std::span<const std::uint8_t> code) noexcept {
    return ValidateEntry(code, kSubMeshGetModelMatrixInspectionBytes,
                         kSubMeshGetModelMatrixEntries);
}

std::string_view Describe(const HandsValidationStatus status) noexcept {
    switch (status) {
    case HandsValidationStatus::valid: return "valid";
    case HandsValidationStatus::windowTooSmall:
        return "inspection window is too small";
    case HandsValidationStatus::malformedPattern:
        return "internal pattern is malformed";
    case HandsValidationStatus::entryMismatch:
        return "iLuxEntity::SetMatrix entry does not match";
    }
    return "unknown hands mapping validation status";
}

bool IsHandsHudObjectName(const std::string_view name) noexcept {
    constexpr std::string_view kExact = "HudObject";
    constexpr std::string_view kSuffix = "_HudObject";
    return name == kExact ||
           (name.size() >= kSuffix.size() &&
            name.substr(name.size() - kSuffix.size()) == kSuffix);
}

bool IsHandsAttachmentObjectName(const std::string_view name) noexcept {
    constexpr std::string_view kHandheldTerminalSuffix = "_open";
    return IsHandsHudObjectName(name) ||
           (name.size() >= kHandheldTerminalSuffix.size() &&
            name.substr(name.size() - kHandheldTerminalSuffix.size()) ==
                kHandheldTerminalSuffix);
}

} // namespace soma::mapping
