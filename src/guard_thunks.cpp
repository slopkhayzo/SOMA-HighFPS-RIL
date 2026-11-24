#include "guard_thunks.h"

#include "x64_emitter.h"

#include <Windows.h>

#include <cstring>

namespace soma::guards {
namespace {

using x64::Emitter;

constexpr std::size_t kPage = 4096;
constexpr std::size_t kThunkSize = 64; // 46 bytes of code, padded
constexpr std::size_t kStubSize = 128; // 105 bytes of code, padded

std::size_t RoundUp(const std::size_t value, const std::size_t alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

void EmitThunk(std::uint8_t* at, const Shared* shared, void* const* original,
               const std::uint32_t slot, const std::uint8_t* stub) {
    Emitter e(at);
    e.Bytes({0x0F, 0xB6, 0x05}); // movzx eax, byte ptr [rip + armed]
    e.Rel32(const_cast<const std::uint8_t*>(&shared->armed));
    e.Bytes({0x85, 0xC0});       // test eax, eax
    e.Bytes({0x74, 0x1D});       // je direct (+40)
    e.Bytes({0x65, 0x44, 0x8B, 0x1C, 0x25, 0x48, 0x00, 0x00, 0x00}); // mov r11d, gs:[48h]
    e.Bytes({0x44, 0x3B, 0x1D}); // cmp r11d, dword ptr [rip + threadId]
    e.Rel32(const_cast<const std::uint32_t*>(&shared->threadId));
    e.Bytes({0x75, 0x0B}); // jne direct (+40)
    e.Bytes({0x41, 0xBA}); // mov r10d, slot
    e.Imm32(slot);
    e.Bytes({0xE9}); // jmp stub
    e.Rel32(stub);
    // direct: (+40)
    e.Bytes({0xFF, 0x25}); // jmp qword ptr [rip + original]
    e.Rel32(original);
}

// In: r10d = slot, rcx = the callee's first argument, [rsp] = return address.
void EmitStub(std::uint8_t* at, const Shared* shared, void* const* originals) {
    Emitter e(at);
    e.Bytes({0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52}); // push rcx, rdx, r8, r9, r10
    e.Bytes({0x48, 0x83, 0xEC, 0x60});                         // sub rsp, 60h
    e.Bytes({0xF3, 0x0F, 0x7F, 0x44, 0x24, 0x20});             // movdqu [rsp+20h], xmm0
    e.Bytes({0xF3, 0x0F, 0x7F, 0x4C, 0x24, 0x30});             // movdqu [rsp+30h], xmm1
    e.Bytes({0xF3, 0x0F, 0x7F, 0x54, 0x24, 0x40});             // movdqu [rsp+40h], xmm2
    e.Bytes({0xF3, 0x0F, 0x7F, 0x5C, 0x24, 0x50});             // movdqu [rsp+50h], xmm3
    e.Bytes({0x49, 0x89, 0xC8});                               // mov r8, rcx (saved above)
    e.Bytes({0x44, 0x89, 0xD1});                               // mov ecx, r10d
    e.Bytes({0x48, 0x8B, 0x94, 0x24, 0x88, 0x00, 0x00, 0x00}); // mov rdx, [rsp+88h]
    e.Bytes({0xFF, 0x15});                                     // call qword ptr [rip + callback]
    e.Rel32(&shared->callback);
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

bool Block::Create(const std::uint32_t slots, const Callback callback, std::wstring& error) {
    capacity_ = slots;
    const std::size_t sharedSize = kPage;
    const std::size_t originalsSize = RoundUp(capacity_ * sizeof(void*), kPage);
    codeSize_ = RoundUp(kStubSize + capacity_ * kThunkSize, kPage);
    base_ = static_cast<std::uint8_t*>(VirtualAlloc(
        nullptr, sharedSize + originalsSize + codeSize_, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (base_ == nullptr) {
        error = L"VirtualAlloc failed for the guard thunks, error " + std::to_wstring(GetLastError());
        return false;
    }
    shared_ = reinterpret_cast<Shared*>(base_);
    shared_->callback = callback;
    originals_ = reinterpret_cast<void**>(base_ + sharedSize);
    code_ = base_ + sharedSize + originalsSize;

    std::memset(code_, 0xCC, codeSize_);
    EmitStub(code_, shared_, originals_);
    for (std::uint32_t slot = 0; slot < capacity_; ++slot) {
        EmitThunk(code_ + kStubSize + slot * kThunkSize, shared_, originals_ + slot, slot, code_);
    }
    DWORD previous = 0;
    if (!VirtualProtect(code_, codeSize_, PAGE_EXECUTE_READ, &previous)) {
        error = L"VirtualProtect failed for the guard thunks, error " +
                std::to_wstring(GetLastError());
        return false;
    }
    FlushInstructionCache(GetCurrentProcess(), code_, codeSize_);
    return true;
}

void* Block::Bind(const std::uint32_t slot, void* original) {
    if (slot >= capacity_) {
        return nullptr;
    }
    *reinterpret_cast<void* volatile*>(originals_ + slot) = original;
    return code_ + kStubSize + slot * kThunkSize;
}

void* Block::Original(const std::uint32_t slot) const {
    return slot < capacity_ ? originals_[slot] : nullptr;
}

} // namespace soma::guards
