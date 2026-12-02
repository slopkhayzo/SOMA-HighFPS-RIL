#include "visibility_patch.h"

#include "game_addresses.h"

#include <Windows.h>

#include <array>
#include <cstring>
#include <utility>

namespace soma::visibility {
namespace {

// Soma.exe (GOG): the four simulation-side checks (see the header).
constexpr std::array<Site, 4> kSites{{
    {0x2047D9, Kind::registerCounter, 6}, // cmp [rax+1Ch],r8d;  je 0x204815
    {0x202683, Kind::registerCounter, 6}, // cmp [rax+1Ch],r9d;  je 0x2026AB
    {0x004040, Kind::registerCounter, 6}, // cmp [rax+1Ch],r14d; je 0x4056
    {0x0F6574, Kind::memoryCounter, 8},   // cmp [counter],eax;  je 0xF6591
}};
constexpr std::array<std::array<std::uint8_t, 8>, 4> kOriginal{{
    {0x44, 0x39, 0x40, 0x1C, 0x74, 0x36},
    {0x44, 0x39, 0x48, 0x1C, 0x74, 0x22},
    {0x44, 0x39, 0x70, 0x1C, 0x74, 0x10},
    {0x39, 0x05, 0x96, 0xC1, 0x69, 0x00, 0x74, 0x15},
}};

void Emit(std::vector<std::uint8_t>& out, std::initializer_list<std::uint8_t> bytes) {
    out.insert(out.end(), bytes.begin(), bytes.end());
}

// jmp qword ptr [rip+0]; dq target
void EmitJumpAbsolute(std::vector<std::uint8_t>& out, const std::uintptr_t target) {
    Emit(out, {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00});
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::uint8_t>(target >> shift));
    }
}

// Space near `base` for stubs (rel32 reach from the sites).
std::uint8_t* AllocateNear(const std::uintptr_t base, const std::size_t size) {
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    const std::uintptr_t granularity = info.dwAllocationGranularity;
    constexpr std::uintptr_t kReach = 0x70000000; // well inside +-2 GB
    for (std::uintptr_t distance = granularity; distance < kReach; distance += granularity) {
        for (const int direction : {-1, 1}) {
            const std::uintptr_t candidate =
                direction < 0 ? (base > distance ? base - distance : 0) : base + distance;
            if (candidate == 0) continue;
            const std::uintptr_t aligned = candidate & ~(granularity - 1);
            void* const memory =
                VirtualAlloc(reinterpret_cast<void*>(aligned), size, MEM_RESERVE | MEM_COMMIT,
                             PAGE_READWRITE);
            if (memory != nullptr) return static_cast<std::uint8_t*>(memory);
        }
    }
    return nullptr;
}

} // namespace

std::vector<std::uint8_t> BuildStub(const Kind kind, const std::uint8_t* const original,
                                    const std::size_t size, const std::uintptr_t site,
                                    const std::uintptr_t counter) {
    std::vector<std::uint8_t> out;
    const std::uintptr_t back = site + size;
    if (kind == Kind::registerCounter) {
        // 44 39 /r disp8 (cmp [base+disp8], r32 with REX.R), 74 rel8
        if (size != 6 || original[0] != 0x44 || original[1] != 0x39 || original[4] != 0x74 ||
            (original[2] & 0xC0) != 0x40 || (original[2] & 0x07) == 0x04 ||
            (original[2] & 0x07) == 0x05) {
            return {};
        }
        const std::uint8_t modrm = original[2];
        const std::uint8_t disp = original[3];
        const std::uint8_t reg = static_cast<std::uint8_t>((modrm >> 3) & 7);
        const std::uintptr_t visible =
            back + static_cast<std::intptr_t>(static_cast<std::int8_t>(original[5]));
        // cmp [m],rX; je visible          (mark == counter)
        Emit(out, {0x44, 0x39, modrm, disp, 0x74, 0x00});
        const std::size_t je1 = out.size() - 1;
        // push rX; sub rXd,[m]; cmp rXd,1; pop rX; je visible  (counter - mark == 1)
        Emit(out, {0x41, static_cast<std::uint8_t>(0x50 + reg)});
        Emit(out, {0x44, 0x2B, modrm, disp});
        Emit(out, {0x41, 0x83, static_cast<std::uint8_t>(0xF8 + reg), 0x01});
        Emit(out, {0x41, static_cast<std::uint8_t>(0x58 + reg)});
        Emit(out, {0x74, 0x00});
        const std::size_t je2 = out.size() - 1;
        EmitJumpAbsolute(out, back);
        const std::size_t target = out.size();
        out[je1] = static_cast<std::uint8_t>(target - (je1 + 1));
        out[je2] = static_cast<std::uint8_t>(target - (je2 + 1));
        EmitJumpAbsolute(out, visible);
        return out;
    }
    // 39 05 disp32 (cmp [rip+disp32], eax), 74 rel8
    if (size != 8 || original[0] != 0x39 || original[1] != 0x05 || original[6] != 0x74) {
        return {};
    }
    std::int32_t disp32 = 0;
    std::memcpy(&disp32, original + 2, sizeof(disp32));
    if (site + 6 + static_cast<std::intptr_t>(disp32) != counter) return {};
    const std::uintptr_t visible =
        back + static_cast<std::intptr_t>(static_cast<std::int8_t>(original[7]));
    // push rcx; mov rcx,counter; mov ecx,[rcx]; cmp ecx,eax; je hit;
    // dec ecx; cmp ecx,eax; je hit; pop rcx; jmp back; hit: pop rcx; jmp visible
    Emit(out, {0x51, 0x48, 0xB9});
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::uint8_t>(counter >> shift));
    }
    Emit(out, {0x8B, 0x09, 0x39, 0xC1, 0x74, 0x00});
    const std::size_t je1 = out.size() - 1;
    Emit(out, {0xFF, 0xC9, 0x39, 0xC1, 0x74, 0x00});
    const std::size_t je2 = out.size() - 1;
    Emit(out, {0x59});
    EmitJumpAbsolute(out, back);
    const std::size_t hit = out.size();
    out[je1] = static_cast<std::uint8_t>(hit - (je1 + 1));
    out[je2] = static_cast<std::uint8_t>(hit - (je2 + 1));
    Emit(out, {0x59});
    EmitJumpAbsolute(out, visible);
    return out;
}

