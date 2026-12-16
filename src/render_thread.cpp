#include "render_thread.h"

#include "guard_thunks.h"
#include "frame_trace.h"
#include "game_addresses.h"
#include "logger.h"
#include "pe_image.h"
#include "rtti.h"

#include <Windows.h>
#include <MinHook.h>
#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace soma::renderthread {
namespace {

constexpr const char* kGraphicsClass = "hpl::cLowLevelGraphicsSDL";
constexpr std::uint32_t kPresentSlot = 0x1B0 / 8; // SDL_GL_SwapWindow wrapper
constexpr std::uint32_t kFlushSlot = 0x1B8 / 8;   // after PostRender, before the present
// Slots the main thread may call during play without the game's context:
// 10, 17, 22, 25 (census: VariableUpdate, tick, OnDraw, once per pass from
// cEngine::Run; no GL there), 18 (returns this+0x10), and the factories whose
// GL objects are shared with the upload context's share group: 38 font data,
// 39 GLSL program, 40 GLSL shader, 41 shader parser (no GL), 42 texture, 43
// vertex buffer, 46 buffer object. Guarded (context back to the main thread):
// 44 framebuffer and 47 occlusion query (objects GL does not share between
// contexts) and 45 depth-stencil renderbuffer (used with framebuffers).
constexpr std::uint32_t kSimulationSlots[] = {10, 17, 18, 22, 25, 38, 39, 40, 41, 42, 43, 46};
constexpr std::uint32_t kCleanFrames = 60;
constexpr std::uint64_t kLoggedMoves = 20;
constexpr int kSdlShareWithCurrentContext = 22; // SDL_GL_SHARE_WITH_CURRENT_CONTEXT
constexpr unsigned kGlRenderer = 0x1F01;
constexpr unsigned kGlVersion = 0x1F02;
constexpr unsigned kGlSyncGpuCommandsComplete = 0x9117;
constexpr std::uint64_t kGlTimeoutIgnored = ~0ull;

using SceneRenderFn = void (*)(void* scene, float frameTime, std::uint64_t flags);
using MethodFn = void (*)(void* object);

struct Sdl {
    int (*makeCurrent)(void* window, void* context) = nullptr;
    void* (*currentWindow)() = nullptr;
    void* (*currentContext)() = nullptr;
    void* (*createContext)(void* window) = nullptr;
    int (*setAttribute)(int attribute, int value) = nullptr;
    int (*getAttribute)(int attribute, int* value) = nullptr;
    const char* (*getError)() = nullptr;
};

struct Gl {
    const unsigned char*(WINAPI* getString)(unsigned name) = nullptr;
    void(WINAPI* flush)() = nullptr;
    void(WINAPI* finish)() = nullptr;
    void*(WINAPI* fenceSync)(unsigned condition, unsigned flags) = nullptr;
    void(WINAPI* waitSync)(void* sync, unsigned flags, std::uint64_t timeout) = nullptr;
    void(WINAPI* deleteSync)(void* sync) = nullptr;
};

Sdl g_sdl;
Gl g_gl;
SceneRenderFn g_sceneRender = nullptr;
MethodFn g_present = nullptr;
MethodFn g_flush = nullptr;
guards::Block g_guards;
bool g_installed = false;
std::uintptr_t g_imageBase = 0;
std::atomic<DWORD> g_mainThread{0};
DWORD g_renderThread = 0;
double g_ticksPerMs = 0.0;
std::uint64_t g_mainSpinTicks = 0;
std::uint64_t g_renderSpinTicks = 0;

// Main thread only.
std::atomic<Mode> g_mode{Mode::idle};
void* g_window = nullptr;
void* g_gameContext = nullptr;
void* g_uploadContext = nullptr;
bool g_dirty = true;
std::uint32_t g_cleanFrames = 0;
bool g_inHandoff = false;
bool g_reportedNestedGuard = false;
bool g_ticked = false;
BeforeFrameFn g_beforeFrame = nullptr;
ArmFn g_armLifetimes = nullptr;

// Requests run on the render thread in posting order; a handoff waits for it.
using Work = void (*)(void* argument);
constexpr std::uint64_t kRequestRing = 8;
struct Request {
    Work work = nullptr;
    void* argument = nullptr;
};
Request g_requests[kRequestRing];
alignas(64) std::atomic<std::uint64_t> g_posted{0};
alignas(64) std::atomic<std::uint64_t> g_completed{0};
alignas(64) std::atomic<bool> g_renderSleeping{false};
alignas(64) std::atomic<bool> g_mainSleeping{false};
HANDLE g_wakeRender = nullptr;
HANDLE g_wakeMain = nullptr;

std::atomic<std::uint64_t> g_frames{0};
std::atomic<std::uint64_t> g_serialFrames{0};
std::atomic<std::uint64_t> g_calls{0};
std::atomic<std::uint64_t> g_toRender{0};
std::atomic<std::uint64_t> g_toMain{0};
std::atomic<std::uint64_t> g_guarded{0};
std::atomic<std::uint64_t> g_fences{0};
std::atomic<std::uint64_t> g_postRenderMain{0};
std::atomic<std::uint64_t> g_scriptsSkipped{0};
bool g_postRenderOnMain = true;
using ModuleRenderFn = void (*)(void* module, void* functions);
ModuleRenderFn g_moduleRenderSolid = nullptr;

std::atomic<std::uint64_t> g_scriptsCalls{0};
std::atomic<DWORD> g_scriptsFirstThread{0};

// The module's slot 31 loads the script declaration it calls: a
// `lea rdx,[rip+disp32]` to "void OnRenderSolid(..." among its first bytes.
bool NamesRenderSolid(const std::uint8_t* code) {
    static constexpr char kDeclaration[] = "void OnRenderSolid(";
    for (std::size_t index = 0; index + 7 <= 0x90; ++index) {
        if (code[index] != 0x48 || code[index + 1] != 0x8D || code[index + 2] != 0x15) continue;
        std::int32_t displacement = 0;
        std::memcpy(&displacement, code + index + 3, sizeof(displacement));
        const auto* const text = reinterpret_cast<const char*>(code + index + 7 + displacement);
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(text, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT) continue;
        if (std::memcmp(text, kDeclaration, sizeof(kDeclaration) - 1) == 0) return true;
    }
    return false;
}

void ModuleRenderSolidDetour(void* module, void* functions) {
    g_scriptsCalls.fetch_add(1, std::memory_order_relaxed);
    DWORD expected = 0;
    g_scriptsFirstThread.compare_exchange_strong(expected, GetCurrentThreadId());
    if (g_renderThread != 0 && GetCurrentThreadId() == g_renderThread) {
        g_scriptsSkipped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_moduleRenderSolid(module, functions);
}
std::atomic<std::uint64_t> g_waitTicks{0};
std::atomic<std::uint64_t> g_renderTicks{0};
std::atomic<std::uint64_t> g_switchTicks{0};

std::uint64_t Now() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart);
}

