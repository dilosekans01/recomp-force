/* nx_malloc.c: small memory blocks without the C library's lock (the Switch).
 *
 * devkitA64's malloc has one lock for the whole program, and a taken one goes to the kernel. Mesa's shader compiler does
 * little else than allocate: two or three threads of it at once took 7 s a shader instead of 0.3, and in play the renderer,
 * the presenter and the game's threads waited for each other at it (2026-12-22, measured on the console). Here each thread
 * keeps its own free blocks for each size up to 4 KB, taken from and given back to a common store a batch at a time; bigger
 * ones are the C library's as before. The linker sends _malloc_r and the others here (--wrap), so malloc, free, new and
 * the libraries' use of them all come through. A block's size is known by the 64 KB of the heap it lies in, so any thread
 * may free it. */
#ifdef __SWITCH__
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <switch.h>

struct _reent;
void *__real__malloc_r(struct _reent *r, size_t n);
void __real__free_r(struct _reent *r, void *p);
void *__real__realloc_r(struct _reent *r, void *p, size_t n);
void *__real__calloc_r(struct _reent *r, size_t a, size_t b);
void *__real__memalign_r(struct _reent *r, size_t align, size_t n);

#define SMALL_MAX 4096u
#define PAGE_BITS 16
#define REGION (1u << 20)           /* taken from the C library at a time */
#define CLASSES 32
static const uint16_t class_size[CLASSES] = { 0, 16, 32, 48, 64, 80, 96, 112, 128, 144, 160, 176, 192, 208, 224, 240, 256,
    320, 384, 448, 512, 640, 768, 896, 1024, 1280, 1536, 2048, 2560, 3072, 4096, 0 };
static uint8_t class_of64[SMALL_MAX / 64 + 1];   /* over 256 bytes: by (n + 63) / 64 */
static uint8_t page_class[65536];                /* each 64 KB of the heap: the class of its blocks, 0: the C library's */
static uintptr_t heap_lo, heap_hi;
extern char *fake_heap_start, *fake_heap_end;

typedef struct Block { struct Block *next, *next_batch; } Block;   /* (next_batch: in a batch's first) */
typedef struct { Block *head, *spare; uint32_t n; } Cache;         /* spare: a whole batch */
static __thread Cache cache[CLASSES];
static __thread int only_real;     /* inside the C library's own: its calls among themselves are its */
static struct { Mutex lock; Block *batches; char *at, *end; } store[CLASSES];
static Mutex region_lock; static char *region_at, *region_end;
int g_nx_malloc_off;               /* a test: new blocks from the C library */

