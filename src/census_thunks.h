#pragma once

#include "phases.h"

#include <cstdint>
#include <string>

// Generated x64 entry thunks that count calls per phase and thread kind, then
// tail-jump to the original target. They are installed in place of vtable
// slots and import/function-pointer entries.
//
// A counting thunk clobbers only rax, r10, r11 and flags, which hold nothing
// at a Windows x64 function entry, and is never on the stack. A recording
// thunk additionally hands calls made outside the render phases (or from any
// thread but the main one) to a C++ recorder through a common stub that saves
// rcx, rdx, r8, r9 and xmm0-xmm3; the stub is on the stack only while the
// recorder runs, so the recorder must not fault or throw. A capture thunk
// hands every call to the recorder (with the callee's rcx, `this` for a
// method) and leaves the filtering to it.
//
// Counters are 32-bit and wrap; readers take deltas. Increments from threads
// other than the main one are not atomic: concurrent calls can lose counts,
// but a slot that was called never reads zero.
namespace soma::thunks {

// `phaseAndThread` is the phase index, plus 8 when the caller is not the main
// thread; `thisPointer` is the callee's first argument (rcx).
using Recorder = void (*)(std::uint32_t slot, std::uintptr_t returnAddress,
                          std::uint32_t phaseAndThread, std::uintptr_t thisPointer);

#pragma warning(push)
#pragma warning(disable : 4324) // padded to its own cache line on purpose
struct alignas(64) Shared {
    volatile std::uint8_t phase;         // kPhase*, written by the main thread
    std::uint8_t reserved[3];
    volatile std::uint32_t mainThreadId; // calls from this thread count as "main"
    Recorder recorder;
};
#pragma warning(pop)

struct Counts {
    std::uint32_t main[kPhaseCount];
    std::uint32_t other[kPhaseCount];
};

class Block {
public:
    // Slots [0, countingSlots) count only; the next recordingSlots also record
    // callers outside the render phases; the last captureSlots record every
    // call. All code is generated here and sealed read+execute; later changes
    // are data only.
    [[nodiscard]] bool Create(std::uint32_t countingSlots, std::uint32_t recordingSlots,
                              std::uint32_t captureSlots, Recorder recorder, std::wstring& error);
    [[nodiscard]] std::uint32_t CountingSlots() const noexcept { return counting_; }
    [[nodiscard]] std::uint32_t FirstCaptureSlot() const noexcept { return firstCapture_; }
    [[nodiscard]] std::uint32_t Capacity() const noexcept { return capacity_; }

    // Points the slot at `original` and returns the thunk to install. Can be
    // called again to retarget a slot that is already installed.
    [[nodiscard]] void* Bind(std::uint32_t slot, void* original);
    [[nodiscard]] void* Entry(std::uint32_t slot) const;
    [[nodiscard]] void* Original(std::uint32_t slot) const;
    [[nodiscard]] bool Owns(const void* address) const;

    [[nodiscard]] Shared& State() const { return *shared_; }
    void Read(std::uint32_t slot, Counts& counts) const;

private:
    std::uint8_t* base_ = nullptr;
    Shared* shared_ = nullptr;
    std::uint32_t* mainCounters_ = nullptr;
    std::uint32_t* otherCounters_ = nullptr;
    void** originals_ = nullptr;
    std::uint8_t* code_ = nullptr;
    std::size_t codeSize_ = 0;
    std::uint32_t counting_ = 0;
    std::uint32_t firstCapture_ = 0;
    std::uint32_t capacity_ = 0;
};

} // namespace soma::thunks
