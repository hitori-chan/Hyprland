#include <plugins/HookSystem.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <sys/mman.h>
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

#if defined(__x86_64__)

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
static constexpr uint8_t PLUSONE[] = {0x89, 0xF8, 0x83, 0xC0, 0x01, 0xC3}; // mov %edi, %eax | add $1, %eax | ret

// a copy of it in two pages of its own, OFFSET bytes into the first. x86-64's trampolines must lie within 2 GB of the
// source, and the hook system puts them beside a mapping named Hyprland (a build below such a directory) or where mmap
// does: so the pages go by address into the free place nearest its trampolines, found as it finds a page near a source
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

        memcpy(mem + offset, PLUSONE, sizeof(PLUSONE));
        __builtin___clear_cache(reinterpret_cast<char*>(mem), reinterpret_cast<char*>(mem) + LEN);
        return reinterpret_cast<FN>(mem + offset);
    }

    return nullptr;
}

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