void Add(std::atomic<std::uint64_t>& counter, std::uint64_t value) noexcept {
    counter.store(counter.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
}

std::wstring Widen(const char* text) {
    std::wstring wide;
    for (const char* c = text; c != nullptr && *c != '\0'; ++c) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*c)));
    }
    return wide;
}

std::wstring GlString(unsigned name) {
    return Widen(reinterpret_cast<const char*>(g_gl.getString(name)));
}

// Overlap (Stage 1).
bool g_overlap = false;
std::atomic<std::uint64_t> g_released{0}; // highest scene ticket released
std::uint64_t g_runningSceneTicket = 0;   // render thread
std::uint64_t g_frameTicket = 0;          // main: the frame in flight's last request
std::atomic<std::uint64_t> g_releasedFrames{0};
std::atomic<std::uint64_t> g_frameWaits{0};
std::atomic<std::uint64_t> g_frameWaitTicks{0};
std::atomic<std::uint64_t> g_guiDeferred{0};
// Stage 1b.
bool g_overlapCulling = false;
std::atomic<std::uint64_t> g_setupDone{0};   // highest scene ticket whose setup has ended
std::uint64_t g_windowTicket = 0;            // main: the released frame's scene ticket
bool g_releasedNow = false;                  // render thread: the main thread runs again
BeforeReleaseFn g_beforeRelease = nullptr;
std::atomic<std::uint64_t> g_windowWaits{0};
std::atomic<std::uint64_t> g_windowWaitTicks{0};

// --- handing calls to the render thread -----------------------------------

DWORD WINAPI RenderThread(void*) {
    SetThreadDescription(GetCurrentThread(), L"SOMA.FPSFix render");
    std::uint64_t handled = 0;
    for (;;) {
        const std::uint64_t spinEnd = Now() + g_renderSpinTicks;
        while (g_posted.load(std::memory_order_acquire) == handled) {
            if (Now() < spinEnd) {
                _mm_pause();
                continue;
            }
            g_renderSleeping.store(true, std::memory_order_seq_cst);
            if (g_posted.load(std::memory_order_seq_cst) == handled) {
                WaitForSingleObject(g_wakeRender, INFINITE);
            }
            g_renderSleeping.store(false, std::memory_order_relaxed);
        }
        ++handled;
        const Request& request = g_requests[handled % kRequestRing];
        request.work(request.argument);
        g_completed.store(handled, std::memory_order_seq_cst);
        if (g_mainSleeping.exchange(false, std::memory_order_seq_cst)) {
            SetEvent(g_wakeMain);
        }
    }
}

