#include "HookSystem.hpp"
#include "HookA64.hpp"
#include "../debug/log/Logger.hpp"
#include "../helpers/varlist/VarList.hpp"
#include "../token/TokenManager.hpp"
#include "../helpers/MiscFunctions.hpp"

#define register
#include <udis86.h>
#undef register
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <sys/stat.h>
#include <sys/types.h>

#include <hyprutils/string/Numeric.hpp>

using namespace Hyprutils::String;

using namespace Plugins;

UP<CHookSystem>& Plugins::hookSystem() {
    static UP<CHookSystem> p;
    return p;
}

CFunctionHook::CFunctionHook(HANDLE owner, void* source, void* destination) : m_source(source), m_destination(destination), m_owner(owner) {
    ;
}

CFunctionHook::~CFunctionHook() {
    if (m_active)
        unhook();
}

CFunctionHook::SInstructionProbe CFunctionHook::getInstructionLenAt(void* start) {
    ud_t udis;

    ud_init(&udis);
    ud_set_mode(&udis, 64);
    ud_set_syntax(&udis, UD_SYN_ATT);

    size_t curOffset = 1;
    size_t insSize   = 0;
    while (true) {
        ud_set_input_buffer(&udis, sc<uint8_t*>(start), curOffset);
        insSize = ud_disassemble(&udis);
        if (insSize != curOffset)
            break;
        curOffset++;
    }

    // check for RIP refs
    std::string ins;
    if (const auto CINS = ud_insn_asm(&udis); CINS)
        ins = std::string(CINS);

    return {insSize, ins};
}

CFunctionHook::SInstructionProbe CFunctionHook::probeMinimumJumpSize(void* start, size_t min) {

    size_t              size = 0;

    std::string         instrs = "";
    std::vector<size_t> sizes;

    while (size <= min) {
        // find info about this instruction
        auto probe = getInstructionLenAt(sc<uint8_t*>(start) + size);
        sizes.push_back(probe.len);
        size += probe.len;
        instrs += std::format("{}\n", probe.assembly);
    }

    return {size, instrs, sizes};
}

CFunctionHook::SAssembly CFunctionHook::fixInstructionProbeRIPCalls(const SInstructionProbe& probe) {
    SAssembly returns;

    // analyze the code and fix what we know how to.
    uint64_t currentAddress = rc<uint64_t>(m_source);
    // actually newline + 1
    size_t lastAsmNewline = 0;
    // needle for destination binary
    size_t            currentDestinationOffset = 0;

    std::vector<char> finalBytes;
    finalBytes.resize(probe.len);

    for (auto const& len : probe.insSizes) {

        // copy original bytes to our finalBytes
        for (size_t i = 0; i < len; ++i) {
            finalBytes[currentDestinationOffset + i] = *rc<char*>(currentAddress + i);
        }

        std::string code = probe.assembly.substr(lastAsmNewline, probe.assembly.find('\n', lastAsmNewline) - lastAsmNewline);
        if (code.contains("%rip")) {
            CVarList    tokens{code, 0, 's'};
            size_t      plusPresent  = tokens[1][0] == '+' ? 1 : 0;
            size_t      minusPresent = tokens[1][0] == '-' ? 1 : 0;
            std::string addr         = tokens[1].substr((plusPresent || minusPresent), tokens[1].find("(%rip)") - (plusPresent || minusPresent));
            auto        addrResult   = strToNumber<int64_t>(addr);
            if (!addrResult)
                return {};
            const int32_t OFFSET = (minusPresent ? -1 : 1) * *addrResult;
            if (OFFSET == 0)
                return {};
            const uint64_t DESTINATION = currentAddress + OFFSET + len;

            auto           ADDREND   = code.find("(%rip)");
            auto           ADDRSTART = (code.substr(0, ADDREND).find_last_of(' '));

            if (ADDREND == std::string::npos || ADDRSTART == std::string::npos)
                return {};

            const uint64_t PREDICTEDRIP = rc<uint64_t>(m_landTrampolineAddr) + currentDestinationOffset + len;
            const int32_t  NEWRIPOFFSET = DESTINATION - PREDICTEDRIP;

            size_t         ripOffset = 0;

            // find %rip usage offset from beginning
            for (int i = len - 4 /* 32-bit */; i > 0; --i) {
                if (*rc<int32_t*>(currentAddress + i) == OFFSET) {
                    ripOffset = i;
                    break;
                }
            }

            if (ripOffset == 0)
                return {};

            // fix offset in the final bytes. This doesn't care about endianness
            *rc<int32_t*>(&finalBytes[currentDestinationOffset + ripOffset]) = NEWRIPOFFSET;

            currentDestinationOffset += len;
        } else {
            currentDestinationOffset += len;
        }

        lastAsmNewline = probe.assembly.find('\n', lastAsmNewline) + 1;
        currentAddress += len;
    }

    return {finalBytes};
}

