// Runs Samus Returns' recompiled code natively: loads the module built from the player's dump
// (rf_aot.dll / librf_aot.so, the same library the Azahar-based build loads; see
// src/core/arm/rf_aot/aot_generated.h), looks up the function for each guest PC, and runs guest
// threads function to function. There is no emulator behind it: system calls go to the HLE kernel
// (kernel.c), and code the module lacks is reported (there is no JIT to fall back on).

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstddef>
#include <string>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include "aot_generated.h"
#include "rf/rf.h"
#include "cpu.h"

#ifndef RF_AOT_RUNTIME_SHA256
#error "RF_AOT_RUNTIME_SHA256 must be defined (the SHA-256 of aot_runtime.h)"
#endif

// cpu.h mirrors RfAot::Ctx for the C runtime.
static_assert(sizeof(CPU) == sizeof(RfAot::Ctx));
#define SAME(a, b) static_assert(offsetof(CPU, a) == offsetof(RfAot::Ctx, b))
SAME(r, r);
SAME(n, n);
SAME(cf, c);
SAME(v, v);
SAME(q, q);
SAME(ge, ge);
SAME(cpsr_rest, cpsr_rest);
SAME(thumb, thumb);
SAME(s, s);
SAME(fpscr, fpscr);
SAME(tls, tls_ro);
SAME(tls_rw, tls_rw);
SAME(ticks, ticks);
SAME(budget, budget);
SAME(exit, exit);
SAME(svc, svc);
SAME(excl_valid, excl_valid);
SAME(excl_addr, excl_addr);
SAME(excl_value, excl_value);
SAME(pages, pages);
SAME(mem, mem);
#undef SAME