// Main thread: waits until the render thread has run `ticket`. After the
// spin it sleeps but keeps dispatching messages sent to its windows (a
// SendMessage from the render thread or the driver would otherwise deadlock).
void WaitFor(std::uint64_t ticket) {
    const std::uint64_t spinEnd = Now() + g_mainSpinTicks;
    while (g_completed.load(std::memory_order_acquire) < ticket) {
        if (Now() < spinEnd) {
            _mm_pause();
            continue;
        }
        g_mainSleeping.store(true, std::memory_order_seq_cst);
        if (g_completed.load(std::memory_order_seq_cst) < ticket &&
            MsgWaitForMultipleObjectsEx(1, &g_wakeMain, INFINITE, QS_SENDMESSAGE, 0) !=
                WAIT_OBJECT_0) {
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        g_mainSleeping.store(false, std::memory_order_relaxed);
    }
}

// Main thread: waits until scene ticket `ticket` is released (or done).
void WaitForRelease(std::uint64_t ticket) {
    const std::uint64_t spinEnd = Now() + g_mainSpinTicks;
    const auto ready = [ticket] {
        return g_released.load(std::memory_order_acquire) >= ticket ||
               g_completed.load(std::memory_order_acquire) >= ticket;
    };
    while (!ready()) {
        if (Now() < spinEnd) {
            _mm_pause();
            continue;
        }
        g_mainSleeping.store(true, std::memory_order_seq_cst);
        if (!ready() &&
            MsgWaitForMultipleObjectsEx(1, &g_wakeMain, INFINITE, QS_SENDMESSAGE, 0) !=
                WAIT_OBJECT_0) {
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        g_mainSleeping.store(false, std::memory_order_relaxed);
    }
}

// Overlap: cEngine::Run's question "is a tick due?" (cLogicTimer::WantUpdate).
// Stock asks it right before it draws. With a frame in flight, OnDraw waits
// for that frame first, so a tick falling due during the wait would be missed
// for a frame: the picture stops at the newest tick (alpha clamped to 1) and
// jumps in the next one. So the wait is done here: until the tick is due (it
// then runs on time, next to the frame in flight) or the frame is done.
using WantUpdateFn = bool (*)(void* timer, int minimumUpdates);
using EngineClockFn = std::uint64_t (*)();
WantUpdateFn g_wantUpdate = nullptr;
EngineClockFn g_engineClock = nullptr; // microseconds
HANDLE g_dueTimer = nullptr;           // high resolution; nullptr: milliseconds
std::atomic<std::uint64_t> g_dueWaits{0};
std::atomic<std::uint64_t> g_dueTicks{0};
std::atomic<std::uint64_t> g_dueWaitTicks{0};

bool OnMainThread() noexcept;

bool FrameInFlight() noexcept {
    return g_completed.load(std::memory_order_acquire) < g_frameTicket;
}

// The next tick's time, engine microseconds (cLogicTimer +0).
std::uint64_t Deadline(const void* timer) noexcept {
    std::uint64_t deadline = 0;
    std::memcpy(&deadline, timer, sizeof(deadline));
    return deadline;
}

// Main thread: until no frame is in flight or the engine clock is at
// `deadline`.
void WaitForFrameOrDeadline(std::uint64_t deadline) {
    const std::uint64_t spinEnd = Now() + g_mainSpinTicks;
    while (FrameInFlight()) {
        const std::uint64_t now = g_engineClock();
        if (now >= deadline) return;
        if (Now() < spinEnd) {
            _mm_pause();
            continue;
        }
        const std::uint64_t remaining = deadline - now;
        HANDLE handles[2]{g_wakeMain, g_dueTimer};
        DWORD count = 1;
        DWORD timeout = static_cast<DWORD>(std::min<std::uint64_t>(remaining / 1000, 1000)) + 1;
        if (g_dueTimer != nullptr) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(std::min<std::uint64_t>(remaining, 1'000'000)) * 10;
            if (SetWaitableTimer(g_dueTimer, &due, 0, nullptr, nullptr, FALSE)) count = 2;
        }
        g_mainSleeping.store(true, std::memory_order_seq_cst);
        if (g_completed.load(std::memory_order_seq_cst) < g_frameTicket &&
            MsgWaitForMultipleObjectsEx(count, handles, timeout, QS_SENDMESSAGE, 0) ==
                WAIT_OBJECT_0 + count) {
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        g_mainSleeping.store(false, std::memory_order_relaxed);
    }
}

bool WantUpdateDetour(void* timer, int minimumUpdates) {
    if (g_wantUpdate(timer, minimumUpdates)) return true;
    if (!g_overlap || !OnMainThread() || !FrameInFlight()) return false;
    // Refused although due: the engine's catch-up limit for this pass.
    if (g_engineClock() >= Deadline(timer)) return false;
    const std::uint64_t begin = Now();
    WaitForFrameOrDeadline(Deadline(timer));
    const std::uint64_t waited = Now() - begin;
    frame_trace::AddWait(static_cast<std::int64_t>(waited));
    Add(g_dueWaits, 1);
    Add(g_dueWaitTicks, waited);
    const bool due = g_wantUpdate(timer, minimumUpdates);
    if (due) Add(g_dueTicks, 1);
    return due;
}

// `call rel32` to the engine's microsecond clock at +0x19, then
// `mov r8,[rbx]`, the deadline it is compared with.
bool HookWantUpdate() {
    auto* const code = reinterpret_cast<std::uint8_t*>(addresses::Get(addresses::Name::wantUpdate));
    static constexpr std::uint8_t kLoadDeadline[] = {0x4C, 0x8B, 0x03};
    if (code == nullptr || code[0x19] != 0xE8 ||
        std::memcmp(code + 0x1E, kLoadDeadline, sizeof(kLoadDeadline)) != 0) {
        return false;
    }
    std::int32_t displacement = 0;
    std::memcpy(&displacement, code + 0x1A, sizeof(displacement));
    g_engineClock = reinterpret_cast<EngineClockFn>(code + 0x1E + displacement);
    g_dueTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_ALL_ACCESS);
    return MH_CreateHook(code, reinterpret_cast<void*>(&WantUpdateDetour),
                         reinterpret_cast<void**>(&g_wantUpdate)) == MH_OK;
}

std::uint64_t Post(Work work, void* argument) {
    const std::uint64_t ticket = g_posted.load(std::memory_order_relaxed) + 1;
    if (ticket > kRequestRing) WaitFor(ticket - kRequestRing);
    Request& request = g_requests[ticket % kRequestRing];
    request.work = work;
    request.argument = argument;
    g_posted.store(ticket, std::memory_order_seq_cst);
    if (g_renderSleeping.exchange(false, std::memory_order_seq_cst)) SetEvent(g_wakeRender);
    return ticket;
}

void Handoff(Work work, void* argument) {
    const std::uint64_t begin = Now();
    g_inHandoff = true;
    WaitFor(Post(work, argument));
    g_inHandoff = false;
    Add(g_calls, 1);
    Add(g_waitTicks, Now() - begin);
}

struct SceneCall {
    void* scene;
    float frameTime;
    std::uint64_t flags;
    void* fence;
    std::uint64_t ticket; // with Overlap: released at the end of setup
};

SceneCall g_sceneCallStorage{}; // Overlap: the frame in flight's scene call

// Render thread: whether this frame's renderer setup has returned.
bool g_pastSetup = false;
using SetupFn = void (*)(void* renderer);
SetupFn g_setup = nullptr;

// Render thread: the scene ticket being rendered, kept for the window's end.
std::uint64_t g_sceneTicketForWindow = 0;

// Render thread: lets the main thread go on with the next tick.
void Release() {
    if (g_runningSceneTicket == 0) return;
    if (g_beforeRelease != nullptr && g_overlapCulling) g_beforeRelease();
    g_releasedNow = true;
    g_released.store(g_runningSceneTicket, std::memory_order_seq_cst);
    g_runningSceneTicket = 0;
    g_releasedFrames.fetch_add(1, std::memory_order_relaxed);
    if (g_mainSleeping.exchange(false, std::memory_order_seq_cst)) SetEvent(g_wakeMain);
}

// Planar reflections. After its setup, cRendererDeferred's render calls its
// reflection pass (GOG 0x3F2790, Steam 0x3FA600, called at Steam 0x289888): when
// the settings at renderer+0x438 have reflections on (+0x7C) and the plane is
// in view, it renders the world again through the same renderer, with its
// own container update, culling and setup. That nested pass must not overlap
// the main thread's container changes either: a frame that may have one keeps
// the main thread held (or the container window open) until the reflection
// pass's setup has ended, or until the pass returns.
using ReflectionFn = bool (*)(void* renderer, void* reflection);
ReflectionFn g_reflection = nullptr;
int g_reflectionDepth = 0;        // render thread: inside the reflection pass
bool g_windowClosed = false;      // render thread: this scene's window has closed
bool g_inScene = false;           // render thread: inside RunScene
std::atomic<std::uint64_t> g_reflectionHolds{0};  // frames whose release waited for it
std::atomic<std::uint64_t> g_reflectionSetups{0}; // reflection passes that reached setup

constexpr std::size_t kRendererSettings = 0x438;
constexpr std::size_t kSettingsReflection = 0x7C;

bool ReflectionMayRun(void* renderer) {
    if (g_reflection == nullptr) return false;
    const auto* settings = *reinterpret_cast<const std::uint8_t* const*>(
        static_cast<const std::uint8_t*>(renderer) + kRendererSettings);
    return settings == nullptr || settings[kSettingsReflection] != 0;
}

// Render thread: the main thread runs again and the container window closes.
void CloseWindow() {
    g_pastSetup = true;
    Release();
    if (g_sceneTicketForWindow != 0) {
        g_setupDone.store(g_sceneTicketForWindow, std::memory_order_seq_cst);
        g_sceneTicketForWindow = 0;
        g_windowClosed = true;
        if (g_mainSleeping.exchange(false, std::memory_order_seq_cst)) SetEvent(g_wakeMain);
    }
}

void SetupDetour(void* renderer) {
    g_setup(renderer);
    if (g_renderThread == 0 || GetCurrentThreadId() != g_renderThread) return;
    if (g_reflectionDepth > 0) {
        g_reflectionSetups.fetch_add(1, std::memory_order_relaxed);
    } else if (g_overlap && g_sceneTicketForWindow != 0 && ReflectionMayRun(renderer)) {
        // A reflection pass may follow: the release waits for it.
        g_reflectionHolds.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // Stage 1: the scene's culling and render lists are done; what follows
    // reads them and the GPU. Stage 1b released earlier: this closes the
    // container window.
    CloseWindow();
}

bool ReflectionDetour(void* renderer, void* reflection) {
    if (!g_overlap || g_renderThread == 0 || GetCurrentThreadId() != g_renderThread) {
        return g_reflection(renderer, reflection);
    }
    ++g_reflectionDepth;
    const bool result = g_reflection(renderer, reflection);
    --g_reflectionDepth;
    // Not drawn (out of view) or done: nothing more reads the containers.
    if (g_reflectionDepth == 0) CloseWindow();
    return result;
}

void RunScene(void* argument) {
    g_pastSetup = false;
    g_windowClosed = false;
    g_inScene = true;
    const auto& call = *static_cast<const SceneCall*>(argument);
    g_runningSceneTicket = call.ticket;
    g_sceneTicketForWindow = call.ticket;
    g_releasedNow = false;
    if (call.fence != nullptr) {
        g_gl.waitSync(call.fence, 0, kGlTimeoutIgnored);
        g_gl.deleteSync(call.fence);
    }
    const std::uint64_t begin = Now();
    g_sceneRender(call.scene, call.frameTime, call.flags);
    frame_trace::SceneDone(static_cast<std::int64_t>(Now() - begin));
    g_inScene = false;
    g_runningSceneTicket = 0;
    g_releasedNow = false;
    if (g_sceneTicketForWindow != 0) {
        // No setup ran (no world), or it waited for a reflection pass that
        // never came: the window closes with the scene.
        g_setupDone.store(g_sceneTicketForWindow, std::memory_order_seq_cst);
        g_sceneTicketForWindow = 0;
    }
    Add(g_renderTicks, Now() - begin);
}

struct DispatchCall {
    DispatchFn original;
    void* updater;
    int message;
    float step;
};

void RunDispatch(void* argument) {
    const auto& call = *static_cast<const DispatchCall*>(argument);
    call.original(call.updater, call.message, call.step);
}

struct MethodCall {
    MethodFn method;
    void* object;
};

void RunMethod(void* argument) {
    const auto& call = *static_cast<const MethodCall*>(argument);
    call.method(call.object);
}

struct ContextCall {
    void* context; // nullptr releases
    bool ok = false;
    std::string error;
};

void RunMakeCurrent(void* argument) {
    auto& call = *static_cast<ContextCall*>(argument);
    call.ok = g_sdl.makeCurrent(g_window, call.context) == 0;
    if (!call.ok) call.error = g_sdl.getError();
}

void RunSetPriority(void* argument) {
    SetThreadPriority(GetCurrentThread(), *static_cast<const int*>(argument));
}

// --- moving the context ------------------------------------------------------

void Fail(const std::wstring& reason) {
    g_mode.store(Mode::stopped, std::memory_order_relaxed);
    g_guards.State().armed = 0;
    log::Write(log::Level::error,
               L"Render thread stopped, everything stays on the main thread: " + reason);
}

bool Valid(PROC proc) {
    const auto value = reinterpret_cast<std::intptr_t>(proc);
    return value != 0 && value != 1 && value != 2 && value != 3 && value != -1;
}

// Main thread, game context current.
bool ResolveGl(std::wstring& error) {
    const HMODULE gl = GetModuleHandleW(L"opengl32.dll");
    if (gl == nullptr) {
        error = L"opengl32.dll is not loaded";
        return false;
    }
    using GetProcFn = PROC(WINAPI*)(LPCSTR);
    const auto getProc = reinterpret_cast<GetProcFn>(GetProcAddress(gl, "wglGetProcAddress"));
    g_gl.getString = reinterpret_cast<decltype(g_gl.getString)>(GetProcAddress(gl, "glGetString"));
    g_gl.flush = reinterpret_cast<decltype(g_gl.flush)>(GetProcAddress(gl, "glFlush"));
    g_gl.finish = reinterpret_cast<decltype(g_gl.finish)>(GetProcAddress(gl, "glFinish"));
    if (getProc != nullptr) {
        const PROC fenceSync = getProc("glFenceSync");
        const PROC waitSync = getProc("glWaitSync");
        const PROC deleteSync = getProc("glDeleteSync");
        if (Valid(fenceSync) && Valid(waitSync) && Valid(deleteSync)) {
            g_gl.fenceSync = reinterpret_cast<decltype(g_gl.fenceSync)>(fenceSync);
            g_gl.waitSync = reinterpret_cast<decltype(g_gl.waitSync)>(waitSync);
            g_gl.deleteSync = reinterpret_cast<decltype(g_gl.deleteSync)>(deleteSync);
        }
    }
    if (g_gl.getString == nullptr || g_gl.flush == nullptr || g_gl.finish == nullptr ||
        g_gl.fenceSync == nullptr) {
        error = L"GL functions missing (glFenceSync needs GL 3.2 or ARB_sync)";
        return false;
    }
    return true;
}

bool Begin() {
    void* const window = g_sdl.currentWindow();
    void* const context = g_sdl.currentContext();
    if (window == nullptr || context == nullptr) return false;
    g_window = window;
    g_gameContext = context;
    std::wstring error;
    if (!ResolveGl(error)) {
        Fail(error);
        return false;
    }
    int priority = GetThreadPriority(GetCurrentThread());
    if (priority != THREAD_PRIORITY_ERROR_RETURN) Handoff(&RunSetPriority, &priority);
    wchar_t text[192]{};
    _snwprintf_s(text, _countof(text), _TRUNCATE,
                 L"Render thread: game context %p on window %p, priority %d; ", context, window,
                 priority);
    log::Write(log::Level::info, text + GlString(kGlVersion) + L", " + GlString(kGlRenderer) +
                                     L"; serial until " + std::to_wstring(kCleanFrames) +
                                     L" frames in a row need no main-thread GL");
    g_dirty = true;
    g_cleanFrames = 0;
    g_mode.store(Mode::serial, std::memory_order_relaxed);
    if (g_armLifetimes != nullptr) g_armLifetimes(false);
    g_guards.State().armed = 1;
    return true;
}

bool CreateUploadContext(std::wstring& error) {
    int share = 0;
    g_sdl.getAttribute(kSdlShareWithCurrentContext, &share);
    g_sdl.setAttribute(kSdlShareWithCurrentContext, 1);
    void* const context = g_sdl.createContext(g_window);
    g_sdl.setAttribute(kSdlShareWithCurrentContext, share);
    if (context == nullptr) {
        error = L"SDL_GL_CreateContext (shared) failed: " + Widen(g_sdl.getError());
        g_sdl.makeCurrent(g_window, g_gameContext);
        return false;
    }
    g_uploadContext = context;
    wchar_t text[96]{};
    _snwprintf_s(text, _countof(text), _TRUNCATE, L"Render thread: upload context %p created; ",
                 context);
    log::Write(log::Level::info, text + GlString(kGlVersion));
    return true;
}

void LogMove(const wchar_t* what, std::uint64_t count, std::uint64_t ticks) {
    if (count <= kLoggedMoves || count % 100 == 0) {
        wchar_t text[160]{};
        _snwprintf_s(text, _countof(text), _TRUNCATE, L"Render thread: %s (%llu), %.2f ms", what,
                     static_cast<unsigned long long>(count), static_cast<double>(ticks) / g_ticksPerMs);
        log::Write(log::Level::info, text);
    }
}

bool EnterRender() {
    const std::uint64_t begin = Now();
    std::wstring error;
    if (g_uploadContext == nullptr) {
        if (!CreateUploadContext(error)) {
            Fail(error);
            return false;
        }
    } else if (g_sdl.makeCurrent(g_window, g_uploadContext) != 0) {
        Fail(L"SDL_GL_MakeCurrent(upload context) failed: " + Widen(g_sdl.getError()));
        return false;
    }
    ContextCall take{g_gameContext};
    Handoff(&RunMakeCurrent, &take);
    if (!take.ok) {
        g_sdl.makeCurrent(g_window, g_gameContext);
        Fail(L"the render thread cannot make the game's context current: " +
             Widen(take.error.c_str()));
        return false;
    }
    g_mode.store(Mode::render, std::memory_order_relaxed);
    if (g_armLifetimes != nullptr) g_armLifetimes(true);
    const std::uint64_t ticks = Now() - begin;
    Add(g_switchTicks, ticks);
    Add(g_toRender, 1);
    LogMove(L"context to the render thread", g_toRender.load(std::memory_order_relaxed), ticks);
    return true;
}

void LeaveRender() {
    const std::uint64_t begin = Now();
    g_gl.finish(); // the upload context's work completes before the game's context sees it here
    ContextCall release{nullptr};
    Handoff(&RunMakeCurrent, &release);
    if (!release.ok || g_sdl.makeCurrent(g_window, g_gameContext) != 0) {
        log::Write(log::Level::error,
                   L"Render thread: cannot take the game's context back to the main thread: " +
                       Widen(release.ok ? g_sdl.getError() : release.error.c_str()));
    }
    g_mode.store(Mode::serial, std::memory_order_relaxed);
    if (g_armLifetimes != nullptr) g_armLifetimes(false);
    g_dirty = true;
    g_cleanFrames = 0;
    const std::uint64_t ticks = Now() - begin;
    Add(g_switchTicks, ticks);
    Add(g_toMain, 1);
    LogMove(L"context back to the main thread", g_toMain.load(std::memory_order_relaxed), ticks);
}

// Guard callback: the main thread calls a cLowLevelGraphicsSDL method the
// simulation does not use, outside the handed-over calls.
void OnGuardedCall(std::uint32_t slot, std::uintptr_t returnAddress, std::uintptr_t /*self*/) {
    Add(g_guarded, 1);
    g_dirty = true;
    if (g_mode.load(std::memory_order_relaxed) != Mode::render) return;
    if (g_inHandoff) {
        if (!g_reportedNestedGuard) {
            g_reportedNestedGuard = true;
            wchar_t text[160]{};
            _snwprintf_s(text, _countof(text), _TRUNCATE,
                         L"Render thread: slot %u called from RVA 0x%llX during a handoff; it runs "
                         L"on the upload context",
                         slot, static_cast<unsigned long long>(returnAddress - g_imageBase));
            log::Write(log::Level::warning, text);
        }
        return;
    }
    const std::uint64_t count = g_toMain.load(std::memory_order_relaxed) + 1;
    if (count <= kLoggedMoves || count % 100 == 0) {
        wchar_t text[160]{};
        _snwprintf_s(text, _countof(text), _TRUNCATE,
                     L"Render thread: main thread calls %hs slot %u (+0x%X) from RVA 0x%llX",
                     kGraphicsClass, slot, slot * 8,
                     static_cast<unsigned long long>(returnAddress - g_imageBase));
        log::Write(log::Level::info, text);
    }
    LeaveRender();
}

// Serial mode: the main thread runs a routed call itself, guards off meanwhile.
class DirectCall {
public:
    DirectCall() : armed_(g_guards.State().armed) { g_guards.State().armed = 0; }
    ~DirectCall() { g_guards.State().armed = armed_; }
    DirectCall(const DirectCall&) = delete;
    DirectCall& operator=(const DirectCall&) = delete;

private:
    std::uint8_t armed_;
};

bool OnMainThread() noexcept {
    return GetCurrentThreadId() == g_mainThread.load(std::memory_order_relaxed);
}

// --- the routed calls -------------------------------------------------------

void SceneRenderDetour(void* scene, float frameTime, std::uint64_t flags) {
    if (!OnMainThread()) {
        g_sceneRender(scene, frameTime, flags);
        return;
    }
    Mode mode = g_mode.load(std::memory_order_relaxed);
    if (mode == Mode::idle && Begin()) mode = Mode::serial;
    if (mode == Mode::serial) {
        if (g_dirty) {
            g_dirty = false;
            g_cleanFrames = 0;
        } else if (++g_cleanFrames >= kCleanFrames) {
            mode = EnterRender() ? Mode::render : g_mode.load(std::memory_order_relaxed);
        }
    }
    if (mode == Mode::render) {
        void* fence = nullptr;
        if (g_ticked) {
            // The main thread uploads in the tick and VariableUpdate only
            // (census): a frame without a tick has nothing to fence.
            fence = g_gl.fenceSync(kGlSyncGpuCommandsComplete, 0);
            g_gl.flush();
            Add(g_fences, 1);
        }
        g_ticked = false;
        if (g_beforeFrame != nullptr) g_beforeFrame();
        if (g_overlap) {
            // One frame in flight: the last one is done before this one starts.
            if (g_completed.load(std::memory_order_acquire) < g_frameTicket) {
                WaitFor(g_frameTicket);
            }
            const std::uint64_t begin = Now();
            g_inHandoff = true;
            g_sceneCallStorage = SceneCall{scene, frameTime, flags, fence, 0};
            g_sceneCallStorage.ticket = g_posted.load(std::memory_order_relaxed) + 1;
            const std::uint64_t ticket = Post(&RunScene, &g_sceneCallStorage);
            g_frameTicket = ticket;
            g_windowTicket = ticket;
            WaitForRelease(ticket);
            g_inHandoff = false;
            Add(g_calls, 1);
            Add(g_waitTicks, Now() - begin);
            Add(g_frames, 1);
            return;
        }
        SceneCall call{scene, frameTime, flags, fence, 0};
        Handoff(&RunScene, &call);
        Add(g_frames, 1);
        return;
    }
    g_ticked = false;
    if (mode == Mode::serial) {
        Add(g_serialFrames, 1);
        DirectCall direct;
        g_sceneRender(scene, frameTime, flags);
        return;
    }
    g_sceneRender(scene, frameTime, flags);
}

void RouteMethod(MethodFn method, void* object) {
    if (!OnMainThread()) {
        method(object);
        return;
    }
    const Mode mode = g_mode.load(std::memory_order_relaxed);
    if (mode == Mode::render && g_overlap) {
        // Posted without waiting; one storage per method (flush, present),
        // reused only once the frame is done (OnDraw waits for it).
        static MethodCall storage[2]{};
        MethodCall& call = storage[method == g_present ? 1 : 0];
        call = MethodCall{method, object};
        g_frameTicket = Post(&RunMethod, &call);
        Add(g_calls, 1);
    } else if (mode == Mode::render) {
        MethodCall call{method, object};
        Handoff(&RunMethod, &call);
    } else if (mode == Mode::serial) {
        DirectCall direct;
        method(object);
    } else {
        method(object);
    }
}

void PresentDetour(void* graphics) {
    if (OnMainThread()) frame_trace::FrameEnd();
    RouteMethod(g_present, graphics);
}
void FlushDetour(void* graphics) { RouteMethod(g_flush, graphics); }

// cGui's post-swap handler (updateable slot 1, 0x227860): clears the GUI
// sets' draw queues, which the frame in flight may still be drawing.
using GuiPostSwapFn = void (*)(void* gui);
GuiPostSwapFn g_guiPostSwap = nullptr;
void* g_pendingGui = nullptr;

void GuiPostSwapDetour(void* gui) {
    if (g_overlap && OnMainThread() &&
        g_completed.load(std::memory_order_acquire) < g_frameTicket) {
        g_pendingGui = gui;
        g_guiDeferred.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    g_guiPostSwap(gui);
}

bool IsSimulationSlot(std::uint32_t slot) {
    for (const std::uint32_t simulation : kSimulationSlots) {
        if (slot == simulation) return true;
    }
    return false;
}

template <typename T>
bool Resolve(HMODULE module, const char* name, T& function) {
    function = reinterpret_cast<T>(GetProcAddress(module, name));
    return function != nullptr;
}

} // namespace

bool Install(std::uintptr_t sceneRender, const Options& options, std::wstring& error) {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
    g_mainSpinTicks = static_cast<std::uint64_t>(options.mainSpinMicroseconds * g_ticksPerMs / 1000.0);
    g_renderSpinTicks =
        static_cast<std::uint64_t>(options.renderSpinMicroseconds * g_ticksPerMs / 1000.0);
    g_mainThread.store(pe::PrimaryThreadId(), std::memory_order_relaxed);

    const HMODULE sdl = GetModuleHandleW(L"SDL2.dll");
    if (sdl == nullptr || !Resolve(sdl, "SDL_GL_MakeCurrent", g_sdl.makeCurrent) ||
        !Resolve(sdl, "SDL_GL_GetCurrentWindow", g_sdl.currentWindow) ||
        !Resolve(sdl, "SDL_GL_GetCurrentContext", g_sdl.currentContext) ||
        !Resolve(sdl, "SDL_GL_CreateContext", g_sdl.createContext) ||
        !Resolve(sdl, "SDL_GL_SetAttribute", g_sdl.setAttribute) ||
        !Resolve(sdl, "SDL_GL_GetAttribute", g_sdl.getAttribute) ||
        !Resolve(sdl, "SDL_GetError", g_sdl.getError)) {
        error = L"SDL2.dll GL context exports not found";
        return false;
    }

    pe::Image image{};
    if (!pe::Load(reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr)), image)) {
        error = L"cannot read the executable's PE image";
        return false;
    }
    g_imageBase = image.base;
    const std::vector<rtti::VTable> tables = rtti::Scan(image);
    const rtti::VTable* graphics = nullptr;
    for (const rtti::VTable& table : tables) {
        if (table.name == kGraphicsClass && table.offset == 0) {
            graphics = &table;
            break;
        }
    }
    if (graphics == nullptr || graphics->slots <= kFlushSlot) {
        error = L"hpl::cLowLevelGraphicsSDL vtable not found or too short";
        return false;
    }
    if (!g_guards.Create(graphics->slots, &OnGuardedCall, error)) return false;
    g_guards.State().threadId = g_mainThread.load(std::memory_order_relaxed);
    g_guards.State().armed = 0;

    g_wakeRender = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_wakeMain = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE thread = CreateThread(nullptr, 0, &RenderThread, nullptr, 0, &g_renderThread);
    if (g_wakeRender == nullptr || g_wakeMain == nullptr || thread == nullptr) {
        error = L"cannot create the render thread";
        return false;
    }
    CloseHandle(thread);

    if (MH_CreateHook(reinterpret_cast<void*>(sceneRender),
                      reinterpret_cast<void*>(&SceneRenderDetour),
                      reinterpret_cast<void**>(&g_sceneRender)) != MH_OK) {
        error = L"MH_CreateHook(cScene::Render) failed";
        return false;
    }
    g_postRenderOnMain = options.postRenderOnMain;
    g_overlap = options.overlap;
    if (g_overlap && !HookWantUpdate()) {
        log::Write(log::Level::error,
                   L"Render thread: cannot hook the engine's tick decision; frames stay serial");
        g_overlap = false;
    }
    if (g_overlap) {
        // mov [rsp+8],rbx; push rdi; sub rsp,20h; mov rax,[rcx+88h]
        static constexpr std::uint8_t kGuiPrologue[] = {0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48,
                                                        0x83, 0xEC, 0x20, 0x48, 0x8B, 0x81, 0x88,
                                                        0x00, 0x00, 0x00};
        void* const gui =
            reinterpret_cast<void*>(addresses::Get(addresses::Name::guiPostSwap));
        if (gui == nullptr || std::memcmp(gui, kGuiPrologue, sizeof(kGuiPrologue)) != 0 ||
            MH_CreateHook(gui, reinterpret_cast<void*>(&GuiPostSwapDetour),
                          reinterpret_cast<void**>(&g_guiPostSwap)) != MH_OK) {
            log::Write(log::Level::error,
                       L"Render thread: cannot hook cGui's post-swap handler; frames stay serial");
            g_overlap = false;
        }
    }
    {
        // push rdi; sub rsp,20h; mov rax,[rcx+438h]
        static constexpr std::uint8_t kSetupPrologue[] = {0x40, 0x57, 0x48, 0x83, 0xEC, 0x20,
                                                          0x48, 0x8B, 0x81, 0x38, 0x04, 0x00,
                                                          0x00};
        void* const setup =
            reinterpret_cast<void*>(addresses::Get(addresses::Name::rendererSetup));
        if (setup == nullptr || std::memcmp(setup, kSetupPrologue, sizeof(kSetupPrologue)) != 0 ||
            MH_CreateHook(setup, reinterpret_cast<void*>(&SetupDetour),
                          reinterpret_cast<void**>(&g_setup)) != MH_OK) {
            log::Write(log::Level::error,
                       L"Render thread: cannot hook the renderer setup; no "
                       L"release point");
        }
    }
    if (g_overlap) {
        // mov [rsp+8],rbx; push rdi; sub rsp,20h; mov rax,[rcx+438h]; mov rdi,rdx;
        // mov rbx,rcx; cmp byte [rax+7Ch],0
        static constexpr std::uint8_t kReflectionPrologue[] = {
            0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0x81, 0x38,
            0x04, 0x00, 0x00, 0x48, 0x8B, 0xFA, 0x48, 0x8B, 0xD9, 0x80, 0x78, 0x7C, 0x00};
        void* const reflection =
            reinterpret_cast<void*>(addresses::Get(addresses::Name::rendererReflection));
        if (reflection == nullptr ||
            std::memcmp(reflection, kReflectionPrologue, sizeof(kReflectionPrologue)) != 0 ||
            MH_CreateHook(reflection, reinterpret_cast<void*>(&ReflectionDetour),
                          reinterpret_cast<void**>(&g_reflection)) != MH_OK) {
            g_reflection = nullptr;
            log::Write(log::Level::error,
                       L"Render thread: cannot hook the renderer's reflection pass; frames "
                       L"stay serial");
            g_overlap = false;
        }
    }
    g_overlapCulling = g_overlap && options.overlapCulling;
    if (options.skipRenderScripts) {
        // cLuxUserModule's iLuxUpdateable vtable (+0x110) slot 31; the build's
        // compiler differs (Steam's Soma.exe has a stack-cookie prologue), so
        // it is found through RTTI and checked by the script method it names.
        void* target = nullptr;
        for (const rtti::VTable& table : tables) {
            if (table.name == "cLuxUserModule" && table.offset == 0x110 && table.slots > 31) {
                target = reinterpret_cast<void**>(table.address)[31];
                break;
            }
        }
        if (target == nullptr || !NamesRenderSolid(static_cast<const std::uint8_t*>(target)) ||
            MH_CreateHook(target, reinterpret_cast<void*>(&ModuleRenderSolidDetour),
                          reinterpret_cast<void**>(&g_moduleRenderSolid)) != MH_OK) {
            log::Write(log::Level::error,
                       L"Render thread: cannot hook the modules' OnRenderSolid loop; scripts "
                       L"keep running in the render");
        }
    }

    auto** slots = reinterpret_cast<void**>(graphics->address);
    g_present = reinterpret_cast<MethodFn>(slots[kPresentSlot]);
    g_flush = reinterpret_cast<MethodFn>(slots[kFlushSlot]);
    std::uint32_t guarded = 0;
    for (std::uint32_t slot = 0; slot < graphics->slots; ++slot) {
        void* replacement = nullptr;
        if (slot == kPresentSlot) {
            replacement = reinterpret_cast<void*>(&PresentDetour);
        } else if (slot == kFlushSlot) {
            replacement = reinterpret_cast<void*>(&FlushDetour);
        } else if (IsSimulationSlot(slot)) {
            continue;
        } else {
            replacement = g_guards.Bind(slot, slots[slot]);
            ++guarded;
        }
        if (!pe::WritePointer(slots + slot, replacement)) {
            error = L"cannot patch cLowLevelGraphicsSDL slot " + std::to_wstring(slot);
            return false;
        }
    }
    g_installed = true;
    log::Write(log::Level::info,
               L"Render thread installed: guards on " + std::to_wstring(guarded) + L" of " +
                   std::to_wstring(graphics->slots) + L" cLowLevelGraphicsSDL slots; spin " +
                   std::to_wstring(static_cast<int>(options.mainSpinMicroseconds)) + L"/" +
                   std::to_wstring(static_cast<int>(options.renderSpinMicroseconds)) + L" us");
    return true;
}

