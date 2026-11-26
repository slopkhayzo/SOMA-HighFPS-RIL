#include "lifetime_guard.h"

#include "guard_thunks.h"
#include "logger.h"
#include "rtti.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>

namespace soma::lifetimes {
namespace {

std::uint64_t Now() {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart);
}

double ToMilliseconds(const std::uint64_t ticks) {
    static const double perMs = [] {
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);
        return static_cast<double>(frequency.QuadPart) / 1000.0;
    }();
    return static_cast<double>(ticks) / perMs;
}

// What a frame's render lists point to: renderables (sub-meshes, lights,
// particle emitters, billboards, beams, decals' and fog areas' entities,
// ropes, terrain patches...), their owners' meshes and the GPU resources they
// draw with. cParticleSystem is left out (its slot 0 is not its destructor);
// its emitters are renderables.
constexpr const char* kGuardedBases[] = {
    "hpl::iRenderable", "hpl::cMeshEntity",    "hpl::cMesh",       "hpl::cMaterial",
    "hpl::iTexture",    "hpl::iGpuShader",     "hpl::iVertexBuffer", "hpl::cFrameSubImage",
    "hpl::iFontData",   "hpl::iVideoStream",
};
// A wait this long probably means the render thread needs something the main
// thread holds while it deletes.
constexpr double kLongWaitMilliseconds = 500.0;

#pragma warning(push)
#pragma warning(disable : 4324) // padded to its own cache line on purpose
struct alignas(64) Counter {
    std::atomic<std::uint64_t> deletions{0};
    std::atomic<std::uint64_t> waits{0};
};
#pragma warning(pop)

guards::Block g_guards;
WaitFn g_wait = nullptr;
DeletedFn g_deletedObserver = nullptr;
std::vector<std::string> g_classNames;
std::vector<std::uint32_t> g_thunkClass; // thunk index -> class index
std::unique_ptr<Counter[]> g_counters;   // per class; written by the main thread only
Stats g_static;
std::atomic<std::uint64_t> g_deletions{0};
std::atomic<std::uint64_t> g_waits{0};
std::atomic<std::uint64_t> g_waitTicks{0};
std::atomic<std::uint64_t> g_longestTicks{0};
bool g_installed = false;

void Add(std::atomic<std::uint64_t>& counter, const std::uint64_t value) {
    counter.store(counter.load(std::memory_order_relaxed) + value, std::memory_order_relaxed);
}

