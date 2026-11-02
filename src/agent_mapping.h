#pragma once

#include "code_build.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace soma::mapping {

inline constexpr std::size_t kAgentOnUpdateInspectionBytes = 0x80;

enum class AgentValidationStatus {
    valid,
    windowTooSmall,
    malformedPattern,
    entryMismatch,
};

// Indexed by CodeBuild.
[[nodiscard]] std::span<const std::string_view, kCodeBuildCount>
AgentOnUpdateEntryPatterns() noexcept;
[[nodiscard]] AgentValidationStatus ValidateAgentOnUpdate(
    std::span<const std::uint8_t> code) noexcept;
[[nodiscard]] std::string_view Describe(AgentValidationStatus status) noexcept;

} // namespace soma::mapping
