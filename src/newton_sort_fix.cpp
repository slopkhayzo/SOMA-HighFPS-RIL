#include "newton_sort_fix.h"

#include "near_memory.h"
#include "signature_scan.h"

#include <atomic>
#include <cstring>
#include <span>

namespace soma::newtonfix {
namespace {

// mov rcx,[rbx+90h]; call sort; cmp dword [rdi+1AA0h],1; jbe +0Ah;
// mov dword [rdi+2264h],0 (Newton's own lock)
constexpr const char* kCallSite =
    "48 8B 8B 90 00 00 00 E8 ?? ?? ?? ?? 83 BF A0 1A 00 00 01 76 0A C7 87 64 22 00 00 00 00 00 00";
constexpr std::size_t kCallOffset = 7;
// The sort: sub rsp,8; mov r8,[rcx+18h]; movsx rdx,byte [rcx+28h]; mov r9,rcx
constexpr std::uint8_t kSortPrologue[] = {0x48, 0x83, 0xEC, 0x08, 0x4C, 0x8B, 0x41, 0x18,
                                          0x48, 0x0F, 0xBE, 0x51, 0x28, 0x4C, 0x8B, 0xC9};
constexpr std::size_t kSortedFlag = 0x29;

using SortFn = float (*)(void* axis);
SortFn g_sort = nullptr;
SRWLOCK g_lock = SRWLOCK_INIT;
std::atomic<std::uint64_t> g_sorts{0};
std::atomic<std::uint64_t> g_averted{0};

void SortOnce(void* const axis) {
    AcquireSRWLockExclusive(&g_lock);
    if (*(static_cast<const volatile std::uint8_t*>(axis) + kSortedFlag) == 0) {
        (void)g_sort(axis);
        g_sorts.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_averted.fetch_add(1, std::memory_order_relaxed);
    }
    ReleaseSRWLockExclusive(&g_lock);
}

bool TextSection(const HMODULE module, std::span<const std::uint8_t>& text) {
    const auto base = reinterpret_cast<std::uintptr_t>(module);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
        if (std::memcmp(section->Name, ".text", 6) == 0) {
            text = {reinterpret_cast<const std::uint8_t*>(base + section->VirtualAddress),
                    section->Misc.VirtualSize};
            return true;
        }
    }
    return false;
}

} // namespace

bool Install(const HMODULE newton, std::wstring& error) {
    std::span<const std::uint8_t> text;
    if (newton == nullptr || !TextSection(newton, text)) {
        error = L"newton.dll has no code section to check";
        return false;
    }
    const signature::ParseResult parsed = signature::Parse(kCallSite);
    if (parsed.status != signature::ParseStatus::valid) {
        error = L"bad pattern";
        return false;
    }
    const signature::MatchResult match = signature::FindUnique(text, parsed.pattern);
    if (match.status != signature::MatchStatus::unique) {
        error = L"the ray cast's sort call was not found (different newton.dll)";
        return false;
    }
    auto* const call = const_cast<std::uint8_t*>(text.data()) + match.offset + kCallOffset;
    std::int32_t displacement = 0;
    std::memcpy(&displacement, call + 1, sizeof(displacement));
    const std::uint8_t* const sort = call + 5 + displacement;
    if (sort < text.data() || sort + sizeof(kSortPrologue) > text.data() + text.size() ||
        std::memcmp(sort, kSortPrologue, sizeof(kSortPrologue)) != 0) {
        error = L"the ray cast's sort is not the expected function";
        return false;
    }

    // jmp qword ptr [rip+0]; dq SortOnce
    std::uint8_t* const stub = AllocateNear(reinterpret_cast<std::uintptr_t>(newton), 64);
    if (stub == nullptr) {
        error = L"no memory near newton.dll for the stub";
        return false;
    }
    const std::uint8_t jump[] = {0xFF, 0x25, 0, 0, 0, 0};
    void (*const target)(void*) = &SortOnce;
    std::memcpy(stub, jump, sizeof(jump));
    std::memcpy(stub + sizeof(jump), &target, sizeof(target));
    const std::int64_t reach = stub - (call + 5);
    DWORD protection = 0;
    if (reach < INT32_MIN || reach > INT32_MAX ||
        !VirtualProtect(stub, 64, PAGE_EXECUTE_READ, &protection)) {
        error = L"the stub cannot be used";
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    g_sort = reinterpret_cast<SortFn>(const_cast<std::uint8_t*>(sort));
    if (!VirtualProtect(call, 5, PAGE_EXECUTE_READWRITE, &protection)) {
        error = L"newton.dll's code cannot be changed";
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    const auto redirected = static_cast<std::int32_t>(reach);
    std::memcpy(call + 1, &redirected, sizeof(redirected));
    DWORD ignored = 0;
    (void)VirtualProtect(call, 5, protection, &ignored);
    (void)FlushInstructionCache(GetCurrentProcess(), call, 5);
    (void)FlushInstructionCache(GetCurrentProcess(), stub, 64);
    return true;
}

Stats Read() noexcept {
    return {g_sorts.load(std::memory_order_relaxed), g_averted.load(std::memory_order_relaxed)};
}

} // namespace soma::newtonfix