static uint32_t batch_of(uint32_t c) { const uint32_t k = 8192u / class_size[c]; return k > 64 ? 64 : k < 4 ? 4 : k; }
static void init(void) {
    mutexLock(&region_lock);
    if (!heap_lo) {
        uint32_t c = 17;
        for (uint32_t i = 5; i <= SMALL_MAX / 64; i++) { while (class_size[c] < i * 64) c++; class_of64[i] = (uint8_t)c; }
        heap_hi = (uintptr_t)fake_heap_end;
        __atomic_store_n(&heap_lo, (uintptr_t)fake_heap_start & ~(uintptr_t)0xffff, __ATOMIC_RELEASE);
    }
    mutexUnlock(&region_lock);
}
static inline uint32_t class_for(size_t n) { return n <= 256 ? (n ? (uint32_t)(n + 15) >> 4 : 1) : class_of64[(n + 63) >> 6]; }
static inline uint32_t class_at(const void *p) {
    const uintptr_t a = (uintptr_t)p;
    if (a < heap_lo || a >= heap_hi) return 0;
    const uintptr_t k = (a - heap_lo) >> PAGE_BITS;
    return k < sizeof page_class ? page_class[k] : 0;
}
static char *new_page(struct _reent *r, uint32_t c) {   /* 64 KB for a class */
    char *p = NULL;
    mutexLock(&region_lock);
    if (region_at == region_end) {
        only_real++; region_at = __real__memalign_r(r, 1u << PAGE_BITS, REGION); only_real--;
        region_end = region_at ? region_at + REGION : NULL;
    }
    if (region_at && (((uintptr_t)region_at - heap_lo) >> PAGE_BITS) < sizeof page_class) { p = region_at; region_at += 1u << PAGE_BITS; }
    mutexUnlock(&region_lock);
    if (p) __atomic_store_n(&page_class[((uintptr_t)p - heap_lo) >> PAGE_BITS], (uint8_t)c, __ATOMIC_RELEASE);
    return p;
}
static Block *refill(struct _reent *r, uint32_t c) {   /* a batch from the store: a chain */
    const uint32_t size = class_size[c], want = batch_of(c);
    mutexLock(&store[c].lock);
    Block *b = store[c].batches;
    if (b) { store[c].batches = b->next_batch; mutexUnlock(&store[c].lock); return b; }
    if ((size_t)(store[c].end - store[c].at) < size) {
        char *p = new_page(r, c);
        if (!p) { mutexUnlock(&store[c].lock); return NULL; }
        store[c].at = p; store[c].end = p + (1u << PAGE_BITS);
    }
    char *at = store[c].at; uint32_t n = (uint32_t)((size_t)(store[c].end - at) / size); if (n > want) n = want;
    store[c].at = at + (size_t)n * size;
    mutexUnlock(&store[c].lock);
    for (uint32_t i = 0; i < n; i++) ((Block *)(at + (size_t)i * size))->next = i + 1 < n ? (Block *)(at + (size_t)(i + 1) * size) : NULL;
    return (Block *)at;
}
static void give_back(uint32_t c, Block *b) {
    mutexLock(&store[c].lock); b->next_batch = store[c].batches; store[c].batches = b; mutexUnlock(&store[c].lock);
}
static void *small_malloc(struct _reent *r, size_t n) {
    if (!heap_lo) init();
    const uint32_t c = class_for(n);
    Cache *k = &cache[c];
    Block *b = k->head;
    if (!b) {
        if (k->spare) { b = k->spare; k->spare = NULL; k->n = batch_of(c); }
        else { b = refill(r, c); if (!b) return NULL; k->n = batch_of(c); }   /* (n: at least as many as there are) */
    }
    k->head = b->next; if (k->n) k->n--;
    return b;
}
static void small_free(void *p, uint32_t c) {
    Cache *k = &cache[c]; Block *b = p;
    if (k->n >= batch_of(c)) {   /* a batch: put aside, the one before it given back */
        if (k->spare) give_back(c, k->spare);
        k->spare = k->head; k->head = NULL; k->n = 0;
    }
    b->next = k->head; k->head = b; k->n++;
}
void nx_malloc_thread_end(void) {   /* its free blocks to the others */
    for (uint32_t c = 1; c < CLASSES - 1; c++) {
        Cache *k = &cache[c];
        if (k->head) give_back(c, k->head);
        if (k->spare) give_back(c, k->spare);
        *k = (Cache){ 0 };
    }
}

void *__wrap__malloc_r(struct _reent *r, size_t n) {
    if (n <= SMALL_MAX && !only_real && !g_nx_malloc_off) { void *p = small_malloc(r, n); if (p) return p; }
    return __real__malloc_r(r, n);
}
void __wrap__free_r(struct _reent *r, void *p) {
    if (!p) return;
    const uint32_t c = class_at(p);
    if (c) small_free(p, c); else __real__free_r(r, p);
}
void *__wrap__calloc_r(struct _reent *r, size_t a, size_t b) {
    size_t n;
    if (!__builtin_mul_overflow(a, b, &n) && n <= SMALL_MAX && !only_real && !g_nx_malloc_off) {
        void *p = small_malloc(r, n); if (p) return memset(p, 0, n);
    }
    only_real++; void *p = __real__calloc_r(r, a, b); only_real--;
    return p;
}
void *__wrap__realloc_r(struct _reent *r, void *p, size_t n) {
    if (!p) return __wrap__malloc_r(r, n);
    const uint32_t c = class_at(p);
    if (!c) { only_real++; void *q = __real__realloc_r(r, p, n); only_real--; return q; }
    if (!n) { small_free(p, c); return NULL; }
    const size_t had = class_size[c];
    if (n <= had && (n > had / 2 || had <= 64)) return p;
    void *q = __wrap__malloc_r(r, n);
    if (!q) return NULL;
    memcpy(q, p, n < had ? n : had);
    small_free(p, c);
    return q;
}
/* (Mesa's and new's come here, for 16 bytes; a class's blocks lie at multiples of its size from a 64 KB boundary) */
void *__wrap__memalign_r(struct _reent *r, size_t align, size_t n) {
    if (n <= SMALL_MAX && align <= 1024 && !only_real && !g_nx_malloc_off) {
        if (!heap_lo) init();
        uint32_t c = class_for(n);
        while (c < CLASSES - 1 && class_size[c] % align) c++;
        if (align && c < CLASSES - 1) { void *p = small_malloc(r, class_size[c]); if (p) return p; }
    }
    only_real++; void *p = __real__memalign_r(r, align, n); only_real--;
    return p;
}
#endif
