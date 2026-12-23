/* Guest address space (from Woohoo! Flight School). */
#include "cpu.h"
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#elif defined(__SWITCH__)
#include "nx.h"
#else
#include <sys/mman.h>
#endif

uint8_t *g_mem;

#ifdef _WIN32
/* Windows: the 4 GiB are only reserved; a page is committed (zero-filled) the first time anything touches it, as Linux's
   MAP_NORESERVE does, so the commit charge stays near what the game uses */
static LONG CALLBACK commit_on_touch(EXCEPTION_POINTERS *e) {
    EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *a = (uint8_t *)r->ExceptionInformation[1];
    if (a < g_mem || a >= g_mem + ((size_t)1 << 32)) return EXCEPTION_CONTINUE_SEARCH;
    uint8_t *chunk = g_mem + (((size_t)(a - g_mem)) & ~(size_t)0xffff);
    return VirtualAlloc(chunk, 0x10000, MEM_COMMIT, PAGE_READWRITE) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}
#endif

int rt_mem_init(void) {
#ifdef _WIN32
    g_mem = VirtualAlloc(NULL, (SIZE_T)1 << 32, MEM_RESERVE, PAGE_READWRITE);
    if (!g_mem) return -1;
    AddVectoredExceptionHandler(1, commit_on_touch);
    return 0;
#elif defined(__SWITCH__)
    size_t size;   /* reserved; the parts the game is given committed as it is given them (nx.c) */
    g_mem = rf_nx_guest_memory(&size);
    return g_mem ? 0 : -1;
#else
    void *p = mmap(NULL, (size_t)1 << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return -1;
    g_mem = p;
    return 0;
#endif
}

/* Windows: commit guest pages before the OS itself reads or writes them (file I/O does not fault into
   commit_on_touch, it just fails) */
void rt_mem_commit(uint32_t addr, size_t len) {
#ifdef _WIN32
    if (!len) return;
    uint64_t lo = addr & ~0xffffull, hi = ((uint64_t)addr + len + 0xffff) & ~0xffffull;
    if (hi > (1ull << 32)) hi = 1ull << 32;
    VirtualAlloc(g_mem + lo, (SIZE_T)(hi - lo), MEM_COMMIT, PAGE_READWRITE);
#elif defined(__SWITCH__)
    rf_nx_guest_commit(addr, len);
#else
    (void)addr; (void)len;
#endif
}

/* Writes to guest memory that the GPU's caches must see (#37): the game's data-cache flushes and GX commands (gsp.c),
   file reads (fs.c), the renderer's own write-backs (pica_vk.c). Each 4 KiB page holds the generation of its last such
   write; a cached texture or target none of whose pages is newer than its hash need not be hashed again. Re-hashing every
   texture and target in each command list that used it (about 15 a frame) was 40% of the GX thread's list time on a PC.
   The generation is taken after the bytes are written, and a cache notes it before it hashes, so a write racing a hash is
   seen the next time. */
static uint32_t *page_gen;   /* 1 Mi pages: the whole 4 GiB */
static uint32_t gen_now = 1, gen_floor;
static uint32_t *pages(void) {
    uint32_t *p = __atomic_load_n(&page_gen, __ATOMIC_ACQUIRE);
    if (p) return p;
    uint32_t *n = calloc((size_t)1 << 20, sizeof *n), *expected = NULL;
    if (!n) return NULL;
    if (!__atomic_compare_exchange_n(&page_gen, &expected, n, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { free(n); return expected; }
    return n;
}
void rt_mem_written(uint32_t start, uint32_t end) {
    uint32_t *p = pages();
    const uint32_t g = __atomic_add_fetch(&gen_now, 1, __ATOMIC_ACQ_REL);
    if (!p) { __atomic_store_n(&gen_floor, g, __ATOMIC_RELEASE); return; }
    if (end <= start) return;
    for (uint32_t i = start >> 12, last = (end - 1) >> 12; ; i++) { __atomic_store_n(&p[i], g, __ATOMIC_RELEASE); if (i == last) break; }
}
void rt_mem_written_all(void) { __atomic_store_n(&gen_floor, __atomic_add_fetch(&gen_now, 1, __ATOMIC_ACQ_REL), __ATOMIC_RELEASE); }
uint32_t rt_mem_gen(void) { return __atomic_load_n(&gen_now, __ATOMIC_ACQUIRE); }
int rt_mem_written_since(uint32_t start, uint32_t end, uint32_t gen) {
    if (__atomic_load_n(&gen_floor, __ATOMIC_ACQUIRE) > gen) return 1;
    const uint32_t *p = pages();
    if (!p) return 1;
    if (end <= start) return 0;
    for (uint32_t i = start >> 12, last = (end - 1) >> 12; ; i++) { if (__atomic_load_n(&p[i], __ATOMIC_ACQUIRE) > gen) return 1; if (i == last) break; }
    return 0;
}

/* write tmp over dst (rename() does not replace an existing file on Windows) */
int rt_replace_file(const char *tmp, const char *dst) {
#ifdef _WIN32
    return MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
#else
    return rename(tmp, dst);
#endif
}

