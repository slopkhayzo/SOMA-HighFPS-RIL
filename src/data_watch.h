#pragma once

// Data watch (development probe): hardware data breakpoints (DR0-DR3,
// read/write, 4 bytes) on up to four globals of Soma.exe, armed on every
// thread of the process. Each access is counted by the code address that
// made it, the frame phase the engine was in (phases.h) and the kind of
// thread. Answers "who reads this global, and in which phase", e.g. the
// render frame counter that cScene::Render increments (plan, Phase 7:
// Bunker's Lambert trap).

#include <cstdint>
#include <string>
#include <vector>

namespace soma::datawatch {

// rvas: image-relative addresses of the watched globals (at most four).
[[nodiscard]] bool Install(const std::vector<std::uintptr_t>& rvas, std::wstring& error);
// Main thread, at cEngine::Run entry.
void SetMainThread() noexcept;
// Writes the histogram to the log (at exit).
void Report() noexcept;

} // namespace soma::datawatch