bool Installed() noexcept { return g_installed; }

std::uint32_t ThreadId() noexcept { return g_renderThread; }

bool OnRenderThread() noexcept {
    return g_renderThread != 0 && GetCurrentThreadId() == g_renderThread;
}

void SetBeforeFrame(BeforeFrameFn callback) noexcept { g_beforeFrame = callback; }

void SetArmLifetimes(ArmFn arm) noexcept { g_armLifetimes = arm; }

bool WaitForFrame() noexcept {
    if (!g_overlap || !OnMainThread() ||
        g_completed.load(std::memory_order_acquire) >= g_frameTicket) {
        return false;
    }
    const std::uint64_t begin = Now();
    WaitFor(g_frameTicket);
    frame_trace::AddWait(static_cast<std::int64_t>(Now() - begin));
    g_frameWaits.fetch_add(1, std::memory_order_relaxed);
    g_frameWaitTicks.fetch_add(Now() - begin, std::memory_order_relaxed);
    return true;
}

void BeforeDraw() noexcept {
    if (!g_installed || !OnMainThread()) return;
    (void)WaitForFrame();
    if (g_pendingGui != nullptr) {
        void* const gui = g_pendingGui;
        g_pendingGui = nullptr;
        g_guiPostSwap(gui);
    }
}