// MSVC deleting destructors take the delete flags in edx and test bit 0 before
// freeing; secondary vtables point at `sub rcx, imm; jmp` adjustors. A soft
// check on the first bytes: a `test dl, 1` or a `mov r32, edx`.
bool LooksLikeDeletingDestructor(const std::uint8_t* code, const bool follow = true) {
    __try {
        if (follow && code[0] == 0x48 && (code[1] == 0x83 || code[1] == 0x81) && code[2] == 0xE9) {
            const std::size_t immediate = code[1] == 0x83 ? 1 : 4;
            const std::uint8_t* jump = code + 3 + immediate;
            if (jump[0] == 0xE9) {
                std::int32_t displacement = 0;
                std::memcpy(&displacement, jump + 1, sizeof(displacement));
                return LooksLikeDeletingDestructor(jump + 5 + displacement, false);
            }
            return false;
        }
        for (std::size_t index = 0; index + 2 < 96; ++index) {
            if (code[index] == 0xF6 && code[index + 1] == 0xC2 && code[index + 2] == 0x01) {
                return true; // test dl, 1
            }
            // mov r32, edx (8B /r with rm = edx), optionally REX.R for r8d-r15d.
            if (code[index] == 0x8B && (code[index + 1] & 0xC7) == 0xC2 && code[index + 1] != 0xD2) {
                return true;
            }
        }
        return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void OnDeletion(const std::uint32_t thunk, std::uintptr_t /*returnAddress*/,
                const std::uintptr_t thisPointer) {
    if (g_deletedObserver != nullptr) {
        g_deletedObserver(thisPointer);
    }
    Add(g_deletions, 1);
    Counter* counter = thunk < g_thunkClass.size() ? &g_counters[g_thunkClass[thunk]] : nullptr;
    if (counter != nullptr) {
        Add(counter->deletions, 1);
    }
    const std::uint64_t begin = Now();
    if (g_wait == nullptr || !g_wait()) {
        return;
    }
    const std::uint64_t ticks = Now() - begin;
    Add(g_waits, 1);
    Add(g_waitTicks, ticks);
    if (ticks > g_longestTicks.load(std::memory_order_relaxed)) {
        g_longestTicks.store(ticks, std::memory_order_relaxed);
    }
    if (counter != nullptr) {
        Add(counter->waits, 1);
    }
    if (ToMilliseconds(ticks) > kLongWaitMilliseconds) {
        wchar_t text[192]{};
        _snwprintf_s(text, _countof(text), _TRUNCATE,
                     L"Lifetime guard: deleting a %hs waited %.0f ms for the render thread",
                     counter != nullptr ? g_classNames[g_thunkClass[thunk]].c_str() : "?",
                     ToMilliseconds(ticks));
        log::Write(log::Level::warning, text);
    }
}

} // namespace

bool Install(const pe::Image& image, const std::uint32_t mainThreadId, const WaitFn wait,
             std::wstring& error) {
    g_wait = wait;
    struct Target {
        void** slot;
        std::uint32_t classIndex;
    };
    std::vector<Target> targets;
    for (const rtti::VTable& table : rtti::Scan(image)) {
        const bool guarded = std::any_of(std::begin(kGuardedBases), std::end(kGuardedBases),
                                         [&](const char* base) { return rtti::DerivesFrom(table, base); });
        if (!guarded || table.slots == 0) {
            continue;
        }
        auto** slots = reinterpret_cast<void**>(table.address);
        if (!LooksLikeDeletingDestructor(static_cast<const std::uint8_t*>(slots[0]))) {
            ++g_static.skipped;
            log::Write(log::Level::info, L"Lifetime guard: " + std::wstring(table.name.begin(), table.name.end()) +
                                             L" +" + std::to_wstring(table.offset) +
                                             L": slot 0 is not a deleting destructor; not guarded");
            continue;
        }
        auto found = std::find(g_classNames.begin(), g_classNames.end(), table.name);
        if (found == g_classNames.end()) {
            g_classNames.push_back(table.name);
            found = g_classNames.end() - 1;
        }
        targets.push_back(Target{slots, static_cast<std::uint32_t>(found - g_classNames.begin())});
    }
    if (targets.empty()) {
        error = L"no renderable or GPU resource vtables found";
        return false;
    }
    if (!g_guards.Create(static_cast<std::uint32_t>(targets.size()), &OnDeletion, error)) {
        return false;
    }
    g_guards.State().threadId = mainThreadId;
    g_guards.State().armed = 0;
    g_counters = std::make_unique<Counter[]>(g_classNames.size());
    for (std::uint32_t index = 0; index < targets.size(); ++index) {
        void* const thunk = g_guards.Bind(index, targets[index].slot[0]);
        if (!pe::WritePointer(targets[index].slot, thunk)) {
            error = L"cannot patch a destructor slot of " +
                    std::wstring(g_classNames[targets[index].classIndex].begin(),
                                 g_classNames[targets[index].classIndex].end());
            return false;
        }
        g_thunkClass.push_back(targets[index].classIndex);
    }
    g_static.classes = static_cast<std::uint32_t>(g_classNames.size());
    g_static.vtables = static_cast<std::uint32_t>(targets.size());
    g_installed = true;
    log::Write(log::Level::info,
               L"Lifetime guard: deleting destructors of " + std::to_wstring(g_static.classes) +
                   L" classes (" + std::to_wstring(g_static.vtables) + L" vtables) wait for the "
                   L"render thread while a frame is in flight; " +
                   std::to_wstring(g_static.skipped) + L" vtables left alone");
    return true;
}

void SetMainThread() {
    if (g_installed) g_guards.State().threadId = GetCurrentThreadId();
}

void Arm(const bool armed) {
    if (g_installed) {
        g_guards.State().armed = armed ? 1 : 0;
    }
}

void SetDeletionObserver(const DeletedFn observer) {
    g_deletedObserver = observer;
}

Stats Read() {
    Stats stats = g_static;
    stats.deletions = g_deletions.load(std::memory_order_relaxed);
    stats.waits = g_waits.load(std::memory_order_relaxed);
    stats.waitTicks = g_waitTicks.load(std::memory_order_relaxed);
    stats.longestTicks = g_longestTicks.load(std::memory_order_relaxed);
    return stats;
}

std::vector<ClassCount> ReadClasses() {
    std::vector<ClassCount> classes;
    for (std::size_t index = 0; index < g_classNames.size(); ++index) {
        const std::uint64_t deletions = g_counters[index].deletions.load(std::memory_order_relaxed);
        if (deletions != 0) {
            classes.push_back(ClassCount{g_classNames[index], deletions,
                                         g_counters[index].waits.load(std::memory_order_relaxed)});
        }
    }
    std::sort(classes.begin(), classes.end(),
              [](const ClassCount& a, const ClassCount& b) { return a.deletions > b.deletions; });
    return classes;
}

} // namespace soma::lifetimes
