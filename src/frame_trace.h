#pragma once

// Per-frame trace for the render/simulation split (plan Phase 1): how long
// each updater message took in the frame, the scene render and present, and
// which game time the frame showed. One fixed-size record per present in a
// buffer allocated up front; the CSV is written once, when cEngine::Run ends.
// The messages are timed on the engine's main thread. With a render thread,
// the main thread closes its part of a frame when it hands the present over
// (FrameEnd) and the swap side completes the oldest closed frame, so the
// next frame's messages can be timed while the last one is still presented.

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
// Main thread: time it spent waiting for the render thread's frame in
// flight (renderthread::WaitForFrame), counted in the frame being built.
void AddWait(std::int64_t ticks) noexcept;
// The thread that ran cScene::Render, when it returns: its duration, for the
// frame about to be swapped (render thread) or being built (main thread).
void SceneDone(std::int64_t ticks) noexcept;
// Main thread, when the frame's present is handed to the render thread.
void FrameEnd() noexcept;
void SwapBegin() noexcept;
void SwapEnd(std::int32_t sessionTick) noexcept;

void Write() noexcept;

} // namespace soma::frame_trace
