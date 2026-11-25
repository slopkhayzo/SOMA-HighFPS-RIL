#include "time_probe.h"

#include "logger.h"
#include "render_thread.h"

#include <Windows.h>
#include <MinHook.h>

#include <array>
#include <atomic>
#include <cstdio>
#include <utility>

namespace soma::timeprobe {
namespace {

constexpr std::size_t kMaximum = 8;
using Fn = void* (*)(void*, void*, void*, void*);

struct Slot {
    std::uintptr_t rva = 0;
    Fn original = nullptr;
    // [0] main thread, [1] render thread, [2] other
    std::array<std::atomic<std::uint64_t>, 3> calls{};
    std::array<std::atomic<std::uint64_t>, 3> ticks{};
};

std::array<Slot, kMaximum> g_slots{};
std::size_t g_count = 0;
double g_ticksPerMs = 1.0;
DWORD g_mainThread = 0;

std::uint64_t Now() noexcept {
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<std::uint64_t>(counter.QuadPart);
}

template <std::size_t Index>
void* Detour(void* a0, void* a1, void* a2, void* a3) {
    const std::uint64_t begin = Now();
    void* const result = g_slots[Index].original(a0, a1, a2, a3);
    const std::uint64_t elapsed = Now() - begin;
    const DWORD self = GetCurrentThreadId();
    const std::size_t kind = self == renderthread::ThreadId() ? 1 : self == g_mainThread ? 0 : 2;
    g_slots[Index].calls[kind].fetch_add(1, std::memory_order_relaxed);
    g_slots[Index].ticks[kind].fetch_add(elapsed, std::memory_order_relaxed);
    return result;
}

template <std::size_t... Index>
constexpr std::array<void*, sizeof...(Index)> MakeDetours(std::index_sequence<Index...>) {
    return {reinterpret_cast<void*>(&Detour<Index>)...};
}
const std::array<void*, kMaximum> g_detours = MakeDetours(std::make_index_sequence<kMaximum>{});

} // namespace

bool Install(const std::vector<std::uintptr_t>& rvas, std::wstring& error) {
    if (rvas.empty() || rvas.size() > kMaximum) {
        error = L"needs one to eight addresses";
        return false;
    }
    LARGE_INTEGER frequency{};
    QueryPerformanceFrequency(&frequency);
    g_ticksPerMs = static_cast<double>(frequency.QuadPart) / 1000.0;
    // Installed on the bootstrap thread; the engine's main thread is the
    // first one to run cEngine::Run: approximated by the process's first.
    g_mainThread = 0;
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    for (std::size_t index = 0; index < rvas.size(); ++index) {
        g_slots[index].rva = rvas[index];
        if (MH_CreateHook(reinterpret_cast<void*>(base + rvas[index]), g_detours[index],
                          reinterpret_cast<void**>(&g_slots[index].original)) != MH_OK) {
            error = L"cannot hook an address";
            return false;
        }
        g_count = index + 1;
    }
    return true;
}

void SetMainThread() noexcept { g_mainThread = GetCurrentThreadId(); }

void Report() noexcept {
    static constexpr const char* kKinds[3] = {"main", "render", "other"};
    for (std::size_t index = 0; index < g_count; ++index) {
        for (std::size_t kind = 0; kind < 3; ++kind) {
            const std::uint64_t calls = g_slots[index].calls[kind].load();
            if (calls == 0) continue;
            const double ms = static_cast<double>(g_slots[index].ticks[kind].load()) / g_ticksPerMs;
            wchar_t text[200]{};
            _snwprintf_s(text, _countof(text), _TRUNCATE,
                         L"Time probe: Soma.exe+0x%llX on %hs: %llu calls, %.1f ms, %.4f ms per "
                         L"call",
                         static_cast<unsigned long long>(g_slots[index].rva), kKinds[kind],
                         static_cast<unsigned long long>(calls), ms,
                         ms / static_cast<double>(calls));
            log::Write(log::Level::info, text);
        }
    }
}

} // namespace soma::timeprobe
