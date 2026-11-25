// Runs stand-ins for the patched visibility checks, unpatched and patched:
// each is a small function of the same instruction shape as the game's site.
#include "visibility_patch.h"

#include <Windows.h>

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Expect(const bool condition, const std::string& message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        ++g_failures;
    }
}

using CheckFn = int (*)(const void* renderable, std::uint32_t counter);

struct Renderable {
    std::uint8_t padding[0x1C]{};
    std::uint32_t mark = 0;
};

// Executable copy of `code` with room after it; returns its address.
std::uint8_t* MakeCode(const std::vector<std::uint8_t>& code) {
    auto* const memory = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    std::memcpy(memory, code.data(), code.size());
    return memory;
}

int Run(std::uint8_t* code, const std::uint32_t mark, const std::uint32_t counter,
        std::uint32_t* memoryCounter) {
    Renderable renderable{};
    renderable.mark = mark;
    if (memoryCounter != nullptr) *memoryCounter = counter;
    return reinterpret_cast<CheckFn>(code)(&renderable, counter);
}

struct Case {
    std::uint32_t counter;
    std::uint32_t mark;
    int unpatched;
    int patched;
};

const Case kCases[] = {
    {100, 100, 1, 1}, {100, 99, 0, 1}, {100, 98, 0, 0}, {100, 101, 0, 0},
    {0, 0xFFFFFFFFU, 0, 1}, {0, 0, 1, 1}, {7, 0, 0, 0},
};

// cmp [rax+1Ch], rXd; je visible: rX loaded from edx.
void TestRegisterCounter(const char* name, std::initializer_list<std::uint8_t> load,
                         const std::uint8_t modrm, const bool saveR14) {
    std::vector<std::uint8_t> code;
    if (saveR14) code.insert(code.end(), {0x41, 0x56}); // push r14
    code.insert(code.end(), {0x48, 0x89, 0xC8});         // mov rax, rcx
    code.insert(code.end(), load);                       // mov rXd, edx
    const std::size_t site = code.size();
    code.insert(code.end(), {0x44, 0x39, modrm, 0x1C}); // cmp [rax+1Ch], rXd
    const std::size_t je = code.size();
    code.insert(code.end(), {0x74, 0x00});              // je visible
    code.insert(code.end(), {0x31, 0xC0});              // xor eax, eax
    if (saveR14) code.insert(code.end(), {0x41, 0x5E}); // pop r14
    code.push_back(0xC3);
    code[je + 1] = static_cast<std::uint8_t>(code.size() - (je + 2));
    code.insert(code.end(), {0xB8, 0x01, 0x00, 0x00, 0x00}); // mov eax, 1
    if (saveR14) code.insert(code.end(), {0x41, 0x5E});
    code.push_back(0xC3);

    std::uint8_t* const unpatched = MakeCode(code);
    std::uint8_t* const patched = MakeCode(code);
    const soma::visibility::Site sites[] = {
        {site, soma::visibility::Kind::registerCounter, 6}};
    std::wstring error;
    Expect(soma::visibility::PatchSites(reinterpret_cast<std::uintptr_t>(patched), sites, 1, 0,
                                        error),
           std::string(name) + ": patch");
    for (const Case& test : kCases) {
        const std::string label = std::string(name) + " counter " + std::to_string(test.counter) +
                                  " mark " + std::to_string(test.mark);
        Expect(Run(unpatched, test.mark, test.counter, nullptr) == test.unpatched,
               label + " (unpatched)");
        Expect(Run(patched, test.mark, test.counter, nullptr) == test.patched,
               label + " (patched)");
    }
}

// mov eax,[rcx+1Ch]; cmp [rip+counter], eax; je visible
void TestMemoryCounter() {
    std::vector<std::uint8_t> code = {0x8B, 0x41, 0x1C}; // mov eax, [rcx+1Ch]
    const std::size_t site = code.size();
    code.insert(code.end(), {0x39, 0x05, 0, 0, 0, 0}); // cmp [rip+disp32], eax
    const std::size_t je = code.size();
    code.insert(code.end(), {0x74, 0x00, 0x31, 0xC0, 0xC3});
    code[je + 1] = static_cast<std::uint8_t>(code.size() - (je + 2));
    code.insert(code.end(), {0xB8, 0x01, 0x00, 0x00, 0x00, 0xC3});
    constexpr std::size_t kCounterOffset = 256;
    const auto disp = static_cast<std::int32_t>(kCounterOffset - (site + 6));
    std::memcpy(code.data() + site + 2, &disp, sizeof(disp));

    std::uint8_t* const unpatched = MakeCode(code);
    std::uint8_t* const patched = MakeCode(code);
    const soma::visibility::Site sites[] = {{site, soma::visibility::Kind::memoryCounter, 8}};
    std::wstring error;
    Expect(soma::visibility::PatchSites(reinterpret_cast<std::uintptr_t>(patched), sites, 1,
                                        reinterpret_cast<std::uintptr_t>(patched) +
                                            kCounterOffset,
                                        error),
           "memory counter: patch");
    for (const Case& test : kCases) {
        const std::string label = "memory counter " + std::to_string(test.counter) + " mark " +
                                  std::to_string(test.mark);
        Expect(Run(unpatched, test.mark, test.counter,
                   reinterpret_cast<std::uint32_t*>(unpatched + kCounterOffset)) ==
                   test.unpatched,
               label + " (unpatched)");
        Expect(Run(patched, test.mark, test.counter,
                   reinterpret_cast<std::uint32_t*>(patched + kCounterOffset)) == test.patched,
               label + " (patched)");
    }
}

void TestShapeRejected() {
    const std::uint8_t wrong[6] = {0x44, 0x39, 0x44, 0x24, 0x74, 0x10}; // SIB form
    Expect(soma::visibility::BuildStub(soma::visibility::Kind::registerCounter, wrong, 6, 0x1000,
                                       0)
               .empty(),
           "a SIB operand is refused");
}

} // namespace

int main() {
    TestRegisterCounter("r8d", {0x41, 0x89, 0xD0}, 0x40, false);  // mov r8d, edx
    TestRegisterCounter("r9d", {0x41, 0x89, 0xD1}, 0x48, false);  // mov r9d, edx
    TestRegisterCounter("r14d", {0x41, 0x89, 0xD6}, 0x70, true);  // mov r14d, edx
    TestMemoryCounter();
    TestShapeRejected();
    if (g_failures == 0) std::cout << "visibility_patch tests passed\n";
    return g_failures == 0 ? 0 : 1;
}
