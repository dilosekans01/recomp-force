/* Direct3D 11 PICA200 renderer, using pica_vk.c as the reference and pica_gl.c's CPU-vertex path.
 * Vertices are shaded by the CPU (pica_sw.c: pica_d3d11_gpu_vs returns 0) and rendered by a generic HLSL pixel shader
 * translated from shaders/pica.frag (TEV, lighting, fog, alpha test, depth/W-buffer, textures). Draws run immediately
 * into D3D11 render targets; render targets are uploaded from guest memory when it changed and written back when a
 * command list ends or something reads them. Textures are decoded with pica_decode_level and cached. Optional GPU copy
 * paths (aliases/scan-out) are left to the CPU fallback. */
#include "pica_d3d11.h"
#include "pica_d3d11_shaders.h"
#include "pica_d3d11_common_sc.h"
#include "rf/rf.h"
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define R(i) pica_regs[i]
#define REL(p) do { if (p) { ((IUnknown *)(p))->lpVtbl->Release((IUnknown *)(p)); (p) = NULL; } } while (0)
#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
extern unsigned long long g_vk_draws, g_vk_batches, g_vk_uploads, g_vk_tex_uploads, g_vk_passes, g_vk_verts, g_vk_idx;
extern int g_samus_returns;
extern float ff_arm_gain(unsigned shader, float *near_w);
extern float g_ui_cy, g_ui_dy, g_ui_dx, g_ui_clip;

static int state = -1;
static pthread_mutex_t d3d_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int reset_pending;
static int q_res = 1, q_aniso = 1, cur_scale = 1;
static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static ID3D11VertexShader *vs_pica, *vs_fs;
static ID3D11PixelShader *ps_pica, *ps_blit, *ps_depth_up, *ps_depth_rd;
static ID3D11InputLayout *in_layout;
static ID3D11Buffer *cbuf_draw, *cbuf_vars, *cbuf_blit, *vbo, *ibo;
static size_t vbo_cap, ibo_cap;
static uint8_t *ring_vmap, *ring_imap;
static size_t ring_voff, ring_ioff;
static ID3D11Buffer *lut_buf;
static ID3D11ShaderResourceView *lut_srv;
static uint32_t lut_version = UINT32_MAX;
static ID3D11Texture2D *white_tex;
static ID3D11ShaderResourceView *white_srv;
static ID3D11SamplerState *smp_point, *smp_linear;
static ID3D11SamplerState *samplers[1 << 16];

typedef struct { uint64_t key; ID3D11BlendState *s; } BlendCache;
typedef struct { uint64_t key; ID3D11DepthStencilState *s; } DsCache;
typedef struct { uint64_t key; ID3D11RasterizerState *s; } RsCache;
static BlendCache bcache[512]; static int bc_next;
static DsCache dcache[512]; static int dc_next;
static RsCache rcache[32]; static int rc_next;

typedef struct {
    uint32_t addr, w, h; int fmt, depth, sub, read_back;
    ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; ID3D11RenderTargetView *rtv; ID3D11DepthStencilView *dsv;
    ID3D11Texture2D *stg, *down; ID3D11RenderTargetView *down_rtv; ID3D11ShaderResourceView *down_srv;
    ID3D11Texture2D *up_tex; ID3D11ShaderResourceView *up_srv; int up_depth;
    uint64_t hash;
    int synced, dirty, pending_clear, readback_done, wb_pending;
    uint8_t clear_px[4], clear_st;
    uint32_t use_seq, draw_seq, drawn_seq, checked_list;
} Surf;
#define MAX_SURF 64
static Surf surfs[MAX_SURF]; static int nsurf;
static Surf *cur_c, *cur_d;
static uint32_t surf_seq, use_seq, list_no = 1, batch_no = 1;
static int batch_open;

typedef struct { uint32_t addr, w, h; int fmt, levels; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; uint64_t hash; uint32_t checked_list;
                 int glyph_sheet; unsigned glyph_ver; } Tex;   /* glyph_sheet: one of the game's button icon sheets (rf/glyphs.cpp) */
static Tex *texs; static int ntex, cap_tex;
static ID3D11Texture2D *map_tex; static ID3D11ShaderResourceView *map_srv; static ID3D11RenderTargetView *map_rtv;
static uint32_t map_w, map_h; static int map_scale, map_valid;
static ID3D11Texture2D *mb_tex, *mb_stg; static ID3D11RenderTargetView *mb_rtv; static ID3D11Query *mb_q;
static uint32_t mb_w, mb_h; static int mb_pending, mb_state; static float mb_uv[4]; static unsigned mb_keeps;
static void map_readback_drop(void) {
    REL(mb_rtv); REL(mb_tex); REL(mb_stg); REL(mb_q);
    mb_w = mb_h = 0; mb_pending = 0; mb_state = 0;
}

static uint64_t hash_mem(uint32_t addr, uint32_t size) {
    uint64_t h[4] = { 0x9E3779B97F4A7C15ull ^ size, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull, 0x27D4EB2F165667C5ull };
    const uint8_t *p = g_mem + addr;
    uint32_t i = 0;
    for (; i + 32 <= size; i += 32)
        for (int l = 0; l < 4; l++) { uint64_t v; memcpy(&v, p + i + 8 * l, 8); h[l] = (h[l] ^ v) * 0x100000001B3ull; h[l] ^= h[l] >> 29; }
    uint64_t r = h[0] ^ (h[1] * 0x9E3779B97F4A7C15ull) ^ (h[2] * 0xC2B2AE3D27D4EB4Full) ^ (h[3] * 0x165667B19E3779F9ull);
    for (; i < size; i++) r = (r ^ p[i]) * 0x100000001B3ull;
    return r;
}
static uint64_t mix64(uint64_t h, uint64_t v) { h ^= v; h *= 0x100000001B3ull; h ^= h >> 31; return h; }

static void *scratch(size_t n) {
    static void *p; static size_t cap;
    if (n > cap) { free(p); cap = n + (n >> 2); p = malloc(cap); if (!p) cap = 0; }
    return p;
}

static uint32_t fb_off(uint32_t x, uint32_t y, uint32_t w, uint32_t h, uint32_t bpp) {
    static const uint8_t mx[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, my[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
    y = h - 1 - y;
    return (mx[x & 7] + my[y & 7] + (x & ~7u) * 8 + (y & ~7u) * w) * bpp;
}
static uint32_t surf_bpp(const Surf *s) {
    static const uint32_t cb[5] = { 4, 3, 2, 2, 2 }, db[4] = { 2, 3, 3, 4 };
    return s->depth ? db[s->fmt & 3] : cb[s->fmt < 5 ? s->fmt : 0];
}
static uint32_t surf_size(const Surf *s) { return s->w * s->h * surf_bpp(s); }

static void decode_px(const Surf *s, const uint8_t *p, uint8_t *o) {
    uint32_t v;
    if (s->depth) {
        float z = s->fmt == 0 ? (float)(p[0] | p[1] << 8) / 65535.f : (float)(p[0] | p[1] << 8 | p[2] << 16) / 16777215.f;
        memcpy(o, &z, 4); return;
    }
    switch (s->fmt) {
    case 0: o[0] = p[3]; o[1] = p[2]; o[2] = p[1]; o[3] = p[0]; break;
    case 1: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = 255; break;
    case 2: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 6 & 31) * 255 / 31); o[2] = (uint8_t)((v >> 1 & 31) * 255 / 31); o[3] = (v & 1) ? 255 : 0; break;
    case 3: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 11) * 255 / 31); o[1] = (uint8_t)((v >> 5 & 63) * 255 / 63); o[2] = (uint8_t)((v & 31) * 255 / 31); o[3] = 255; break;
    default: v = p[0] | p[1] << 8; o[0] = (uint8_t)((v >> 12) * 17); o[1] = (uint8_t)((v >> 8 & 15) * 17); o[2] = (uint8_t)((v >> 4 & 15) * 17); o[3] = (uint8_t)((v & 15) * 17); break;
    }
}

static void detile_color(const Surf *s, const uint8_t *src, uint8_t *dst) {
    const uint32_t w = s->w, h = s->h, bpp = surf_bpp(s);
    if (!(w & 7) && !(h & 7) && (s->fmt == 0 || s->fmt == 1)) {
        static uint8_t ox[64], oy[64];
        if (!oy[63]) for (int i = 0; i < 64; i++) { ox[i] = (uint8_t)((i & 1) | (i >> 1 & 2) | (i >> 2 & 4)); oy[i] = (uint8_t)((i >> 1 & 1) | (i >> 2 & 2) | (i >> 3 & 4)); }
        uint8_t *p = dst;
        for (uint32_t ty = 0; ty < h; ty += 8) for (uint32_t tx = 0; tx < w; tx += 8)
            for (int i = 0; i < 64; i++, p += bpp) {
                const uint8_t *c = src + ((size_t)(h - 1 - (ty + oy[i])) * w + tx + ox[i]) * 4;
                if (bpp == 4) { p[0] = c[3]; p[1] = c[2]; p[2] = c[1]; p[3] = c[0]; }
                else { p[0] = c[2]; p[1] = c[1]; p[2] = c[0]; }
            }
        return;
    }
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        const uint8_t *c = src + ((size_t)y * w + x) * 4;
        uint8_t *p = dst + fb_off(x, y, w, h, bpp);
        uint32_t r = c[0], g = c[1], b = c[2], a = c[3], v;
        switch (s->fmt) {
        case 0: p[0] = (uint8_t)a; p[1] = (uint8_t)b; p[2] = (uint8_t)g; p[3] = (uint8_t)r; break;
        case 1: p[0] = (uint8_t)b; p[1] = (uint8_t)g; p[2] = (uint8_t)r; break;
        case 2: v = (r >> 3) << 11 | (g >> 3) << 6 | (b >> 3) << 1 | (a >= 128); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        case 3: v = (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        default: v = (r >> 4) << 12 | (g >> 4) << 8 | (b >> 4) << 4 | (a >> 4); p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); break;
        }
    }
}

/* ---------------- shaders / device helpers ---------------- */
static ID3DBlob *compile_blob(const char *src, const char *entry, const char *target) {
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "pica_d3d11: shader %s (%s): %s\n", entry, target, err ? (const char *)err->lpVtbl->GetBufferPointer(err) : "?");
        REL(err); return NULL;
    }
    REL(err);
    return blob;
}
static ID3D11VertexShader *make_vs(const char *src, const char *entry, const char *target, ID3DBlob **keep) {
    ID3DBlob *b = compile_blob(src, entry, target);
    if (!b) return NULL;
    ID3D11VertexShader *s = NULL;
    HRESULT hr = dev->lpVtbl->CreateVertexShader(dev, b->lpVtbl->GetBufferPointer(b), b->lpVtbl->GetBufferSize(b), NULL, &s);
    if (FAILED(hr)) { fprintf(stderr, "pica_d3d11: CreateVertexShader failed (%#lx)\n", (unsigned long)hr); REL(b); return NULL; }
    if (keep) *keep = b; else REL(b);
    return s;
}
static ID3D11PixelShader *make_ps(const char *src, const char *entry, const char *target) {
    ID3DBlob *b = compile_blob(src, entry, target);
    if (!b) return NULL;
    ID3D11PixelShader *s = NULL;
    HRESULT hr = dev->lpVtbl->CreatePixelShader(dev, b->lpVtbl->GetBufferPointer(b), b->lpVtbl->GetBufferSize(b), NULL, &s);
    if (FAILED(hr)) fprintf(stderr, "pica_d3d11: CreatePixelShader failed (%#lx)\n", (unsigned long)hr);
    REL(b);
    return s;
}