// the first instruction becomes a branch to a trampoline in reach, which jumps to the hook; the displaced one runs in a
// second one and branches back behind itself
// a jump (not a call) from inside the function to its first instruction enters the hook again; it is not looked for
bool CFunctionHook::hookA64() {
#if defined(__aarch64__)
    const auto SOURCE = rc<uint64_t>(m_source);
    if (SOURCE & 3) {
        LOG(Log::ERR, "[functionhook] failed, the source {:x} is no instruction's address", SOURCE);
        return false;
    }

    // what no place can run is refused before a trampoline is taken for it: a slot is never given back
    const uint32_t ORIGINAL = *rc<const uint32_t*>(m_source);
    if (!A64::relocate(ORIGINAL, SOURCE, SOURCE)) {
        LOG(Log::ERR, "[functionhook] failed, unsupported first instruction {:08x}", ORIGINAL);
        return false;
    }

    const auto LAUNCH = Plugins::hookSystem()->getAddressForTrampoNear(SOURCE);

    if (!LAUNCH) {
        LOG(Log::ERR, "[functionhook] failed, no room for a trampoline within a branch of the source");
        return false;
    }

    const auto LAND     = LAUNCH + 16;
    const auto MOVED    = A64::relocate(ORIGINAL, SOURCE, LAND);
    const auto TOLAUNCH = A64::branch(SOURCE, LAUNCH);
    const auto BACK     = A64::branch(LAND + 4, SOURCE + 4);

    if (!MOVED || !TOLAUNCH || !BACK) {
        LOG(Log::ERR, "[functionhook] failed, out of range with the trampoline at {:x}: {}", LAUNCH,
            !MOVED ? std::format("the first instruction {:08x} from there to its target", ORIGINAL) : "the branch to it or back");
        return false;
    }

    const uint32_t LAUNCHCODE[] = {A64::LDR_X17_NEXT, A64::BR_X17};
    const uint32_t LANDCODE[]   = {*MOVED, *BACK};
    memcpy(rc<void*>(LAUNCH), LAUNCHCODE, sizeof(LAUNCHCODE));
    memcpy(rc<void*>(LAUNCH + 8), &m_destination, sizeof(m_destination));
    memcpy(rc<void*>(LAND), LANDCODE, sizeof(LANDCODE));
    __builtin___clear_cache(rc<char*>(LAUNCH), rc<char*>(LAND + sizeof(LANDCODE)));

    const auto PAGESIZE_VAR = sysconf(_SC_PAGE_SIZE);
    const auto PAGE         = rc<void*>(SOURCE - SOURCE % PAGESIZE_VAR);
    if (mprotect(PAGE, PAGESIZE_VAR, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        LOG(Log::ERR, "[functionhook] failed, the source can't be written: {}", strerror(errno));
        return false;
    }

    // the other threads are not stopped: one at the entry now fetches the old word or the new, as cores do, not by the Arm ARM's rule for patched code
    __atomic_store_n(rc<uint32_t*>(m_source), *TOLAUNCH, __ATOMIC_RELEASE);
    __builtin___clear_cache(rc<char*>(SOURCE), rc<char*>(SOURCE + 4));
    mprotect(PAGE, PAGESIZE_VAR, PROT_READ | PROT_EXEC);

    m_originalBytes.resize(sizeof(ORIGINAL));
    memcpy(m_originalBytes.data(), &ORIGINAL, sizeof(ORIGINAL));
    m_launchTrampolineAddr = rc<void*>(LAUNCH);
    m_landTrampolineAddr   = rc<void*>(LAND);
    m_original             = m_landTrampolineAddr;
    m_hookLen              = sizeof(ORIGINAL);
    m_active               = true;

    Plugins::hookSystem()->m_activeHooks.emplace(SOURCE);

    return true;
#else
    return false;
#endif
}

bool CFunctionHook::hook() {

    // check for unsupported platforms
#if !defined(__x86_64__) && !defined(__aarch64__)
    return false;
#endif

    if (Plugins::hookSystem()->m_activeHooks.contains(rc<uint64_t>(m_source))) {
        // TODO: return actual error codes...
        LOG(Log::ERR, "[functionhook] failed, function is already hooked");
        return false;
    }

#if defined(__aarch64__)
    return hookA64();
#endif

    // jmp rel32
    // offset for relative addr: 1
    static constexpr uint8_t RELATIVE_JMP_ADDRESS[]      = {0xE9, 0x00, 0x00, 0x00, 0x00};
    static constexpr size_t  RELATIVE_JMP_ADDRESS_OFFSET = 1;
    // movabs $0,%rax | jmpq *rax
    static constexpr uint8_t ABSOLUTE_JMP_ADDRESS[]      = {0x48, 0xB8, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xE0};
    static constexpr size_t  ABSOLUTE_JMP_ADDRESS_OFFSET = 2;
    // nop
    static constexpr uint8_t NOP = 0x90;

    // alloc trampolines
    const auto MAX_TRAMPOLINE_SIZE = HOOK_TRAMPOLINE_MAX_SIZE; // we will never need more.
    m_launchTrampolineAddr         = rc<void*>(Plugins::hookSystem()->getAddressForTrampo());
    m_landTrampolineAddr           = rc<void*>(Plugins::hookSystem()->getAddressForTrampo());

    // probe instructions to be trampolin'd
    SInstructionProbe probe;
    try {
        probe = probeMinimumJumpSize(m_source, sizeof(RELATIVE_JMP_ADDRESS));
    } catch (std::exception& e) { return false; }

    const auto PROBEFIXEDASM = fixInstructionProbeRIPCalls(probe);

    if (PROBEFIXEDASM.bytes.empty()) {
        LOG(Log::ERR, "[functionhook] failed, unsupported asm / failed assembling:\n{}", probe.assembly);
        return false;
    }

    if (std::abs(rc<int64_t>(m_source) - rc<int64_t>(m_landTrampolineAddr)) > 2000000000 /* 2 GB */) {
        LOG(Log::ERR, "[functionhook] failed, source and trampo are over 2GB apart");
        return false;
    }

    const size_t HOOKSIZE = PROBEFIXEDASM.bytes.size();
    const size_t ORIGSIZE = probe.len;

    const auto   TRAMPOLINE_SIZE = sizeof(RELATIVE_JMP_ADDRESS) + HOOKSIZE;

    if (TRAMPOLINE_SIZE > MAX_TRAMPOLINE_SIZE) {
        LOG(Log::ERR, "[functionhook] failed, not enough space in trampo to alloc:\n{}", probe.assembly);
        return false;
    }

    m_originalBytes.resize(ORIGSIZE);
    memcpy(m_originalBytes.data(), m_source, ORIGSIZE);

    // populate land trampoline
    memcpy(m_landTrampolineAddr, PROBEFIXEDASM.bytes.data(), HOOKSIZE);                                        // first, original but fixed func bytes
    memcpy(sc<uint8_t*>(m_landTrampolineAddr) + HOOKSIZE, RELATIVE_JMP_ADDRESS, sizeof(RELATIVE_JMP_ADDRESS)); // then, jump to source

    // populate short jump addr
    *rc<int32_t*>(sc<uint8_t*>(m_landTrampolineAddr) + TRAMPOLINE_SIZE - sizeof(RELATIVE_JMP_ADDRESS) + RELATIVE_JMP_ADDRESS_OFFSET) =
        sc<int64_t>((sc<uint8_t*>(m_source) + probe.len)                     // jump to source + probe len (skip header)
                    - (sc<uint8_t*>(m_landTrampolineAddr) + TRAMPOLINE_SIZE) // from trampo + size - jmp (not - size because jmp is rel to rip after instr)
        );

    // populate launch trampoline
    memcpy(m_launchTrampolineAddr, ABSOLUTE_JMP_ADDRESS, sizeof(ABSOLUTE_JMP_ADDRESS)); // long jump to our hk

    // populate long jump addr
    *rc<uint64_t*>(sc<uint8_t*>(m_launchTrampolineAddr) + ABSOLUTE_JMP_ADDRESS_OFFSET) = rc<uint64_t>(m_destination); // long jump to hk fn

    // make short jump to launch trampoile
    const auto     PAGESIZE_VAR = sysconf(_SC_PAGE_SIZE);
    const uint8_t* PROTSTART    = sc<uint8_t*>(m_source) - (rc<uint64_t>(m_source) % PAGESIZE_VAR);
    const size_t   PROTLEN      = std::ceil(sc<float>(ORIGSIZE + (rc<uint64_t>(m_source) - rc<uint64_t>(PROTSTART))) / sc<float>(PAGESIZE_VAR)) * PAGESIZE_VAR;
    mprotect(const_cast<uint8_t*>(PROTSTART), PROTLEN, PROT_READ | PROT_WRITE | PROT_EXEC);
    memcpy(m_source, RELATIVE_JMP_ADDRESS, sizeof(RELATIVE_JMP_ADDRESS));

    size_t currentOp = sizeof(RELATIVE_JMP_ADDRESS);
    memset(sc<uint8_t*>(m_source) + currentOp, NOP, ORIGSIZE - currentOp);

    // populate short jump addr
    *rc<int32_t*>(sc<uint8_t*>(m_source) + RELATIVE_JMP_ADDRESS_OFFSET) = sc<int32_t>( //
        rc<uint64_t>(m_launchTrampolineAddr)                                           // jump to the launch trampoline which jumps to hk
        - (rc<uint64_t>(m_source) + 5)                                                 // from source
    );

    // revert mprot
    mprotect(const_cast<uint8_t*>(PROTSTART), PROTLEN, PROT_READ | PROT_EXEC);

    // set original addr to land trampo addr
    m_original = m_landTrampolineAddr;

    m_active  = true;
    m_hookLen = ORIGSIZE;

    Plugins::hookSystem()->m_activeHooks.emplace(rc<uint64_t>(m_source));

    return true;
}

bool CFunctionHook::unhook() {
    // check for unsupported platforms
#if !defined(__x86_64__) && !defined(__aarch64__)
    return false;
#endif

    if (!m_active)
        return false;

    // allow write to src: every page the patch spans, as hook()
    const auto     PAGESIZE_VAR = sysconf(_SC_PAGE_SIZE);
    const uint8_t* PROTSTART    = sc<uint8_t*>(m_source) - (rc<uint64_t>(m_source) % PAGESIZE_VAR);
    const size_t   PROTLEN      = std::ceil(sc<float>(m_hookLen + (rc<uint64_t>(m_source) - rc<uint64_t>(PROTSTART))) / sc<float>(PAGESIZE_VAR)) * PAGESIZE_VAR;

    if (mprotect(const_cast<uint8_t*>(PROTSTART), PROTLEN, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        // the source can't be written (a mapping split at vm.max_map_count, a sealed one) and the write would fault. The entry
        // keeps its jump to the launch trampoline, and that one is sent on to the land trampoline: the function's own first
        // instructions and the jump back behind them. So the hook is a detour to the function, whatever becomes of the
        // plugin. The trampolines are ours, writable for good and never reused; one aligned store
        LOG(Log::ERR, "[functionhook] unhook failed, the source can't be written: its hook now only passes to the function: {}", strerror(errno));
#if defined(__aarch64__)
        // the literal that br x17 goes by
        __atomic_store_n(rc<uint64_t*>(sc<uint8_t*>(m_launchTrampolineAddr) + 8), rc<uint64_t>(m_landTrampolineAddr), __ATOMIC_RELEASE);
#else
        const int64_t REL = rc<int64_t>(m_landTrampolineAddr) - (rc<int64_t>(m_launchTrampolineAddr) + 5);
        if (REL == sc<int32_t>(REL)) {
            // jmp rel32 over the movabs's first bytes: it leaves rax, which a variadic function reads
            uint64_t word = 0;
            memcpy(&word, m_launchTrampolineAddr, sizeof(word));
            word = (word & 0xFFFFFF0000000000) | sc<uint64_t>(sc<uint32_t>(REL)) << 8 | 0xE9;
            __atomic_store_n(rc<uint64_t*>(m_launchTrampolineAddr), word, __ATOMIC_RELEASE);
        } else // out of a jmp's reach: the movabs's address
            memcpy(sc<uint8_t*>(m_launchTrampolineAddr) + 2, &m_landTrampolineAddr, sizeof(m_landTrampolineAddr));
#endif

        // still counted as hooked: its entry is the jump. The destructor must not come back
        m_active = false;
        return false;
    }

    Plugins::hookSystem()->m_activeHooks.erase(rc<uint64_t>(m_source));

    // write back original bytes
#if defined(__aarch64__)
    // one store, as the hook's: a thread entering meanwhile fetches the branch or the instruction, never bytes of both
    uint32_t original = 0;
    memcpy(&original, m_originalBytes.data(), sizeof(original));
    __atomic_store_n(rc<uint32_t*>(m_source), original, __ATOMIC_RELEASE);
#else
    memcpy(m_source, m_originalBytes.data(), m_hookLen);
#endif
    __builtin___clear_cache(sc<char*>(m_source), sc<char*>(m_source) + m_hookLen);

    // revert mprot
    mprotect(const_cast<uint8_t*>(PROTSTART), PROTLEN, PROT_READ | PROT_EXEC);

    // reset vars
    m_active               = false;
    m_hookLen              = 0;
    m_landTrampolineAddr   = nullptr; // no unmapping, it's managed by the HookSystem
    m_launchTrampolineAddr = nullptr; // no unmapping, it's managed by the HookSystem
    m_original             = nullptr;
    m_originalBytes.clear();

    return true;
}

CFunctionHook* CHookSystem::initHook(HANDLE owner, void* source, void* destination) {
    return m_hooks.emplace_back(makeUnique<CFunctionHook>(owner, source, destination)).get();
}

bool CHookSystem::removeHook(CFunctionHook* hook) {
    std::erase_if(m_hooks, [&](const auto& other) { return other.get() == hook; });
    return true; // todo: make false if not found
}

void CHookSystem::removeAllHooksFrom(HANDLE handle) {
    std::erase_if(m_hooks, [&](const auto& other) { return other->m_owner == handle; });
}

static uintptr_t seekNewPageAddr() {
    const uint64_t PAGESIZE_VAR = sysconf(_SC_PAGE_SIZE);
    auto           MAPS         = std::ifstream("/proc/self/maps");

    uint64_t       lastStart = 0, lastEnd = 0;

    bool           anchoredToHyprland = false;

    std::string    line;
    while (std::getline(MAPS, line)) {
        CVarList props{line, 0, 's', true};

        uint64_t start = 0, end = 0;
        if (props[0].empty()) {
            LOG(Log::WARN, "seekNewPageAddr: unexpected line in self maps");
            continue;
        }

        CVarList startEnd{props[0], 0, '-', true};

        try {
            start = std::stoull(startEnd[0], nullptr, 16);
            end   = std::stoull(startEnd[1], nullptr, 16);
        } catch (std::exception& e) {
            LOG(Log::WARN, "seekNewPageAddr: unexpected line in self maps: {}", line);
            continue;
        }

        LOG(Log::DEBUG, "seekNewPageAddr: page 0x{:x} - 0x{:x}", start, end);

        if (lastStart == 0) {
            lastStart = start;
            lastEnd   = end;
            continue;
        }

        if (!anchoredToHyprland && line.contains("Hyprland")) {
            LOG(Log::DEBUG, "seekNewPageAddr: Anchored to hyprland at 0x{:x}", start);
            anchoredToHyprland = true;
        } else if (start - lastEnd > PAGESIZE_VAR * 2) {
            if (!anchoredToHyprland) {
                LOG(Log::DEBUG, "seekNewPageAddr: skipping gap 0x{:x}-0x{:x}, not anchored to Hyprland code pages yet.", lastEnd, start);
                lastStart = start;
                lastEnd   = end;
                continue;
            }

            LOG(Log::DEBUG, "seekNewPageAddr: found gap: 0x{:x}-0x{:x} ({} bytes)", lastEnd, start, start - lastEnd);
            MAPS.close();
            return lastEnd;
        }

        lastStart = start;
        lastEnd   = end;
    }

    MAPS.close();
    return 0;
}

uint64_t CHookSystem::getAddressForTrampo() {
    // yes, technically this creates a memory leak of 64B every hook creation. But I don't care.
    // tracking all the users of the memory would be painful.
    // Nobody will hook 100k times, and even if, that's only 6.4 MB. Nothing.

    SAllocatedPage* page = nullptr;
    for (auto& p : m_pages) {
        if (p.used + HOOK_TRAMPOLINE_MAX_SIZE > p.len)
            continue;

        page = &p;
        break;
    }

    if (!page)
        page = &m_pages.emplace_back();

    if (!page->addr) {
        // allocate it
        LOG(Log::DEBUG, "getAddressForTrampo: Allocating new page for hooks");
        const uint64_t PAGESIZE_VAR = sysconf(_SC_PAGE_SIZE);
        const auto     BASEPAGEADDR = seekNewPageAddr();
        for (int attempt = 0; attempt < 2; ++attempt) {
            for (int i = 0; i <= 2; ++i) {
                const auto PAGEADDR = BASEPAGEADDR + i * PAGESIZE_VAR;

                page->addr = rc<uint64_t>(mmap(rc<void*>(PAGEADDR), PAGESIZE_VAR, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
                page->len  = PAGESIZE_VAR;
                page->used = 0;

                LOG(Log::DEBUG, "Attempted to allocate 0x{:x}, got 0x{:x}", PAGEADDR, page->addr);

                if (page->addr == rc<uint64_t>(MAP_FAILED))
                    continue;
                if (page->addr != PAGEADDR && attempt == 0) {
                    munmap(rc<void*>(page->addr), PAGESIZE_VAR);
                    page->addr = 0;
                    page->len  = 0;
                    continue;
                }

                break;
            }
            if (page->addr)
                break;
        }
    }

    const auto ADDRFORCONSUMER = page->addr + page->used;

    page->used += HOOK_TRAMPOLINE_MAX_SIZE;

    LOG(Log::DEBUG, "getAddressForTrampo: Returning addr 0x{:x} for page at 0x{:x}", ADDRFORCONSUMER, page->addr);

    return ADDRFORCONSUMER;
}

// a slot of HOOK_TRAMPOLINE_MAX_SIZE that a single A64 branch reaches from SOURCE and back, 0 if there is none
uint64_t CHookSystem::getAddressForTrampoNear(uint64_t source) {
    const uint64_t PAGESIZE_VAR = sysconf(_SC_PAGE_SIZE);
    const auto     DISTANCE     = [source](uint64_t addr) { return addr > source ? addr - source : source - addr; };
    const auto     INREACH      = [&](uint64_t page) { return DISTANCE(page) < sc<uint64_t>(A64::BRANCH_RANGE) - 2 * PAGESIZE_VAR; };

    for (auto& p : m_pages) {
        if (!INREACH(p.addr) || p.used + HOOK_TRAMPOLINE_MAX_SIZE > p.len)
            continue;

        p.used += HOOK_TRAMPOLINE_MAX_SIZE;
        return p.addr + p.used - HOOK_TRAMPOLINE_MAX_SIZE;
    }

    // the free page on each side of every mapping, but those the heap and the stack grow into
    std::vector<uint64_t> candidates;
    std::ifstream         maps("/proc/self/maps");
    std::string           line;
    uint64_t              lastEnd  = 0;
    bool                  lastHeap = false;
    while (std::getline(maps, line)) {
        uint64_t start = 0, end = 0;
        if (sscanf(line.c_str(), "%lx-%lx", &start, &end) != 2)
            continue;

        if (start - lastEnd >= 2 * PAGESIZE_VAR) {
            if (lastEnd && !lastHeap && INREACH(lastEnd))
                candidates.emplace_back(lastEnd);
            if (INREACH(start - PAGESIZE_VAR) && !line.ends_with("[stack]"))
                candidates.emplace_back(start - PAGESIZE_VAR);
        }

        lastEnd  = end;
        lastHeap = line.ends_with("[heap]");
    }

    std::ranges::sort(candidates, {}, DISTANCE);

    for (const auto& ADDR : candidates) {
        const auto PAGE = mmap(rc<void*>(ADDR), PAGESIZE_VAR, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (PAGE == MAP_FAILED)
            continue;
        if (rc<uint64_t>(PAGE) != ADDR) {
            munmap(PAGE, PAGESIZE_VAR);
            continue;
        }

        LOG(Log::DEBUG, "getAddressForTrampoNear: a page at 0x{:x} for 0x{:x}", ADDR, source);
        m_pages.emplace_back(SAllocatedPage{.addr = ADDR, .len = PAGESIZE_VAR, .used = HOOK_TRAMPOLINE_MAX_SIZE});
        return ADDR;
    }

    return 0;
}
