#include <plugins/HookA64.hpp>
#include <plugins/HookSystem.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

using namespace Plugins;

// the hook system's own, for the tests
class CHookSystemTest {
  public:
    // where its trampolines are: one is taken
    static uint64_t trampoline() {
        return hookSystem()->getAddressForTrampo();
    }
};

#if defined(__x86_64__) || defined(__aarch64__)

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

// x + 1, in code that runs at any place
#if defined(__x86_64__)
static constexpr uint8_t PLUSONE[] = {0x89, 0xF8, 0x83, 0xC0, 0x01, 0xC3}; // mov %edi, %eax | add $1, %eax | ret
#else
static constexpr uint8_t PLUSONE[] = {0x00, 0x04, 0x00, 0x11, 0xC0, 0x03, 0x5F, 0xD6}; // add w0, w0, #1 | ret
#endif

// a copy of it in two pages of its own at MEM, OFFSET bytes into the first
static FN plusOneAt(uint8_t* mem, size_t offset) {
    memcpy(mem + offset, PLUSONE, sizeof(PLUSONE));
    __builtin___clear_cache(reinterpret_cast<char*>(mem), reinterpret_cast<char*>(mem) + 2 * sysconf(_SC_PAGE_SIZE));
    return reinterpret_cast<FN>(mem + offset);
}

#if defined(__x86_64__)

// x86-64's trampolines must lie within 2 GB of the source, and the hook system puts them beside a mapping named Hyprland
// (a build below such a directory) or where mmap does: so the pages go by address into the free place nearest its
// trampolines, found as it finds a page near a source
static FN plusOne(size_t offset) {
    const uint64_t PAGE = sysconf(_SC_PAGE_SIZE), LEN = 2 * PAGE;
    const uint64_t NEAR     = CHookSystemTest::trampoline();
    const auto     DISTANCE = [NEAR](uint64_t addr) { return addr > NEAR ? addr - NEAR : NEAR - addr; };

    // on each side of every mapping, a page away from it, but where the heap and the stack grow
    std::vector<uint64_t> candidates;
    std::ifstream         maps("/proc/self/maps");
    std::string           line;
    uint64_t              lastEnd  = 0;
    bool                  lastHeap = false;
    while (std::getline(maps, line)) {
        uint64_t start = 0, end = 0;
        if (sscanf(line.c_str(), "%lx-%lx", &start, &end) != 2)
            continue;

        if (start - lastEnd >= LEN + 2 * PAGE) {
            if (lastEnd && !lastHeap)
                candidates.emplace_back(lastEnd + PAGE);
            if (!line.ends_with("[stack]"))
                candidates.emplace_back(start - LEN - PAGE);
        }

        lastEnd  = end;
        lastHeap = line.ends_with("[heap]");
    }

    std::ranges::sort(candidates, {}, DISTANCE);

    for (const auto& ADDR : candidates) {
        if (DISTANCE(ADDR) > (1UL << 30))
            break;

        auto* mem = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(ADDR), LEN, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0));
        if (mem == MAP_FAILED)
            continue;
        if (reinterpret_cast<uint64_t>(mem) != ADDR) {
            munmap(mem, LEN);
            continue;
        }

        return plusOneAt(mem, offset);
    }

    return nullptr;
}

#else