/* specialized fragment shaders: one compiled HLSL shader per material state (the SC_ words pica_vk.c specializes) */
#define MAX_PSV 512
typedef struct { uint32_t sc[38]; ID3D11PixelShader *ps; int used; } PsVar;
static PsVar ps_vars[MAX_PSV]; static int ps_var_count;
static uint32_t ps_hash(const uint32_t *sc) { uint32_t h = 2166136261u; const uint8_t *b = (const uint8_t *)sc; for (int i = 0; i < 38 * 4; i++) h = (h ^ b[i]) * 16777619u; return h; }
static ID3D11PixelShader *make_ps_spec_raw(const uint32_t *sc) {
    char pre[2048];
    snprintf(pre, sizeof pre,
        "#define PWR_SPEC 1\n"
        "#define PWR_NDEPTH %du\n"
        "#define SC_SRC0 0x%08xu\n#define SC_SRC1 0x%08xu\n#define SC_SRC2 0x%08xu\n#define SC_SRC3 0x%08xu\n#define SC_SRC4 0x%08xu\n#define SC_SRC5 0x%08xu\n"
        "#define SC_OPS0 0x%08xu\n#define SC_OPS1 0x%08xu\n#define SC_OPS2 0x%08xu\n#define SC_OPS3 0x%08xu\n#define SC_OPS4 0x%08xu\n#define SC_OPS5 0x%08xu\n"
        "#define SC_CMB0 0x%08xu\n#define SC_CMB1 0x%08xu\n#define SC_CMB2 0x%08xu\n#define SC_CMB3 0x%08xu\n#define SC_CMB4 0x%08xu\n#define SC_CMB5 0x%08xu\n"
        "#define SC_SCL0 0x%08xu\n#define SC_SCL1 0x%08xu\n#define SC_SCL2 0x%08xu\n#define SC_SCL3 0x%08xu\n#define SC_SCL4 0x%08xu\n#define SC_SCL5 0x%08xu\n"
        "#define SC_BUFCFG 0x%08xu\n#define SC_ALPHA 0x%08xu\n#define SC_TEXEN 0x%08xu\n#define SC_LIGHT 0x%08xu\n#define SC_ZBUF 0x%08xu\n"
        "#define SC_LC0 0x%08xu\n#define SC_LC1 0x%08xu\n#define SC_LNUM 0x%08xu\n#define SC_LPERM 0x%08xu\n#define SC_LABS 0x%08xu\n#define SC_LIN 0x%08xu\n#define SC_LSCL 0x%08xu\n#define SC_LCFG 0x%08xu\n",
        (sc[29] >> 4) & 1u,
        sc[1], sc[2], sc[3], sc[4], sc[5], sc[6], sc[7], sc[8], sc[9], sc[10], sc[11], sc[12],
        sc[13], sc[14], sc[15], sc[16], sc[17], sc[18], sc[19], sc[20], sc[21], sc[22], sc[23], sc[24],
        sc[25], sc[26], sc[27], sc[28], sc[29] & 1u, sc[30], sc[31], sc[32], sc[33], sc[34], sc[35], sc[36], sc[37]);
    size_t nl = strlen(pre), ns = strlen(pica_d3d11_fs_src);
    char *src = (char *)malloc(nl + ns + 1);
    if (!src) return NULL;
    memcpy(src, pre, nl); memcpy(src + nl, pica_d3d11_fs_src, ns + 1);
    ID3D11PixelShader *ps = NULL;
    ID3DBlob *b = compile_blob(src, "ps_main", "ps_5_0");
    if (b) {
        if (SUCCEEDED(dev->lpVtbl->CreatePixelShader(dev, b->lpVtbl->GetBufferPointer(b), b->lpVtbl->GetBufferSize(b), NULL, &ps))) {}
        REL(b);
    }
    free(src);
    return ps;
}
static ID3D11PixelShader *make_ps_spec(const uint32_t *sc) {
    ID3D11PixelShader *ps = make_ps_spec_raw(sc);
    if (!ps) fprintf(stderr, "pica_d3d11: ps variant compile failed\n");
    return ps;
}
typedef struct { int id, n; ID3D11PixelShader **out; } PsPreJob;
static void *ps_pre_worker(void *arg) {
    PsPreJob *j = arg;
    for (int i = j->id; i < j->n; i += 8) j->out[i] = make_ps_spec_raw(pica_d3d11_common_sc[i]);
    return NULL;
}
static void ps_precompile(void) {
    const int n = (int)(sizeof(pica_d3d11_common_sc) / sizeof(pica_d3d11_common_sc[0]));
    ID3D11PixelShader **out = calloc((size_t)n, sizeof *out);
    if (!out) return;
    enum { NT = 8 };
    pthread_t th[NT]; PsPreJob jobs[NT]; int created[NT], nc = 0;
    const int nt = n < NT ? n : NT;
    for (int i = 0; i < nt; i++) {
        jobs[i].id = i; jobs[i].n = n; jobs[i].out = out;
        if (pthread_create(&th[i], NULL, ps_pre_worker, &jobs[i]) == 0) created[nc++] = i; else ps_pre_worker(&jobs[i]);
    }
    for (int k = 0; k < nc; k++) pthread_join(th[created[k]], NULL);
    int ok = 0;
    for (int i = 0; i < n; i++) {
        if (!out[i]) continue;
        const uint32_t *sc = pica_d3d11_common_sc[i];
        uint32_t h = ps_hash(sc); int inserted = 0;
        for (int k = 0; k < MAX_PSV; k++) {
            PsVar *e = &ps_vars[(h + (uint32_t)k) & (MAX_PSV - 1)];
            if (!e->used) { memcpy(e->sc, sc, sizeof e->sc); e->ps = out[i]; e->used = 1; ps_var_count++; inserted = 1; ok++; break; }
        }
        if (!inserted) { ID3D11PixelShader *p = out[i]; REL(p); }
    }
    free(out);
    fprintf(stderr, "pica_d3d11: precompiled %d of %d ps variants\n", ok, n);
}
static ID3D11PixelShader *ps_get(const uint32_t *sc) {
    uint32_t h = ps_hash(sc);
    for (int i = 0; i < MAX_PSV; i++) {
        PsVar *e = &ps_vars[(h + (uint32_t)i) & (MAX_PSV - 1)];
        if (!e->used) {
            if (ps_var_count >= MAX_PSV) return ps_pica;
            ID3D11PixelShader *ps = make_ps_spec(sc);
            if (!ps) return ps_pica;
            memcpy(e->sc, sc, sizeof e->sc); e->ps = ps; e->used = 1; ps_var_count++;
            return ps;
        }
        if (!memcmp(e->sc, sc, sizeof e->sc)) return e->ps;
    }
    return ps_pica;
}
static void draw_state_sc(uint32_t sc[38]) {
    static const int tb[6] = { 0x0C0, 0x0C8, 0x0D0, 0x0D8, 0x0F0, 0x0F8 };
    memset(sc, 0, 38 * sizeof *sc);
    sc[0] = 1;
    for (int i = 0; i < 6; i++) { sc[1 + i] = R(tb[i]) & 0x0FFF0FFF; sc[7 + i] = R(tb[i] + 1) & 0x777FFF; sc[13 + i] = R(tb[i] + 2) & 0x000F000F; sc[19 + i] = R(tb[i] + 4) & 0x00030003; }
    sc[25] = R(0x0E0) & 0x1FF07; sc[26] = R(0x104) & 0x71; sc[27] = pica_sc_texen(); sc[28] = (R(0x08F) & 1) && !(R(0x1C6) & 1);
    sc[29] = (R(0x06D) & 1) | (((R(0x06D) & 1) && (R(0x04D) & 0xffffff) == 0xBF0000 && (R(0x04E) & 0x7fffff) == 0) ? 16 : 0);
    if (sc[28]) pica_sc_light(&sc[30]);
}
static void unbind_ps(void) {
    ID3D11ShaderResourceView *nulls[4] = { NULL, NULL, NULL, NULL };
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 4, nulls);
}
static void bind_blit_cb(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1) {
    float p[8] = { x0, y0, x1, y1, u0, v0, u1, v1 };
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)cbuf_blit, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, p, sizeof p);
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)cbuf_blit, 0);
    }
    ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &cbuf_blit);
}
/* fullscreen textured quad: dst NDC (x0,y_top,x1,y_bottom), src texture rectangle in uv */
static void blit_draw(ID3D11PixelShader *ps, ID3D11ShaderResourceView *srv, ID3D11SamplerState *smp,
                      float nx0, float ny0, float nx1, float ny1, float u0, float v0, float u1, float v1,
                      ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, int w, int h,
                      ID3D11BlendState *bs, ID3D11DepthStencilState *ds, ID3D11RasterizerState *rs) {
    unbind_ps();
    if (rtv) ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &rtv, dsv);
    else ctx->lpVtbl->OMSetRenderTargets(ctx, 0, NULL, dsv);
    D3D11_VIEWPORT vp = { 0, 0, (float)w, (float)h, 0, 1 };
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
    RECT sc = { 0, 0, w, h };
    ctx->lpVtbl->RSSetScissorRects(ctx, 1, &sc);
    ctx->lpVtbl->OMSetBlendState(ctx, bs, NULL, 0xFFFFFFFF);
    ctx->lpVtbl->OMSetDepthStencilState(ctx, ds, 0);
    ctx->lpVtbl->RSSetState(ctx, rs);
    ctx->lpVtbl->IASetInputLayout(ctx, NULL);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->lpVtbl->VSSetShader(ctx, vs_fs, NULL, 0);
    ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
    bind_blit_cb(nx0, ny0, nx1, ny1, u0, v0, u1, v1);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &srv);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &smp);
    ctx->lpVtbl->Draw(ctx, 4, 0);
    ID3D11ShaderResourceView *nulls[1] = { NULL };
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, nulls);
}

static ID3D11BlendState *get_blend(int enable, int sfc, int dfc, int eq, int sfa, int dfa, int eqa, int mask) {
    uint64_t k = 0;
    k = mix64(k, (uint64_t)enable | (uint64_t)mask << 8);
    k = mix64(k, (uint64_t)sfc | (uint64_t)dfc << 8 | (uint64_t)eq << 16 | (uint64_t)sfa << 24 | (uint64_t)dfa << 32 | (uint64_t)eqa << 40);
    k |= 1ull << 63;
    for (int i = 0; i < 512; i++) if (bcache[i].s && bcache[i].key == k) return bcache[i].s;
    static const D3D11_BLEND bf[15] = { D3D11_BLEND_ZERO, D3D11_BLEND_ONE, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_INV_SRC_COLOR,
        D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_DEST_COLOR, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
        D3D11_BLEND_DEST_ALPHA, D3D11_BLEND_INV_DEST_ALPHA, D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR,
        D3D11_BLEND_BLEND_FACTOR, D3D11_BLEND_INV_BLEND_FACTOR, D3D11_BLEND_SRC_ALPHA_SAT };
    static const D3D11_BLEND_OP bo[5] = { D3D11_BLEND_OP_ADD, D3D11_BLEND_OP_SUBTRACT, D3D11_BLEND_OP_REV_SUBTRACT, D3D11_BLEND_OP_MIN, D3D11_BLEND_OP_MAX };
    D3D11_BLEND_DESC d; memset(&d, 0, sizeof d);
    d.RenderTarget[0].BlendEnable = enable ? TRUE : FALSE;
    d.RenderTarget[0].SrcBlend = bf[sfc < 15 ? sfc : 1]; d.RenderTarget[0].DestBlend = bf[dfc < 15 ? dfc : 1];
    d.RenderTarget[0].BlendOp = bo[eq < 5 ? eq : 0];
    d.RenderTarget[0].SrcBlendAlpha = bf[sfa < 15 ? sfa : 1]; d.RenderTarget[0].DestBlendAlpha = bf[dfa < 15 ? dfa : 1];
    d.RenderTarget[0].BlendOpAlpha = bo[eqa < 5 ? eqa : 0];
    d.RenderTarget[0].RenderTargetWriteMask = (UINT8)(mask & 15);
    ID3D11BlendState *s = NULL;
    if (FAILED(dev->lpVtbl->CreateBlendState(dev, &d, &s))) return NULL;
    int slot = bc_next++ & 511;
    REL(bcache[slot].s); bcache[slot].key = k; bcache[slot].s = s;
    return s;
}
static D3D11_COMPARISON_FUNC dcomp(int f) {
    static const D3D11_COMPARISON_FUNC m[8] = { D3D11_COMPARISON_NEVER, D3D11_COMPARISON_ALWAYS, D3D11_COMPARISON_EQUAL, D3D11_COMPARISON_NOT_EQUAL,
        D3D11_COMPARISON_LESS, D3D11_COMPARISON_LESS_EQUAL, D3D11_COMPARISON_GREATER, D3D11_COMPARISON_GREATER_EQUAL };
    return m[f < 8 ? f : 1];
}
static D3D11_STENCIL_OP stop(int o) {
    static const D3D11_STENCIL_OP m[8] = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_ZERO, D3D11_STENCIL_OP_REPLACE, D3D11_STENCIL_OP_INCR_SAT,
        D3D11_STENCIL_OP_DECR_SAT, D3D11_STENCIL_OP_INVERT, D3D11_STENCIL_OP_INCR, D3D11_STENCIL_OP_DECR };
    return m[o & 7];
}
static ID3D11DepthStencilState *get_ds(int dt, int dw, int dfn, int ste, int sfn, int sref_unused, int scm, int swm, int sfail, int sdfail, int spass) {
    uint64_t k = 0;
    k = mix64(k, (uint64_t)dt | (uint64_t)dw << 1 | (uint64_t)dfn << 2 | (uint64_t)ste << 5 | (uint64_t)sfn << 6);
    k = mix64(k, (uint64_t)scm | (uint64_t)swm << 8 | (uint64_t)sfail << 16 | (uint64_t)sdfail << 24 | (uint64_t)spass << 32);
    k |= 1ull << 63;
    (void)sref_unused;
    for (int i = 0; i < 512; i++) if (dcache[i].s && dcache[i].key == k) return dcache[i].s;
    D3D11_DEPTH_STENCIL_DESC d; memset(&d, 0, sizeof d);
    d.DepthEnable = dt ? TRUE : FALSE;
    d.DepthWriteMask = dw ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = dcomp(dfn);
    d.StencilEnable = ste ? TRUE : FALSE;
    d.StencilReadMask = (UINT8)scm; d.StencilWriteMask = (UINT8)swm;
    d.FrontFace.StencilFunc = dcomp(sfn); d.BackFace.StencilFunc = dcomp(sfn);
    d.FrontFace.StencilFailOp = stop(sfail); d.BackFace.StencilFailOp = stop(sfail);
    d.FrontFace.StencilDepthFailOp = stop(sdfail); d.BackFace.StencilDepthFailOp = stop(sdfail);
    d.FrontFace.StencilPassOp = stop(spass); d.BackFace.StencilPassOp = stop(spass);
    ID3D11DepthStencilState *s = NULL;
    if (FAILED(dev->lpVtbl->CreateDepthStencilState(dev, &d, &s))) return NULL;
    int slot = dc_next++ & 511;
    REL(dcache[slot].s); dcache[slot].key = k; dcache[slot].s = s;
    return s;
}
static ID3D11RasterizerState *get_rast(int cull) {
    uint64_t k = 0x1000ull + (uint64_t)cull;
    for (int i = 0; i < 32; i++) if (rcache[i].s && rcache[i].key == k) return rcache[i].s;
    D3D11_RASTERIZER_DESC d; memset(&d, 0, sizeof d);
    d.FillMode = D3D11_FILL_SOLID;
    d.CullMode = cull == 1 ? D3D11_CULL_BACK : cull == 2 ? D3D11_CULL_FRONT : D3D11_CULL_NONE;
    d.FrontCounterClockwise = TRUE;   /* matches the GL backend's glFrontFace(GL_CW) with the Y mirror */
    d.DepthClipEnable = TRUE; d.ScissorEnable = TRUE; d.MultisampleEnable = FALSE; d.AntialiasedLineEnable = FALSE;
    ID3D11RasterizerState *s = NULL;
    if (FAILED(dev->lpVtbl->CreateRasterizerState(dev, &d, &s))) return NULL;
    int slot = rc_next++ & 31;
    REL(rcache[slot].s); rcache[slot].key = k; rcache[slot].s = s;
    return s;
}

