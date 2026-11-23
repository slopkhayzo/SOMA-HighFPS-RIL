#include "census_thunks.h"

#include "x64_emitter.h"

#include <Windows.h>

#include <cstring>

namespace soma::thunks {
namespace {

using x64::Emitter;

constexpr std::size_t kPage = 4096;
constexpr std::size_t kCountingSize = 64;  // 52 bytes of code, padded
constexpr std::size_t kRecordingSize = 128; // 75 bytes of code (capture: 66), padded
constexpr std::size_t kStubSize = 128;      // 105 bytes of code, padded
constexpr std::size_t kCounterStride = kPhaseCount * sizeof(std::uint32_t);

std::size_t RoundUp(const std::size_t value, const std::size_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

// Counts in counters[phase] (main thread) or counters[phase] + otherDelta.
// Leaves rax = phase (+8 off the main thread is added by the caller).
void EmitCount(Emitter& e, const std::uint32_t* mainCounter, const Shared* shared) {
    e.Bytes({0x4C, 0x8D, 0x15}); // lea r10, [rip + mainCounter]
    e.Rel32(mainCounter);
    e.Bytes({0x0F, 0xB6, 0x05}); // movzx eax, byte ptr [rip + phase]
    e.Rel32(const_cast<const std::uint8_t*>(&shared->phase));
    e.Bytes({0x83, 0xE0, 0x07}); // and eax, 7
    e.Bytes({0x65, 0x44, 0x8B, 0x1C, 0x25, 0x48, 0x00, 0x00, 0x00}); // mov r11d, gs:[48h]
    e.Bytes({0x44, 0x3B, 0x1D}); // cmp r11d, dword ptr [rip + mainThreadId]
    e.Rel32(const_cast<const std::uint32_t*>(&shared->mainThreadId));
}

void EmitCounting(std::uint8_t* at, const std::uint32_t* mainCounter, const std::uint32_t otherDelta,
                  const Shared* shared, void* const* original) {
    Emitter e(at);
    EmitCount(e, mainCounter, shared);
    e.Bytes({0x74, 0x07});       // je +7
    e.Bytes({0x49, 0x81, 0xC2}); // add r10, otherDelta
    e.Imm32(otherDelta);
    e.Bytes({0x41, 0xFF, 0x04, 0x82}); // inc dword ptr [r10 + rax*4]
    e.Bytes({0xFF, 0x25});             // jmp qword ptr [rip + original]
    e.Rel32(original);
}

void EmitRecording(std::uint8_t* at, const std::uint32_t* mainCounter,
                   const std::uint32_t otherDelta, const Shared* shared, void* const* original,
                   const std::uint32_t slot, const std::uint8_t* stub) {
    Emitter e(at);
    EmitCount(e, mainCounter, shared);                      // ends at +33
    e.Bytes({0x75, 0x0F});                                  // jne other (+50)
    e.Bytes({0x41, 0xFF, 0x04, 0x82});                      // inc dword ptr [r10 + rax*4]
    e.Bytes({0x83, 0xF8, static_cast<std::uint8_t>(kPhaseRender)}); // cmp eax, kPhaseRender
    e.Bytes({0x72, 0x14});                                  // jb record (+64)
    e.Bytes({0xFF, 0x25});                                  // jmp qword ptr [rip + original]
    e.Rel32(original);
    // other: (+50)
    e.Bytes({0x49, 0x81, 0xC2}); // add r10, otherDelta
    e.Imm32(otherDelta);
    e.Bytes({0x41, 0xFF, 0x04, 0x82}); // inc dword ptr [r10 + rax*4]
    e.Bytes({0x83, 0xC8, 0x08});       // or eax, 8
    // record: (+64)
    e.Bytes({0x41, 0xBA}); // mov r10d, slot
    e.Imm32(slot);
    e.Bytes({0xE9}); // jmp stub
    e.Rel32(stub);
}

// Every call: counts like EmitCounting, then always goes to the stub (66 bytes).
void EmitCapture(std::uint8_t* at, const std::uint32_t* mainCounter, const std::uint32_t otherDelta,
                 const Shared* shared, const std::uint32_t slot, const std::uint8_t* stub) {
    Emitter e(at);
    EmitCount(e, mainCounter, shared);  // ends at +33
    e.Bytes({0x75, 0x06});              // jne other (+41)
    e.Bytes({0x41, 0xFF, 0x04, 0x82});  // inc dword ptr [r10 + rax*4]
    e.Bytes({0xEB, 0x0E});              // jmp record (+55)
    // other: (+41)
    e.Bytes({0x49, 0x81, 0xC2}); // add r10, otherDelta
    e.Imm32(otherDelta);
    e.Bytes({0x41, 0xFF, 0x04, 0x82}); // inc dword ptr [r10 + rax*4]
    e.Bytes({0x83, 0xC8, 0x08});       // or eax, 8
    // record: (+55)
    e.Bytes({0x41, 0xBA}); // mov r10d, slot
    e.Imm32(slot);
    e.Bytes({0xE9}); // jmp stub
    e.Rel32(stub);
}

// In: r10d = slot, eax = phase (+8 off the main thread), rcx = the callee's
// first argument, [rsp] = return address.
void EmitStub(std::uint8_t* at, const Shared* shared, void* const* originals) {
    Emitter e(at);
    e.Bytes({0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52}); // push rcx, rdx, r8, r9, r10
    e.Bytes({0x48, 0x83, 0xEC, 0x60});                         // sub rsp, 60h
    e.Bytes({0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20});             // movdqu [rsp+20h], xmm0
    e.Bytes({0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30});             // movdqu [rsp+30h], xmm1
    e.Bytes({0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40});             // movdqu [rsp+40h], xmm2
    e.Bytes({0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50});             // movdqu [rsp+50h], xmm3
    e.Bytes({0x49, 0x89, 0xC9});                               // mov r9, rcx (saved above)
    e.Bytes({0x44, 0x89, 0xD1});                               // mov ecx, r10d
    e.Bytes({0x48, 0x8B, 0x94, 0x24, 0x88, 0x00, 0x00, 0x00}); // mov rdx, [rsp+88h]
    e.Bytes({0x41, 0x89, 0xC0});                               // mov r8d, eax
    e.Bytes({0xFF, 0x15});                                     // call qword ptr [rip + recorder]
    e.Rel32(&shared->recorder);
    e.Bytes({0xF3, 0x0F, 0x6F, 0x44, 0x24, 0x20}); // movdqu xmm0, [rsp+20h]
    e.Bytes({0xF3, 0x0F, 0x6F, 0x4C, 0x24, 0x30}); // movdqu xmm1, [rsp+30h]
    e.Bytes({0xF3, 0x0F, 0x6F, 0x54, 0x24, 0x40}); // movdqu xmm2, [rsp+40h]
    e.Bytes({0xF3, 0x0F, 0x6F, 0x5C, 0x24, 0x50}); // movdqu xmm3, [rsp+50h]
    e.Bytes({0x48, 0x83, 0xC4, 0x60});             // add rsp, 60h
    e.Bytes({0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59}); // pop r10, r9, r8, rdx, rcx
    e.Bytes({0x4C, 0x8D, 0x1D});                               // lea r11, [rip + originals]
    e.Rel32(originals);
    e.Bytes({0x43, 0xFF, 0x24, 0xD3}); // jmp qword ptr [r11 + r10*8]
}

} // namespace

bool Block::Create(const std::uint32_t countingSlots, const std::uint32_t recordingSlots,
                   const std::uint32_t captureSlots, const Recorder recorder,
                   std::wstring& error) {
    counting_ = countingSlots;
    firstCapture_ = countingSlots + recordingSlots;
    capacity_ = countingSlots + recordingSlots + captureSlots;
    const std::size_t sharedSize = kPage;
    const std::size_t countersSize = RoundUp(capacity_ * kCounterStride, kPage);
    const std::size_t originalsSize = RoundUp(capacity_ * sizeof(void*), kPage);
    codeSize_ = RoundUp(kStubSize + counting_ * kCountingSize +
                            (recordingSlots + captureSlots) * kRecordingSize,
                        kPage);
    const std::size_t total = sharedSize + 2 * countersSize + originalsSize + codeSize_;
    if (2 * countersSize + originalsSize + codeSize_ >= 0x7FFF0000u) {
        error = L"thunk block too large";
        return false;
    }
    base_ = static_cast<std::uint8_t*>(
        VirtualAlloc(nullptr, total, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (base_ == nullptr) {
        error = L"VirtualAlloc failed for the thunk block, error " +
                std::to_wstring(GetLastError());
        return false;
    }
    shared_ = reinterpret_cast<Shared*>(base_);
    shared_->recorder = recorder;
    mainCounters_ = reinterpret_cast<std::uint32_t*>(base_ + sharedSize);
    otherCounters_ = reinterpret_cast<std::uint32_t*>(base_ + sharedSize + countersSize);
    originals_ = reinterpret_cast<void**>(base_ + sharedSize + 2 * countersSize);
    code_ = base_ + sharedSize + 2 * countersSize + originalsSize;

    std::memset(code_, 0xCC, codeSize_);
    const auto otherDelta = static_cast<std::uint32_t>(
        reinterpret_cast<std::uint8_t*>(otherCounters_) -
        reinterpret_cast<std::uint8_t*>(mainCounters_));
    EmitStub(code_, shared_, originals_);
    for (std::uint32_t slot = 0; slot < capacity_; ++slot) {
        auto* entry = static_cast<std::uint8_t*>(Entry(slot));
        const std::uint32_t* counter = mainCounters_ + slot * kPhaseCount;
        if (slot < counting_) {
            EmitCounting(entry, counter, otherDelta, shared_, originals_ + slot);
        } else if (slot < firstCapture_) {
            EmitRecording(entry, counter, otherDelta, shared_, originals_ + slot, slot, code_);
        } else {
            EmitCapture(entry, counter, otherDelta, shared_, slot, code_);
        }
    }
    DWORD previous = 0;
    if (!VirtualProtect(code_, codeSize_, PAGE_EXECUTE_READ, &previous)) {
        error = L"VirtualProtect failed for the thunk code, error " +
                std::to_wstring(GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), code_, codeSize_);
    return true;
}

void* Block::Entry(const std::uint32_t slot) const {
    if (slot >= capacity_) {
        return nullptr;
    }
    if (slot < counting_) {
        return code_ + kStubSize + slot * kCountingSize;
    }
    return code_ + kStubSize + counting_ * kCountingSize + (slot - counting_) * kRecordingSize;
}

void* Block::Bind(const std::uint32_t slot, void* original) {
    if (slot >= capacity_) {
        return nullptr;
    }
    *reinterpret_cast<void* volatile*>(originals_ + slot) = original;
    return Entry(slot);
}

void* Block::Original(const std::uint32_t slot) const {
    return slot < capacity_ ? originals_[slot] : nullptr;
}

bool Block::Owns(const void* address) const {
    const auto* byte = static_cast<const std::uint8_t*>(address);
    return byte >= code_ && byte < code_ + codeSize_;
}

void Block::Read(const std::uint32_t slot, Counts& counts) const {
    if (slot >= capacity_) {
        counts = Counts{};
        return;
    }
    for (int phase = 0; phase < kPhaseCount; ++phase) {
        counts.main[phase] =
            *reinterpret_cast<volatile const std::uint32_t*>(mainCounters_ + slot * kPhaseCount + phase);
        counts.other[phase] = *reinterpret_cast<volatile const std::uint32_t*>(
            otherCounters_ + slot * kPhaseCount + phase);
    }
}

} // namespace soma::thunks
