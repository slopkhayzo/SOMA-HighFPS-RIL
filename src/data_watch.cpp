#include "data_watch.h"

#include "census.h"
#include "logger.h"
#include "phases.h"
#include "render_thread.h"

#include <Windows.h>
#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>

namespace soma::datawatch {
namespace {

enum ThreadKind : std::uint8_t { kMain = 0, kRender = 1, kOther = 2 };

constexpr const char* KindName(const int kind) {
    return kind == kMain ? "main" : kind == kRender ? "render" : "other";
}

// Key: code address (32 bits of RVA, or the full address outside Soma.exe),
// watch index, phase, thread kind.
struct Entry {
    std::atomic<std::uint64_t> key{0};
    std::atomic<std::uint64_t> count{0};
};
constexpr std::size_t kEntries = 4096;
std::array<Entry, kEntries> g_entries{};
std::atomic<std::uint64_t> g_overflow{0};
std::atomic<std::uint64_t> g_hits{0};

std::uintptr_t g_imageBase = 0;
std::uintptr_t g_imageEnd = 0;
std::array<std::uintptr_t, 4> g_addresses{};
std::size_t g_count = 0;
std::atomic<DWORD> g_mainThread{0};
HANDLE g_armThread = nullptr;
bool g_installed = false;

// Arming thread only: ids already armed (fixed storage: the arming thread
// must not allocate while another thread is suspended).
std::array<DWORD, 2048> g_armed{};
std::size_t g_armedCount = 0;

std::uint64_t MakeKey(const std::uint64_t rip, const int watch, const int phase,
                      const int kind) {
    const bool inImage = rip >= g_imageBase && rip < g_imageEnd;
    const std::uint64_t code = inImage ? (rip - g_imageBase) : (rip & 0xFFFFFFFFFFULL);
    return (code << 16) | (static_cast<std::uint64_t>(inImage ? 1 : 0) << 15) |
           (static_cast<std::uint64_t>(watch) << 8) | (static_cast<std::uint64_t>(phase) << 4) |
           static_cast<std::uint64_t>(kind) | (1ULL << 63);
}

void Count(const std::uint64_t key) {
    std::size_t index = static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ULL) >> 52) % kEntries;
    for (std::size_t probe = 0; probe < 64; ++probe) {
        Entry& entry = g_entries[(index + probe) % kEntries];
        std::uint64_t current = entry.key.load(std::memory_order_relaxed);
        if (current == 0 &&
            entry.key.compare_exchange_strong(current, key, std::memory_order_relaxed)) {
            current = key;
        }
        if (current == key) {
            entry.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    g_overflow.fetch_add(1, std::memory_order_relaxed);
}

LONG CALLBACK Handler(EXCEPTION_POINTERS* info) {
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    CONTEXT* const context = info->ContextRecord;
    const DWORD64 hit = context->Dr6 & 0xF;
    if (hit == 0) return EXCEPTION_CONTINUE_SEARCH;
    const DWORD self = GetCurrentThreadId();
    const int kind = self == g_mainThread.load(std::memory_order_relaxed) ? kMain
                     : self == renderthread::ThreadId()                  ? kRender
                                                                         : kOther;
    const int phase = *census::PhaseSink();
    for (int watch = 0; watch < 4; ++watch) {
        if ((hit & (1ULL << watch)) != 0) {
            // A data breakpoint traps after the access: Rip is the next
            // instruction; the report names that address.
            Count(MakeKey(context->Rip, watch, phase, kind));
        }
    }
    g_hits.fetch_add(1, std::memory_order_relaxed);
    context->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

bool IsArmed(const DWORD id) {
    for (std::size_t index = 0; index < g_armedCount; ++index) {
        if (g_armed[index] == id) return true;
    }
    return false;
}

void Arm(const DWORD id) {
    if (g_armedCount == g_armed.size()) return;
    HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT |
                                   THREAD_QUERY_INFORMATION,
                               FALSE, id);
    if (thread == nullptr) return;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (SuspendThread(thread) != static_cast<DWORD>(-1)) {
        if (GetThreadContext(thread, &context)) {
            DWORD64 dr7 = 0;
            DWORD64* const registers[4] = {&context.Dr0, &context.Dr1, &context.Dr2,
                                           &context.Dr3};
            for (std::size_t watch = 0; watch < g_count; ++watch) {
                *registers[watch] = g_addresses[watch];
                // Local enable; RW = 11 (read or write); LEN = 11 (4 bytes).
                dr7 |= 1ULL << (watch * 2);
                dr7 |= 0xFULL << (16 + watch * 4);
            }
            context.Dr6 = 0;
            context.Dr7 = dr7;
            if (SetThreadContext(thread, &context)) g_armed[g_armedCount++] = id;
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
}

DWORD WINAPI ArmMain(void*) {
    const DWORD self = GetCurrentThreadId();
    const DWORD process = GetCurrentProcessId();
    for (;;) {
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot != INVALID_HANDLE_VALUE) {
            THREADENTRY32 entry{};
            entry.dwSize = sizeof(entry);
            for (BOOL more = Thread32First(snapshot, &entry); more;
                 more = Thread32Next(snapshot, &entry)) {
                if (entry.th32OwnerProcessID == process && entry.th32ThreadID != self &&
                    !IsArmed(entry.th32ThreadID)) {
                    Arm(entry.th32ThreadID);
                }
            }
            CloseHandle(snapshot);
        }
        Sleep(250);
    }
}

} // namespace

bool Install(const std::vector<std::uintptr_t>& rvas, std::wstring& error) {
    if (rvas.empty() || rvas.size() > 4) {
        error = L"needs one to four addresses";
        return false;
    }
    const HMODULE module = GetModuleHandleW(nullptr);
    g_imageBase = reinterpret_cast<std::uintptr_t>(module);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
    const auto* const nt =
        reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_imageBase + dos->e_lfanew);
    g_imageEnd = g_imageBase + nt->OptionalHeader.SizeOfImage;
    g_count = rvas.size();
    for (std::size_t index = 0; index < g_count; ++index) {
        if (rvas[index] == 0 || rvas[index] >= nt->OptionalHeader.SizeOfImage ||
            (rvas[index] & 3) != 0) {
            error = L"an address is outside the image or not 4-byte aligned";
            return false;
        }
        g_addresses[index] = g_imageBase + rvas[index];
    }
    if (AddVectoredExceptionHandler(1, &Handler) == nullptr) {
        error = L"cannot add the exception handler";
        return false;
    }
    g_armThread = CreateThread(nullptr, 0, &ArmMain, nullptr, 0, nullptr);
    if (g_armThread == nullptr) {
        error = L"cannot start the arming thread";
        return false;
    }
    g_installed = true;
    return true;
}

void SetMainThread() noexcept {
    g_mainThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
}

void Report() noexcept {
    if (!g_installed) return;
    struct Row {
        std::uint64_t key;
        std::uint64_t count;
    };
    std::vector<Row> rows;
    for (const Entry& entry : g_entries) {
        const std::uint64_t key = entry.key.load(std::memory_order_relaxed);
        if (key != 0) rows.push_back({key, entry.count.load(std::memory_order_relaxed)});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& left, const Row& right) {
        return left.count > right.count;
    });
    wchar_t text[256]{};
    _snwprintf_s(text, _countof(text), _TRUNCATE,
                 L"Data watch: %llu hits, %zu sites, overflow %llu, %zu threads armed",
                 static_cast<unsigned long long>(g_hits.load()), rows.size(),
                 static_cast<unsigned long long>(g_overflow.load()), g_armedCount);
    log::Write(log::Level::info, text);
    for (const Row& row : rows) {
        const std::uint64_t key = row.key & ~(1ULL << 63);
        const int kind = static_cast<int>(key & 0xF);
        const int phase = static_cast<int>((key >> 4) & 0xF);
        const int watch = static_cast<int>((key >> 8) & 0x7F);
        const bool inImage = ((key >> 15) & 1) != 0;
        const std::uint64_t code = key >> 16;
        _snwprintf_s(text, _countof(text), _TRUNCATE,
                     L"Data watch: global 0x%llX after %hs0x%llX phase %hs thread %hs: %llu",
                     static_cast<unsigned long long>(g_addresses[watch] - g_imageBase),
                     inImage ? "Soma.exe+" : "", static_cast<unsigned long long>(code),
                     PhaseName(phase), KindName(kind),
                     static_cast<unsigned long long>(row.count));
        log::Write(log::Level::info, text);
    }
}

} // namespace soma::datawatch