/* ---------------- surfaces ---------------- */
static void rtvs_drop(void);
static void aliases_drop_all(void);
static void tex_free_cached(Tex *t) { REL(t->srv); REL(t->tex); memset(t, 0, sizeof *t); }
static void surf_free(Surf *s) {
    REL(s->dsv); REL(s->rtv); REL(s->srv); REL(s->tex);
    REL(s->down_rtv); REL(s->down_srv); REL(s->down); REL(s->stg);
    REL(s->up_srv); REL(s->up_tex);
    memset(s, 0, sizeof *s);
}
static void surf_drop_all(void) {
    for (int i = 0; i < nsurf; i++) surf_free(&surfs[i]);
            nsurf = 0; cur_c = cur_d = NULL;
        for (int i = 0; i < ntex; i++) tex_free_cached(&texs[i]);
        ntex = 0;
        REL(map_rtv); REL(map_srv); REL(map_tex); map_valid = 0; map_w = map_h = 0; map_scale = 0;
        map_readback_drop();
        rtvs_drop(); aliases_drop_all();
}

static int surf_make_tex(Surf *s) {
    int W = (int)(s->w * (uint32_t)cur_scale), H = (int)(s->h * (uint32_t)cur_scale);
    D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
    d.Width = (UINT)W; d.Height = (UINT)H; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    if (s->depth) {
        d.Format = s->fmt == 3 ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R32_TYPELESS;
        d.BindFlags = D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &s->tex))) return -1;
        D3D11_DEPTH_STENCIL_VIEW_DESC dv; memset(&dv, 0, sizeof dv);
        dv.Format = s->fmt == 3 ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : DXGI_FORMAT_D32_FLOAT;
        dv.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        if (FAILED(dev->lpVtbl->CreateDepthStencilView(dev, (ID3D11Resource *)s->tex, &dv, &s->dsv))) return -1;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv; memset(&sv, 0, sizeof sv);
        sv.Format = s->fmt == 3 ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : DXGI_FORMAT_R32_FLOAT;
        sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sv.Texture2D.MipLevels = 1;
        if (FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)s->tex, &sv, &s->srv))) s->srv = NULL;
    } else {
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &s->tex))) return -1;
        if (FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)s->tex, NULL, &s->rtv))) return -1;
        if (FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)s->tex, NULL, &s->srv))) return -1;
    }
    return 0;
}
static int writeback_surface(Surf *s);
static void flush_dirty_(void);
static void clear_color_surf(Surf *s) {
    if (!s->rtv) return;
    unbind_ps();
    ID3D11RenderTargetView *nullrtv = NULL;
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
    float c[4] = { s->clear_px[0] / 255.f, s->clear_px[1] / 255.f, s->clear_px[2] / 255.f, s->clear_px[3] / 255.f };
    ctx->lpVtbl->ClearRenderTargetView(ctx, s->rtv, c);
}
static void clear_depth_surf(Surf *s) {
    if (!s->dsv) return;
    float z; memcpy(&z, s->clear_px, 4);
    ctx->lpVtbl->ClearDepthStencilView(ctx, s->dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, z, s->clear_st);
}
static ID3D11Texture2D *surf_up_tex(Surf *s, int depth) {
    if (s->up_tex && s->up_depth == depth) return s->up_tex;
    REL(s->up_srv); REL(s->up_tex); s->up_depth = depth;
    D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
    d.Width = s->w; d.Height = s->h; d.MipLevels = 1; d.ArraySize = 1; d.Format = depth ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &s->up_tex))) { s->up_tex = NULL; return NULL; }
    if (FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)s->up_tex, NULL, &s->up_srv))) { REL(s->up_tex); return NULL; }
    return s->up_tex;
}
static void upload_depth_tex(Surf *s) {
    const uint32_t w = s->w, h = s->h;
    float *z = scratch((size_t)w * h * 4);
    if (!z) return;
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        const uint8_t *p = g_mem + s->addr + fb_off(x, y, w, h, surf_bpp(s));
        uint32_t bits; decode_px(s, p, (uint8_t *)&bits);
        float f; memcpy(&f, &bits, 4);
        z[(size_t)y * w + x] = f;
    }
    ID3D11Texture2D *up = surf_up_tex(s, 1);
    if (!up) return;
    ctx->lpVtbl->UpdateSubresource(ctx, (ID3D11Resource *)up, 0, NULL, z, w * 4, 0);
    int W = (int)(w * (uint32_t)cur_scale), H = (int)(h * (uint32_t)cur_scale);
    ID3D11BlendState *bs = get_blend(0, 1, 0, 0, 1, 0, 0, 0);
    ID3D11DepthStencilState *ds = get_ds(1, 1, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0);
    ID3D11RasterizerState *rs = get_rast(0);
    /* depth only: a 1x1 color target would clip the WxH depth write to one pixel */
    blit_draw(ps_depth_up, s->up_srv, smp_point, -1, 1, 1, -1, 0, 0, 1, 1, NULL, s->dsv, W, H, bs, ds, rs);
}
static int surf_upload(Surf *s) {
    const uint32_t w = s->w, h = s->h, S = (uint32_t)cur_scale;
    const size_t W = (size_t)w * S, H = (size_t)h * S;
    if (s->depth) {
        upload_depth_tex(s);
    } else {
        uint8_t *d = scratch((size_t)w * h * 4);
        if (!d) return -1;
        for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
            uint8_t px[4]; decode_px(s, g_mem + s->addr + fb_off(x, y, w, h, surf_bpp(s)), px);
            memcpy(d + ((size_t)y * w + x) * 4, px, 4);
        }
        if (S == 1) {
            ctx->lpVtbl->UpdateSubresource(ctx, (ID3D11Resource *)s->tex, 0, NULL, d, w * 4, 0);
        } else {
            ID3D11Texture2D *up = surf_up_tex(s, 0);
            if (!up) return -1;
            ctx->lpVtbl->UpdateSubresource(ctx, (ID3D11Resource *)up, 0, NULL, d, w * 4, 0);
            blit_draw(ps_blit, s->up_srv, smp_point, -1, 1, 1, -1, 0, 0, 1, 1, s->rtv, NULL, (int)W, (int)H,
                      get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
        }
    }
    s->hash = hash_mem(s->addr, surf_size(s)); s->synced = 1; s->checked_list = list_no; s->wb_pending = 0; s->draw_seq = ++surf_seq;
    g_vk_uploads++;
    return 0;
}
/* ---------------- GPU copies of targets in VRAM (the glow/bloom chain) ----------------
   Like pica_vk.c's CopyAlias: a TextureCopy of a target or a scaled DisplayTransfer stays on the GPU as an image at
   the internal resolution; its guest bytes are made (filtered to 1x) only when something needs them. */
#define MAX_ALIAS 12
typedef struct {
    uint32_t addr, span, w, h, cw, ch, seq;
    int valid, deferred, checked_list;
    uint64_t hash;
    ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; ID3D11RenderTargetView *rtv;
} CopyAlias;
static CopyAlias aliases[MAX_ALIAS];
static ID3D11Texture2D *aw_down, *aw_stg; static ID3D11RenderTargetView *aw_rtv; static uint32_t aw_w, aw_h;
static void alias_drop_slot(int i) { REL(aliases[i].srv); REL(aliases[i].rtv); REL(aliases[i].tex); memset(&aliases[i], 0, sizeof aliases[i]); }
static void aliases_drop_all(void) {
    for (int i = 0; i < MAX_ALIAS; i++) alias_drop_slot(i);
    REL(aw_rtv); REL(aw_down); REL(aw_stg); aw_w = aw_h = 0;
}
static int alias_make_tex(CopyAlias *a, uint32_t w, uint32_t h) {
    uint32_t W = w * (uint32_t)cur_scale, H = h * (uint32_t)cur_scale;
    if (a->tex && a->w == w && a->h == h) return 0;
    REL(a->srv); REL(a->rtv); REL(a->tex); memset(&a->tex, 0, 8); a->w = w; a->h = h;
    D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
    d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &a->tex)) ||
        FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)a->tex, NULL, &a->rtv)) ||
        FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)a->tex, NULL, &a->srv))) { REL(a->srv); REL(a->rtv); REL(a->tex); a->w = a->h = 0; return -1; }
    return 0;
}
static int alias_take(uint32_t out, uint32_t span) {
    for (int i = 0; i < MAX_ALIAS; i++) if (aliases[i].tex && aliases[i].addr == out && aliases[i].span == span) { aliases[i].valid = 0; aliases[i].deferred = 0; return i; }
    for (int i = 0; i < MAX_ALIAS; i++) if (!aliases[i].tex) return i;
    int best = -1;
    for (int i = 0; i < MAX_ALIAS; i++) if (!aliases[i].valid || !aliases[i].deferred) { if (best < 0 || (int32_t)(aliases[i].seq - aliases[best].seq) < 0) best = i; }
    if (best < 0) for (int i = 0; i < MAX_ALIAS; i++) if (best < 0 || (int32_t)(aliases[i].seq - aliases[best].seq) < 0) best = i;
    alias_drop_slot(best);
    return best;
}
/* an alias's image -> its guest bytes (tiled RGBA8, the part the copy wrote), filtered to 1x on the GPU */
static void alias_writeback(int i) {
    CopyAlias *a = &aliases[i];
    if (!a->valid || !a->deferred || !a->srv || !a->tex) return;
    const uint32_t S = (uint32_t)cur_scale, W = a->w, H = a->h;
    if (!aw_down || aw_w != W || aw_h != H) {
        REL(aw_rtv); REL(aw_down); REL(aw_stg); aw_w = aw_h = 0;
        D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
        d.Width = W; d.Height = H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &aw_down)) ||
            FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)aw_down, NULL, &aw_rtv))) { REL(aw_rtv); REL(aw_down); return; }
        d.BindFlags = 0; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &aw_stg))) { REL(aw_rtv); REL(aw_down); return; }
        aw_w = W; aw_h = H;
    }
    a->deferred = 0;
    if (S > 1) blit_draw(ps_blit, a->srv, smp_linear, -1, 1, 1, -1, 0, 0, 1, 1, aw_rtv, NULL, (int)W, (int)H,
                         get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
    unbind_ps();
    ID3D11RenderTargetView *nullrtv = NULL;
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
    ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)aw_stg, S > 1 ? (ID3D11Resource *)aw_down : (ID3D11Resource *)a->tex);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)aw_stg, 0, D3D11_MAP_READ, 0, &m))) {
        static const uint8_t mx2[8] = { 0, 1, 4, 5, 16, 17, 20, 21 }, my2[8] = { 0, 2, 8, 10, 32, 34, 40, 42 };
        uint8_t *base = g_mem + a->addr;
        for (uint32_t r2 = 0; r2 < a->ch && r2 < H; r2++) {
            const uint8_t *row = (const uint8_t *)m.pData + (size_t)(H - 1 - r2) * m.RowPitch;
            for (uint32_t x = 0; x < a->cw && x < W; x++) {
                uint8_t *q = base + (size_t)(mx2[x & 7] + my2[r2 & 7] + (x & ~7u) * 8 + (r2 & ~7u) * W) * 4;
                const uint8_t *c = row + (size_t)x * 4;
                q[0] = c[3]; q[1] = c[2]; q[2] = c[1]; q[3] = c[0];
            }
        }
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)aw_stg, 0);
    }
    a->hash = hash_mem(a->addr, a->span); a->checked_list = list_no;
}
static void aliases_writeback_range(uint32_t start, uint32_t end) {
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (a->tex && a->valid && a->deferred && start < a->addr + a->span && a->addr < end) alias_writeback(i);
    }
}
static int alias_hash_ok(int i) {
    CopyAlias *a = &aliases[i];
    if (!a->valid || !a->tex) return 0;
    if (a->checked_list != list_no) {
        a->checked_list = list_no;
        if (hash_mem(a->addr, a->span) != a->hash) { a->valid = 0; a->deferred = 0; return 0; }
    }
    return 1;
}
static ID3D11ShaderResourceView *alias_view(uint32_t addr, uint32_t w, uint32_t h, int fmt, int levels) {
    if (fmt != 0 || levels != 1) return NULL;
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->tex || a->addr != addr || a->w != w || a->h != h) continue;
        if (!alias_hash_ok(i)) continue;
        return a->srv;
    }
    return NULL;
}
static void alias_overlay_surf(Surf *t) {
    if (!t || t->depth || t->sub || t->fmt != 0 || !t->tex) return;
    CopyAlias *best = NULL;
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->tex || !a->valid || !a->deferred || a->addr != t->addr || a->w != t->w) continue;
        if (a->cw > t->w || a->ch > t->h || (int32_t)(a->seq - t->drawn_seq) <= 0) continue;
        if (!best || (int32_t)(a->seq - best->seq) > 0) best = a;
    }
    if (!best) return;
    const uint32_t S = (uint32_t)cur_scale, rows = best->ch < t->h ? best->ch : t->h;
    const uint32_t cols = best->cw < t->w ? best->cw : t->w;
    unbind_ps();
    ID3D11RenderTargetView *nullrtv = NULL;
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
    D3D11_BOX box = { 0, (UINT)((best->h - rows) * S), 0, cols * S, (UINT)(best->h * S), 1 };
    ctx->lpVtbl->CopySubresourceRegion(ctx, (ID3D11Resource *)t->tex, 0, 0, (UINT)((t->h - rows) * S), 0, (ID3D11Resource *)best->tex, 0, &box);
    t->drawn_seq = t->draw_seq = ++surf_seq;
}
/* does an alias cover this target (its actual rows, not the rounded-up padding)? */
static int alias_covers_surf(const Surf *s) {
    for (int i = 0; i < MAX_ALIAS; i++) {
        const CopyAlias *a = &aliases[i];
        if (a->tex && a->valid && a->addr == s->addr && a->w == s->w && a->ch + 16 >= s->h) return 1;
    }
    return 0;
}
static void alias_blit_region(ID3D11ShaderResourceView *srv, uint32_t sw, uint32_t sh, ID3D11RenderTargetView *rtv, uint32_t dw, uint32_t dh,
                              float u0, float v0, float u1, float v1, uint32_t dx, uint32_t dy, uint32_t w, uint32_t h) {
    float nx0 = (float)dx / dw * 2.f - 1.f, nx1 = (float)(dx + w) / dw * 2.f - 1.f;
    float ny0 = 1.f - (float)dy / dh * 2.f, ny1 = 1.f - (float)(dy + h) / dh * 2.f;
    blit_draw(ps_blit, srv, smp_linear, nx0, ny0, nx1, ny1, u0, v0, u1, v1, rtv, NULL, (int)dw, (int)dh,
              get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
}

static void surf_sync(Surf *s) {
    if (!s || s->sub) return;
    int changed = !s->synced;
    if (!changed && s->checked_list != list_no) {
        s->checked_list = list_no;
        if (hash_mem(s->addr, surf_size(s)) != s->hash) changed = 1;
    }
    if (changed) {
        surf_upload(s);
        s->pending_clear = 0;
    }
    if (s->pending_clear) {
        s->pending_clear = 0; s->draw_seq = ++surf_seq;
        if (s->depth) clear_depth_surf(s);
        else clear_color_surf(s);
        s->dirty = 0; s->synced = 1; s->checked_list = list_no;
    }
    if (!s->depth) alias_overlay_surf(s);
}
static Surf *surf_get(uint32_t addr, uint32_t w, uint32_t h, int fmt, int depth) {
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->addr == addr && s->w == w && s->h == h && s->fmt == fmt && s->depth == depth && !s->sub) return s;
    }
    Surf *s = NULL;
    if (nsurf < MAX_SURF) s = &surfs[nsurf++];
    else {
        for (int i = 0; i < nsurf; i++) {
            Surf *c = &surfs[i];
            if (c == cur_c || c == cur_d) continue;
            if (!s || c->use_seq < s->use_seq) s = c;
        }
        if (!s) return NULL;
        if (s->dirty || s->wb_pending) writeback_surface(s);
        surf_free(s);
    }
    memset(s, 0, sizeof *s);
    s->addr = addr; s->w = w; s->h = h; s->fmt = fmt; s->depth = depth;
    if (surf_make_tex(s)) { fprintf(stderr, "pica_d3d11: target texture %ux%u failed\n", w, h); surf_free(s); return NULL; }
    return s;
}

