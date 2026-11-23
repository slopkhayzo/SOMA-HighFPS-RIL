#pragma once

#include "pe_image.h"

#include <cstdint>
#include <string>
#include <vector>

// MSVC x64 RTTI: every polymorphic class has, per base subobject, a vtable
// preceded by a pointer to its RTTICompleteObjectLocator (signature 1,
// image-relative type, hierarchy and self references).
namespace soma::rtti {

struct VTable {
    std::uintptr_t address = 0; // first slot
    std::uint32_t slots = 0;
    std::uint32_t offset = 0;   // subobject offset inside the complete object
    std::string name;           // ns::Class (templates keep their decorated form)
    std::vector<std::string> bases;
};

// Slots are counted while they hold plausible function entries in an
// executable section of the same image.
[[nodiscard]] std::vector<VTable> Scan(const pe::Image& image);
[[nodiscard]] std::string Demangle(const char* decorated);
[[nodiscard]] bool DerivesFrom(const VTable& table, const char* name);

} // namespace soma::rtti
