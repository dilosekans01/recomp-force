/* Direct3D 11 PICA200 renderer (pica_d3d11.c): pica_vk.c's public functions forward here while it is on
 * (Direct3D 11 presentation, video_d3d11.c). Same meanings as their pica_vk_ twins (gpu.h, pica_int.h). */
#ifndef PWR_PICA_D3D11_H
#define PWR_PICA_D3D11_H
#include "pica_int.h"

int  pica_d3d11_init(void);   /* on the GX worker, at the first draw: 0 when the renderer is on */
int  pica_d3d11_on(void);
void pica_d3d11_quality(int resolution, int aniso);
void pica_d3d11_draw(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                     const uint32_t *slots, uint32_t n, int topo);
void pica_d3d11_flush(void);
void pica_d3d11_filled(uint32_t start, uint32_t end);
void pica_d3d11_gx_reads(uint32_t start, uint32_t end);
int  pica_d3d11_display_transfer(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags);
void pica_d3d11_state_reset(void);
int  pica_d3d11_programs(void);
int  pica_d3d11_gpu_vs(void);
int  pica_d3d11_texture_copy(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line);
int  pica_d3d11_transfer_gpu(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags);
int  pica_d3d11_texture_copy_fill(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line);
int  pica_d3d11_copy_overtakes(void);
void pica_d3d11_scanout_invalidate(uint32_t start, uint32_t end);
void pica_d3d11_scan_lock(int on);
int  pica_d3d11_scanout(uint32_t addr, void **handle, uint32_t *w, uint32_t *h, uint32_t *gen);
void pica_d3d11_sync_range(uint32_t start, uint32_t end);
void pica_d3d11_sync_all(void);
void pica_d3d11_sync_ready(void);
void pica_d3d11_discard_range(uint32_t start, uint32_t end);
void pica_d3d11_alias_discard(uint32_t start, uint32_t end);
int  pica_d3d11_map_keep(uint32_t addr, uint32_t w, uint32_t h);
int  pica_d3d11_map_valid(void);
int  pica_d3d11_map_box(float uv[4]);
int  pica_d3d11_bottom_pixels(uint32_t addr, uint8_t *out);   /* video.c, main thread */
void pica_d3d11_preload(int on);
void pica_d3d11_saves_wait(void);
#endif