static void detile_depth(Surf *s, const float *src) {
    const uint32_t w = s->w, h = s->h, bpp = surf_bpp(s);
    uint8_t *dst = g_mem + s->addr;
    for (uint32_t y = 0; y < h; y++) for (uint32_t x = 0; x < w; x++) {
        float z = src[(size_t)y * w + x];
        z = z < 0 ? 0 : z > 1 ? 1 : z;
        uint8_t *q = dst + fb_off(x, y, w, h, bpp);
        if (s->fmt == 0) { uint32_t v = (uint32_t)(z * 65535.f + .5f); q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8); }
        else { uint32_t v = (uint32_t)(z * 16777215.f + .5f); q[0] = (uint8_t)v; q[1] = (uint8_t)(v >> 8); q[2] = (uint8_t)(v >> 16); }
        if (s->fmt == 3) q[3] = 0;
    }
}
static int wb_queue(Surf *s) {
    if (!s || !s->dirty || s->depth) return 0;
    const uint32_t w = s->w, h = s->h, S = (uint32_t)cur_scale;
    if (!s->stg) {
        D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
        d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &s->stg))) return -1;
    }
    ID3D11Texture2D *from = s->tex;
    if (S > 1) {
        if (!s->down) {
            D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
            d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &s->down))) return -1;
            if (FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)s->down, NULL, &s->down_rtv))) return -1;
            if (FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)s->down, NULL, &s->down_srv))) return -1;
        }
        blit_draw(ps_blit, s->srv, smp_linear, -1, 1, 1, -1, 0, 0, 1, 1, s->down_rtv, NULL, (int)w, (int)h,
                  get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
        from = s->down;
    }
    unbind_ps();
    ID3D11RenderTargetView *nullrtv = NULL;
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
    ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)s->stg, (ID3D11Resource *)from);
    s->dirty = 0; s->wb_pending = 1;
    return 0;
}
static int wb_finish(Surf *s) {
    if (!s || !s->wb_pending) return 0;
    const uint32_t w = s->w, h = s->h;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)s->stg, 0, D3D11_MAP_READ, 0, &m))) {
        if (m.RowPitch == w * 4) detile_color(s, (const uint8_t *)m.pData, g_mem + s->addr);
        else {
            uint8_t *rows = scratch((size_t)w * h * 4);
            if (rows) {
                for (uint32_t y = 0; y < h; y++) memcpy(rows + (size_t)y * w * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
                detile_color(s, rows, g_mem + s->addr);
            }
        }
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)s->stg, 0);
    }
    s->hash = hash_mem(s->addr, surf_size(s)); s->synced = 1; s->wb_pending = 0; s->checked_list = list_no; s->draw_seq = ++surf_seq;
    return 0;
}
/* A texture over a render target of the same width and format but another height (Federation Force's glow:
   its targets 32x56, 64x112, 128x208, 256x416 are sampled as the power-of-two textures 32x64, 64x128, 128x256,
   256x512): the target's rows copied on the GPU into an image of the texture's size, at the internal resolution,
   in the textures' row order (as pica_vk.c rt_view does). */
typedef struct { uint32_t addr, w, h, src_seq; Surf *src; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; ID3D11RenderTargetView *rtv; unsigned use; } RtView;
#define MAX_RTV 12
static RtView rtvs[MAX_RTV]; static unsigned rtv_use;
static void rtvs_drop(void) {
    for (int i = 0; i < MAX_RTV; i++) { REL(rtvs[i].srv); REL(rtvs[i].rtv); REL(rtvs[i].tex); memset(&rtvs[i], 0, sizeof rtvs[i]); }
}
static ID3D11ShaderResourceView *rt_view(Surf *s, uint32_t addr, uint32_t w, uint32_t h) {
    if (!s || s->depth || s->sub || s->fmt != 0 || !s->srv || !s->tex || s->w != w) return NULL;
    if (addr < s->addr || ((addr - s->addr) % (w * 32)) || (addr - s->addr) / (w * 4) >= s->h) return NULL;
    const uint32_t S = (uint32_t)cur_scale, o = (addr - s->addr) / (w * 4);
    RtView *r = NULL;
    for (int i = 0; i < MAX_RTV && !r; i++) if (rtvs[i].tex && rtvs[i].addr == addr && rtvs[i].w == w && rtvs[i].h == h) r = &rtvs[i];
    int fresh = 0;
    if (!r) {
        for (int i = 0; i < MAX_RTV && !r; i++) if (!rtvs[i].tex) r = &rtvs[i];
        if (!r) { r = &rtvs[0]; for (int i = 1; i < MAX_RTV; i++) if (rtvs[i].use < r->use) r = &rtvs[i]; }
        REL(r->srv); REL(r->rtv); REL(r->tex); memset(r, 0, sizeof *r);
        D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
        d.Width = w * S; d.Height = h * S; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &r->tex)) ||
            FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)r->tex, NULL, &r->rtv)) ||
            FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)r->tex, NULL, &r->srv))) { REL(r->srv); REL(r->rtv); REL(r->tex); memset(r, 0, sizeof *r); return NULL; }
        r->addr = addr; r->w = w; r->h = h; fresh = 1;
    }
    r->use = ++rtv_use;
    if (!fresh && r->src == s && r->src_seq == s->draw_seq) return r->srv;
    unbind_ps();
    ID3D11RenderTargetView *nullrtv = NULL;
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
    if (fresh) { float black[4] = { 0, 0, 0, 0 }; ctx->lpVtbl->ClearRenderTargetView(ctx, r->rtv, black); }
    const uint32_t rows = s->h - o < h ? s->h - o : h;
    D3D11_BOX box = { 0, (UINT)((s->h - o - rows) * S), 0, w * S, (UINT)((s->h - o) * S), 1 };
    ctx->lpVtbl->CopySubresourceRegion(ctx, (ID3D11Resource *)r->tex, 0, 0, (UINT)((h - rows) * S), 0, (ID3D11Resource *)s->tex, 0, &box);
    r->src = s; r->src_seq = s->draw_seq;
    return r->srv;
}

static int writeback_surface(Surf *s) {
    if (!s) return 0;
    if (!s->depth) {
        if (s->dirty) wb_queue(s);
        if (s->wb_pending) wb_finish(s);
        return 0;
    }
    if (!s->dirty || !s->read_back) return 0;
    if (!s->srv) { s->dirty = 0; return 0; }
    /* depth target -> R32_FLOAT 1x -> staging -> guest 16/24-bit depth */
    const uint32_t w = s->w, h = s->h;
    D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
    d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R32_FLOAT;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *one = NULL; ID3D11RenderTargetView *ortv = NULL; ID3D11Texture2D *stg = NULL;
    if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &one)) ||
        FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)one, NULL, &ortv))) { REL(one); s->dirty = 0; return -1; }
    blit_draw(ps_depth_rd, s->srv, smp_point, -1, 1, 1, -1, 0, 0, 1, 1, ortv, NULL, (int)w, (int)h,
              get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &stg))) {
        unbind_ps();
        ID3D11RenderTargetView *nullrtv = NULL;
        ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
        ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)stg, (ID3D11Resource *)one);
        D3D11_MAPPED_SUBRESOURCE m;
        float *all = scratch((size_t)w * h * 4);
        if (all && SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &m))) {
            for (uint32_t y = 0; y < h; y++) memcpy(all + (size_t)y * (size_t)w, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
            ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)stg, 0);
            detile_depth(s, all);
        }
        REL(stg);
    }
    REL(ortv); REL(one);
    s->hash = hash_mem(s->addr, surf_size(s)); s->synced = 1; s->dirty = 0; s->checked_list = list_no;
    return 0;
}

/* ---------------- scan-out at the internal resolution + bottom read-back ---------------- */
#define MAX_SCAN 16
static struct { uint32_t addr, end, w, h, tw, th, valid, gen; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; ID3D11RenderTargetView *rtv; IDXGIKeyedMutex *km; HANDLE handle; } scans[MAX_SCAN];
static pthread_mutex_t scan_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t scan_gen;
static void scan_release(int i) {
    if (scans[i].tex && scans[i].km) {
        if (SUCCEEDED(scans[i].km->lpVtbl->AcquireSync(scans[i].km, 0, INFINITE))) scans[i].km->lpVtbl->ReleaseSync(scans[i].km, 0);
        ctx->lpVtbl->Flush(ctx);
    }
    REL(scans[i].rtv); REL(scans[i].srv);
    if (scans[i].km) scans[i].km->lpVtbl->Release(scans[i].km);
    REL(scans[i].tex);
    memset(&scans[i], 0, sizeof scans[i]);
}
static void scanouts_drop(void) {
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].tex) scan_release(i);
    pthread_mutex_unlock(&scan_lock);
}
static int scan_make(int k, int W, int H) {
    D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
    d.Width = (UINT)W; d.Height = (UINT)H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &scans[k].tex))) return -1;
    if (FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)scans[k].tex, NULL, &scans[k].srv)) ||
        FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)scans[k].tex, NULL, &scans[k].rtv)) ||
        FAILED(((IUnknown *)scans[k].tex)->lpVtbl->QueryInterface((IUnknown *)scans[k].tex, &IID_IDXGIKeyedMutex, (void **)&scans[k].km))) {
        scan_release(k); return -1;
    }
    IDXGIResource *ir = NULL;
    if (FAILED(((IUnknown *)scans[k].tex)->lpVtbl->QueryInterface((IUnknown *)scans[k].tex, &IID_IDXGIResource, (void **)&ir)) || !ir) { scan_release(k); return -1; }
    ir->lpVtbl->GetSharedHandle(ir, &scans[k].handle);
    ir->lpVtbl->Release(ir);
    if (!scans[k].handle) { scan_release(k); return -1; }
    scans[k].gen = ++scan_gen;
    return 0;
}
void pica_d3d11_scan_lock(int on) { if (on) pthread_mutex_lock(&scan_lock); else pthread_mutex_unlock(&scan_lock); }
int pica_d3d11_scanout(uint32_t addr, void **handle, uint32_t *w, uint32_t *h, uint32_t *gen) {
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].valid && scans[i].addr == addr && scans[i].handle) {
        *handle = scans[i].handle; *w = scans[i].tw; *h = scans[i].th; *gen = scans[i].gen; return 1;
    }
    return 0;
}
void pica_d3d11_scanout_invalidate(uint32_t start, uint32_t end) {
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < MAX_SCAN; i++) if (scans[i].valid && start < scans[i].end && scans[i].addr < end) scans[i].valid = 0;
    pthread_mutex_unlock(&scan_lock);
}
/* bottom screen: 1x filtered copy from the scan-out texture to staging, harvested without waiting by the presenter */
#define NRB 8
static struct { ID3D11Texture2D *stg; ID3D11Query *q; uint32_t addr; int pending; } rb[NRB]; static int rb_next;
static ID3D11Texture2D *rb_tex; static ID3D11RenderTargetView *rb_rtv;
static uint8_t rb_last[2][240 * 320 * 4]; static uint32_t rb_last_addr[2]; static unsigned rb_last_seq[2], rb_seq;
static int rb_done(int k) {
    if (!rb[k].pending) return 1;
    if (!rb[k].q) return 1;
    return ctx->lpVtbl->GetData(ctx, (ID3D11Asynchronous *)rb[k].q, NULL, 0, 0) == S_OK;
}
static void rb_harvest(int k) {
    if (!rb[k].pending || !rb[k].stg) { rb[k].pending = 0; return; }
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)rb[k].stg, 0, D3D11_MAP_READ, 0, &m))) {
        const int j = rb_last_addr[0] == rb[k].addr ? 0 : rb_last_addr[1] == rb[k].addr ? 1 : rb_last_seq[0] <= rb_last_seq[1] ? 0 : 1;
        for (int y = 0; y < 320; y++) memcpy(rb_last[j] + (size_t)y * 240 * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, 240 * 4);
        rb_last_addr[j] = rb[k].addr; rb_last_seq[j] = ++rb_seq;
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)rb[k].stg, 0);
    }
    rb[k].pending = 0;
}
static void rb_issue(uint32_t addr, int sk, uint32_t W, uint32_t H) {
    if (!rb_tex) {
        D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
        d.Width = 240; d.Height = 320; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &rb_tex))) return;
        if (FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)rb_tex, NULL, &rb_rtv))) { REL(rb_tex); return; }
    }
    int j = -1;
    for (int t = 0; t < NRB; t++) {
        const int c = (rb_next + t) % NRB;
        if (rb[c].pending && rb_done(c)) rb_harvest(c);
        if (!rb[c].pending) { j = c; break; }
    }
    if (j < 0) return;
    rb_next = (j + 1) % NRB;
    blit_draw(ps_blit, scans[sk].srv, smp_linear, -1, 1, 1, -1, 0, 0, 1, 1, rb_rtv, NULL, 240, 320,
              get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
    if (!rb[j].stg) {
        D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
        d.Width = 240; d.Height = 320; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &rb[j].stg))) return;
    }
    if (!rb[j].q) {
        D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
        if (FAILED(dev->lpVtbl->CreateQuery(dev, &qd, &rb[j].q))) return;
    }
    ID3D11RenderTargetView *nullrtv = NULL;
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
    ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)rb[j].stg, (ID3D11Resource *)rb_tex);
    ctx->lpVtbl->End(ctx, (ID3D11Asynchronous *)rb[j].q);
    rb[j].addr = addr; rb[j].pending = 1;
}
int pica_d3d11_bottom_pixels(uint32_t addr, uint8_t *out) {
    if (state != 1) return 0;
    pthread_mutex_lock(&d3d_lock);
    pthread_mutex_lock(&scan_lock);
    for (int i = 0; i < NRB; i++) if (rb[i].pending && rb_done(i)) rb_harvest(i);
    int k = rb_last_addr[0] == addr && rb_last_seq[0] ? 0 : rb_last_addr[1] == addr && rb_last_seq[1] ? 1 : -1;
    if (k < 0) k = rb_last_seq[0] > rb_last_seq[1] ? 0 : rb_last_seq[1] ? 1 : -1;
    if (k >= 0) {
        const uint8_t *b = rb_last[k];
        for (int y = 0; y < 240; y++) for (int x = 0; x < 320; x++) {
            const uint8_t *p = b + ((size_t)(319 - x) * 240 + (size_t)(239 - y)) * 4; uint8_t *d = out + ((size_t)y * 320 + (size_t)x) * 4;
            d[0] = p[0]; d[1] = p[1]; d[2] = p[2]; d[3] = 255;
        }
    }
    pthread_mutex_unlock(&scan_lock);
    pthread_mutex_unlock(&d3d_lock);
    return k >= 0;
}

