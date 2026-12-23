#ifndef RF_NATIVE_RUNTIME_H
#define RF_NATIVE_RUNTIME_H
#include "cpu.h"
#include <stddef.h>
int rt_mem_init(void);                                  /* reserve the 4 GiB guest address space */
int rt_replace_file(const char *tmp, const char *dst);  /* rename() that also replaces dst on Windows */
void rt_mem_commit(uint32_t addr, size_t len);          /* Windows: commit guest pages before file I/O into them; the Switch:
                                                          memory behind them (kernel.c k_add_region: all the game is given) */
/* writes to guest memory the GPU's caches must see (runtime.c): [start, end) was written; everything was; the generation
   now (note it before hashing); whether a page of [start, end) was written after generation gen */
void rt_mem_written(uint32_t start, uint32_t end);
void rt_mem_written_all(void);
uint32_t rt_mem_gen(void);
int rt_mem_written_since(uint32_t start, uint32_t end, uint32_t gen);
#endif