bool PatchSites(const std::uintptr_t base, const Site* const sites, const std::size_t count,
                const std::uintptr_t counter, std::wstring& error) {
    constexpr std::size_t kStubSlot = 96;
    std::uint8_t* const stubs = AllocateNear(base, count * kStubSlot);
    if (stubs == nullptr) {
        error = L"no memory near the image for the stubs";
        return false;
    }
    std::vector<std::vector<std::uint8_t>> built;
    for (std::size_t index = 0; index < count; ++index) {
        const std::uintptr_t site = base + sites[index].rva;
        std::vector<std::uint8_t> stub =
            BuildStub(sites[index].kind, reinterpret_cast<const std::uint8_t*>(site),
                      sites[index].size, site, counter);
        if (stub.empty() || stub.size() > kStubSlot) {
            error = L"a visibility check does not have the expected shape";
            VirtualFree(stubs, 0, MEM_RELEASE);
            return false;
        }
        const auto stubAddress = reinterpret_cast<std::uintptr_t>(stubs + index * kStubSlot);
        const std::int64_t rel = static_cast<std::int64_t>(stubAddress) -
                                 static_cast<std::int64_t>(site + 5);
        if (rel < INT32_MIN || rel > INT32_MAX) {
            error = L"the stubs are out of jump reach";
            VirtualFree(stubs, 0, MEM_RELEASE);
            return false;
        }
        std::memcpy(stubs + index * kStubSlot, stub.data(), stub.size());
        built.push_back(std::move(stub));
    }
    DWORD old = 0;
    if (!VirtualProtect(stubs, count * kStubSlot, PAGE_EXECUTE_READ, &old)) {
        error = L"cannot make the stubs executable";
        VirtualFree(stubs, 0, MEM_RELEASE);
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), stubs, count * kStubSlot);
    for (std::size_t index = 0; index < count; ++index) {
        auto* const site = reinterpret_cast<std::uint8_t*>(base + sites[index].rva);
        const auto stubAddress = reinterpret_cast<std::uintptr_t>(stubs + index * kStubSlot);
        const auto rel = static_cast<std::int32_t>(static_cast<std::int64_t>(stubAddress) -
                                                   static_cast<std::int64_t>(
                                                       reinterpret_cast<std::uintptr_t>(site) + 5));
        std::array<std::uint8_t, 8> bytes{};
        bytes.fill(0x90);
        bytes[0] = 0xE9;
        std::memcpy(bytes.data() + 1, &rel, sizeof(rel));
        if (!VirtualProtect(site, sites[index].size, PAGE_EXECUTE_READWRITE, &old)) {
            error = L"cannot unprotect a visibility check";
            return false;
        }
        std::memcpy(site, bytes.data(), sites[index].size);
        VirtualProtect(site, sites[index].size, old, &old);
        FlushInstructionCache(GetCurrentProcess(), site, sites[index].size);
    }
    return true;
}

bool Install(std::wstring& error) {
    const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
    // Each site is found by its pattern (game_addresses) plus its offset in it.
    constexpr std::array<std::pair<addresses::Name, std::uintptr_t>, 4> kFound{{
        {addresses::Name::visibilityMeshA, 0x11},
        {addresses::Name::visibilityMeshB, 0x17},
        {addresses::Name::visibilityLuxLoop, 0xA},
        {addresses::Name::visibilityLuxTest, 0xB},
    }};
    std::array<Site, 4> sites = kSites;
    for (std::size_t index = 0; index < sites.size(); ++index) {
        const std::uintptr_t start = addresses::Get(kFound[index].first);
        if (start == 0) {
            error = L"a visibility check was not found in this Soma.exe";
            return false;
        }
        sites[index].rva = start + kFound[index].second - base;
        // The memory-counter site's disp32 (bytes 2-5) differs between builds.
        for (std::size_t byte = 0; byte < sites[index].size; ++byte) {
            if (sites[index].kind == Kind::memoryCounter && byte >= 2 && byte < 6) continue;
            if (reinterpret_cast<const std::uint8_t*>(base + sites[index].rva)[byte] !=
                kOriginal[index][byte]) {
                error = L"a visibility check does not match";
                return false;
            }
        }
    }
    // The frame counter: the address the Lux test compares with.
    const std::uintptr_t luxTest = base + sites[3].rva;
    std::int32_t displacement = 0;
    std::memcpy(&displacement, reinterpret_cast<const void*>(luxTest + 2), sizeof(displacement));
    const std::uintptr_t counter = luxTest + 6 + static_cast<std::intptr_t>(displacement);
    return PatchSites(base, sites.data(), sites.size(), counter, error);
}

} // namespace soma::visibility