/* ---------------- textures / samplers / LUT ---------------- */
static void tex_upload_cpu(Tex *t) {
    uint32_t maddr = t->addr;
    for (int l = 0; l < t->levels; l++) {
        uint32_t lw = t->w >> l, lh = t->h >> l;
        uint32_t *d = scratch((size_t)lw * lh * 4);
        if (!d) return;
        pica_decode_level(maddr, t->fmt, lw, lh, d);
        if (l == 0 && t->glyph_sheet) rf_glyph_patch(t->glyph_sheet, (uint8_t *)d, lw, lh);   /* the device's face-button icons */
        ctx->lpVtbl->UpdateSubresource(ctx, (ID3D11Resource *)t->tex, (UINT)l, NULL, d, lw * 4, 0);
        maddr += lw * lh * (uint32_t)pica_tex_bpp[t->fmt] / 8;
    }
    g_vk_tex_uploads++;
}
static int tex_make_cached(Tex *t) {
    D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
    d.Width = t->w; d.Height = t->h; d.MipLevels = (UINT)t->levels; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    HRESULT _hr = dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &t->tex);
    if (FAILED(_hr)) { static int once; if (!once) { once = 1; fprintf(stderr, "pica_d3d11: CreateTexture2D %ux%u lv%d hr=%08lx reason=%08lx\n", t->w, t->h, t->levels, (unsigned long)_hr, (unsigned long)dev->lpVtbl->GetDeviceRemovedReason(dev)); } return -1; }
    _hr = dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)t->tex, NULL, &t->srv);
    if (FAILED(_hr)) { static int once2; if (!once2) { once2 = 1; fprintf(stderr, "pica_d3d11: CreateSRV %ux%u hr=%08lx reason=%08lx\n", t->w, t->h, (unsigned long)_hr, (unsigned long)dev->lpVtbl->GetDeviceRemovedReason(dev)); } return -1; }
    return 0;
}
static ID3D11ShaderResourceView *tex_get(int unit) {

    static const int dimr[3] = { 0x082, 0x092, 0x09A }, addrr[3] = { 0x085, 0x095, 0x09D }, fmtr[3] = { 0x08E, 0x096, 0x09E }, lodr[3] = { 0x084, 0x094, 0x09C };
    if ((R(addrr[unit]) & 0x0fffffffu) == PICA_MAP_TEX) return map_valid && map_srv ? map_srv : white_srv;
    const uint32_t dim = R(dimr[unit]), h = dim & 0x7ff, w = (dim >> 16) & 0x7ff, addr = pa_to_va(R(addrr[unit]) << 3);
    const int fmt = (int)(R(fmtr[unit]) & 15);
    if (!w || !h || !addr || fmt > 13) return white_srv;
    int levels = (int)(R(lodr[unit]) >> 16 & 15) + 1;
    while (levels > 1 && ((w >> (levels - 1)) < 8 || (h >> (levels - 1)) < 8)) levels--;
    uint32_t size = 0;
    for (int l = 0; l < levels; l++) size += (w >> l) * (h >> l) * (uint32_t)pica_tex_bpp[fmt] / 8;
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->depth || s->sub) continue;
        if (s->addr == addr && s->w == w && s->h == h && s->fmt == fmt) {
            surf_sync(s);
            return s->srv ? s->srv : white_srv;
        }
    }
    if (fmt == 0 && levels == 1) {
        Surf *best = NULL;
        for (int i = 0; i < nsurf; i++) {
            Surf *s = &surfs[i];
            if (s->depth || s->sub || s->fmt != 0 || s->w != w || s->h < 1) continue;
            if (!(s->addr == addr || (addr > s->addr && addr + (uint64_t)w * h * 4 <= s->addr + surf_size(s)))) continue;
            if (addr >= s->addr + surf_size(s) || s->addr >= addr + size) continue;
            if (((addr - s->addr) % (w * 32)) || (addr - s->addr) / (w * 4) >= s->h) continue;
            surf_sync(s);
            if (!best || s->use_seq > best->use_seq) best = s;
        }
        if (best && best != cur_c) {
            ID3D11ShaderResourceView *v = rt_view(best, addr, w, h);
            if (v) return v;
        }
    }
    { ID3D11ShaderResourceView *av = alias_view(addr, w, h, fmt, levels); if (av) return av; }
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->depth || s->sub) continue;
        if (!(addr >= s->addr + surf_size(s) || s->addr >= addr + size)) {
            /* another target overlaps the texture: its bytes in guest memory must be current */
            surf_sync(s);
            if (s->dirty || s->wb_pending) writeback_surface(s);
        }
    }
    Tex *t = NULL;
    for (int i = 0; i < ntex; i++) if (texs[i].addr == addr && texs[i].w == w && texs[i].h == h && texs[i].fmt == fmt && texs[i].levels == levels) { t = &texs[i]; break; }
    int need = 0;
    if (!t) {
        if (ntex == cap_tex) { cap_tex = cap_tex ? cap_tex * 2 : 256; texs = realloc(texs, (size_t)cap_tex * sizeof *texs); if (!texs) { cap_tex = ntex = 0; return white_srv; } }
        t = &texs[ntex++]; memset(t, 0, sizeof *t);
        t->addr = addr; t->w = w; t->h = h; t->fmt = fmt; t->levels = levels; t->hash = hash_mem(addr, size); t->checked_list = list_no;
        if (tex_make_cached(t)) { fprintf(stderr, "pica_d3d11: texture %ux%u failed\n", w, h); tex_free_cached(t); ntex--; return white_srv; }
        need = 1;
    } else if (t->checked_list != list_no) {
        t->checked_list = list_no;
        uint64_t hh = hash_mem(addr, size);
        if (t->hash != hh) { t->hash = hh; need = 1; }
    }
    const unsigned gv = rf_glyph_version();
    if (!need && !t->glyph_sheet && t->glyph_ver != gv) {   /* not a sheet when it came: one found since? */
        t->glyph_ver = gv;
        if (w >= 64 && h >= 64 && rf_glyph_sheet(g_mem + addr, w, h, fmt)) need = 2;
    }
    if (!need && t->glyph_sheet && t->glyph_ver != gv) need = 2;   /* another device's face-button icons */
    if (need) {
        t->glyph_sheet = rf_glyph_sheet(g_mem + addr, w, h, fmt);
        t->glyph_ver = rf_glyph_version();
        tex_upload_cpu(t);
    }
    return t->srv ? t->srv : white_srv;
}
static ID3D11SamplerState *sampler_for(int unit) {
    static const int parr[3] = { 0x083, 0x093, 0x09B }, lodr[3] = { 0x084, 0x094, 0x09C };
    const uint32_t par = R(parr[unit]);
    const int ws = (int)((par >> 12) & 3), wt = (int)((par >> 8) & 3), mag = (int)((par >> 1) & 1), min = (int)((par >> 2) & 1), mip = (int)((par >> 24) & 1);
    int maxl = (int)(R(lodr[unit]) >> 16 & 15); if (maxl > 15) maxl = 15;
    const uint32_t bcol = R(unit == 0 ? 0x081 : unit == 1 ? 0x091 : 0x099);
    int an = (min || mag) && q_aniso > 1 ? (q_aniso >= 16 ? 4 : q_aniso >= 8 ? 3 : q_aniso >= 4 ? 2 : 1) : 0;
    const int key = ws | wt << 2 | mag << 4 | min << 5 | mip << 6 | maxl << 7 | an << 13;
    if (samplers[key]) return samplers[key];
    D3D11_SAMPLER_DESC sd; memset(&sd, 0, sizeof sd);
    if (an) sd.Filter = D3D11_FILTER_ANISOTROPIC;
    else if (min && mag && mip) sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    else if (min && mag) sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    else if (min && !mag) sd.Filter = mip ? D3D11_FILTER_MIN_LINEAR_MAG_POINT_MIP_LINEAR : D3D11_FILTER_MIN_LINEAR_MAG_MIP_POINT;
    else if (!min && mag) sd.Filter = mip ? D3D11_FILTER_MIN_POINT_MAG_MIP_LINEAR : D3D11_FILTER_MIN_POINT_MAG_LINEAR_MIP_POINT;
    else if (mip) sd.Filter = D3D11_FILTER_MIN_POINT_MAG_MIP_LINEAR;
    else sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    static const D3D11_TEXTURE_ADDRESS_MODE am[4] = { D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_BORDER, D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_MIRROR };
    sd.AddressU = am[ws & 3]; sd.AddressV = am[wt & 3]; sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.BorderColor[0] = (float)(bcol & 255) / 255.f; sd.BorderColor[1] = (float)((bcol >> 8) & 255) / 255.f;
    sd.BorderColor[2] = (float)((bcol >> 16) & 255) / 255.f; sd.BorderColor[3] = (float)(bcol >> 24) / 255.f;
    sd.MinLOD = 0; sd.MaxLOD = (float)maxl; sd.MaxAnisotropy = an ? (UINT)(1u << an) : 1;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    ID3D11SamplerState *s = NULL;
    if (FAILED(dev->lpVtbl->CreateSamplerState(dev, &sd, &s))) return smp_point;
    samplers[key] = s;
    return s;
}
static void update_lut(void) {
    if (lut_version == light_lut_version && lut_buf) return;
    if (!lut_buf) {
        D3D11_BUFFER_DESC bd; memset(&bd, 0, sizeof bd);
        bd.ByteWidth = (UINT)((24 * 256 + 128) * 4); bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->lpVtbl->CreateBuffer(dev, &bd, NULL, &lut_buf))) return;
        D3D11_SHADER_RESOURCE_VIEW_DESC sv; memset(&sv, 0, sizeof sv);
        sv.Format = DXGI_FORMAT_R32_UINT; sv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sv.Buffer.NumElements = 24 * 256 + 128;
        if (FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)lut_buf, &sv, &lut_srv))) return;
    }
    uint32_t *all = scratch((24 * 256 + 128) * 4);
    if (!all) return;
    memcpy(all, light_lut, sizeof light_lut);
    memcpy(all + 24 * 256, fog_lut, sizeof fog_lut);
    ctx->lpVtbl->UpdateSubresource(ctx, (ID3D11Resource *)lut_buf, 0, NULL, all, 0, 0);
    lut_version = light_lut_version;
}

