#include "container_guard.h"

#include "game_addresses.h"
#include "guard_thunks.h"
#include "logger.h"
#include "rtti.h"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <vector>

namespace soma::containers {
namespace {

std::uint64_t Now() {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart);
}

// SOMA, GOG build (census and probes: slots and RVAs as found there).
constexpr const char* kManagerClass = "hpl::cRenderableContainer_Manager";
constexpr const char* kHashTreeClass = "hpl::cRenderableContainer_HashTree";

using MethodFn = void (*)(void* self);

// Vtable slots whose calls on the main thread wait for the window: adds,
// removes and re-files (manager and hash tree, primary and +8 interfaces).
struct GuardedSlot {
    const char* className;
    std::uint32_t offset;
    std::uint32_t slot;
    bool waits; // false: counted only (the hash tree's per-node query test)
};
// The manager's +8 slot 1 is not here: it is deferred like the moved set
// (ChangedDetour). route1 had 241 of its 259 waits there, all from one
// caller: a light whose colour crosses black tells its container (0x2AF90D).
constexpr GuardedSlot kGuardedSlots[] = {
    {kManagerClass, 0, 3, true},   {kManagerClass, 0, 4, true},   {kManagerClass, 0, 19, true},
    {kManagerClass, 8, 2, true},   {kHashTreeClass, 0, 3, true},
    {kHashTreeClass, 0, 4, true},  {kHashTreeClass, 0, 19, true}, {kHashTreeClass, 8, 1, true},
    {kHashTreeClass, 8, 2, true},  {kHashTreeClass, 0, 17, false},
};

using MovedFn = void (*)(void* self, void* renderable);
// A held call, applied in the order it was made.
struct Deferred {
    MovedFn original;
    void* self;
    void* renderable;
};

Hooks g_hooks;
DWORD g_mainThread = 0;
DWORD g_renderThread = 0;
guards::Block g_guards;
std::vector<bool> g_guardWaits; // per guard thunk: waits (true) or counts
MethodFn g_managerUpdate = nullptr;
MovedFn g_movedInsert = nullptr;
MovedFn g_changed = nullptr; // manager +8 slot 1
std::atomic<std::uint64_t> g_changedDeferred{0};
std::vector<Deferred> g_deferred; // main thread only
std::atomic<std::uint64_t> g_updates{0};
std::atomic<std::uint64_t> g_deferredCount{0};
std::atomic<std::uint64_t> g_applied{0};
std::atomic<std::uint64_t> g_waits{0};
std::atomic<std::uint64_t> g_waitTicks{0};
std::atomic<std::uint64_t> g_queriesInWindow{0};
std::atomic<std::uint64_t> g_mainUpdates{0};
std::atomic<std::uint64_t> g_lateSkipped{0};
bool g_reportedLate = false; // render thread
// Per guard thunk (main thread only): waits and their time; callers that
// waited (return address -> count), a small open table.
std::vector<std::uint64_t> g_guardWaitCount;
std::vector<std::uint64_t> g_guardWaitTicks;
std::vector<std::uint64_t> g_guardCalls;
struct CallerCount {
    std::uintptr_t caller = 0;
    std::uint32_t guard = 0;
    std::uint64_t waits = 0;
    std::uint64_t ticks = 0;
};
std::array<CallerCount, 256> g_callers{};
std::uintptr_t g_imageBase = 0;
bool g_installed = false;

void Add(std::atomic<std::uint64_t>& counter, const std::uint64_t value) {
    counter.store(counter.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
}

// Main thread: the window is open, so wait for it to close; then the held
// inserts go in before the call that needs the containers current.
void WaitAndFlush(const std::uint32_t guard, const std::uintptr_t caller) {
    if (g_hooks.windowOpen()) {
        const std::uint64_t begin = Now();
        g_hooks.waitWindow();
        const std::uint64_t ticks = Now() - begin;
        Add(g_waits, 1);
        Add(g_waitTicks, ticks);
        if (guard < g_guardWaitCount.size()) {
            ++g_guardWaitCount[guard];
            g_guardWaitTicks[guard] += ticks;
        }
        const std::size_t start = (caller >> 2) % g_callers.size();
        for (std::size_t probe = 0; probe < g_callers.size(); ++probe) {
            CallerCount& entry = g_callers[(start + probe) % g_callers.size()];
            if (entry.caller == 0 || entry.caller == caller) {
                entry.caller = caller;
                entry.guard = guard;
                ++entry.waits;
                entry.ticks += ticks;
                break;
            }
        }
    }
    FlushDeferred();
}

// Guard thunk callback (main thread, armed): a structural call or UpdateContainer.
void OnGuardedCall(const std::uint32_t guard, const std::uintptr_t returnAddress,
                   std::uintptr_t /*thisPointer*/) {
    if (guard < g_guardCalls.size()) ++g_guardCalls[guard];
    if (guard < g_guardWaits.size() && !g_guardWaits[guard]) {
        if (g_hooks.windowOpen()) {
            Add(g_queriesInWindow, 1);
        }
        return;
    }
    WaitAndFlush(guard, returnAddress);
}

// Manager +0x10 v1: a renderable moved and joins the set the next update re-files.
void MovedInsertDetour(void* self, void* renderable) {
    if (GetCurrentThreadId() == g_mainThread) {
        if (g_hooks.windowOpen()) {
            g_deferred.push_back(Deferred{g_movedInsert, self, renderable});
            Add(g_deferredCount, 1);
            return;
        }
        FlushDeferred();
    }
    g_movedInsert(self, renderable);
}

// Manager +8 slot 1: a renderable's state changed (a light turned black or
// back on). Held during the window like a moved object: the frame in flight
// keeps the containers it was released with; a later add, remove or re-file
// of the same object waits and applies this first.
void ChangedDetour(void* self, void* renderable) {
    if (GetCurrentThreadId() == g_mainThread) {
        if (g_hooks.windowOpen()) {
            g_deferred.push_back(Deferred{g_changed, self, renderable});
            Add(g_changedDeferred, 1);
            return;
        }
        FlushDeferred();
    }
    g_changed(self, renderable);
}

// Manager v20: the per-frame update, normally from the renderer's culling.
void ManagerUpdateDetour(void* self) {
    const DWORD thread = GetCurrentThreadId();
    if (thread == g_mainThread) {
        Add(g_mainUpdates, 1); // reached through UpdateContainer, already guarded
    } else if (thread == g_renderThread && g_hooks.lateUpdate != nullptr && g_hooks.lateUpdate()) {
        Add(g_lateSkipped, 1);
        if (!g_reportedLate) {
            g_reportedLate = true;
            log::Write(log::Level::warning,
                       L"Container guard: a container update came after the main thread was "
                       L"released; skipped (the main thread may be changing the containers)");
        }
        return;
    }
    g_managerUpdate(self);
    if (thread == g_renderThread) {
        Add(g_updates, 1);
        g_hooks.updated();
    }
}

const rtti::VTable* FindTable(const std::vector<rtti::VTable>& tables, const char* name,
                              const std::uint32_t offset) {
    for (const rtti::VTable& table : tables) {
        if (table.offset == offset && table.name == name) {
            return &table;
        }
    }
    return nullptr;
}

} // namespace

bool Install(const pe::Image& image, const std::uint32_t mainThreadId,
             const std::uint32_t renderThreadId, const Hooks& hooks, std::wstring& error) {
    g_hooks = hooks;
    g_mainThread = mainThreadId;
    g_renderThread = renderThreadId;
    const std::vector<rtti::VTable> tables = rtti::Scan(image);
    const rtti::VTable* manager = FindTable(tables, kManagerClass, 0);
    const rtti::VTable* managerMoved = FindTable(tables, kManagerClass, 0x10);
    if (manager == nullptr || managerMoved == nullptr || manager->slots <= 20 ||
        managerMoved->slots <= 1) {
        error = L"cRenderableContainer_Manager vtables not found";
        return false;
    }
    auto** managerSlots = reinterpret_cast<void**>(manager->address);
    auto** movedSlots = reinterpret_cast<void**>(managerMoved->address);
    // Soft check: the slots must still point where this build's code does.
    const std::uintptr_t managerUpdate = addresses::Get(addresses::Name::containerManagerUpdate);
    const std::uintptr_t movedInsert = addresses::Get(addresses::Name::containerMovedInsert);
    if (managerUpdate == 0 || movedInsert == 0 ||
        reinterpret_cast<std::uintptr_t>(managerSlots[20]) != managerUpdate ||
        reinterpret_cast<std::uintptr_t>(movedSlots[1]) != movedInsert) {
        error = L"the container manager's update or moved-object slot is not this build's "
                L"(or another mod redirects it)";
        return false;
    }
    struct Target {
        void** slot; // vtable slot, or nullptr for UpdateContainer (MinHook)
        bool waits;
    };
    std::vector<Target> targets;
    for (const GuardedSlot& guarded : kGuardedSlots) {
        const rtti::VTable* table = FindTable(tables, guarded.className, guarded.offset);
        if (table == nullptr || table->slots <= guarded.slot) {
            error = L"container vtable missing for " +
                    std::wstring(guarded.className, guarded.className + std::strlen(guarded.className));
            return false;
        }
        targets.push_back(Target{reinterpret_cast<void**>(table->address) + guarded.slot,
                                 guarded.waits});
    }
    if (!g_guards.Create(static_cast<std::uint32_t>(targets.size()), &OnGuardedCall, error)) {
        return false;
    }
    g_guards.State().threadId = mainThreadId;
    g_guards.State().armed = 1;
    g_installed = true;
    g_imageBase = image.base;
    g_guardWaitCount.assign(targets.size(), 0);
    g_guardWaitTicks.assign(targets.size(), 0);
    g_guardCalls.assign(targets.size(), 0);
    for (std::uint32_t index = 0; index < targets.size(); ++index) {
        g_guardWaits.push_back(targets[index].waits);
        void* const thunk = g_guards.Bind(index, *targets[index].slot);
        if (!pe::WritePointer(targets[index].slot, thunk)) {
            error = L"cannot patch a container vtable slot";
            return false;
        }
    }
    const rtti::VTable* managerSecond = FindTable(tables, kManagerClass, 8);
    if (managerSecond == nullptr || managerSecond->slots <= 1) {
        error = L"cRenderableContainer_Manager +8 vtable not found";
        return false;
    }
    auto** secondSlots = reinterpret_cast<void**>(managerSecond->address);
    g_managerUpdate = reinterpret_cast<MethodFn>(managerSlots[20]);
    g_movedInsert = reinterpret_cast<MovedFn>(movedSlots[1]);
    g_changed = reinterpret_cast<MovedFn>(secondSlots[1]);
    if (!pe::WritePointer(managerSlots + 20, reinterpret_cast<void*>(&ManagerUpdateDetour)) ||
        !pe::WritePointer(movedSlots + 1, reinterpret_cast<void*>(&MovedInsertDetour)) ||
        !pe::WritePointer(secondSlots + 1, reinterpret_cast<void*>(&ChangedDetour))) {
        error = L"cannot patch the container manager's vtables";
        return false;
    }
    if (hooks.releasesEarly) {
        log::Write(log::Level::info,
                   L"Container guard: the render thread's container update releases the main "
                   L"thread; " + std::to_wstring(targets.size()) +
                       L" container methods wait for the renderer's setup (and a reflection "
                       L"pass's) to end, moved objects are held until then");
    } else {
        log::Write(log::Level::info,
                   L"Container guard: render-thread container updates after the main "
                   L"thread's release are skipped");
    }
    return true;
}

void SetMainThread() {
    if (!g_installed) return;
    g_mainThread = GetCurrentThreadId();
    g_guards.State().threadId = g_mainThread;
}

void FlushDeferred() {
    if (g_deferred.empty()) {
        return;
    }
    // Copy first: an insert never reaches back here, but stay safe if it did.
    std::vector<Deferred> pending;
    pending.swap(g_deferred);
    for (const Deferred& entry : pending) {
        entry.original(entry.self, entry.renderable);
    }
    Add(g_applied, pending.size());
}

void Report() {
    if (!g_installed) return;
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    const double perMs = static_cast<double>(frequency.QuadPart) / 1000.0;
    for (std::size_t index = 0; index < g_guardWaitCount.size(); ++index) {
        if (g_guardCalls[index] == 0) continue;
        const GuardedSlot& slot = kGuardedSlots[index];
        wchar_t text[200]{};
        _snwprintf_s(text, _countof(text), _TRUNCATE,
                     L"Container guard: %hs +0x%X slot %u: %llu main-thread calls, %llu waited "
                     L"(%.1f ms)",
                     slot.className, slot.offset, slot.slot,
                     static_cast<unsigned long long>(g_guardCalls[index]),
                     static_cast<unsigned long long>(g_guardWaitCount[index]),
                     static_cast<double>(g_guardWaitTicks[index]) / perMs);
        log::Write(log::Level::info, text);
    }
    log::Write(log::Level::info,
               L"Container guard: held during windows: " +
                   std::to_wstring(g_deferredCount.load()) + L" moved objects, " +
                   std::to_wstring(g_changedDeferred.load()) + L" state changes; " +
                   std::to_wstring(g_applied.load()) + L" applied afterwards; " +
                   std::to_wstring(g_lateSkipped.load()) + L" late updates skipped");
    std::vector<CallerCount> callers;
    for (const CallerCount& entry : g_callers) {
        if (entry.caller != 0) callers.push_back(entry);
    }
    std::sort(callers.begin(), callers.end(),
              [](const CallerCount& a, const CallerCount& b) { return a.waits > b.waits; });
    for (std::size_t index = 0; index < callers.size() && index < 12; ++index) {
        wchar_t text[200]{};
        _snwprintf_s(text, _countof(text), _TRUNCATE,
                     L"Container guard: waits from Soma.exe+0x%llX (guard %u): %llu, %.1f ms",
                     static_cast<unsigned long long>(callers[index].caller - g_imageBase),
                     callers[index].guard, static_cast<unsigned long long>(callers[index].waits),
                     static_cast<double>(callers[index].ticks) / perMs);
        log::Write(log::Level::info, text);
    }
}

Stats Read() {
    Stats stats;
    stats.updates = g_updates.load(std::memory_order_relaxed);
    stats.deferred = g_deferredCount.load(std::memory_order_relaxed);
    stats.applied = g_applied.load(std::memory_order_relaxed);
    stats.waits = g_waits.load(std::memory_order_relaxed);
    stats.waitTicks = g_waitTicks.load(std::memory_order_relaxed);
    stats.queriesInWindow = g_queriesInWindow.load(std::memory_order_relaxed);
    stats.mainUpdates = g_mainUpdates.load(std::memory_order_relaxed);
    stats.lateSkipped = g_lateSkipped.load(std::memory_order_relaxed);
    return stats;
}

} // namespace soma::containers
