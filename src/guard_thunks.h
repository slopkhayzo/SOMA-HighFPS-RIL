#pragma once

#include <cstdint>
#include <string>

// Generated x64 thunks for vtable slots that must notice calls from one thread
// at the wrong time. While `armed` is non-zero, a call made on the thread
// `threadId` first goes to a C++ callback; every other call tail-jumps straight
// to the original target. The fast path clobbers only rax, r10, r11 and flags,
// which hold nothing at a Windows x64 function entry.
//
// The callback runs from a common stub that saves rcx, rdx, r8, r9 and
// xmm0-xmm3, so it may block or call into other code, but it must not throw.
namespace soma::guards {

using Callback = void (*)(std::uint32_t slot, std::uintptr_t returnAddress,
                          std::uintptr_t thisPointer);

#pragma warning(push)
#pragma warning(disable : 4324) // padded to its own cache line on purpose
struct alignas(64) Shared {
    volatile std::uint8_t armed;
    std::uint8_t reserved[3];
    volatile std::uint32_t threadId;
    Callback callback;
};
#pragma warning(pop)

class Block {
public:
    // All code is generated here and sealed read+execute; later changes are
    // data only (Shared and the original targets).
    [[nodiscard]] bool Create(std::uint32_t slots, Callback callback, std::wstring& error);

    // Points the slot at `original` and returns the thunk to install.
    [[nodiscard]] void* Bind(std::uint32_t slot, void* original);
    [[nodiscard]] void* Original(std::uint32_t slot) const;
    [[nodiscard]] Shared& State() const { return *shared_; }

private:
    std::uint8_t* base_ = nullptr;
    Shared* shared_ = nullptr;
    void** originals_ = nullptr;
    std::uint8_t* code_ = nullptr;
    std::size_t codeSize_ = 0;
    std::uint32_t capacity_ = 0;
};

} // namespace soma::guards
