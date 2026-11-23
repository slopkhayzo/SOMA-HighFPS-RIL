#include "rtti.h"

#include <cstring>
#include <unordered_map>
#include <unordered_set>

namespace soma::rtti {
namespace {

constexpr std::uint32_t kMaxSlots = 1024;
constexpr std::uint32_t kMaxBases = 128;

struct CompleteObjectLocator {
    std::uint32_t signature;
    std::uint32_t offset;
    std::uint32_t constructorOffset;
    std::uint32_t typeDescriptor;  // image-relative
    std::uint32_t classDescriptor; // image-relative
    std::uint32_t self;            // image-relative
};

struct ClassHierarchyDescriptor {
    std::uint32_t signature;
    std::uint32_t attributes;
    std::uint32_t baseCount;
    std::uint32_t baseArray; // image-relative array of image-relative descriptors
};

// TypeDescriptor: vtable pointer, spare pointer, then the decorated name.
constexpr std::size_t kTypeNameOffset = 16;

bool RvaInImage(const pe::Image& image, const std::uint32_t rva, const std::size_t length) {
    return rva != 0 && rva < image.size && length <= image.size - rva;
}

const char* TypeName(const pe::Image& image, const std::uint32_t typeDescriptor) {
    if (!RvaInImage(image, typeDescriptor, kTypeNameOffset + 4)) {
        return nullptr;
    }
    const char* name = reinterpret_cast<const char*>(image.base + typeDescriptor + kTypeNameOffset);
    if (std::strncmp(name, ".?A", 3) != 0) {
        return nullptr;
    }
    // Names are short; refuse anything that runs off the image.
    for (std::size_t index = 0; index < 512; ++index) {
        if (typeDescriptor + kTypeNameOffset + index >= image.size) {
            return nullptr;
        }
        if (name[index] == '\0') {
            return name;
        }
    }
    return nullptr;
}

std::vector<std::string> Bases(const pe::Image& image, const std::uint32_t classDescriptor) {
    std::vector<std::string> bases;
    if (!RvaInImage(image, classDescriptor, sizeof(ClassHierarchyDescriptor))) {
        return bases;
    }
    const auto& hierarchy =
        *reinterpret_cast<const ClassHierarchyDescriptor*>(image.base + classDescriptor);
    if (hierarchy.baseCount > kMaxBases ||
        !RvaInImage(image, hierarchy.baseArray, hierarchy.baseCount * sizeof(std::uint32_t))) {
        return bases;
    }
    const auto* array = reinterpret_cast<const std::uint32_t*>(image.base + hierarchy.baseArray);
    // Entry 0 is the class itself.
    for (std::uint32_t index = 1; index < hierarchy.baseCount; ++index) {
        if (!RvaInImage(image, array[index], sizeof(std::uint32_t))) {
            continue;
        }
        const std::uint32_t type = *reinterpret_cast<const std::uint32_t*>(image.base + array[index]);
        if (const char* name = TypeName(image, type)) {
            bases.push_back(Demangle(name));
        }
    }
    return bases;
}

} // namespace

std::string Demangle(const char* decorated) {
    std::string text(decorated);
    if (text.rfind(".?AV", 0) != 0 && text.rfind(".?AU", 0) != 0) {
        return text;
    }
    text.erase(0, 4);
    if (text.rfind("?$", 0) == 0) {
        return text; // template: keep the decorated form
    }
    if (text.size() >= 2 && text.compare(text.size() - 2, 2, "@@") == 0) {
        text.resize(text.size() - 2);
    }
    std::vector<std::string> parts;
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t at = text.find('@', start);
        const std::size_t end = at == std::string::npos ? text.size() : at;
        if (end > start) {
            parts.push_back(text.substr(start, end - start));
        }
        if (at == std::string::npos) {
            break;
        }
        start = at + 1;
    }
    std::string name;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
        if (!name.empty()) {
            name += "::";
        }
        name += *it;
    }
    return name;
}

bool DerivesFrom(const VTable& table, const char* name) {
    if (table.name == name) {
        return true;
    }
    for (const std::string& base : table.bases) {
        if (base == name) {
            return true;
        }
    }
    return false;
}

std::vector<VTable> Scan(const pe::Image& image) {
    std::vector<VTable> tables;
    const pe::Section* rdata = pe::FindSection(image, ".rdata");
    if (rdata == nullptr) {
        return tables;
    }
    const std::uintptr_t begin = rdata->begin;
    const std::uintptr_t end = rdata->begin + rdata->size;

    std::unordered_set<std::uint32_t> locators;
    for (std::uintptr_t address = begin; address + sizeof(CompleteObjectLocator) <= end;
         address += 4) {
        const auto& locator = *reinterpret_cast<const CompleteObjectLocator*>(address);
        const auto rva = static_cast<std::uint32_t>(address - image.base);
        if (locator.signature == 1 && locator.self == rva &&
            TypeName(image, locator.typeDescriptor) != nullptr) {
            locators.insert(rva);
        }
    }

    std::unordered_map<std::uint32_t, std::vector<std::string>> hierarchies;
    for (std::uintptr_t address = (begin + 7) & ~std::uintptr_t{7}; address + 16 <= end;
         address += 8) {
        const std::uintptr_t value = *reinterpret_cast<const std::uintptr_t*>(address);
        if (value < image.base || value >= image.base + image.size) {
            continue;
        }
        const auto locatorRva = static_cast<std::uint32_t>(value - image.base);
        if (locators.count(locatorRva) == 0) {
            continue;
        }
        const auto& locator =
            *reinterpret_cast<const CompleteObjectLocator*>(image.base + locatorRva);
        VTable table;
        table.address = address + 8;
        table.offset = locator.offset;
        table.name = Demangle(TypeName(image, locator.typeDescriptor));
        auto found = hierarchies.find(locator.classDescriptor);
        if (found == hierarchies.end()) {
            found = hierarchies.emplace(locator.classDescriptor,
                                        Bases(image, locator.classDescriptor)).first;
        }
        table.bases = found->second;
        while (table.slots < kMaxSlots && table.address + (table.slots + 1) * 8 <= end) {
            const std::uintptr_t entry =
                *reinterpret_cast<const std::uintptr_t*>(table.address + table.slots * 8);
            if (!pe::PlausibleEntry(image, entry)) {
                break;
            }
            ++table.slots;
        }
        if (table.slots != 0) {
            tables.push_back(std::move(table));
        }
    }
    return tables;
}

} // namespace soma::rtti