/* ---------------- draw ---------------- */
static int here(void) {
    if (state != 1) return 0;
    if (reset_pending) {
        reset_pending = 0;
        for (int i = 0; i < nsurf; i++) surf_free(&surfs[i]);
        nsurf = 0; cur_c = cur_d = NULL;
        scanouts_drop(); rtvs_drop(); aliases_drop_all(); batch_open = 0;
        for (int i = 0; i < ntex; i++) tex_free_cached(&texs[i]);
        ntex = 0; REL(map_rtv); REL(map_srv); REL(map_tex); map_valid = 0; map_readback_drop();
        list_no++;
    }
    return 1;
}
static int ensure_pass(void) {
    const uint32_t w = R(0x11E) & 0x7ff, h = ((R(0x11E) >> 12) & 0x3ff) + 1;
    const uint32_t caddr = pa_to_va((R(0x11D) & 0x0fffffff) << 3), daddr = pa_to_va((R(0x11C) & 0x0fffffff) << 3);
    int cfmt = (int)((R(0x117) >> 16) & 7); const int dfmt = (int)(R(0x116) & 3);
    if (cfmt > 4) cfmt = 0;
    if (!caddr || !w || !h) return -1;
    if (batch_open && cur_c && cur_c->addr == caddr && cur_c->w == w && cur_c->h == h && cur_c->fmt == cfmt &&
        ((!daddr && !cur_d) || (cur_d && cur_d->addr == daddr && cur_d->fmt == dfmt))) return 0;
    if (!batch_open && q_res != cur_scale) {
        for (int i = 0; i < nsurf; i++) if ((surfs[i].dirty || surfs[i].wb_pending) && (!surfs[i].depth || surfs[i].read_back)) writeback_surface(&surfs[i]);
        for (int i = 0; i < nsurf; i++) surf_free(&surfs[i]);
        nsurf = 0; cur_c = cur_d = NULL;
        for (int i = 0; i < ntex; i++) tex_free_cached(&texs[i]);
        ntex = 0;
        REL(map_rtv); REL(map_srv); REL(map_tex); map_valid = 0; map_readback_drop();
        rtvs_drop(); aliases_drop_all();
        cur_scale = q_res;
        fprintf(stderr, "pica_d3d11: 3D resolution %dx\n", cur_scale);
    }
    cur_c = surf_get(caddr, w, h, cfmt, 0);
    cur_d = !daddr ? NULL : surf_get(daddr, w, h, dfmt, 1);
    if (!cur_c || (daddr && !cur_d)) { cur_c = cur_d = NULL; return -1; }
    cur_c->use_seq = ++use_seq;
    if (cur_d) cur_d->use_seq = ++use_seq;
    surf_sync(cur_c);
    batch_open = 1;
    g_vk_passes++;
    return 0;
}
static void ring_unmap(void) {
    if (ring_vmap) {
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)vbo, 0);
        ring_vmap = NULL;
    }
    if (ring_imap) {
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)ibo, 0);
        ring_imap = NULL;
    }
}
static int ring_map_buf(ID3D11Buffer *buf, uint8_t **pmap, size_t *poff, size_t need, size_t cap) {
    if (*pmap) {
        if (*poff + need <= cap) return 1;
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)buf, 0);
        *pmap = NULL; *poff = 0;
    }
    if (*poff + need > cap) *poff = 0;
    const D3D11_MAP mode = *poff ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD;
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)buf, 0, mode, 0, &m))) return 0;
    *pmap = (uint8_t *)m.pData;
    return 1;
}
static int ensure_ring(size_t vneed, size_t ineed) {
    if (!vbo || vneed > vbo_cap) {
        if (vbo_cap) ring_unmap();
        size_t cap = vbo_cap ? vbo_cap : 8u << 20;
        while (cap < vneed) cap *= 2;
        D3D11_BUFFER_DESC bd; memset(&bd, 0, sizeof bd);
        bd.ByteWidth = (UINT)cap; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_VERTEX_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Buffer *nb = NULL;
        if (FAILED(dev->lpVtbl->CreateBuffer(dev, &bd, NULL, &nb))) return 0;
        REL(vbo); vbo = nb; vbo_cap = cap; ring_voff = 0;
    }
    if (!ibo || ineed > ibo_cap) {
        if (ibo_cap) ring_unmap();
        size_t cap = ibo_cap ? ibo_cap : 2u << 20;
        while (cap < ineed) cap *= 2;
        D3D11_BUFFER_DESC bd; memset(&bd, 0, sizeof bd);
        bd.ByteWidth = (UINT)cap; bd.Usage = D3D11_USAGE_DYNAMIC; bd.BindFlags = D3D11_BIND_INDEX_BUFFER; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Buffer *nb = NULL;
        if (FAILED(dev->lpVtbl->CreateBuffer(dev, &bd, NULL, &nb))) return 0;
        REL(ibo); ibo = nb; ibo_cap = cap; ring_ioff = 0;
    }
    if (!ring_map_buf(vbo, &ring_vmap, &ring_voff, vneed, vbo_cap)) return 0;
    if (!ring_map_buf(ibo, &ring_imap, &ring_ioff, ineed, ibo_cap)) {
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)vbo, 0); ring_vmap = NULL;
        return 0;
    }
    return 1;
}

void pica_d3d11_quality(int resolution, int aniso) {
    pthread_mutex_lock(&d3d_lock);
    q_res = resolution < 1 ? 1 : resolution > 10 ? 10 : resolution;
    q_aniso = aniso < 1 ? 1 : aniso;
    pthread_mutex_unlock(&d3d_lock);
}
int pica_d3d11_programs(void) { return state == 1 ? 6 : 0; }
int pica_d3d11_gpu_vs(void) { return 0; }
int pica_d3d11_on(void) { return state == 1; }
void pica_d3d11_preload(int on) { (void)on; }
void pica_d3d11_saves_wait(void) {}

void pica_d3d11_draw(const Vtx *vcache, const uint32_t *vlist_index, const uint32_t *vlist_slot, uint32_t nvlist,
                     const uint32_t *slots, uint32_t n, int topo) {
    (void)vlist_index;
    if (!vcache) return;
    pthread_mutex_lock(&d3d_lock);
    if (!here()) { pthread_mutex_unlock(&d3d_lock); return; }
    uint32_t msc[38]; draw_state_sc(msc);
    float msx = 1, msy = 1, ucy = 0, udy = 0, udx = 0, uclip = 0;
    if (rf_single()) {
        const uint32_t fw = R(0x11E) & 0x7ff, fh = ((R(0x11E) >> 12) & 0x3ff) + 1;
        if (fw == 240 && fh == 320) {
            const uint32_t dim = R(0x082);
            const int quad = n == 6 && (R(0x080) & 1) && (dim >> 16 & 0x7ff) == 1024 && (dim & 0x7ff) == 512 && (R(0x08E) & 15) == 7;
            if (rf_skip_bottom_draw(quad)) return;
        } else rf_bottom_frame();
        if (f24(R(0x041)) == 120.f && f24(R(0x043)) == 200.f) {
            static float world_px;
            const V4 c3 = pica_vs_cf[3];
            const int camera = c3.x == 0.f && c3.y == 0.f && c3.z == -1.f && c3.w == 0.f, depth = R(0x107) & 1, shadow = (R(0x100) & 3) == 3;
            const float px = -pica_vs_cf[1].x;
            if (depth && !shadow) {
                rf_world_scale(&msx, &msy);
                if (camera) { const float g = rf_fov_gain(px); msx *= g; msy *= g; world_px = px; }
                { float nw; if (!g_samus_returns) ff_arm_gain(R(0x2BA) & 0xffff, &nw); }
            } else if (depth && camera && world_px > 0.f && fabsf(px - world_px) < 1e-3f * world_px) {
                msx = msy = rf_fov_gain(px);
            } else if (!depth && pica_top_ui()) {
                pica_top_ui_scale(vcache, vlist_slot, nvlist, &msx, &msy);
                ucy = g_ui_cy; udy = g_ui_dy; udx = g_ui_dx; uclip = g_ui_clip;
            }
        }
    }
    if (ensure_pass()) goto out;
    ID3D11ShaderResourceView *tex[3];
    const uint32_t tex_en = R(0x080);
    for (int u = 0; u < 3; u++) tex[u] = (tex_en >> u) & 1 ? tex_get(u) : white_srv;
    static uint32_t remap[65536], tri_idx[3 * 65536];
    uint32_t nidx = 0;
    #define PUT(a, b, c) (tri_idx[nidx++] = (a), tri_idx[nidx++] = (b), tri_idx[nidx++] = (c))
    if (topo == 1) { for (uint32_t i = 2; i < n; i++) { if (i & 1) PUT(i - 1, i - 2, i); else PUT(i - 2, i - 1, i); } }
    else if (topo == 2) { for (uint32_t i = 2; i < n; i++) PUT(0, i - 1, i); }
    else { for (uint32_t i = 0; i + 2 < n; i += 3) PUT(i, i + 1, i + 2); }
    #undef PUT
    if (!nidx || nvlist > 65536) goto out;
    for (uint32_t i = 0; i < nvlist; i++) remap[vlist_slot[i]] = i;
    ring_voff = (ring_voff + 15) & ~(size_t)15; ring_ioff = (ring_ioff + 15) & ~(size_t)15;
    if (!ensure_ring((size_t)nvlist * sizeof(Vtx), (size_t)nidx * 4)) goto out;
    const uint32_t voff = (uint32_t)ring_voff, ioff = (uint32_t)ring_ioff;
    Vtx *vd = (Vtx *)(ring_vmap + ring_voff);
    for (uint32_t i = 0; i < nvlist; i++) vd[i] = vcache[vlist_slot[i]];
    if (msx != 1 || msy != 1 || udy != 0 || udx != 0)
        for (uint32_t i = 0; i < nvlist; i++) {
            const float wv = vd[i].pos.w;
            vd[i].pos.x = vd[i].pos.x * msx + udx * wv;
            vd[i].pos.y = (vd[i].pos.y - ucy * wv) * msy + (ucy + udy) * wv;
        }
    ring_voff += (size_t)nvlist * sizeof(Vtx);
    uint32_t *idx = (uint32_t *)(ring_imap + ring_ioff);
    for (uint32_t i = 0; i < nidx; i++) idx[i] = remap[slots[tri_idx[i]]];
    ring_ioff += (size_t)nidx * 4;
    ring_unmap();   /* Direct3D 11 needs dynamic buffers unmapped before DrawIndexed reads them */

    /* fragment constants: PICA registers 0x040-0x1DF and the decoded light parameters */
    static uint8_t fsu[129 * 16];
    memcpy(fsu, &pica_regs[0x040], 104 * 16);
    float *lf = (float *)(fsu + 104 * 16);
    for (int l = 0; l < 8; l++) {
        const int b = 0x140 + 0x10 * l;
        lf[4 * l + 0] = pica_f16(R(b + 4)); lf[4 * l + 1] = pica_f16(R(b + 4) >> 16); lf[4 * l + 2] = pica_f16(R(b + 5)); lf[4 * l + 3] = 0;
        int sx = (int)(R(b + 6) & 0x1fff), sy = (int)((R(b + 6) >> 16) & 0x1fff), sz = (int)(R(b + 7) & 0x1fff);
        if (sx & 0x1000) sx -= 0x2000; if (sy & 0x1000) sy -= 0x2000; if (sz & 0x1000) sz -= 0x2000;
        lf[32 + 4 * l + 0] = (float)sx / 2047.f; lf[32 + 4 * l + 1] = (float)sy / 2047.f; lf[32 + 4 * l + 2] = (float)sz / 2047.f; lf[32 + 4 * l + 3] = 0;
        lf[64 + 4 * l + 0] = pica_f20(R(b + 0xA)); lf[64 + 4 * l + 1] = pica_f20(R(b + 0xB)); lf[64 + 4 * l + 2] = lf[64 + 4 * l + 3] = 0;
    }
    lf[96] = f24(R(0x04D)); lf[97] = f24(R(0x04E)); lf[98] = lf[99] = 0;
    D3D11_MAPPED_SUBRESOURCE mc;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)cbuf_draw, 0, D3D11_MAP_WRITE_DISCARD, 0, &mc))) {
        memcpy(mc.pData, fsu, sizeof fsu);
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)cbuf_draw, 0);
    }
    update_lut();

    const uint32_t om = R(0x107), bl = R(0x101), kc = R(0x103);
    const int depth_on = cur_d && ((R(0x114) & 3) || (R(0x115) & 3)), color_on = (R(0x113) & 15) != 0;
    const float vw = f24(R(0x041)), vh = f24(R(0x043)), S = (float)cur_scale;
    int vx = (int)(R(0x068) & 0x3ff), vy = (int)(R(0x068) >> 16 & 0x3ff);
    if (vx & 0x200) vx -= 0x400; if (vy & 0x200) vy -= 0x400;
    int gl_scx = 0, gl_scy = 0, gl_scw = (int)(cur_c->w * (uint32_t)cur_scale), gl_sch = (int)(cur_c->h * (uint32_t)cur_scale);
    if (R(0x065) & 3) {
        int ax = (int)(R(0x066) & 0x3ff), ay = (int)(R(0x066) >> 16 & 0x3ff), bx = (int)(R(0x067) & 0x3ff), by = (int)(R(0x067) >> 16 & 0x3ff);
        if (bx >= (int)cur_c->w) bx = (int)cur_c->w - 1; if (by >= (int)cur_c->h) by = (int)cur_c->h - 1;
        gl_scx = ax * cur_scale; gl_scy = ay * cur_scale;
        gl_scw = bx >= ax ? (bx - ax + 1) * cur_scale : 0; gl_sch = by >= ay ? (by - ay + 1) * cur_scale : 0;
    }
    if (uclip > 0.f) {
        const int lo = (int)lroundf((1.f + udy - uclip) * vh * S + (float)vy * S), hi = (int)lroundf((1.f + udy + uclip) * vh * S + (float)vy * S);
        int a = gl_scy, z = gl_scy + gl_sch;
        if (a < lo) a = lo; if (z > hi) z = hi;
        gl_scy = a; gl_sch = z > a ? z - a : 0;
    }
    const int cm = (int)(R(0x040) & 3);
    const int cull = cm == 1 ? 1 : cm == 2 ? 2 : 0;
    const int blend = (int)((R(0x100) >> 8) & 1);
    const int sfac = (int)(bl >> 16 & 15), dfac = (int)(bl >> 20 & 15), eq = (int)(bl & 7);
    const int sfa = (int)(bl >> 24 & 15), dfa = (int)(bl >> 28 & 15), eqa = (int)(bl >> 8 & 7);
    float bc[4] = { (kc & 255) / 255.f, (kc >> 8 & 255) / 255.f, (kc >> 16 & 255) / 255.f, (kc >> 24) / 255.f };
    const int cmask = color_on ? (int)((om >> 8) & 15) : 0;
    int dt = depth_on && (om & 1); const int dw = depth_on && ((om >> 12) & 1);
    int dfn = (int)((om >> 4) & 7);
    if (dw && !dt) { dt = 1; dfn = 1; }
    const uint32_t sf = R(0x105), so = R(0x106);
    const int ste = depth_on && (sf & 1) && cur_d && cur_d->fmt == 3;
    const int sfn = (int)(sf >> 4 & 7), sref = (int)(sf >> 16 & 255), scmask = (int)(sf >> 24);
    const int swmask = (R(0x115) & 3) ? (int)(sf >> 8 & 255) : 0;
    const int sfail = (int)(so & 7), sdfail = (int)(so >> 4 & 7), spass = (int)(so >> 8 & 7);
    if (cur_d && (dt || dw || ste)) surf_sync(cur_d);

    ID3D11BlendState *bs = get_blend(blend, sfac, dfac, eq, sfa, dfa, eqa, cmask);
    ID3D11DepthStencilState *ds = get_ds(dt && cur_d, dw && cur_d, dfn, ste, sfn, sref, scmask, swmask, sfail, sdfail, spass);
    ID3D11RasterizerState *rs = get_rast(cull);
    ID3D11DepthStencilView *dsv = cur_d ? cur_d->dsv : NULL;
    if (dsv == NULL) { dt = 0; }
    if (gl_scw <= 0 || gl_sch <= 0) goto out;
    int targetW = (int)(cur_c->w * (uint32_t)cur_scale), targetH = (int)(cur_c->h * (uint32_t)cur_scale);
    /* the vertex shader mirrors y, so the target rows run the same way as Vulkan's: no flip of the scissor or the viewport */
    RECT sc = { gl_scx, gl_scy, gl_scx + gl_scw, gl_scy + gl_sch };
    if (sc.left < 0) sc.left = 0; if (sc.top < 0) sc.top = 0;
    if (sc.right > targetW) sc.right = targetW; if (sc.bottom > targetH) sc.bottom = targetH;
    if (sc.right <= sc.left || sc.bottom <= sc.top) goto out;
    D3D11_VIEWPORT vp;
    vp.TopLeftX = (float)(vx * cur_scale); vp.Width = 2.0f * vw * S;
    vp.TopLeftY = (float)(vy * cur_scale); vp.Height = 2.0f * vh * S;
    vp.MinDepth = 0; vp.MaxDepth = 1;

    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &cur_c->rtv, dsv);
    ctx->lpVtbl->OMSetBlendState(ctx, bs, bc, 0xFFFFFFFF);
    ctx->lpVtbl->OMSetDepthStencilState(ctx, ds, (UINT)sref);
    ctx->lpVtbl->RSSetState(ctx, rs);
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
    ctx->lpVtbl->RSSetScissorRects(ctx, 1, &sc);
    ctx->lpVtbl->IASetInputLayout(ctx, in_layout);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    UINT stride = (UINT)sizeof(Vtx), off = voff;
    ctx->lpVtbl->IASetVertexBuffers(ctx, 0, 1, &vbo, &stride, &off);
    ctx->lpVtbl->IASetIndexBuffer(ctx, ibo, DXGI_FORMAT_R32_UINT, ioff);
    ctx->lpVtbl->VSSetShader(ctx, vs_pica, NULL, 0);
    ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &cbuf_vars);
    ctx->lpVtbl->PSSetShader(ctx, ps_get(msc), NULL, 0);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &cbuf_draw);
    ID3D11ShaderResourceView *srvs[4] = { tex[0] ? tex[0] : white_srv, tex[1] ? tex[1] : white_srv, tex[2] ? tex[2] : white_srv, lut_srv ? lut_srv : white_srv };
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 4, srvs);
    ID3D11SamplerState *s3[3] = { sampler_for(0), sampler_for(1), sampler_for(2) };
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 3, s3);
    ctx->lpVtbl->DrawIndexed(ctx, nidx, 0, 0);
    cur_c->dirty = 1; cur_c->draw_seq = cur_c->drawn_seq = ++surf_seq;
    if (cur_d && (dt || dw || ste)) { cur_d->dirty = 1; cur_d->draw_seq = ++surf_seq; }
    g_vk_draws++; g_vk_verts += nvlist; g_vk_idx += nidx;