bool Released() noexcept {
    return g_renderThread != 0 && GetCurrentThreadId() == g_renderThread && g_releasedNow;
}

void SetBeforeRelease(BeforeReleaseFn callback) noexcept { g_beforeRelease = callback; }

bool CullingWindowOpen() noexcept {
    return g_overlapCulling && OnMainThread() && g_windowTicket != 0 &&
           g_setupDone.load(std::memory_order_acquire) < g_windowTicket &&
           g_completed.load(std::memory_order_acquire) < g_windowTicket;
}

void WaitCullingWindow() noexcept {
    if (!CullingWindowOpen()) return;
    const std::uint64_t begin = Now();
    const std::uint64_t ticket = g_windowTicket;
    const std::uint64_t spinEnd = Now() + g_mainSpinTicks;
    const auto closed = [ticket] {
        return g_setupDone.load(std::memory_order_acquire) >= ticket ||
               g_completed.load(std::memory_order_acquire) >= ticket;
    };
    while (!closed()) {
        if (Now() < spinEnd) {
            _mm_pause();
            continue;
        }
        g_mainSleeping.store(true, std::memory_order_seq_cst);
        if (!closed() &&
            MsgWaitForMultipleObjectsEx(1, &g_wakeMain, INFINITE, QS_SENDMESSAGE, 0) !=
                WAIT_OBJECT_0) {
            MSG message;
            PeekMessageW(&message, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
        }
        g_mainSleeping.store(false, std::memory_order_relaxed);
    }
    g_windowWaits.fetch_add(1, std::memory_order_relaxed);
    g_windowWaitTicks.fetch_add(Now() - begin, std::memory_order_relaxed);
}

void ContainersUpdated() noexcept {
    if (!g_overlapCulling || g_renderThread == 0 || GetCurrentThreadId() != g_renderThread) {
        return;
    }
    Release();
}

bool LateContainerUpdate() noexcept {
    return g_overlap && g_renderThread != 0 && GetCurrentThreadId() == g_renderThread &&
           g_inScene && g_windowClosed;
}

bool PastSetup() noexcept {
    return g_renderThread != 0 && GetCurrentThreadId() == g_renderThread && g_pastSetup;
}

void SetMainThread() noexcept {
    if (!g_installed) return;
    g_mainThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
    g_guards.State().threadId = GetCurrentThreadId();
}

void OnTick() noexcept { g_ticked = true; }

void PostRender(DispatchFn original, void* updater, int message, float step) {
    if (!g_installed || !OnMainThread()) {
        original(updater, message, step);
        return;
    }
    const Mode mode = g_mode.load(std::memory_order_relaxed);
    if (mode == Mode::render && g_postRenderOnMain) {
        g_postRenderMain.fetch_add(1, std::memory_order_relaxed);
        original(updater, message, step);
    } else if (mode == Mode::render) {
        DispatchCall call{original, updater, message, step};
        Handoff(&RunDispatch, &call);
    } else if (mode == Mode::serial) {
        DirectCall direct;
        original(updater, message, step);
    } else {
        original(updater, message, step);
    }
}

void Stop() noexcept {
    if (!g_installed || !OnMainThread()) return;
    const Mode mode = g_mode.load(std::memory_order_relaxed);
    if (mode == Mode::stopped) return;
    BeforeDraw();
    if (mode == Mode::render) LeaveRender();
    g_mode.store(Mode::stopped, std::memory_order_relaxed);
    g_guards.State().armed = 0;
    const Stats stats = Read();
    wchar_t text[1000]{};
    _snwprintf_s(text, _countof(text), _TRUNCATE,
                 L"Render thread stopped: %llu frames handed over, %llu serial, %llu context moves "
                 L"to it and %llu back, %llu guarded calls, %llu fences; waiting %.1f ms, "
                 L"rendering %.1f ms, switching %.1f ms; PostRender on the main thread %llu, "
                 L"OnRenderSolid scripts skipped %llu of %llu (first caller thread %lu, render thread %lu); "
                 L"overlap: %llu frames released at setup end, %llu frame waits (%.1f ms), "
                 L"%llu GUI clears deferred, %llu container-window waits (%.1f ms), "
                 L"%llu tick decisions held (%.1f ms), %llu ticks started on time in them; "
                 L"%llu releases held for a reflection pass, %llu reflection setups",
                 static_cast<unsigned long long>(stats.frames),
                 static_cast<unsigned long long>(stats.serialFrames),
                 static_cast<unsigned long long>(stats.toRender),
                 static_cast<unsigned long long>(stats.toMain),
                 static_cast<unsigned long long>(stats.guarded),
                 static_cast<unsigned long long>(stats.fences), stats.waitMs, stats.renderMs,
                 stats.switchMs, static_cast<unsigned long long>(stats.postRenderMain),
                 static_cast<unsigned long long>(stats.scriptsSkipped),
                 static_cast<unsigned long long>(g_scriptsCalls.load()),
                 static_cast<unsigned long>(g_scriptsFirstThread.load()),
                 static_cast<unsigned long>(g_renderThread),
                 static_cast<unsigned long long>(stats.released),
                 static_cast<unsigned long long>(stats.frameWaits), stats.frameWaitMs,
                 static_cast<unsigned long long>(stats.guiDeferred),
                 static_cast<unsigned long long>(g_windowWaits.load()),
                 static_cast<double>(g_windowWaitTicks.load()) / g_ticksPerMs,
                 static_cast<unsigned long long>(stats.dueWaits), stats.dueWaitMs,
                 static_cast<unsigned long long>(stats.dueTicks),
                 static_cast<unsigned long long>(stats.reflectionHolds),
                 static_cast<unsigned long long>(stats.reflectionSetups));
    log::Write(log::Level::info, text);
}

Stats Read() noexcept {
    Stats stats{};
    stats.mode = g_mode.load(std::memory_order_relaxed);
    stats.frames = g_frames.load(std::memory_order_relaxed);
    stats.serialFrames = g_serialFrames.load(std::memory_order_relaxed);
    stats.calls = g_calls.load(std::memory_order_relaxed);
    stats.toRender = g_toRender.load(std::memory_order_relaxed);
    stats.toMain = g_toMain.load(std::memory_order_relaxed);
    stats.guarded = g_guarded.load(std::memory_order_relaxed);
    stats.fences = g_fences.load(std::memory_order_relaxed);
    stats.postRenderMain = g_postRenderMain.load(std::memory_order_relaxed);
    stats.scriptsSkipped = g_scriptsSkipped.load(std::memory_order_relaxed);
    stats.released = g_releasedFrames.load(std::memory_order_relaxed);
    stats.frameWaits = g_frameWaits.load(std::memory_order_relaxed);
    stats.frameWaitMs =
        static_cast<double>(g_frameWaitTicks.load(std::memory_order_relaxed)) / g_ticksPerMs;
    stats.guiDeferred = g_guiDeferred.load(std::memory_order_relaxed);
    stats.dueWaits = g_dueWaits.load(std::memory_order_relaxed);
    stats.dueTicks = g_dueTicks.load(std::memory_order_relaxed);
    stats.reflectionHolds = g_reflectionHolds.load(std::memory_order_relaxed);
    stats.reflectionSetups = g_reflectionSetups.load(std::memory_order_relaxed);
    const double perMs = g_ticksPerMs > 0.0 ? g_ticksPerMs : 1.0;
    stats.dueWaitMs = static_cast<double>(g_dueWaitTicks.load(std::memory_order_relaxed)) / perMs;
    stats.waitMs = static_cast<double>(g_waitTicks.load(std::memory_order_relaxed)) / perMs;
    stats.renderMs = static_cast<double>(g_renderTicks.load(std::memory_order_relaxed)) / perMs;
    stats.switchMs = static_cast<double>(g_switchTicks.load(std::memory_order_relaxed)) / perMs;
    return stats;
}

const wchar_t* ModeName(Mode mode) noexcept {
    switch (mode) {
    case Mode::idle: return L"idle";
    case Mode::serial: return L"serial";
    case Mode::render: return L"render";
    case Mode::stopped: return L"stopped";
    }
    return L"?";
}

} // namespace soma::renderthread
