#pragma once

#include <cstddef>
#include <string_view>

namespace soma::mapping {

// Supported builds of the game-side (Lux) code. The GOG Soma.exe is also
// shipped by Steam as Soma_NoSteam.exe. The Steam Soma.exe has the same class
// layouts and engine code, but its game code was compiled with /GS cookies,
// C++ EH frames and more inlining, so some entry signatures differ. Lists of
// per-build entry signatures are indexed in this order.
enum class CodeBuild : std::size_t {
    gog = 0,
    steam = 1,
};

inline constexpr std::size_t kCodeBuildCount = 2;

[[nodiscard]] constexpr std::wstring_view Describe(const CodeBuild build) noexcept {
    return build == CodeBuild::steam ? L"Steam Soma.exe" : L"GOG / Soma_NoSteam.exe";
}

} // namespace soma::mapping