out:
    pthread_mutex_unlock(&d3d_lock);
}

/* ---------------- flush / read-backs ---------------- */
static void flush_dirty_(void) {
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (!s->dirty) continue;
        if (s->depth) { if (s->read_back) writeback_surface(s); }
        else wb_queue(s);
    }
}
void pica_d3d11_flush(void) {
    pthread_mutex_lock(&d3d_lock);
    if (here()) {
        flush_dirty_();
        batch_no++; list_no++; batch_open = 0; cur_c = cur_d = NULL;
        g_vk_batches++;
    }
    pthread_mutex_unlock(&d3d_lock);
}
void pica_d3d11_sync_range(uint32_t start, uint32_t end) {
    pthread_mutex_lock(&d3d_lock);
    if (state == 1) {
        aliases_writeback_range(start, end);
        for (int i = 0; i < nsurf; i++) {
            Surf *s = &surfs[i]; uint32_t sz = surf_size(s);
            if ((s->dirty || s->wb_pending) && (!s->depth || s->read_back) && start < s->addr + sz && s->addr < end) writeback_surface(s);
        }
        list_no++;
    }
    pthread_mutex_unlock(&d3d_lock);
}
void pica_d3d11_sync_all(void) {
    pthread_mutex_lock(&d3d_lock);
    if (state == 1) {
        flush_dirty_();
        aliases_writeback_range(0, 0xFFFFFFFFu);
        for (int i = 0; i < nsurf; i++) if (surfs[i].dirty || surfs[i].wb_pending) writeback_surface(&surfs[i]);
        list_no++;
    }
    pthread_mutex_unlock(&d3d_lock);
}
void pica_d3d11_sync_ready(void) {}
void pica_d3d11_filled(uint32_t start, uint32_t end) {
    pthread_mutex_lock(&d3d_lock);
    if (state == 1) for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i]; uint32_t sz = surf_size(s);
        if (s->addr < start || s->addr + sz > end) continue;
        decode_px(s, g_mem + s->addr, s->clear_px);
        s->clear_st = s->depth && s->fmt == 3 ? g_mem[s->addr + 3] : 0;
        s->pending_clear = 1; s->hash = hash_mem(s->addr, sz); s->synced = 1; s->dirty = 0; s->wb_pending = 0; s->checked_list = list_no;
    }
    pthread_mutex_unlock(&d3d_lock);
}
void pica_d3d11_gx_reads(uint32_t start, uint32_t end) {
    pthread_mutex_lock(&d3d_lock);
    if (state == 1) for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->depth && start < s->addr + surf_size(s) && s->addr < end) s->read_back = 1;
    }
    pthread_mutex_unlock(&d3d_lock);
}
static void discard_overlap(uint32_t start, uint32_t end) {
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i]; uint32_t sz = surf_size(s);
        if (start >= s->addr + sz || s->addr >= end) continue;
        int whole = s->addr >= start && s->addr + sz <= end;
        const int covered = !s->depth && alias_covers_surf(s);
        if (!whole && !covered && (s->dirty || s->wb_pending) && (!s->depth || s->read_back)) {
            if (!(s->wb_pending && !s->dirty)) writeback_surface(s);
        }
        s->dirty = 0; s->wb_pending = 0; s->synced = 0; s->pending_clear = 0;
        if (whole) s->read_back = 0;
    }
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->tex || !a->valid || start >= a->addr + a->span || a->addr >= end) continue;
                a->valid = 0; a->deferred = 0;
    }
}

