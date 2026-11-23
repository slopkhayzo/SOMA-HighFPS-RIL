#pragma once

// Per-frame trace for the render/simulation split (plan Phase 1): how long
// each updater message took in the frame, the scene render and present, and
// which game time the frame showed. One fixed-size record per present in a
// buffer allocated up front; the CSV is written once, when cEngine::Run ends.
// Everything runs on the engine's main thread.

#include <cstdint>
#include <string>

namespace soma::frame_trace {

[[nodiscard]] bool Install(const std::wstring& csvPath) noexcept;
[[nodiscard]] bool Enabled() noexcept;

void MessageBegin(int message) noexcept;
void MessageEnd(int message) noexcept;
// What the frame shows: the presentation clock's older serial plus alpha,
// in ticks; valid=false when the clock had no sample (frame shown stock).
void Shown(std::uint64_t olderSerial, double alpha, bool valid) noexcept;
void SwapBegin() noexcept;
void SwapEnd(std::int32_t sessionTick) noexcept;

void Write() noexcept;

} // namespace soma::frame_trace
