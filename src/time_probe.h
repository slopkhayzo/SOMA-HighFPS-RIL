#pragma once

// Function timing (development probe): inclusive wall time per call of up to
// eight Soma.exe functions, by thread kind (main, render). Only for
// functions whose arguments are integers or pointers in rcx, rdx, r8, r9:
// the timer call before the original clobbers xmm0-xmm5, so a function with
// float arguments would get garbage.

#include <cstdint>
#include <string>
#include <vector>

namespace soma::timeprobe {

// After MinHook is initialised, before MH_EnableHook.
[[nodiscard]] bool Install(const std::vector<std::uintptr_t>& rvas, std::wstring& error);
// Main thread, at cEngine::Run entry.
void SetMainThread() noexcept;
void Report() noexcept;

} // namespace soma::timeprobe