void pica_d3d11_discard_range(uint32_t start, uint32_t end) {
    pthread_mutex_lock(&d3d_lock);
    if (state == 1) { discard_overlap(start, end); list_no++; }
    pthread_mutex_unlock(&d3d_lock);
}
void pica_d3d11_alias_discard(uint32_t start, uint32_t end) {
    pthread_mutex_lock(&d3d_lock);
    if (state == 1) {
        for (int i = 0; i < MAX_ALIAS; i++) {
            CopyAlias *a = &aliases[i];
            if (!a->tex || !a->valid) continue;
            if (a->addr >= start && a->addr + a->span <= end) { a->valid = 0; a->deferred = 0; }
        }
    }
    pthread_mutex_unlock(&d3d_lock);
}
int pica_d3d11_display_transfer(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    const uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = out_dim & 0xffff, oh = out_dim >> 16;
    static const uint32_t obpp[8] = { 4, 3, 2, 2, 2, 4, 4, 4 };
    const uint32_t osz = ow * oh * obpp[(flags >> 12) & 7];
    if (ow && oh) pica_d3d11_scanout_invalidate(out, out + osz);
    int ret = 0;
    pthread_mutex_lock(&d3d_lock);
    if (state == 1) {
        if (ow && oh) discard_overlap(out, out + osz);
        const uint32_t ofmt = (flags >> 12) & 7;
        if (((flags >> 8) & 7) == 0 && (ofmt == 1 || ofmt == 2) && !(flags & 0x0300000Bu) && iw == ow && oh && oh <= ih) {
            Surf *src = NULL;
            for (int i = 0; i < nsurf; i++) {
                Surf *c = &surfs[i];
                if (c->depth || c->addr != in || c->w != iw || c->fmt != 0 || !c->synced || !c->srv || c->h < oh || c->h > ih) continue;
                if (!src || c->use_seq > src->use_seq) src = c;
            }
            if (src) {
                const uint32_t S = (uint32_t)cur_scale, W = ow * S, H = (uint32_t)oh * S;
                pthread_mutex_lock(&scan_lock);
                int k = -1;
                for (int i = 0; i < MAX_SCAN; i++) if (scans[i].tex && scans[i].addr == out && scans[i].w == ow && scans[i].h == oh) { k = i; break; }
                for (int i = 0; k < 0 && i < MAX_SCAN; i++) if (!scans[i].tex) k = i;
                for (int i = 0; k < 0 && i < MAX_SCAN; i++) if (!scans[i].valid) k = i;
                if (k >= 0) {
                    if (!scans[k].tex || scans[k].tw != W || scans[k].th != H) {
                        if (scans[k].tex) scan_release(k);
                        if (scan_make(k, (int)W, (int)H) == 0) { scans[k].addr = out; scans[k].w = ow; scans[k].h = oh; scans[k].tw = W; scans[k].th = H; }
                    }
                    if (scans[k].tex) {
                        scans[k].end = out + ow * oh * (ofmt == 1 ? 3u : 2u);
                        if (SUCCEEDED(scans[k].km->lpVtbl->AcquireSync(scans[k].km, 0, INFINITE))) {
                            const float v0 = (float)((src->h - oh) * S) / (float)(src->h * S);
                            blit_draw(ps_blit, src->srv, smp_point, -1, 1, 1, -1, 0, v0, 1, 1, scans[k].rtv, NULL, (int)W, (int)H,
                                      get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
                            scans[k].km->lpVtbl->ReleaseSync(scans[k].km, 0);
                            ctx->lpVtbl->Flush(ctx);
                            scans[k].valid = 1; ret = 1;
                            if (ow == 240 && oh == 320) { rb_issue(out, k, W, H); ctx->lpVtbl->Flush(ctx); }
                        }
                    }
                }
                pthread_mutex_unlock(&scan_lock);
            }
        }
    }
    pthread_mutex_unlock(&d3d_lock);
    return ret;
}
static void alias_supersede(uint32_t start, uint32_t end) {
    for (int i = 0; i < nsurf; i++) {
        Surf *s = &surfs[i];
        if (s->addr >= end || start >= s->addr + surf_size(s)) continue;
        s->dirty = 0; s->wb_pending = 0; s->synced = 0;
    }
    for (int i = 0; i < MAX_ALIAS; i++) {
        CopyAlias *a = &aliases[i];
        if (!a->tex || !a->valid || start >= a->addr + a->span || a->addr >= end) continue;
        a->valid = 0; a->deferred = 0;
    }
}
/* gsp.c: a TextureCopy replaces the destination's bytes on the GPU, so its old copies need not land first */
int pica_d3d11_copy_overtakes(void) { return state == 1 && !reset_pending; }
int pica_d3d11_texture_copy(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    int ret = 0;
    pthread_mutex_lock(&d3d_lock);
    if (state == 1 && !reset_pending) {
        const uint32_t iw = (in_line & 0xffff) * 16, ig = (in_line >> 16) * 16;
        const uint32_t ow = (out_line & 0xffff) * 16, og = (out_line >> 16) * 16;
        const uint32_t ospan = ow ? size + (size / ow + 1) * og : size;
        const uint32_t S = (uint32_t)cur_scale;
        /* into the gap columns of a texture alias (Federation Force's 16-pixel strip, zero bytes) */
        if (!ret && iw && ow && !ig) {
            int src_zero = 1; const uint8_t *p = g_mem + in;
            for (uint32_t i = 0; i < size; i++) if (p[i]) { src_zero = 0; break; }
            if (src_zero) for (int k = 0; k < MAX_ALIAS && !ret; k++) {
                CopyAlias *a = &aliases[k];
                if (!a->tex || !a->valid || out < a->addr || out + size > a->addr + a->span) continue;
                const uint32_t step = ow + og, chunks = size / ow;
                if (step && a->w * 32 == step && a->w >= ow / 32 && (out - a->addr) % step == a->w * 32 - ow && chunks * 8 == a->ch) {
                    a->cw = a->w; ret = 1;
                }
            }
        }
        /* a whole texture alias copied elsewhere */
        if (!ret && iw && ow) for (int k = 0; k < MAX_ALIAS && !ret; k++) {
            CopyAlias *a = &aliases[k];
            if (!a->tex || !a->valid || a->addr != in || a->w * a->h * 4u != size) continue;
            if (!alias_hash_ok(k)) continue;
            const uint32_t step = ow + og, chunks = size / ow;
            if (!step || size % ow || (step % 32) || chunks * 8 != a->h || ow / 32 != a->w) continue;
            const uint32_t W = step / 32, H = chunks * 8, span = W * H * 4;
            alias_supersede(out, out + span);
            const int ni = alias_take(out, span);
            CopyAlias *n = &aliases[ni];
            if (alias_make_tex(n, W, H) == 0) {
                float black[4] = { 0, 0, 0, 0 }; ctx->lpVtbl->ClearRenderTargetView(ctx, n->rtv, black);
                alias_blit_region(a->srv, a->w * S, a->h * S, n->rtv, W * S, H * S, 0, 0, 1, 1, 0, 0, a->w * S, a->h * S);
                n->addr = out; n->span = span; n->cw = a->w; n->ch = a->h; n->seq = ++surf_seq;
                n->valid = 1; n->deferred = 1; n->hash = hash_mem(out, span); n->checked_list = list_no;
                ret = 1;
            }
        }
        /* a whole target copied as tile rows with a gap (RGBA8, 16 bytes per unit) */
        if (!ret && iw && ow && !ig) {
            const int bpp = 4;
            Surf *s = NULL;
            for (int i = 0; i < nsurf; i++) {
                Surf *c = &surfs[i];
                if (c->depth || c->sub || c->fmt != 0 || c->addr != in || !c->synced || !c->srv || !c->tex || surf_size(c) != size) continue;
                if (!s || c->use_seq > s->use_seq) s = c;
            }
            if (s) {
                if (s->synced && s->srv && iw == s->w * 8 * bpp && ow == iw && (iw + og) % (8 * bpp) == 0 && s->h >= 8 && !(s->h & 7)) {
                    const uint32_t W = (iw + og) / (8 * bpp), span = (s->h / 8) * (iw + og);
                    uint32_t H = 8; while (H < s->h) H <<= 1;
                    alias_supersede(out, out + span);
                    const int ni = alias_take(out, span);
                    CopyAlias *n = &aliases[ni];
                    if (alias_make_tex(n, W, H) == 0) {
                        float black[4] = { 0, 0, 0, 0 }; ctx->lpVtbl->ClearRenderTargetView(ctx, n->rtv, black);
                        unbind_ps();
                        ID3D11RenderTargetView *nullrtv = NULL;
                        ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
                        D3D11_BOX box = { 0, 0, 0, s->w * S, s->h * S, 1 };
                        ctx->lpVtbl->CopySubresourceRegion(ctx, (ID3D11Resource *)n->tex, 0, 0, (H - s->h) * S, 0, (ID3D11Resource *)s->tex, 0, &box);
                        n->addr = out; n->span = span; n->cw = s->w; n->ch = s->h; n->seq = ++surf_seq;
                        n->valid = 1; n->deferred = 1; n->hash = hash_mem(out, span); n->checked_list = list_no;
                        ret = 1;
                    }
                }
            }
        }
        if (!ret) discard_overlap(out, out + ospan);
    }
    pthread_mutex_unlock(&d3d_lock);
    return ret;
}
int pica_d3d11_transfer_gpu(uint32_t in, uint32_t out, uint32_t in_dim, uint32_t out_dim, uint32_t flags) {
    int ret = 0;
    pthread_mutex_lock(&d3d_lock);
    if (state == 1 && !reset_pending) {
        const uint32_t iw = in_dim & 0xffff, ih = in_dim >> 16, ow = (out_dim & 0xffff) / 2, oh = (out_dim >> 16) / 2;
        if (((flags >> 24) & 3) == 2 && ((flags >> 5) & 1) && !((flags >> 1) & 1) && !(flags & 1) && !((flags >> 8) & 7) && !((flags >> 12) & 7) && ow * 2 == iw && oh * 2 == ih) {
            int si = -1;
            for (int i = 0; i < MAX_ALIAS; i++) {
                CopyAlias *a = &aliases[i];
                if (!a->tex || !a->valid || !a->srv || a->addr != in || a->w != iw || a->h < ih) continue;
                if (si < 0 || aliases[si].h != ih) si = i;
            }
            if (si >= 0 && alias_hash_ok(si)) {
                CopyAlias *src = &aliases[si];
                const uint32_t S = (uint32_t)cur_scale, OH = (oh + 15u) & ~15u, span = ow * OH * 4;
                alias_supersede(out, out + span);
                const int ni = alias_take(out, span);
                CopyAlias *n = &aliases[ni];
                if (alias_make_tex(n, ow, OH) == 0) {
                    float black[4] = { 0, 0, 0, 0 }; ctx->lpVtbl->ClearRenderTargetView(ctx, n->rtv, black);
                    float v0 = (float)(src->h - ih) / (float)src->h;
                    alias_blit_region(src->srv, src->w * S, src->h * S, n->rtv, ow * S, OH * S, 0.f, v0, 1.f, 1.f, 0, (OH - oh) * S, ow * S, oh * S);
                    n->addr = out; n->span = span; n->cw = ow; n->ch = oh; n->seq = ++surf_seq;
                    n->valid = 1; n->deferred = 1; n->hash = hash_mem(out, span); n->checked_list = list_no;
                    ret = 1;
                }
            }
        }
    }
    pthread_mutex_unlock(&d3d_lock);
    return ret;
}
int pica_d3d11_texture_copy_fill(uint32_t in, uint32_t out, uint32_t size, uint32_t in_line, uint32_t out_line) {
    (void)in; (void)out; (void)size; (void)in_line; (void)out_line; return 0;
}
void pica_d3d11_state_reset(void) {
    pthread_mutex_lock(&d3d_lock);
    if (state == 1) {
        reset_pending = 1;
        for (int i = 0; i < nsurf; i++) { surfs[i].dirty = 0; surfs[i].wb_pending = 0; }
    }
    pthread_mutex_unlock(&d3d_lock);
}
int pica_d3d11_map_keep(uint32_t addr, uint32_t w, uint32_t h) {
    pthread_mutex_lock(&d3d_lock);
    if (!here()) { pthread_mutex_unlock(&d3d_lock); return 0; }
    Surf *s = NULL;
    for (int i = 0; i < nsurf && !s; i++) if (!surfs[i].depth && !surfs[i].sub && surfs[i].addr == addr && surfs[i].w == w && surfs[i].h == h && surfs[i].fmt == 0) s = &surfs[i];
    if (!s || !s->srv) { pthread_mutex_unlock(&d3d_lock); return 0; }
    int W = (int)(w * (uint32_t)cur_scale), H = (int)(h * (uint32_t)cur_scale);
    if (!map_tex || map_w != w || map_h != h || map_scale != cur_scale) {
        REL(map_rtv); REL(map_srv); REL(map_tex); map_valid = 0; map_readback_drop();
        D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
        d.Width = (UINT)W; d.Height = (UINT)H; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &map_tex))) { pthread_mutex_unlock(&d3d_lock); return 0; }
        if (FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)map_tex, NULL, &map_rtv)) ||
            FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)map_tex, NULL, &map_srv))) { pthread_mutex_unlock(&d3d_lock); return 0; }
        map_w = w; map_h = h; map_scale = cur_scale;
    }
    blit_draw(ps_blit, s->srv, smp_point, -1, 1, 1, -1, 0, 0, 1, 1, map_rtv, NULL, W, H,
              get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
    map_valid = 1;
    if (!mb_pending && !(mb_keeps++ & 7) && (uint64_t)w * h <= 512u * 512u) {
        if (!mb_tex || mb_w != w || mb_h != h) {
            map_readback_drop();
            D3D11_TEXTURE2D_DESC d; memset(&d, 0, sizeof d);
            d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET;
            if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &mb_tex)) ||
                FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)mb_tex, NULL, &mb_rtv))) { map_readback_drop(); }
            else {
                memset(&d, 0, sizeof d);
                d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_STAGING; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &mb_stg))) map_readback_drop();
            }
            if (mb_stg) {
                D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 };
                if (FAILED(dev->lpVtbl->CreateQuery(dev, &qd, &mb_q))) map_readback_drop();
            }
            if (mb_rtv) { mb_w = w; mb_h = h; }
        }
        if (mb_tex && mb_rtv && mb_stg && mb_q) {
            blit_draw(ps_blit, map_srv, smp_linear, -1, 1, 1, -1, 0, 0, 1, 1, mb_rtv, NULL, (int)w, (int)h,
                      get_blend(0, 1, 1, 0, 1, 1, 0, 15), get_ds(0, 0, 1, 0, 1, 0, 0xFF, 0xFF, 0, 0, 0), get_rast(0));
            ID3D11RenderTargetView *nullrtv = NULL;
            ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &nullrtv, NULL);
            ctx->lpVtbl->CopyResource(ctx, (ID3D11Resource *)mb_stg, (ID3D11Resource *)mb_tex);
            ctx->lpVtbl->End(ctx, (ID3D11Asynchronous *)mb_q);
            mb_pending = 1;
        }
    }
    pthread_mutex_unlock(&d3d_lock);
    return 1;
}
int pica_d3d11_map_valid(void) { return state == 1 && map_valid; }
int pica_d3d11_map_box(float uv[4]) {
    if (state != 1) return 0;
    pthread_mutex_lock(&d3d_lock);
    if (mb_pending && mb_q && mb_stg && ctx->lpVtbl->GetData(ctx, (ID3D11Asynchronous *)mb_q, NULL, 0, 0) == S_OK) {
        mb_pending = 0;
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)mb_stg, 0, D3D11_MAP_READ, 0, &m))) {
            int x0 = (int)mb_w, y0 = (int)mb_h, x1 = -1, y1 = -1;
            for (uint32_t y = 0; y < mb_h; y++) {
                const uint8_t *row = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
                for (uint32_t x = 0; x < mb_w; x++) {
                    const uint8_t *t = row + (size_t)x * 4;
                    if ((int)t[0] + (int)t[2] <= 80) continue;
                    if ((int)x < x0) x0 = (int)x; if ((int)x > x1) x1 = (int)x;
                    if ((int)y < y0) y0 = (int)y; if ((int)y > y1) y1 = (int)y;
                }
            }
            ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)mb_stg, 0);
            mb_state = x1 < 0 ? 2 : 1;
            if (x1 >= 0) {
                mb_uv[0] = (float)x0 / (float)mb_w; mb_uv[1] = (float)y0 / (float)mb_h;
                mb_uv[2] = (float)(x1 + 1) / (float)mb_w; mb_uv[3] = (float)(y1 + 1) / (float)mb_h;
            }
        }
    }
    const int r = mb_state;
    if (r) memcpy(uv, mb_uv, sizeof mb_uv);
    pthread_mutex_unlock(&d3d_lock);
    return r;
}

/* ---------------- start / stop ---------------- */
int pica_d3d11_init(void) {
    if (state >= 0) return state == 1 ? 0 : -1;
    state = 0;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &fl, 1, D3D11_SDK_VERSION, &dev, NULL, &ctx);
    if (FAILED(hr)) { fprintf(stderr, "pica_d3d11: D3D11CreateDevice failed (%#lx)\n", (unsigned long)hr); return -1; }
    ID3DBlob *vs_blob = NULL;
    vs_pica = make_vs(pica_d3d11_vs_src, "vs_main", "vs_5_0", &vs_blob);
    ps_pica = make_ps(pica_d3d11_fs_src, "ps_main", "ps_5_0");
    vs_fs = make_vs(d3d11_fullscreen_vs_src, "vs_main", "vs_5_0", NULL);
    ps_blit = make_ps(d3d11_blit_ps_src, "ps_main", "ps_5_0");
    ps_depth_up = make_ps(d3d11_depth_upload_ps_src, "ps_main", "ps_5_0");
    ps_depth_rd = make_ps(d3d11_depth_read_ps_src, "ps_main", "ps_5_0");
    if (!vs_pica || !ps_pica || !vs_fs || !ps_blit || !ps_depth_up || !ps_depth_rd) {
        fprintf(stderr, "pica_d3d11: shader compilation failed\n");
        REL(vs_blob);
        return -1;
    }
    D3D11_INPUT_ELEMENT_DESC il[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, (UINT)offsetof(Vtx, pos), D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, (UINT)offsetof(Vtx, col), D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, (UINT)offsetof(Vtx, uv), D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32G32B32_FLOAT, 0, (UINT)offsetof(Vtx, uv[2]), D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, (UINT)offsetof(Vtx, quat), D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 0, (UINT)offsetof(Vtx, view), D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    if (FAILED(dev->lpVtbl->CreateInputLayout(dev, il, ARRAY_LEN(il), vs_blob->lpVtbl->GetBufferPointer(vs_blob), vs_blob->lpVtbl->GetBufferSize(vs_blob), &in_layout))) {
        fprintf(stderr, "pica_d3d11: CreateInputLayout failed\n"); REL(vs_blob); return -1;
    }
    REL(vs_blob);
    D3D11_BUFFER_DESC bd; memset(&bd, 0, sizeof bd);
    bd.Usage = D3D11_USAGE_DYNAMIC; bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = 129 * 16; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (FAILED(dev->lpVtbl->CreateBuffer(dev, &bd, NULL, &cbuf_draw))) { fprintf(stderr, "pica_d3d11: cbuf_draw failed\n"); return -1; }
    bd.ByteWidth = 16;
    if (FAILED(dev->lpVtbl->CreateBuffer(dev, &bd, NULL, &cbuf_vars))) { fprintf(stderr, "pica_d3d11: cbuf_vars failed\n"); return -1; }
    bd.ByteWidth = 32;
    if (FAILED(dev->lpVtbl->CreateBuffer(dev, &bd, NULL, &cbuf_blit))) { fprintf(stderr, "pica_d3d11: cbuf_blit failed\n"); return -1; }
    /* 1x1 white texture and dummy render target */
    D3D11_TEXTURE2D_DESC td; memset(&td, 0, sizeof td);
    td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    static const uint32_t white_px = 0xFFFFFFFFu;
    D3D11_SUBRESOURCE_DATA sd = { &white_px, 4, 0 };
    if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &td, &sd, &white_tex)) ||
        FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)white_tex, NULL, &white_srv))) { fprintf(stderr, "pica_d3d11: white texture failed\n"); return -1; }
    D3D11_SAMPLER_DESC sdesc; memset(&sdesc, 0, sizeof sdesc);
    sdesc.AddressU = sdesc.AddressV = sdesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.MaxLOD = D3D11_FLOAT32_MAX; sdesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sdesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    if (FAILED(dev->lpVtbl->CreateSamplerState(dev, &sdesc, &smp_point))) return -1;
    sdesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    if (FAILED(dev->lpVtbl->CreateSamplerState(dev, &sdesc, &smp_linear))) return -1;
    cur_scale = q_res;
    ps_precompile();
    state = 1;
    fprintf(stderr, "pica_d3d11: hardware renderer on (Direct3D 11, specialized HLSL pica shaders, CPU vertex shading)\n");
    return 0;
}
