#include "census.h"

#include "logger.h"
#include "rtti.h"

#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <cstdio>
#include <iterator>

namespace soma::census {
namespace {

// SOMA.FPSFix's interpolation resolves this iLuxEntity virtual itself and
// requires its target inside the executable image (runtime.cpp
// GetLuxEntityMesh, slot +0xD8). It stays unpatched on iLuxEntity classes.
constexpr std::uint32_t kFpsFixResolvedOffsets[] = {0xD8};

constexpr std::uint32_t kCallerCapacity = 16384;
constexpr std::uint32_t kCallerProbe = 64;

struct CallerEntry {
    std::atomic<std::uint64_t> key{0};
    std::atomic<std::uint32_t> ready{0};
    std::uint32_t slot = 0;
    std::uint32_t phaseAndThread = 0;
    std::uintptr_t address = 0;
    std::atomic<std::uint64_t> count{0};
};

CallerEntry g_callers[kCallerCapacity];
std::atomic<std::uint64_t> g_callerOverflow{0};

struct CaptureSlot {
    std::uint32_t classIndex = 0;
    std::uint32_t offset = 0; // vtable subobject offset
};
std::vector<CaptureSlot> g_captureSlots; // by slot - first capture slot
std::uint32_t g_firstCapture = 0xFFFFFFFFu;
CaptureFn g_captureFn = nullptr;

struct GlewVariable {
    void** variable = nullptr;
    std::uint32_t slot = 0;
};

thunks::Block g_block;
std::vector<SlotInfo> g_slots;
std::vector<GlewVariable> g_glew;
SRWLOCK g_glewLock = SRWLOCK_INIT;
std::atomic<bool> g_installed{false};
Stats g_stats;
std::atomic<std::uint32_t> g_glewPatched{0};
std::atomic<std::uint32_t> g_glewInits{0};
volatile std::uint8_t g_fallbackPhase = 0;
volatile std::uint32_t g_fallbackMainThread = 0;

using GlewInitFn = unsigned int (*)();
GlewInitFn g_originalGlewInit = nullptr;

inline std::uint64_t CallerKey(const std::uint32_t slot, const std::uintptr_t address,
                               const std::uint32_t phaseAndThread) {
    std::uint64_t value = static_cast<std::uint64_t>(address) ^
                          (static_cast<std::uint64_t>(slot) * 0x9E3779B97F4A7C15ull) ^
                          (static_cast<std::uint64_t>(phaseAndThread) << 59);
    value ^= value >> 31;
    value *= 0xBF58476D1CE4E5B9ull;
    value ^= value >> 29;
    return value | 1;
}

// Runs inside the recording stub on any thread: static memory only, no locks.
void RecordCaller(const std::uint32_t slot, const std::uintptr_t returnAddress,
                  const std::uint32_t phaseAndThread, const std::uintptr_t thisPointer) {
    if (slot >= g_firstCapture) {
        const CaptureSlot& capture = g_captureSlots[slot - g_firstCapture];
        if (g_captureFn != nullptr && thisPointer > capture.offset) {
            g_captureFn(capture.classIndex, thisPointer - capture.offset, phaseAndThread);
        }
        return;
    }
    const std::uint64_t key = CallerKey(slot, returnAddress, phaseAndThread);
    std::uint32_t index = static_cast<std::uint32_t>(key >> 20) & (kCallerCapacity - 1);
    for (std::uint32_t probe = 0; probe < kCallerProbe; ++probe) {
        CallerEntry& entry = g_callers[index];
        std::uint64_t current = entry.key.load(std::memory_order_acquire);
        if (current == 0) {
            std::uint64_t expected = 0;
            if (entry.key.compare_exchange_strong(expected, key, std::memory_order_acq_rel)) {
                entry.slot = slot;
                entry.phaseAndThread = phaseAndThread;
                entry.address = returnAddress;
                entry.count.store(1, std::memory_order_relaxed);
                entry.ready.store(1, std::memory_order_release);
                return;
            }
            current = expected;
        }
        if (current == key) {
            entry.count.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        index = (index + 1) & (kCallerCapacity - 1);
    }
    g_callerOverflow.fetch_add(1, std::memory_order_relaxed);
}

bool EqualsIgnoreCase(const std::string& a, const char* b) {
    const std::size_t length = std::strlen(b);
    if (a.size() != length) {
        return false;
    }
    for (std::size_t index = 0; index < length; ++index) {
        if (std::tolower(static_cast<unsigned char>(a[index])) !=
            std::tolower(static_cast<unsigned char>(b[index]))) {
            return false;
        }
    }
    return true;
}

std::vector<std::string> SplitPrefixes(const std::wstring& text) {
    std::vector<std::string> prefixes;
    std::string current;
    for (const wchar_t c : text) {
        if (c == L',') {
            if (!current.empty()) {
                prefixes.push_back(current);
            }
            current.clear();
        } else if (c != L' ' && c != L'\t') {
            current.push_back(static_cast<char>(c));
        }
    }
    if (!current.empty()) {
        prefixes.push_back(current);
    }
    return prefixes;
}

bool Excluded(const std::string& name, const std::vector<std::string>& prefixes) {
    for (const std::string& prefix : prefixes) {
        if (name.rfind(prefix, 0) == 0) {
            return true;
        }
        // Templates keep their decorated name (?$name@args@ns@@).
        if (prefix.size() > 2 && prefix.compare(prefix.size() - 2, 2, "::") == 0 &&
            name.rfind("?$", 0) == 0 &&
            name.find("@" + prefix.substr(0, prefix.size() - 2) + "@@") != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool IsGlewFunctionVariable(const std::string& name) {
    return name.rfind("__glew", 0) == 0 || name.rfind("__wglew", 0) == 0;
}

void PatchGlewVariables() {
    AcquireSRWLockExclusive(&g_glewLock);
    for (const GlewVariable& glew : g_glew) {
        void* const value = *reinterpret_cast<void* volatile*>(glew.variable);
        if (value == nullptr || g_block.Owns(value)) {
            continue;
        }
        void* const entry = g_block.Bind(glew.slot, value);
        g_slots[glew.slot].target = reinterpret_cast<std::uintptr_t>(value);
        *reinterpret_cast<void* volatile*>(glew.variable) = entry;
        g_glewPatched.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_glewLock);
}

unsigned int GlewInitDetour() {
    const unsigned int result = g_originalGlewInit();
    g_glewInits.fetch_add(1, std::memory_order_relaxed);
    PatchGlewVariables();
    return result;
}

} // namespace

bool Install(const pe::Image& image, const Options& options, std::wstring& error) {
    const std::vector<std::string> prefixes = SplitPrefixes(options.exclude);

    struct VcallPlan {
        std::uint32_t table;
        std::uint32_t index;
    };
    std::vector<rtti::VTable> tables;
    std::vector<VcallPlan> vcalls;
    std::vector<VcallPlan> captures;
    std::vector<std::uint32_t> captureClasses;
    if (options.vcalls) {
        tables = rtti::Scan(image);
        g_stats.vtables = static_cast<std::uint32_t>(tables.size());
        for (std::uint32_t table = 0; table < tables.size(); ++table) {
            const rtti::VTable& vtable = tables[table];
            if (Excluded(vtable.name, prefixes)) {
                ++g_stats.excludedVtables;
                continue;
            }
            const bool luxEntity = vtable.offset == 0 && rtti::DerivesFrom(vtable, "iLuxEntity");
            const auto captured =
                std::find(options.capture.begin(), options.capture.end(), vtable.name);
            for (std::uint32_t index = 0; index < vtable.slots; ++index) {
                const bool resolvedByFpsFix =
                    luxEntity && std::find(std::begin(kFpsFixResolvedOffsets),
                                           std::end(kFpsFixResolvedOffsets),
                                           index * 8) != std::end(kFpsFixResolvedOffsets);
                if (resolvedByFpsFix) {
                    ++g_stats.skippedSlots;
                    continue;
                }
                if (captured != options.capture.end()) {
                    captures.push_back(VcallPlan{table, index});
                    captureClasses.push_back(
                        static_cast<std::uint32_t>(captured - options.capture.begin()));
                } else {
                    vcalls.push_back(VcallPlan{table, index});
                }
            }
        }
    }

    struct GlPlan {
        Kind kind;
        pe::Import import;
    };
    std::vector<GlPlan> gl;
    void** glewInitSlot = nullptr;
    if (options.gl) {
        for (const pe::Import& import : pe::Imports(image)) {
            if (EqualsIgnoreCase(import.dll, "OPENGL32.dll")) {
                gl.push_back(GlPlan{Kind::gl, import});
            } else if (EqualsIgnoreCase(import.dll, "SDL2.dll") &&
                       import.name.rfind("SDL_GL_", 0) == 0) {
                gl.push_back(GlPlan{Kind::sdl, import});
            } else if (EqualsIgnoreCase(import.dll, "glew32.dll")) {
                if (IsGlewFunctionVariable(import.name)) {
                    gl.push_back(GlPlan{Kind::glew, import});
                } else if (import.name == "glewInit") {
                    glewInitSlot = import.slot;
                }
            }
        }
    }
    if (vcalls.empty() && gl.empty()) {
        error = L"nothing to instrument (no RTTI vtables or GL imports found)";
        return false;
    }

    if (!g_block.Create(static_cast<std::uint32_t>(vcalls.size()),
                        static_cast<std::uint32_t>(gl.size()),
                        static_cast<std::uint32_t>(captures.size()), &RecordCaller, error)) {
        return false;
    }
    g_block.State().mainThreadId = pe::PrimaryThreadId();
    g_block.State().phase = kPhaseOutside;
    g_captureFn = options.captureFn;
    for (const std::uint32_t classIndex : captureClasses) {
        g_captureSlots.push_back(CaptureSlot{classIndex, 0});
    }
    g_firstCapture = g_block.FirstCaptureSlot();

    // Slots: counting vcalls, then GL (recording), then captured vcalls.
    g_slots.resize(vcalls.size() + gl.size() + captures.size());
    const auto bindVcall = [&](const std::uint32_t slot, const VcallPlan& plan) {
        const rtti::VTable& vtable = tables[plan.table];
        auto** entry = reinterpret_cast<void**>(vtable.address) + plan.index;
        void* const original = *entry;
        SlotInfo& info = g_slots[slot];
        info.kind = Kind::vcall;
        info.index = plan.index;
        info.offset = vtable.offset;
        info.vtable = vtable.address;
        info.target = reinterpret_cast<std::uintptr_t>(original);
        info.name = vtable.name;
        void* const thunk = g_block.Bind(slot, original);
        if (!pe::WritePointer(entry, thunk)) {
            ++g_stats.failedSlots;
            return;
        }
        ++g_stats.vcallSlots;
    };
    for (std::uint32_t slot = 0; slot < vcalls.size(); ++slot) {
        bindVcall(slot, vcalls[slot]);
    }
    for (std::uint32_t index = 0; index < captures.size(); ++index) {
        g_captureSlots[index].offset = tables[captures[index].table].offset;
        bindVcall(g_firstCapture + index, captures[index]);
        ++g_stats.captureSlots;
    }
    for (std::uint32_t index = 0; index < gl.size(); ++index) {
        const std::uint32_t slot = static_cast<std::uint32_t>(vcalls.size()) + index;
        const GlPlan& plan = gl[index];
        SlotInfo& info = g_slots[slot];
        info.kind = plan.kind;
        info.name = plan.import.name;
        if (plan.kind == Kind::glew) {
            // A data import: the IAT entry holds the variable's address.
            g_glew.push_back(GlewVariable{static_cast<void**>(*plan.import.slot), slot});
            continue;
        }
        void* const original = *plan.import.slot;
        info.target = reinterpret_cast<std::uintptr_t>(original);
        if (!pe::WritePointer(plan.import.slot, g_block.Bind(slot, original))) {
            ++g_stats.failedSlots;
            continue;
        }
        ++g_stats.glSlots;
    }
    g_stats.glewVariables = static_cast<std::uint32_t>(g_glew.size());
    if (!g_glew.empty()) {
        // glewInit may already have run; it fills the variables again on a
        // second call, so the wrapper re-patches after each one.
        PatchGlewVariables();
        if (glewInitSlot != nullptr) {
            g_originalGlewInit = reinterpret_cast<GlewInitFn>(*glewInitSlot);
            if (!pe::WritePointer(glewInitSlot, reinterpret_cast<void*>(&GlewInitDetour))) {
                log::Write(log::Level::warning,
                           L"Census: glewInit import could not be wrapped; GLEW calls are "
                           L"counted only if the game initialised GLEW before the census");
            }
        }
    }
    g_installed.store(true, std::memory_order_release);
    return true;
}

bool Installed() {
    return g_installed.load(std::memory_order_acquire);
}

const std::vector<SlotInfo>& Slots() {
    return g_slots;
}

void Read(const std::uint32_t slot, thunks::Counts& counts) {
    g_block.Read(slot, counts);
}

std::vector<Caller> ReadCallers() {
    std::vector<Caller> callers;
    for (const CallerEntry& entry : g_callers) {
        if (entry.ready.load(std::memory_order_acquire) == 0) {
            continue;
        }
        callers.push_back(Caller{entry.slot, entry.phaseAndThread, entry.address,
                                 entry.count.load(std::memory_order_relaxed)});
    }
    return callers;
}

Stats ReadStats() {
    Stats stats = g_stats;
    stats.glewPatched = g_glewPatched.load(std::memory_order_relaxed);
    stats.glewInits = g_glewInits.load(std::memory_order_relaxed);
    stats.callerOverflow = g_callerOverflow.load(std::memory_order_relaxed);
    return stats;
}

namespace {
std::vector<thunks::Counts> g_baseline;
std::uintptr_t g_imageBase = 0;
}

void Mark() {
    if (!Installed()) return;
    g_baseline.resize(g_slots.size());
    for (std::uint32_t slot = 0; slot < g_slots.size(); ++slot) {
        g_block.Read(slot, g_baseline[slot]);
    }
    log::Write(log::Level::info, L"Census: counting from here.");
}

void SetImageBase(std::uintptr_t base) { g_imageBase = base; }

bool WriteReport(const std::wstring& directory) {
    if (!Installed() || directory.empty()) return false;
    const auto rva = [](std::uintptr_t address) -> unsigned long long {
        return address >= g_imageBase && address - g_imageBase < 0x10000000
                   ? static_cast<unsigned long long>(address - g_imageBase)
                   : static_cast<unsigned long long>(address);
    };
    FILE* file = nullptr;
    const std::wstring slotsPath = directory + L"\\census.csv";
    if (_wfopen_s(&file, slotsPath.c_str(), L"wb") != 0 || file == nullptr) return false;
    std::fputs("slot,kind,name,vtable_rva,offset,index,target_rva", file);
    for (int phase = 0; phase < kPhaseCount; ++phase) std::fprintf(file, ",main_%s", PhaseName(phase));
    for (int phase = 0; phase < kPhaseCount; ++phase) std::fprintf(file, ",other_%s", PhaseName(phase));
    std::fputc('\n', file);
    static constexpr const char* kKinds[] = {"vcall", "gl", "glew", "sdl"};
    for (std::uint32_t slot = 0; slot < g_slots.size(); ++slot) {
        thunks::Counts counts{};
        g_block.Read(slot, counts);
        if (slot < g_baseline.size()) {
            for (int phase = 0; phase < kPhaseCount; ++phase) {
                counts.main[phase] -= g_baseline[slot].main[phase];
                counts.other[phase] -= g_baseline[slot].other[phase];
            }
        }
        bool any = false;
        for (int phase = 0; phase < kPhaseCount; ++phase) {
            any = any || counts.main[phase] != 0 || counts.other[phase] != 0;
        }
        if (!any) continue;
        const SlotInfo& info = g_slots[slot];
        std::fprintf(file, "%u,%s,%s,0x%llX,0x%X,%u,0x%llX", slot,
                     kKinds[static_cast<int>(info.kind)], info.name.c_str(), rva(info.vtable),
                     info.offset, info.index, rva(info.target));
        for (int phase = 0; phase < kPhaseCount; ++phase) std::fprintf(file, ",%u", counts.main[phase]);
        for (int phase = 0; phase < kPhaseCount; ++phase) std::fprintf(file, ",%u", counts.other[phase]);
        std::fputc('\n', file);
    }
    std::fclose(file);

    const std::wstring callersPath = directory + L"\\census-callers.csv";
    if (_wfopen_s(&file, callersPath.c_str(), L"wb") != 0 || file == nullptr) return false;
    std::fputs("slot,name,phase,thread,return_rva,count\n", file);
    for (const Caller& caller : ReadCallers()) {
        const SlotInfo& info = g_slots[caller.slot];
        std::fprintf(file, "%u,%s,%s,%s,0x%llX,%llu\n", caller.slot, info.name.c_str(),
                     PhaseName(static_cast<int>(caller.phaseAndThread & 7U)),
                     (caller.phaseAndThread & 8U) != 0 ? "other" : "main", rva(caller.address),
                     static_cast<unsigned long long>(caller.count));
    }
    std::fclose(file);
    const Stats stats = ReadStats();
    log::Write(log::Level::info,
               L"Census: wrote census.csv and census-callers.csv; vtables " +
                   std::to_wstring(stats.vtables) + L" (excluded " +
                   std::to_wstring(stats.excludedVtables) + L"), vcall slots " +
                   std::to_wstring(stats.vcallSlots) + L" (skipped " +
                   std::to_wstring(stats.skippedSlots) + L", failed " +
                   std::to_wstring(stats.failedSlots) + L"), GL slots " +
                   std::to_wstring(stats.glSlots) + L", GLEW " +
                   std::to_wstring(stats.glewPatched) + L"/" +
                   std::to_wstring(stats.glewVariables) + L", caller overflow " +
                   std::to_wstring(stats.callerOverflow));
    return true;
}

volatile std::uint8_t* PhaseSink() {
    return Installed() ? &g_block.State().phase : &g_fallbackPhase;
}

volatile std::uint32_t* MainThreadSink() {
    return Installed() ? &g_block.State().mainThreadId : &g_fallbackMainThread;
}

} // namespace soma::census
