#pragma once

#include "pe_image.h"

#include <cstdint>
#include <string>

// Overlapped culling (render-thread plan, Phase 7 Stage 1b; ported from
// AmnesiaTheBunker-OptiPerf): the renderer's culling and Setup run
// on the render thread while the main thread already runs the next tick, so the
// renderable containers they read must not change under them.
//
// Each frame the renderer first updates the containers: cRenderableContainer_
// Manager's v20 re-files every renderable that moved since the last frame (an
// unordered set filled through the manager's secondary interface, +0x10 v1)
// and has each sub-container (hash trees) update itself. After that, culling
// and Setup only read them. The main thread is released right after that
// update; until the frame's Setup ends (the "window"), on the main thread:
//   - moved renderables are held back and inserted once the window has closed
//     (set insertion does not depend on order);
//   - the methods that add, remove or re-file objects wait for the window to
//     close, then the held inserts are applied (SOMA's game code never runs
//     the manager's update itself: the census and a probe saw it only in the
//     render, so there is no lazy UpdateContainer to guard as in Bunker);
//   - the hash tree's per-node query test is counted, to catch a traversal
//     that skips the lazy update.
namespace soma::containers {

struct Hooks {
    bool (*windowOpen)() = nullptr; // main thread: a released frame's culling or Setup still runs
    void (*waitWindow)() = nullptr; // main thread: blocks until that window has closed
    void (*updated)() = nullptr;    // render thread: the frame's container update has run
    // Render thread: the main thread changes the containers again, so a
    // container update now would race with it (a nested pass the release did
    // not wait for). The update is skipped: in the stock game nothing moves
    // between a frame's passes, so it would have nothing to re-file.
    bool (*lateUpdate)() = nullptr;
    bool releasesEarly = true; // Stage 1b: the update releases the main thread
};

struct Stats {
    std::uint64_t updates = 0;       // render thread: container updates (one per drawn world)
    std::uint64_t deferred = 0;      // moved renderables held back during a window
    std::uint64_t applied = 0;       // held inserts applied after it
    std::uint64_t waits = 0;         // main-thread container calls that waited for the window
    std::uint64_t waitTicks = 0;
    std::uint64_t queriesInWindow = 0; // per-node query tests on the main thread during a window
    std::uint64_t mainUpdates = 0;     // container updates on the main thread
    std::uint64_t lateSkipped = 0;     // render-thread updates skipped as late
};

[[nodiscard]] bool Install(const pe::Image& image, std::uint32_t mainThreadId,
                           std::uint32_t renderThreadId, const Hooks& hooks, std::wstring& error);
// Main thread, at cEngine::Run entry.
void SetMainThread();
// Main thread: applies moved-renderable inserts held during a window that has
// closed. Cheap when there are none.
void FlushDeferred();
[[nodiscard]] Stats Read();
// Writes per-method wait counts and the busiest callers to the log.
void Report();

} // namespace soma::containers