namespace {

const RfAot::Module* module;
bool code_modded;   // a game mod changed the code (rt_code_changed)
const RfAot::RegionSpan* spans;   // each function's addresses (rf_aot_region_spans; libraries built before it lack it)
RfAot::u32 span_count;
std::vector<RfAot::Handler> arm_handlers; // by (pc - text base) / 4
std::unordered_map<uint32_t, RfAot::Handler> thumb_handlers;
std::vector<uint8_t*> pages; // every guest page, straight into g_mem

/// A time slice in ARM11 cycles: long-running code returns to the dispatcher this often (at loop
/// heads), so other guest threads get a turn (kernel.c k_slice_end).
constexpr uint64_t kSlice = 268'111'856ull / 1000; // about 1 ms of the 3DS's CPU

/// PWR_INTERP=<hex lo>-<hex hi>[,...] or "all" (a test): the game's code in those ranges runs on the fallback
/// interpreter instead of the module, to tell a recompiler bug from a runtime one by bisection.
struct InterpRange { uint32_t lo, hi; };
InterpRange interp_ranges[16];
int interp_count = -1;
bool ForceInterp(uint32_t pc) {
    if (interp_count < 0) {
        interp_count = 0;
        if (const char* e = std::getenv("PWR_INTERP")) {
            if (!std::strcmp(e, "all")) interp_ranges[interp_count++] = {0, 0xFFFFFFFFu};
            while (*e && interp_count < 16 && std::strcmp(e, "all")) {
                char* x; const uint32_t lo = static_cast<uint32_t>(std::strtoul(e, &x, 16)); uint32_t hi = lo;
                if (*x == '-') hi = static_cast<uint32_t>(std::strtoul(x + 1, &x, 16));
                interp_ranges[interp_count++] = {lo, hi};
                e = *x ? x + 1 : x;
            }
            std::fprintf(stderr, "dispatch: %d address range(s) interpreted (PWR_INTERP)\n", interp_count);
        }
    }
    for (int i = 0; i < interp_count; i++) if (pc >= interp_ranges[i].lo && pc < interp_ranges[i].hi) return true;
    return false;
}

/// The functions run last, by where they start: the game's calls and returns all come through rt_run, and arm_handlers has 8
/// bytes for each of its instructions, 15 MB, so nearly every look there waited for memory: 9% of the game's thread on the
/// Switch (Federation Force's mission, 2026-12-22). An entry: the pc (bit 0: Thumb) and the handler's distance from
/// near_base. In pairs: the other of a pair holds what this one pushed out. Hooked functions have bit 1 set too, which no pc
/// looked for has, so rt_run looks for hooks only on its slow path. Whatever changes the handlers or the hooks empties it (NearForget).
constexpr uint32_t kNear = 32768;   // (a mission's frame: 51,000 calls and returns to 7,800 places; with 16384 5.5% missed, with this 3.6%, 2% being hooks)
std::atomic<uint64_t> recent[kNear];
std::atomic<uint32_t> near_changes;
uintptr_t near_base;   // the lowest handler (0: not used)
inline uint32_t NearSlot(uint32_t key) { return (key >> 2) & (kNear - 1); }
void NearForget() {   // (each slot with a pc that is never looked for there)
    near_changes.fetch_add(1);
    for (uint32_t i = 0; i < kNear; i++) recent[i].store(static_cast<uint64_t>((i ^ 2) << 2) << 32, std::memory_order_relaxed);
}
}  // namespace (reopened below)
// (a test) from now on all of the game's code on the fallback interpreter, as PWR_INTERP=all (rf/ff_patches.cpp, with
// rt_watch_set: who reads a field of an object found while the game runs)
extern "C" void rt_interp_all_now(void) {
    ForceInterp(0);
    if (interp_count < 16) interp_ranges[interp_count++] = {0, 0xFFFFFFFFu};
    NearForget();
}
namespace {

RfAot::Handler Lookup(uint32_t pc, uint32_t thumb) {
    if (interp_count != 0 && ForceInterp(pc)) return nullptr;
    const uint32_t offset = pc - module->text_base;
    if (offset >= module->text_size) {
        return nullptr;
    }
    if (thumb) {
        const auto it = thumb_handlers.find(pc);
        return it != thumb_handlers.end() ? it->second : nullptr;
    }
    return (pc & 3) ? nullptr : arm_handlers[offset / 4];
}

// Slow paths: accesses across a page boundary (all memory is one block here).
uint8_t Read8(void*, uint32_t a) {
    return rd8(a);
}
uint16_t Read16(void*, uint32_t a) {
    return static_cast<uint16_t>(rd16(a));
}
uint32_t Read32(void*, uint32_t a) {
    return rd32(a);
}
void Write8(void*, uint32_t a, uint8_t v) {
    wr8(a, v);
}
void Write16(void*, uint32_t a, uint16_t v) {
    wr16(a, v);
}
void Write32(void*, uint32_t a, uint32_t v) {
    wr32(a, v);
}
bool WriteExclusive32(void*, uint32_t a, uint32_t v, uint32_t expected) {
    return __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(g_mem + a), &expected, v, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
bool WriteExclusive64(void*, uint32_t a, uint64_t v, uint64_t expected) {
    return __atomic_compare_exchange_n(reinterpret_cast<uint64_t*>(g_mem + a), &expected, v, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

[[noreturn]] void Missing(CPU* c, const char* why) {
    std::fprintf(stderr,
                 "native: %s at %08x (%s)\n"
                 "    r0=%08x r1=%08x r2=%08x r3=%08x r4=%08x r5=%08x r6=%08x r7=%08x\n"
                 "    r8=%08x r9=%08x r10=%08x r11=%08x r12=%08x sp=%08x lr=%08x\n",
                 why, c->r[15], c->thumb ? "Thumb" : "ARM", c->r[0], c->r[1], c->r[2], c->r[3], c->r[4],
                 c->r[5], c->r[6], c->r[7], c->r[8], c->r[9], c->r[10], c->r[11], c->r[12], c->r[13],
                 c->r[14]);
    if (const char* out = std::getenv("RF_NATIVE_ENTRIES_OUT")) {
        // Like the emulator's recomp-jit-entries file: build_module.py --extra takes it.
        if (FILE* f = std::fopen(out, "a")) {
            std::fprintf(f, "0x%08X 1\n", c->r[15] | c->thumb);
            std::fclose(f);
        }
    }
    std::fflush(stderr);
    std::abort();
}

// Code the module lacks: logged once per address, to stderr and to the entries file (main.c: user/rf/
// recomp-jit-entries-core-native.txt, which the launcher's next build takes with --extra like the emulator's).
std::mutex missing_lock;
std::unordered_set<uint32_t> missing_seen;   // reported in this run
std::unordered_set<uint32_t> listed;         // already in the entries file (from earlier runs too)
std::string entries_file;
uint32_t quiet_lo, quiet_hi;
std::vector<std::pair<uint32_t, uint32_t>> quiet_spans;   // functions turned off on purpose (rt_code_patchable), at boot
// A host function called on entry to one guest function (ARM), before its code runs (rt_set_call_hook): every call goes
// through Lookup here, so this needs no change to the recompiled code.
uint32_t hook_pc = 0xFFFFFFFFu;
void (*hook_fn)(CPU*) = nullptr;   // code put in memory on purpose (Samus Returns' suit swap stub): interpreted silently
// more hooks (rt_add_call_hook): a few entries, checked only when the pc's low bits match one of them
constexpr int kMaxHooks = 32;
uint32_t hook_pcs[kMaxHooks];
void (*hook_fns[kMaxHooks])(CPU*);
int hook_count;
uint64_t hook_bits;   // bit (pc >> 2) & 63 of each hooked pc

void NoteMissing(const CPU* c) {
    const uint32_t at = c->r[15] | c->thumb;
    if (c->r[15] >= quiet_lo && c->r[15] < quiet_hi) {
        return;
    }
    for (const auto& [lo, hi] : quiet_spans) {
        if (c->r[15] >= lo && c->r[15] < hi) return;
    }
    // With a game mod's code the interpreter runs the functions it changed and the code it added: neither belongs in
    // the list for the next build of the game's own code.
    if (code_modded) {
        return;
    }
    std::lock_guard<std::mutex> lock(missing_lock);
    if (!missing_seen.insert(at).second) {
        return;
    }
    std::fprintf(stderr, "native: interpreting %08x (%s): the native code lacks it (lr=%08x)\n", c->r[15],
                 c->thumb ? "Thumb" : "ARM", c->r[14]);
    const char* out = std::getenv("RF_NATIVE_ENTRIES_OUT");
    const std::string path = out ? out : entries_file;
    if (path.empty() || !listed.insert(at).second) {
        return;
    }
    const bool fresh = [&] { FILE* r = std::fopen(path.c_str(), "rb"); if (!r) return true; std::fclose(r); return false; }();
    if (FILE* f = std::fopen(path.c_str(), "a")) {
        if (fresh) {
            std::fprintf(f, "# recomp-force: code the native code lacked (odd = Thumb), for the next build\n");
        }
        std::fprintf(f, "0x%08X 1\n", at);
        std::fclose(f);
    }
}

// Interprets (interp_full.c) until the program counter reaches code the module has: 0 there, 1 the slice ended,
// 2 a system call, -1 an instruction the interpreter does not know.
int InterpretUntilKnown(CPU* c, RfAot::Ctx& ctx) {
    for (;;) {
        const int r = rt_interpret_step(c);
        if (r < 0) {
            return -1;
        }
        if (r == 1) {
            return 2;
        }
        if (ctx.r[15] == EXIT_MAGIC || Lookup(ctx.r[15], ctx.thumb) != nullptr) {
            return 0;
        }
        if (++ctx.ticks >= ctx.budget) {
            ctx.exit = RfAot::Exit::Branch;
            return 1;
        }
    }
}

} // namespace

extern "C" void rt_set_call_hook(uint32_t pc, void (*fn)(CPU*)) {
    hook_fn = fn;
    hook_pc = fn ? pc : 0xFFFFFFFFu;
    NearForget();
}
// another hook (on an ARM function's entry); 0 when the table is full. Set before the game runs the function.
extern "C" int rt_add_call_hook(uint32_t pc, void (*fn)(CPU*)) {
    if (hook_count == kMaxHooks || !fn) return 0;
    hook_pcs[hook_count] = pc; hook_fns[hook_count] = fn; hook_count++;
    hook_bits |= 1ull << ((pc >> 2) & 63);
    NearForget();
    return 1;
}

extern "C" void rt_quiet_range(uint32_t lo, uint32_t hi) {
    quiet_lo = lo;
    quiet_hi = hi;
}

extern "C" void rt_set_entries_file(const char* path) {
    std::lock_guard<std::mutex> lock(missing_lock);
    entries_file = path ? path : "";
    if (FILE* f = path ? std::fopen(path, "rb") : nullptr) {   // the addresses listed by earlier runs are not added again
        char line[128];
        while (std::fgets(line, sizeof line, f)) {
            if (line[0] != '#') listed.insert(static_cast<uint32_t>(std::strtoul(line, nullptr, 0)));
        }
        std::fclose(f);
    }
}

extern "C" int rt_module_load(const char* path) {
#ifdef _WIN32
    const int wide = MultiByteToWideChar(CP_UTF8, 0, path, -1, nullptr, 0);
    std::wstring wpath(static_cast<size_t>(wide), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath.data(), wide);
    HMODULE lib = LoadLibraryExW(wpath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!lib) {
        std::fprintf(stderr, "native: cannot load %s (error %lu)\n", path, GetLastError());
        return -1;
    }
    auto get = reinterpret_cast<const RfAot::Module* (*)()>(GetProcAddress(lib, "rf_aot_module"));
    auto get_spans = reinterpret_cast<const RfAot::RegionSpan* (*)(RfAot::u32*)>(GetProcAddress(lib, "rf_aot_region_spans"));
#else
    void* lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::fprintf(stderr, "native: cannot load %s (%s)\n", path, dlerror());
        return -1;
    }
    auto get = reinterpret_cast<const RfAot::Module* (*)()>(dlsym(lib, "rf_aot_module"));
    auto get_spans = reinterpret_cast<const RfAot::RegionSpan* (*)(RfAot::u32*)>(dlsym(lib, "rf_aot_region_spans"));
#endif
    if (get_spans) spans = get_spans(&span_count);
    module = get ? get() : nullptr;
    if (!module || module->version != RfAot::kModuleVersion ||
        module->ctx_size != sizeof(RfAot::Ctx) ||
        std::strncmp(module->runtime_sha256, RF_AOT_RUNTIME_SHA256, 64) != 0) {
        std::fprintf(stderr, "native: %s was built for another version of the recompiler\n", path);
        module = nullptr;
        return -1;
    }
    arm_handlers.assign(module->text_size / 4 + 1, nullptr);
    size_t entries = 0;
    for (uint32_t s = 0; s < module->shard_count; ++s) {
        const auto& shard = module->shards[s];
        for (uint32_t i = 0; i < *shard.count; ++i) {
            const auto& e = shard.entries[i];
            if (!e.handler || e.pc - module->text_base >= module->text_size) {
                continue;
            }
            if (e.thumb) {
                thumb_handlers.emplace(e.pc, e.handler);
            } else {
                arm_handlers[(e.pc - module->text_base) / 4] = e.handler;
            }
            ++entries;
        }
    }
    near_base = UINTPTR_MAX;
    uintptr_t top = 0;
    const auto span = [&](RfAot::Handler h) { if (h) { near_base = std::min(near_base, reinterpret_cast<uintptr_t>(h)); top = std::max(top, reinterpret_cast<uintptr_t>(h)); } };
    for (const RfAot::Handler h : arm_handlers) span(h);
    for (const auto& t : thumb_handlers) span(t.second);
    if (top < near_base || top - near_base > UINT32_MAX) near_base = 0;
    NearForget();
    pages.resize(1u << 20);
    for (uint32_t i = 0; i < (1u << 20); ++i) {
        pages[i] = g_mem + (static_cast<size_t>(i) << 12);
    }
    std::fprintf(stderr, "native: %zu entry points in %u shards from %s\n", entries,
                 module->shard_count, path);
    if (const char* list = std::getenv("PWR_CALL_TRACE")) {   // <hex>[,<hex>...]: each call of those ARM functions
        for (const char* p = list; *p;) {
            char* end;
            const unsigned long pc = std::strtoul(p, &end, 16);
            if (end == p) break;
            rt_add_call_hook(static_cast<uint32_t>(pc), [](CPU* c) {
                std::fprintf(stderr, "call %08x r0=%08x r1=%08x r2=%08x r3=%08x lr=%08x\n", c->r[15], c->r[0], c->r[1],
                             c->r[2], c->r[3], c->r[14]);
            });
            p = *end == ',' ? end + 1 : end;
        }
    }
    return 0;
}

// Turns off every recompiled function covering one of `words` (sorted), so the fallback interpreter runs that code as
// memory has it; calls between the functions go through Lookup, so the others stay recompiled. `quiet`: their code is
// not listed as code the module lacks. The functions' number and their entry points'.
static std::pair<size_t, size_t> TurnOff(const std::vector<uint32_t>& words, bool quiet, const char* trace) {
    std::unordered_set<RfAot::Handler> off;
    for (RfAot::u32 i = 0; i < span_count; ++i) {
        const auto& s = spans[i];
        const auto it = std::lower_bound(words.begin(), words.end(), s.lo & ~3u);
        if (it == words.end() || *it >= s.hi) continue;
        if (trace && std::getenv(trace)) {
            std::fprintf(stderr, "native: %08x in function %08x [%08x, %08x) runs on the interpreter\n", *it, s.entry, s.lo,
                         s.hi);
        }
        if (quiet) quiet_spans.emplace_back(s.lo & ~3u, s.hi);
        if (const RfAot::Handler h = Lookup(s.entry, s.thumb)) off.insert(h);
    }
    size_t entries = 0;
    for (auto& h : arm_handlers) {
        if (h && off.count(h)) {
            h = nullptr;
            ++entries;
        }
    }
    for (auto it = thumb_handlers.begin(); it != thumb_handlers.end();) {
        if (off.count(it->second)) {
            it = thumb_handlers.erase(it);
            ++entries;
        } else {
            ++it;
        }
    }
    return {off.size(), entries};
}

// Instructions the extras rewrite while the game runs that this native code does not check (rf/patches.cpp: added after
// players built theirs): the functions covering them run on the interpreter, which reads them as memory has them.
extern "C" void rt_code_patchable(const uint32_t* words, uint32_t count) {
    if (!module || !count) return;
    if (!spans) {
        std::fprintf(stderr, "native: this native code was built before 2026-11-02: %u of the extras' instructions do not "
                             "change the game until it is rebuilt (launcher, Native code)\n", count);
        return;
    }
    std::vector<uint32_t> sorted(words, words + count);
    std::sort(sorted.begin(), sorted.end());
    const auto [functions, entries] = TurnOff(sorted, true, "PWR_CODE_MOD_TRACE");
    std::fprintf(stderr, "native: %u of the extras' instructions: %zu functions (%zu entry points) run on the interpreter\n",
                 count, functions, entries);
}

// A game mod changed the code (main.c): every recompiled function covering a changed word is turned off, so the
// fallback interpreter runs the code as the mod left it there. Code a mod adds outside them has no recompiled code in
// any case.
extern "C" void rt_code_changed(uint32_t base, const uint8_t* original, uint32_t original_size, const uint8_t* modded,
                                uint32_t modded_size) {
    if (!module) return;
    code_modded = true;
    NearForget();
    std::vector<uint32_t> changed;
    for (uint32_t a = module->text_base; a + 4 <= module->text_base + module->text_size; a += 4) {
        const uint32_t at = a - base;
        uint32_t was = 0, now = 0;
        if (at + 4 <= original_size) std::memcpy(&was, original + at, 4);
        if (at + 4 <= modded_size) std::memcpy(&now, modded + at, 4);
        if (was != now) changed.push_back(a);
    }
    if (changed.empty()) {
        std::fprintf(stderr, "native: the game mods add code but change none of the recompiled code\n");
        return;
    }
    if (!spans) {
        std::fprintf(stderr, "native: a game mod changes %zu words of the game's code, but this native code was built "
                             "before game mods could change it: rebuild it in the launcher (Native code). Until then the "
                             "recompiled code runs the game's own code there.\n", changed.size());
        return;
    }
    const auto [functions, entries] = TurnOff(changed, false, "PWR_CODE_MOD_TRACE");
    std::fprintf(stderr, "native: a game mod changes %zu words of the game's code: %zu functions (%zu entry points) run "
                         "on the interpreter\n", changed.size(), functions, entries);
}

extern "C" int rt_has_code(uint32_t pc) {
    return module && Lookup(pc & ~1u, pc & 1) != nullptr;
}

extern "C" void rt_cpu_init(CPU* c, uint32_t entry) {
    std::memset(c, 0, sizeof(*c));
    c->cpsr_rest = 0x10;     // user mode
    c->fpscr = 0x03C00000;   // RunFast: default NaN, flush to zero, round to nearest
    c->thumb = entry & 1;
    c->r[15] = entry & ~1u;
    c->pages = pages.data();
    c->mem = {nullptr, Read8, Read16, Read32, Write8, Write16, Write32, WriteExclusive32,
              WriteExclusive64};
}

/// The guest's MXCSR while its code runs; the host's around system calls.
class GuestMxcsr {
public:
    explicit GuestMxcsr(uint32_t fpscr) : host(_mm_getcsr()) {
        Enter(fpscr);
    }
    ~GuestMxcsr() {
        Leave();
    }
    void Enter(uint32_t fpscr) {
        _mm_setcsr(RfAot::MxcsrFor(fpscr, host));
#ifdef __SWITCH__
        // The processor's own default-NaN mode with the guest's: the Switch's code relies on it (flat/aot_flat.h); the
        // Android library's looks at each result itself, which then changes nothing. (_mm_setcsr clears it.)
        if (fpscr & RfAot::FpscrDn) rf_a64_set_fpcr(rf_a64_fpcr() | 1ull << 25);
#endif
    }
    void Leave() {
        _mm_setcsr(host);
    }

private:
    uint32_t host;
};

extern "C" void rt_run(CPU* c) {
    auto& ctx = *reinterpret_cast<RfAot::Ctx*>(c);
    GuestMxcsr mxcsr(ctx.fpscr);
    struct Depth {   // save states never stop a thread inside a nested call (kernel.c k_freeze)
        Depth() { k_nest(1); }
        ~Depth() { k_nest(-1); }
    } depth;
    for (;;) {
        if (ctx.r[15] == EXIT_MAGIC || k_abandoned()) {
            return;
        }
        ctx.ticks = 0;
        ctx.budget = k_preempt_take() ? 0 : kSlice;
        ctx.exit = RfAot::Exit::Branch;
        RfAot::Handler handler;
        for (;;) {
            const uint32_t key = ctx.r[15] | ctx.thumb, slot = NearSlot(key);
            uint64_t e = recent[slot].load(std::memory_order_relaxed);
            if (static_cast<uint32_t>(e >> 32) != key) e = recent[slot ^ 1].load(std::memory_order_relaxed);
            if (static_cast<uint32_t>(e >> 32) == key) {
                handler = reinterpret_cast<RfAot::Handler>(near_base + static_cast<uint32_t>(e));
            } else {
                const uint32_t changes = near_changes.load();
                bool hooked = false, known = false;
                for (const uint32_t at : {slot, slot ^ 1}) {   // (a hooked one seen before)
                    e = recent[at].load(std::memory_order_relaxed);
                    if (static_cast<uint32_t>(e >> 32) == (key | 2) && !ctx.thumb) { known = true; handler = reinterpret_cast<RfAot::Handler>(near_base + static_cast<uint32_t>(e)); break; }
                }
                if (!known && (handler = Lookup(ctx.r[15], ctx.thumb)) == nullptr) {
                    break;
                }
                if (ctx.r[15] == hook_pc && !ctx.thumb) {
                    hooked = true;
                    hook_fn(c);
                    if (k_abandoned()) {   // the hook waited (gsp.c) while a save state was loaded
                        return;
                    }
                }
                if ((hook_bits >> ((ctx.r[15] >> 2) & 63)) & 1 && !ctx.thumb) {
                    for (int i = 0; i < hook_count; i++) if (hook_pcs[i] == ctx.r[15]) { hooked = true; hook_fns[i](c); }
                }
                if (!known && near_base && interp_count == 0) {
                    recent[slot ^ 1].store(recent[slot].load(std::memory_order_relaxed), std::memory_order_relaxed);
                    recent[slot].store(static_cast<uint64_t>(key | (hooked ? 2 : 0)) << 32 | static_cast<uint32_t>(reinterpret_cast<uintptr_t>(handler) - near_base), std::memory_order_relaxed);
                    if (near_changes.load() != changes) NearForget();   // (changed meanwhile)
                }
            }
            handler(ctx);
            if (ctx.exit != RfAot::Exit::Branch || ctx.ticks >= ctx.budget) {
                break;
            }
        }
        if (!handler) {
            if (ctx.r[15] == EXIT_MAGIC) {
                return;
            }
            // Code the module lacks (reached only through a pointer computed at run time): the emulator-based
            // build runs it on its JIT; here the fallback interpreter runs it until it reaches the module's code.
            if (interp_count == 0 || !ForceInterp(c->r[15])) NoteMissing(c);   // PWR_INTERP's ranges are not missing
            const int r = InterpretUntilKnown(c, ctx);
            if (r < 0) {
                mxcsr.Leave();
                Missing(c, "no recompiled code, and an instruction the fallback interpreter cannot run");
            }
            if (r == 0) {
                continue;
            }
        }
        switch (ctx.exit) {
        case RfAot::Exit::Branch:
            // The slice ran out: a scheduling point, like a system call.
            mxcsr.Leave();
            k_slice_end();
            mxcsr.Enter(ctx.fpscr);
            break;
        case RfAot::Exit::Svc:
            mxcsr.Leave();
            rt_svc(c, ctx.svc, ctx.r[15] - (ctx.thumb ? 2 : 4));
            mxcsr.Enter(ctx.fpscr);
            break;
        case RfAot::Exit::Interpret:
        case RfAot::Exit::Patched:
            // Samus Returns' cheats: the frame limiter's trap (rf/cheats.cpp) runs the setter calls waiting for the
            // game thread; then the limiter's own instruction, put back, runs here.
            if (ctx.exit == RfAot::Exit::Patched && rf_game_hook(c) == 0) {
                if (rt_interpret_step(c) != 0) {
                    mxcsr.Leave();
                    Missing(c, "the frame limiter's first instruction");
                }
                break;
            }
            // One instruction (interp.c); the next one is always a resume point of the module.
            if (rt_interpret_one(c) != 0) {
                mxcsr.Leave();
                Missing(c, ctx.exit == RfAot::Exit::Patched ? "a patched instruction interp.c cannot run"
                                                             : "an instruction interp.c cannot run");
            }
            break;
        }
    }
}
