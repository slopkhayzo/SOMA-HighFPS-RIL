#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// Read-only views of a loaded PE32+ module: sections, .pdata, imports.
namespace soma::pe {

struct Section {
    char name[9]{};
    std::uintptr_t begin = 0; // absolute address
    std::size_t size = 0;     // virtual size
    std::uint32_t characteristics = 0;
};

struct Image {
    std::uintptr_t base = 0;
    std::size_t size = 0;
    std::vector<Section> sections;
    const RUNTIME_FUNCTION* functions = nullptr;
    std::uint32_t functionCount = 0;
};

struct Import {
    std::string dll;  // as written in the import descriptor
    std::string name; // by-name imports only
    void** slot = nullptr; // IAT entry
};

[[nodiscard]] bool Load(std::uintptr_t base, Image& image);
[[nodiscard]] const Section* FindSection(const Image& image, const char* name);
[[nodiscard]] bool InExecutableSection(const Image& image, std::uintptr_t address);
[[nodiscard]] bool InImage(const Image& image, std::uintptr_t address);
// False when `address` lies inside a .pdata function without being its start
// (a return address or a case label, not an entry point). Leaf functions have
// no .pdata entry and are accepted.
[[nodiscard]] bool PlausibleEntry(const Image& image, std::uintptr_t address);
[[nodiscard]] std::vector<Import> Imports(const Image& image);

// Replaces a pointer that may live on a read-only page (IAT entry, vtable slot).
[[nodiscard]] bool WritePointer(void** slot, void* value);

// The process's first thread (earliest creation time): the thread that runs
// WinMain and, in HPL3, the engine loop.
[[nodiscard]] DWORD PrimaryThreadId();

} // namespace soma::pe
