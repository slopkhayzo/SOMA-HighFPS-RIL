#include "render_jobs.h"

#include "logger.h"
#include "render_thread.h"

#include <Windows.h>
#include <MinHook.h>
#include <malloc.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace soma::renderjobs {
namespace {

constexpr std::uintptr_t kAddJobRva = 0x380320;
constexpr std::uintptr_t kKickRva = 0x3802B0;
constexpr std::uintptr_t kWaitRva = 0x3800D0;
constexpr std::uintptr_t kConstructorRva = 0x380360;
constexpr std::size_t kEngineJobQueue = 0x58;
// Queue (qwords): [0] ring, [1] read, [2] published, [3] staged, [4] slots,
// [5] jobs executing, [6] threads inside, [8] workers; 0x68 bytes.
constexpr std::size_t kQueueBytes = 0x68;
constexpr std::size_t kQueueSlots = 4;
constexpr std::size_t kQueueWorkers = 8;

using AddJobFn = void (*)(std::int64_t* queue, void* job, char kick);
using QueueFn = void (*)(std::int64_t* queue);
using ConstructorFn = std::int64_t* (*)(std::int64_t* queue, std::uint64_t workers,
                                        std::uint64_t slots);

AddJobFn g_addJob = nullptr;
QueueFn g_kick = nullptr;
QueueFn g_wait = nullptr;
ConstructorFn g_construct = nullptr;
std::atomic<std::uint8_t*> g_engine{nullptr};
double g_ticksPerMs = 1.0;

// Render thread only.
std::int64_t* g_renderQueue = nullptr;
bool g_tried = false;

std::atomic<bool> g_created{false};
std::atomic<int> g_workers{0};
std::atomic<std::uint64_t> g_added{0};
std::atomic<std::uint64_t> g_kicks{0};
std::atomic<std::uint64_t> g_waits{0};
std::atomic<std::uint64_t> g_waitTicks{0};

void Add(std::atomic<std::uint64_t>& counter, std::uint64_t value) noexcept {
    counter.store(counter.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
}

std::uint64_t Now() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart);
}

bool Matches(std::uintptr_t address, std::initializer_list<int> bytes) {
    const auto* code = reinterpret_cast<const std::uint8_t*>(address);
    std::size_t index = 0;
    for (const int expected : bytes) {
        if (expected >= 0 && code[index] != static_cast<std::uint8_t>(expected)) return false;
        ++index;
    }
    return true;
}

std::int64_t* EngineQueue() noexcept {
    std::uint8_t* const engine = g_engine.load(std::memory_order_relaxed);
    return engine == nullptr ? nullptr
                             : *reinterpret_cast<std::int64_t**>(engine + kEngineJobQueue);
}

// Render thread, its first call on the engine's queue: builds its own with
// the engine's constructor (which starts the workers), sized like the engine's.
void Create(const std::int64_t* engineQueue) {
    g_tried = true;
    const std::int64_t slots = engineQueue[kQueueSlots];
    const std::int64_t workers = engineQueue[kQueueWorkers];
    if (slots < 16 || slots > 65536 || workers < 1 || workers > 64) {
        log::Write(log::Level::error,
                   L"Render jobs: the engine's job queue does not look as expected; the render "
                   L"thread keeps using it");
        return;
    }
    auto* const queue = static_cast<std::int64_t*>(_aligned_malloc(kQueueBytes, 16));
    if (queue == nullptr) return;
    std::memset(queue, 0, kQueueBytes);
    const std::uint64_t begin = Now();
    g_construct(queue, static_cast<std::uint64_t>(workers), static_cast<std::uint64_t>(slots));
    g_renderQueue = queue;
    g_workers.store(static_cast<int>(workers), std::memory_order_relaxed);
    g_created.store(true, std::memory_order_relaxed);
    wchar_t text[160]{};
    _snwprintf_s(text, _countof(text), _TRUNCATE,
                 L"Render jobs: the render thread's job queue has %lld workers and %lld slots "
                 L"(built in %.1f ms)",
                 static_cast<long long>(workers), static_cast<long long>(slots),
                 static_cast<double>(Now() - begin) / g_ticksPerMs);
    log::Write(log::Level::info, text);
}

std::int64_t* Route(std::int64_t* queue) {
    if (queue == nullptr || GetCurrentThreadId() != renderthread::ThreadId()) return queue;
    if (queue != EngineQueue()) return queue;
    if (g_renderQueue == nullptr && !g_tried) Create(queue);
    return g_renderQueue != nullptr ? g_renderQueue : queue;
}

void AddJobDetour(std::int64_t* queue, void* job, char kick) {
    std::int64_t* const target = Route(queue);
    if (target != queue && job != nullptr) Add(g_added, 1);
    g_addJob(target, job, kick);
}

