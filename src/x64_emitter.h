#pragma once

#include <cstdint>
#include <cstring>
#include <initializer_list>

namespace soma::x64 {

// Writes machine code into a buffer the caller owns and later seals.
class Emitter {
public:
    explicit Emitter(std::uint8_t* at) : at_(at) {}

    void Bytes(const std::initializer_list<std::uint8_t> bytes) {
        for (const std::uint8_t value : bytes) {
            *at_++ = value;
        }
    }
    void Imm32(const std::uint32_t value) {
        std::memcpy(at_, &value, 4);
        at_ += 4;
    }
    // RIP-relative disp32 or rel32 that ends the instruction.
    void Rel32(const void* target) {
        const auto next = reinterpret_cast<std::intptr_t>(at_ + 4);
        Imm32(static_cast<std::uint32_t>(static_cast<std::int32_t>(
            reinterpret_cast<std::intptr_t>(target) - next)));
    }
    [[nodiscard]] std::uint8_t* At() const { return at_; }

private:
    std::uint8_t* at_;
};

} // namespace soma::x64