// aarch64's trampolines come to the source: the pages go where mmap puts them
static FN plusOne(size_t offset) {
    auto* mem = static_cast<uint8_t*>(mmap(nullptr, 2 * sysconf(_SC_PAGE_SIZE), PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    return mem == MAP_FAILED ? nullptr : plusOneAt(mem, offset);
}

#endif

// such a copy, hooked
static std::pair<FN, CFunctionHook*> hookPlusOne(size_t offset) {
    const auto FUNC = plusOne(offset);
    if (!FUNC)
        return {nullptr, nullptr};

    auto* hook = hookSystem()->initHook(nullptr, reinterpret_cast<void*>(FUNC), reinterpret_cast<void*>(&hooked));
    if (hook->hook())
        return {FUNC, hook};

    hookSystem()->removeHook(hook);
    return {FUNC, nullptr};
}

#endif

#if defined(__x86_64__)

// the restore writes into both pages of an entry that crosses one
TEST(Plugins, x64HookAcrossPages) {
    hookSystem() = makeUnique<CHookSystem>();

    const auto [FUNC, HOOK] = hookPlusOne(sysconf(_SC_PAGE_SIZE) - 3);
    ASSERT_TRUE(FUNC) << "no free pages within 1 GB of the trampolines";
    ASSERT_TRUE(HOOK);
    original = reinterpret_cast<FN>(HOOK->m_original);
    EXPECT_EQ(call(FUNC, 5), -7);

    hookSystem()->removeHook(HOOK);
    EXPECT_EQ(memcmp(reinterpret_cast<void*>(FUNC), PLUSONE, sizeof(PLUSONE)), 0);
    EXPECT_EQ(call(FUNC, 5), 6);

    hookSystem().reset();
}

#endif

#if defined(__x86_64__) || defined(__aarch64__)

// a source that can't be written any more keeps its jump, and the jump leads to the function
TEST(Plugins, hookUnremovable) {
#ifdef SYS_mseal
    hookSystem() = makeUnique<CHookSystem>();

    const auto [FUNC, HOOK] = hookPlusOne(0);
    ASSERT_TRUE(FUNC) << "no pages for the function";
    ASSERT_TRUE(HOOK);
    original = reinterpret_cast<FN>(HOOK->m_original);
    EXPECT_EQ(call(FUNC, 5), -7);

    uint32_t entry = 0, after = 0;
    memcpy(&entry, reinterpret_cast<void*>(FUNC), sizeof(entry));

    // sealed: no mprotect gives the page its write back
    if (syscall(SYS_mseal, reinterpret_cast<void*>(FUNC), sysconf(_SC_PAGE_SIZE), 0) != 0) {
        const auto WHY = errno;
        hookSystem()->removeHook(HOOK);
        hookSystem().reset();
        // a kernel before 6.10 has no seal; any other refusal fails
        ASSERT_EQ(WHY, ENOSYS) << "mseal: " << strerror(WHY);
        GTEST_SKIP() << "no mseal in this kernel";
    }

    hookSystem()->removeHook(HOOK);
    memcpy(&after, reinterpret_cast<void*>(FUNC), sizeof(after));
    EXPECT_EQ(after, entry);
    EXPECT_EQ(call(FUNC, 5), 6);

    // and stays counted as hooked: its first bytes are no function's
    auto* again = hookSystem()->initHook(nullptr, reinterpret_cast<void*>(FUNC), reinterpret_cast<void*>(&hooked));
    EXPECT_FALSE(again->hook());
    hookSystem()->removeHook(again);
    EXPECT_EQ(call(FUNC, 5), 6);

    hookSystem().reset();
#else
    GTEST_SKIP() << "no mseal in this libc's headers";
#endif
}

#endif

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

    auto* first = hookSystem()->initHook(nullptr, reinterpret_cast<void*>(&hooktest_adrp), reinterpret_cast<void*>(&hooked));
    ASSERT_TRUE(first->hook());
    const auto SLOT = reinterpret_cast<uintptr_t>(first->m_original);

    auto*      hook = hookSystem()->initHook(nullptr, reinterpret_cast<void*>(&hooktest_cbz), reinterpret_cast<void*>(&hooked));
    EXPECT_FALSE(hook->hook());
    EXPECT_EQ(call(hooktest_cbz, 5), 6);

    // and takes no trampoline: the next hook's is the slot after the first's
    auto* next = hookSystem()->initHook(nullptr, reinterpret_cast<void*>(&hooktest_stp), reinterpret_cast<void*>(&hooked));
    ASSERT_TRUE(next->hook());
    EXPECT_EQ(reinterpret_cast<uintptr_t>(next->m_original), SLOT + HOOK_TRAMPOLINE_MAX_SIZE);

    hookSystem()->removeHook(next);
    hookSystem()->removeHook(first);
    EXPECT_EQ(call(hooktest_adrp, 5), 1005);
    EXPECT_EQ(call(hooktest_stp, 5), 1005);

    hookSystem().reset();
}

#endif
