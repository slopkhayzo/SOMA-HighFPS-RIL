#pragma once

// Memory for stubs within rel32 reach of a module's code.

#include <Windows.h>

#include <cstddef>
#include <cstdint>

namespace soma {

// Read-write; nullptr if nothing is free within about +-1.75 GB of `base`.
[[nodiscard]] inline std::uint8_t* AllocateNear(const std::uintptr_t base,
                                                const std::size_t size) {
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
            void* const memory = VirtualAlloc(reinterpret_cast<void*>(aligned), size,
                                              MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (memory != nullptr) return static_cast<std::uint8_t*>(memory);
        }
    }
    return nullptr;
}

} // namespace soma
