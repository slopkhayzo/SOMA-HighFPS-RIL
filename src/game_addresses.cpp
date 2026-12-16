#include "game_addresses.h"

#include "logger.h"
#include "signature_scan.h"

#include <Windows.h>

#include <array>
#include <cstring>
#include <span>
#include <string>

namespace soma::addresses {
namespace {

struct Entry {
    const char* name;
    const char* pattern;
};

// Built by research/tools2/make_patterns.py from the GOG build; each one is
// unique there and in Steam's Soma.exe and Soma_NoSteam.exe.
constexpr std::array<Entry, static_cast<std::size_t>(Name::count)> kEntries{{
    // GOG 0x2832A0, Steam 0x2894A0
    {"RendererSetup", "40 57 48 83 EC 20 48 8B 81 38 04 00 00 48 8B F9"},
    // GOG 0x227860, Steam 0x22DC10
    {"GuiPostSwap", "48 89 5C 24 08 57 48 83 EC 20 48 8B 81 88 00 00 00 48 8B F9 48 8B 18"},
    // GOG 0x380320, Steam 0x3880A0
    {"JobAddJob", "48 83 EC 28 48 85 D2 74 1C 4C 8B 49 18 48 8B 01"},
    // GOG 0x3802B0, Steam 0x388030
    {"JobKick", "40 53 48 83 EC 20 80 79 38 00 48 8B D9 74 38 48"},
    // GOG 0x3800D0, Steam 0x387E50
    {"JobWait", "40 56 48 83 EC 20 48 8B F1 48 83 C1 30 48 89 6C"},
    // GOG 0x380360, Steam 0x3880E0
    {"JobQueueConstructor",
     "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 41 54 41 55 48 8B EC 48 83 EC 70 45"},
    // GOG 0x271B80, Steam 0x277F60
    {"CameraFrustum", "40 55 56 41 54 48 8D 6C 24 90 48 81 EC 70 01 00"},
    // GOG 0x2719A0, Steam 0x277D80
    {"CameraBaseFrustum", "40 55 41 55 48 81 EC A8 00 00 00 80 B9 0C 07 00"},
    // GOG 0x271870, Steam 0x277C50
    {"CameraProjection", "40 53 48 83 EC 20 80 B9 09 07 00 00 00 48 8B D9 74 0F"},
    // GOG 0x338900, Steam 0x341C40
    {"SubMeshUpdate", "40 53 48 83 EC 70 48 8B D9 48 8B 89 C8 01 00 00"},
    // GOG 0x3388E0, Steam 0x341C20
    {"SubMeshPalette", "48 8B 81 C8 01 00 00 48 85 C0 74 08 48 8B 80 60"},
    // GOG 0x2047C8, Steam 0x20ABE8
    {"VisibilityMeshA", "48 8B 8B F0 01 00 00 44 8B 05 ?? ?? ?? ?? 48 8B"},
    // GOG 0x20266C, Steam 0x208A8C
    {"VisibilityMeshB", "48 8B 8F F0 01 00 00 44 8B 0D ?? ?? ?? ?? 66 0F"},
    // GOG 0x4036, Steam 0x3BF6
    {"VisibilityLuxLoop", "8B D3 48 8B CE E8 ?? ?? ?? ?? 44 39 70 1C 74 10"},
    // GOG 0xF6569, Steam 0xF9BC9
    {"VisibilityLuxTest", "4C 8B 5B 28 41 8B 83 D0 01 00 00 39 05 ?? ?? ?? ?? 74"},
    // GOG 0x2A4300, Steam 0x2AA070
    {"ContainerManagerUpdate", "48 89 5C 24 20 41 54 48 83 EC 20 48 8B 81 F8 00"},
    // GOG 0x2A6510, Steam 0x2ABD90
    {"ContainerMovedInsert", "48 83 EC 48 80 79 28 00 74 49 48 89 5C 24 40 48"},
    // GOG 0x3B1090, Steam 0x3B90C0
    {"WantUpdate",
     "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 8B F2 48 8B D9"},
    // GOG 0x3F2790, Steam 0x3FA600
    {"RendererReflection", "48 89 5C 24 08 57 48 83 EC 20 48 8B 81 38 04 00"},
}};

std::array<std::uintptr_t, kEntries.size()> g_resolved{};
std::array<bool, kEntries.size()> g_tried{};
SRWLOCK g_lock = SRWLOCK_INIT;

bool TextSection(std::uintptr_t& begin, std::size_t& size) {
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
        if (std::memcmp(section->Name, ".text", 6) == 0) {
            begin = base + section->VirtualAddress;
            size = section->Misc.VirtualSize;
            return true;
        }
    }
    return false;
}

} // namespace

std::uintptr_t Get(const Name name) noexcept {
    const auto index = static_cast<std::size_t>(name);
    if (index >= kEntries.size()) return 0;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_tried[index]) {
        g_tried[index] = true;
        std::uintptr_t begin = 0;
        std::size_t size = 0;
        const signature::ParseResult parsed = signature::Parse(kEntries[index].pattern);
        if (parsed.status == signature::ParseStatus::valid && TextSection(begin, size)) {
            const signature::MatchResult match = signature::FindUnique(
                std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(begin), size),
                parsed.pattern);
            if (match.status == signature::MatchStatus::unique) {
                g_resolved[index] = begin + match.offset;
            } else {
                const char* what = match.status == signature::MatchStatus::noMatch
                                       ? "not found"
                                       : "found more than once";
                log::Write(log::Level::error,
                           L"Game addresses: " +
                               std::wstring(kEntries[index].name,
                                            kEntries[index].name + std::strlen(kEntries[index].name)) +
                               L" " + std::wstring(what, what + std::strlen(what)) +
                               L" in this Soma.exe");
            }
        }
    }
    const std::uintptr_t resolved = g_resolved[index];
    ReleaseSRWLockExclusive(&g_lock);
    return resolved;
}

const char* NameText(const Name name) noexcept {
    const auto index = static_cast<std::size_t>(name);
    return index < kEntries.size() ? kEntries[index].name : "?";
}

} // namespace soma::addresses
