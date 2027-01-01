#pragma once

#include <cstdint>
#include <optional>

// The few A64 instructions a function hook writes or moves. Plain words, so that they are tested on any machine.
namespace Plugins::A64 {
    // ldr x17, #8 | br x17, then the 64-bit address: x17 (IP1) is a veneer's to clobber at a function's entry
    inline constexpr uint32_t LDR_X17_NEXT = 0x58000051;
    inline constexpr uint32_t BR_X17       = 0xD61F0220;

    // b reaches 128 MB either way
    inline constexpr int64_t          BRANCH_RANGE = 1LL << 27;

    constexpr std::optional<uint32_t> branch(uint64_t from, uint64_t to) {
        const auto OFFSET = static_cast<int64_t>(to - from);
        if (OFFSET < -BRANCH_RANGE || OFFSET >= BRANCH_RANGE || OFFSET & 3)
            return std::nullopt;
        return 0x14000000 | (static_cast<uint32_t>(OFFSET >> 2) & 0x03FFFFFF);
    }

    // INS, read at FROM, as it has to read at TO to do the same. adrp is encoded anew: a function with a stack protector
    // often starts with one. Nothing for the others that go by the pc.
    constexpr std::optional<uint32_t> relocate(uint32_t ins, uint64_t from, uint64_t to) {
        if ((ins & 0x9F000000) == 0x90000000) { // adrp
            const int64_t IMM    = static_cast<int32_t>(((ins >> 5 & 0x7FFFF) << 2 | (ins >> 29 & 3)) << 11) >> 11;
            const int64_t TARGET = static_cast<int64_t>(from >> 12) + IMM;
            const int64_t PAGES  = TARGET - static_cast<int64_t>(to >> 12);
            if (PAGES < -(1LL << 20) || PAGES >= 1LL << 20)
                return std::nullopt;
            const auto BITS = static_cast<uint32_t>(PAGES);
            return (ins & 0x9F00001F) | (BITS & 3) << 29 | (BITS >> 2 & 0x7FFFF) << 5;
        }

        // passed as they are, for no core here runs them: cb<cc> (FEAT_CMPBR), FEAT_PAuth_LR's words that go by the pc, a MOPS or movprfx prefix
        const bool GOES_BY_PC = (ins & 0x9F000000) == 0x10000000 // adr
            || (ins & 0x7C000000) == 0x14000000                  // b, bl
            || (ins & 0xFF000000) == 0x54000000                  // b.cond, bc.cond
            || (ins & 0x7C000000) == 0x34000000                  // cbz, cbnz, tbz, tbnz
            || (ins & 0x3B000000) == 0x18000000;                 // ldr, ldrsw, prfm of a literal
        if (GOES_BY_PC)
            return std::nullopt;

        return ins;
    }
}