void KickDetour(std::int64_t* queue) {
    std::int64_t* const target = Route(queue);
    if (target != queue) Add(g_kicks, 1);
    g_kick(target);
}

void WaitDetour(std::int64_t* queue) {
    std::int64_t* const target = Route(queue);
    if (target == queue) {
        g_wait(queue);
        return;
    }
    const std::uint64_t begin = Now();
    g_wait(target);
    Add(g_waits, 1);
    Add(g_waitTicks, Now() - begin);
}

} // namespace

bool Install(std::wstring& error) {
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
    if (!renderthread::Installed()) {
        error = L"needs the render thread";
        return false;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const std::uintptr_t addJob = base + kAddJobRva;
    const std::uintptr_t kick = base + kKickRva;
    const std::uintptr_t wait = base + kWaitRva;
    const std::uintptr_t constructor = base + kConstructorRva;
    // sub rsp,28h; test rdx,rdx; jz; mov r9,[rcx+18h]; mov rax,[rcx]; mov [rax+r9*8],rdx
    if (!Matches(addJob, {0x48, 0x83, 0xEC, 0x28, 0x48, 0x85, 0xD2, 0x74, -1, 0x4C, 0x8B, 0x49,
                          0x18, 0x48, 0x8B, 0x01, 0x4A, 0x89, 0x14, 0xC8})) {
        error = L"job AddJob does not match the GOG build at RVA 0x380320";
        return false;
    }
    // push rbx; sub rsp,20h; cmp byte [rcx+38h],0; mov rbx,rcx; jz; mov rcx,[rcx+58h]
    if (!Matches(kick, {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x80, 0x79, 0x38, 0x00, 0x48, 0x8B,
                        0xD9, 0x74, -1, 0x48, 0x8B, 0x49, 0x58})) {
        error = L"job Kick does not match the GOG build at RVA 0x3802B0";
        return false;
    }
    // push rsi; sub rsp,20h; mov rsi,rcx; add rcx,30h; mov [rsp+38h],rbp; call
    if (!Matches(wait, {0x40, 0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xF1, 0x48, 0x83, 0xC1,
                        0x30, 0x48, 0x89, 0x6C, 0x24, 0x38, 0xE8})) {
        error = L"job Wait does not match the GOG build at RVA 0x3800D0";
        return false;
    }
    // mov [rsp+10h],rbx; mov [rsp+18h],rsi; mov [rsp+20h],rdi; push rbp, r12, r13; mov rbp,rsp
    if (!Matches(constructor, {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x74, 0x24, 0x18, 0x48,
                               0x89, 0x7C, 0x24, 0x20, 0x55, 0x41, 0x54, 0x41, 0x55, 0x48, 0x8B,
                               0xEC})) {
        error = L"job queue constructor does not match the GOG build at RVA 0x380360";
        return false;
    }
    g_construct = reinterpret_cast<ConstructorFn>(constructor);
    if (MH_CreateHook(reinterpret_cast<void*>(addJob), reinterpret_cast<void*>(&AddJobDetour),
                      reinterpret_cast<void**>(&g_addJob)) != MH_OK ||
        MH_CreateHook(reinterpret_cast<void*>(kick), reinterpret_cast<void*>(&KickDetour),
                      reinterpret_cast<void**>(&g_kick)) != MH_OK ||
        MH_CreateHook(reinterpret_cast<void*>(wait), reinterpret_cast<void*>(&WaitDetour),
                      reinterpret_cast<void**>(&g_wait)) != MH_OK) {
        (void)MH_RemoveHook(reinterpret_cast<void*>(addJob));
        (void)MH_RemoveHook(reinterpret_cast<void*>(kick));
        (void)MH_RemoveHook(reinterpret_cast<void*>(wait));
        error = L"cannot hook the job queue";
        return false;
    }
    log::Write(log::Level::info, L"Render jobs installed: the render thread gets its own job "
                                 L"queue on its first job.");
    return true;
}

void SetEngine(void* engine) noexcept {
    g_engine.store(static_cast<std::uint8_t*>(engine), std::memory_order_relaxed);
}

Stats Read() noexcept {
    Stats stats{};
    stats.created = g_created.load(std::memory_order_relaxed);
    stats.workers = g_workers.load(std::memory_order_relaxed);
    stats.added = g_added.load(std::memory_order_relaxed);
    stats.kicks = g_kicks.load(std::memory_order_relaxed);
    stats.waits = g_waits.load(std::memory_order_relaxed);
    stats.waitMs = static_cast<double>(g_waitTicks.load(std::memory_order_relaxed)) / g_ticksPerMs;
    return stats;
}

} // namespace soma::renderjobs
