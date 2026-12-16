#pragma once

// Render/simulation split, Phase 3: SOMA's renderer on a thread of its own,
// still serial (research/docs/soma-render-thread-plan.md). Ported from
// AmnesiaTheBunker-OptiPerf's render_thread (its serial core only).
//
// The render thread keeps the game's GL context for good. The main thread
// gets a second context in the same share group (the upload context), so the
// simulation side keeps streaming textures and linking programs there
// (VariableUpdate does, per the census). The frame's render calls are handed
// to the render thread in order while the main thread waits:
// cScene::Render, PostRender (updater message 3), the flush
// (cLowLevelGraphicsSDL slot 0x1B8) and the present (slot 0x1B0). Before a
// cScene::Render that follows a tick the main thread fences its uploads and
// the render thread waits for that fence on the GPU.
//
// Every other cLowLevelGraphicsSDL slot gets a guard thunk, except the five
// the census saw the simulation call (10, 17, 22, 25, 39): a main-thread call
// outside the handed-over calls moves the context back to the main thread
// first (serial mode: loading screens, render targets, exit). After 60 frames
// in a row without one, cScene::Render moves it to the render thread again.

#include <cstdint>
#include <string>

namespace soma::renderthread {

struct Options {
    double mainSpinMicroseconds = 50.0;   // spin before sleeping, each side
    double renderSpinMicroseconds = 50.0;
    // PostRender (updater message 3) runs on the main thread: it is game
    // code (script modules, GUI and input bookkeeping) and made no GL call
    // in the census; one that does trips the guards (serial fallback).
    bool postRenderOnMain = true;
    // The user modules' OnRenderSolid script loop (cLuxUserModule slot 31,
    // 0x1AAB50) is skipped on the render thread: every shipped body is
    // debug drawing or returns at once, and scripts stay off that thread.
    bool skipRenderScripts = true;
    // Stage 1 (plan, Phase 7): cScene::Render returns to the main thread at
    // the end of the renderer's setup (0x2832A0), and the flush and present
    // are posted without waiting, so the next tick overlaps the frame's
    // passes, flush and present. One frame in flight.
    bool overlap = false;
    // Stage 1b: with overlap, release the main thread right after the
    // container manager's per-frame update (culling and setup overlap the
    // next tick too); the container guard holds the tick's container
    // changes until setup has ended.
    bool overlapCulling = false;
};

enum class Mode : std::uint8_t {
    idle,    // no cScene::Render with a current context yet
    serial,  // the main thread holds the game's context
    render,  // the render thread holds it; render calls are handed over
    stopped, // given up or parked for exit
};

struct Stats {
    Mode mode = Mode::idle;
    std::uint64_t frames = 0;       // cScene::Render calls handed over
    std::uint64_t serialFrames = 0; // ... run on the main thread in serial mode
    std::uint64_t calls = 0;        // calls handed over and waited for
    std::uint64_t toRender = 0;     // context moves to the render thread
    std::uint64_t toMain = 0;       // ... back to the main thread
    std::uint64_t guarded = 0;      // main-thread calls caught by a guard
    std::uint64_t fences = 0;       // upload fences
    std::uint64_t postRenderMain = 0;  // PostRender run on the main thread in render mode
    std::uint64_t scriptsSkipped = 0;  // OnRenderSolid module calls skipped
    std::uint64_t released = 0;        // frames released at the end of setup
    std::uint64_t frameWaits = 0;      // WaitForFrame calls that waited
    double frameWaitMs = 0.0;
    std::uint64_t dueWaits = 0;        // tick decisions held for the frame in flight
    std::uint64_t dueTicks = 0;        // ... in which a tick fell due: it ran on time
    double dueWaitMs = 0.0;
    std::uint64_t guiDeferred = 0;     // cGui post-swap handlers deferred
    std::uint64_t reflectionHolds = 0;  // releases held past setup for a reflection pass
    std::uint64_t reflectionSetups = 0; // reflection passes that reached their setup
    double waitMs = 0.0;            // main: waiting for handed-over calls
    double renderMs = 0.0;          // render thread: cScene::Render
    double switchMs = 0.0;          // context moves, both ways
};

// After the runtime's hooks are created (MinHook initialised), before
// MH_EnableHook. sceneRender: the validated cScene::Render.
[[nodiscard]] bool Install(std::uintptr_t sceneRender, const Options& options,
                           std::wstring& error);
[[nodiscard]] bool Installed() noexcept;
// The render thread's id (0 before Install).
[[nodiscard]] std::uint32_t ThreadId() noexcept;
// Main thread, at cEngine::Run entry.
void SetMainThread() noexcept;
// True on the render thread.
[[nodiscard]] bool OnRenderThread() noexcept;
// True on the render thread once the frame's renderer setup (culling,
// render-list compile, lights, shadows: 0x2832A0) has returned: the
// Stage 1 release point. False on every other thread.
[[nodiscard]] bool PastSetup() noexcept;
// True on the render thread while the main thread already runs again (after
// the frame's release): RIL captures must not read live state then.
[[nodiscard]] bool Released() noexcept;
// Render thread, at the release point, while the main thread still waits
// (Stage 1b): the RIL captures what it would otherwise capture during setup.
using BeforeReleaseFn = void (*)();
void SetBeforeRelease(BeforeReleaseFn callback) noexcept;
// Container guard hooks (Stage 1b).
// Main thread: a released frame's culling or setup still runs.
[[nodiscard]] bool CullingWindowOpen() noexcept;
// Main thread: blocks until that window has closed.
void WaitCullingWindow() noexcept;
// Render thread: the frame's container update has run (the release point).
void ContainersUpdated() noexcept;
// Render thread, with Overlap: a container update in a scene whose window has
// already closed (the main thread changes the containers again). The
// reflection hold should leave none; the container guard skips one if seen.
[[nodiscard]] bool LateContainerUpdate() noexcept;
// Main thread, right before cScene::Render is handed over (render mode only):
// what the frame needs from game state that the render thread must not touch
// (the interpolated camera's frustum, Phase 5).
using BeforeFrameFn = void (*)();
void SetBeforeFrame(BeforeFrameFn callback) noexcept;
// Main thread, after each fixed tick (uploads may follow).
void OnTick() noexcept;
// Main thread: runs the PostRender updater message (handed over in render mode).
using DispatchFn = void (*)(void* updater, int message, float step);
void PostRender(DispatchFn original, void* updater, int message, float step);
// Main thread: waits until no frame is in flight (with Overlap; at once
// otherwise). True if it had to wait. The lifetime guard calls it inside
// guarded deletions; the runtime before the tick's RIL commits.
[[nodiscard]] bool WaitForFrame() noexcept;
// Main thread, at the start of OnDraw (updater message 2): waits for the
// frame in flight, then runs cGui's deferred post-swap handler (the GUI
// queues the last frame drew are cleared before OnDraw fills them again).
void BeforeDraw() noexcept;
// Main thread: the lifetime guard is armed while the render thread holds
// the context.
using ArmFn = void (*)(bool armed);
void SetArmLifetimes(ArmFn arm) noexcept;
// Main thread, at cEngine::Run exit: the context goes back for good.
void Stop() noexcept;
[[nodiscard]] Stats Read() noexcept;
[[nodiscard]] const wchar_t* ModeName(Mode mode) noexcept;

} // namespace soma::renderthread
