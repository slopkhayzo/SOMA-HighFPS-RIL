#include "pe_image.h"

#include <TlHelp32.h>

#include <cstring>

namespace soma::pe {
namespace {

const IMAGE_NT_HEADERS64* Headers(const std::uintptr_t base) {
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        return nullptr;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return nullptr;
    }
    return nt;
}

} // namespace

bool Load(const std::uintptr_t base, Image& image) {
    const IMAGE_NT_HEADERS64* nt = Headers(base);
    if (nt == nullptr) {
        return false;
    }
    image = Image{};
    image.base = base;
    image.size = nt->OptionalHeader.SizeOfImage;
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (WORD index = 0; index < nt->FileHeader.NumberOfSections; ++index, ++section) {
        Section entry;
        std::memcpy(entry.name, section->Name, 8);
        entry.begin = base + section->VirtualAddress;
        entry.size = section->Misc.VirtualSize;
        entry.characteristics = section->Characteristics;
        image.sections.push_back(entry);
    }
    if (nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
        const IMAGE_DATA_DIRECTORY& directory =
            nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
        if (directory.VirtualAddress != 0 && directory.Size >= sizeof(RUNTIME_FUNCTION)) {
            image.functions =
                reinterpret_cast<const RUNTIME_FUNCTION*>(base + directory.VirtualAddress);
            image.functionCount =
                static_cast<std::uint32_t>(directory.Size / sizeof(RUNTIME_FUNCTION));
        }
    }
    return true;
}

const Section* FindSection(const Image& image, const char* name) {
    for (const Section& section : image.sections) {
        if (std::strncmp(section.name, name, 8) == 0) {
            return &section;
        }
    }
    return nullptr;
}

bool InExecutableSection(const Image& image, const std::uintptr_t address) {
    for (const Section& section : image.sections) {
        if ((section.characteristics & IMAGE_SCN_MEM_EXECUTE) != 0 && address >= section.begin &&
            address < section.begin + section.size) {
            return true;
        }
    }
    return false;
}

bool InImage(const Image& image, const std::uintptr_t address) {
    return address >= image.base && address < image.base + image.size;
}

bool PlausibleEntry(const Image& image, const std::uintptr_t address) {
    if (!InExecutableSection(image, address)) {
        return false;
    }
    const auto rva = static_cast<std::uint32_t>(address - image.base);
    std::uint32_t low = 0;
    std::uint32_t high = image.functionCount;
    while (low < high) {
        const std::uint32_t middle = (low + high) / 2;
        if (image.functions[middle].EndAddress <= rva) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    if (low < image.functionCount && rva >= image.functions[low].BeginAddress &&
        rva < image.functions[low].EndAddress) {
        return rva == image.functions[low].BeginAddress;
    }
    return true;
}

std::vector<Import> Imports(const Image& image) {
    std::vector<Import> imports;
    const IMAGE_NT_HEADERS64* nt = Headers(image.base);
    if (nt == nullptr || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT) {
        return imports;
    }
    const IMAGE_DATA_DIRECTORY& directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0) {
        return imports;
    }
    const auto* descriptor =
        reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(image.base + directory.VirtualAddress);
    for (; descriptor->Name != 0; ++descriptor) {
        const char* dll = reinterpret_cast<const char*>(image.base + descriptor->Name);
        const DWORD lookupRva = descriptor->OriginalFirstThunk != 0
                                    ? descriptor->OriginalFirstThunk
                                    : descriptor->FirstThunk;
        const auto* lookup = reinterpret_cast<const IMAGE_THUNK_DATA64*>(image.base + lookupRva);
        auto** slot = reinterpret_cast<void**>(image.base + descriptor->FirstThunk);
        for (; lookup->u1.AddressOfData != 0; ++lookup, ++slot) {
            if (IMAGE_SNAP_BY_ORDINAL64(lookup->u1.Ordinal)) {
                continue;
            }
            const auto* byName = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(
                image.base + static_cast<std::uintptr_t>(lookup->u1.AddressOfData));
            imports.push_back(Import{dll, byName->Name, slot});
        }
    }
    return imports;
}

bool WritePointer(void** slot, void* value) {
    DWORD previous = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &previous)) {
        return false;
    }
    // Aligned pointer stores are atomic: concurrent callers see old or new.
    *reinterpret_cast<void* volatile*>(slot) = value;
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), previous, &ignored);
    return true;
}

DWORD PrimaryThreadId() {
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return 0;
    }
    const DWORD process = GetCurrentProcessId();
    DWORD best = 0;
    ULONGLONG bestTime = ~0ull;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(snapshot, &entry); more; more = Thread32Next(snapshot, &entry)) {
        if (entry.th32OwnerProcessID != process) {
            continue;
        }
        const HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (thread == nullptr) {
            continue;
        }
        FILETIME created{};
        FILETIME exited{};
        FILETIME kernel{};
        FILETIME user{};
        if (GetThreadTimes(thread, &created, &exited, &kernel, &user)) {
            const ULONGLONG time =
                (static_cast<ULONGLONG>(created.dwHighDateTime) << 32) | created.dwLowDateTime;
            if (time < bestTime) {
                bestTime = time;
                best = entry.th32ThreadID;
            }
        }
        CloseHandle(thread);
    }
    CloseHandle(snapshot);
    return best;
}

} // namespace soma::pe
