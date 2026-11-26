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
// Main thread, inside a guarded deletion (lifetime_guard.h): waits until no
// frame that may still reference the object is in flight. Frames are serial
// for now: the main thread never runs while one is, so this never waits.
[[nodiscard]] bool WaitForFrame() noexcept;
// Main thread: the lifetime guard is armed while the render thread holds
// the context.
using ArmFn = void (*)(bool armed);
void SetArmLifetimes(ArmFn arm) noexcept;
// Main thread, at cEngine::Run exit: the context goes back for good.
void Stop() noexcept;
[[nodiscard]] Stats Read() noexcept;
[[nodiscard]] const wchar_t* ModeName(Mode mode) noexcept;

} // namespace soma::renderthread
