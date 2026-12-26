#include <plugins/HookA64.hpp>
#include <plugins/HookSystem.hpp>

#include <gtest/gtest.h>

using namespace Plugins;

// the words are as llvm-mc reads them
TEST(Plugins, a64Branch) {
    EXPECT_EQ(A64::branch(0x1000, 0x1000), 0x14000000U);
    EXPECT_EQ(A64::branch(0x1000, 0x1008), 0x14000002U);
    EXPECT_EQ(A64::branch(0x1000, 0xFFC), 0x17FFFFFFU);
    EXPECT_EQ(A64::branch(0x10000000, 0x17FFFFFC), 0x15FFFFFFU);
    EXPECT_EQ(A64::branch(0x10000000, 0x8000000), 0x16000000U);
    EXPECT_EQ(A64::branch(0x10000000, 0x18000000), std::nullopt);
    EXPECT_EQ(A64::branch(0x10000000, 0x7FFFFFC), std::nullopt);
    EXPECT_EQ(A64::branch(0x1000, 0x1002), std::nullopt);
}

TEST(Plugins, a64RelocateAdrp) {
    // Hyprland's own: 838ca4: adrp x4, f6f000
    constexpr uint32_t ADRP = 0xF00039A4;
    EXPECT_EQ(A64::relocate(ADRP, 0x838CA4, 0x838010), ADRP);
    // a page further on needs a page less, below the source more
    EXPECT_EQ(A64::relocate(ADRP, 0x838CA4, 0x839010), 0xD00039A4U);
    EXPECT_EQ(A64::relocate(0xD00039A4, 0x839CA4, 0x838010), 0xF00039A4U);
    // backwards: adrp x0, .-0x1000
    EXPECT_EQ(A64::relocate(0xF0FFFFE0, 0x5000, 0x4000), 0x90000000U);
    EXPECT_EQ(A64::relocate(0x90000000, 0x4000, 0x5000), 0xF0FFFFE0U);
    // out of its 4 GB
    EXPECT_EQ(A64::relocate(0x90000000, 0x4000, 0x4000 + (1ULL << 33)), std::nullopt);
}

TEST(Plugins, a64RelocateRest) {
    // stp x29, x30, [sp, #-32]! | sub sp, sp, #0x130 | paciasp | ldr x4, [x4, #1184] | mov x5, x0 | movi v0.2d, #0 | ret
    for (const uint32_t INS : {0xA9BE7BFDU, 0xD104C3FFU, 0xD503233FU, 0xF9425084U, 0xAA0003E5U, 0x6F00E400U, 0xD65F03C0U})
        EXPECT_EQ(A64::relocate(INS, 0x1000, 0x9000), INS);

    // adr x0, . | b . | bl . | b.eq . | cbz x0, . | cbnz w1, . | tbz w0, #0, . | tbnz x0, #63, . | ldr x0, . | ldr q0, . | ldrsw x0, .
    for (const uint32_t INS : {0x10000000U, 0x14000000U, 0x94000000U, 0x54000000U, 0xB4000000U, 0x35000001U, 0x36000000U, 0xB7F80000U, 0x58000000U, 0x9C000000U, 0x98000000U})
        EXPECT_EQ(A64::relocate(INS, 0x1000, 0x9000), std::nullopt);
}

#if defined(__aarch64__)

asm(R"(
    .pushsection .data
    .balign 4
hooktest_data:
    .word 1000
    .popsection
    .pushsection .text
    .balign 4
    .globl hooktest_adrp, hooktest_stp, hooktest_cbz
hooktest_adrp:
    adrp x1, hooktest_data
    ldr  w1, [x1, #:lo12:hooktest_data]
    add  w0, w0, w1
    ret
hooktest_stp:
    stp  x29, x30, [sp, #-16]!
    mov  x29, sp
    bl   hooktest_adrp
    ldp  x29, x30, [sp], #16
    ret
hooktest_cbz:
    cbz  w0, 1f
    add  w0, w0, #1
1:  ret
    .popsection
)");

extern "C" {
int hooktest_adrp(int);
int hooktest_stp(int);
int hooktest_cbz(int);
}

using FN = int (*)(int);

static FN  original = nullptr;
static int hooked(int x) {
    return -original(x + 1);
}

// through a pointer the compiler can't see through
static int call(FN f, int x) {
    FN volatile g = f;
    return g(x);
}

TEST(Plugins, a64Hook) {
    hookSystem() = makeUnique<CHookSystem>();

    for (const auto& [FUNC, ADDS] : {std::pair<FN, int>{hooktest_adrp, 1000}, {hooktest_stp, 1000}}) {
        const auto BEFORE = *reinterpret_cast<const uint32_t*>(FUNC);
        EXPECT_EQ(call(FUNC, 5), 5 + ADDS);

        auto* hook = hookSystem()->initHook(nullptr, reinterpret_cast<void*>(FUNC), reinterpret_cast<void*>(&hooked));
        ASSERT_TRUE(hook->hook());
        original = reinterpret_cast<FN>(hook->m_original);
        EXPECT_EQ(call(FUNC, 5), -(6 + ADDS));

        // a function is hooked once
        auto* second = hookSystem()->initHook(nullptr, reinterpret_cast<void*>(FUNC), reinterpret_cast<void*>(&hooked));
        EXPECT_FALSE(second->hook());
        hookSystem()->removeHook(second);

        hookSystem()->removeHook(hook);
        EXPECT_EQ(*reinterpret_cast<const uint32_t*>(FUNC), BEFORE);
        EXPECT_EQ(call(FUNC, 5), 5 + ADDS);
    }

    hookSystem().reset();
}

TEST(Plugins, a64HookRefused) {
    hookSystem() = makeUnique<CHookSystem>();

    auto* hook = hookSystem()->initHook(nullptr, reinterpret_cast<void*>(&hooktest_cbz), reinterpret_cast<void*>(&hooked));
    EXPECT_FALSE(hook->hook());
    EXPECT_EQ(call(hooktest_cbz, 5), 6);

    hookSystem().reset();
}

#endif
