/* Direct3D 11 presentation (Windows; --renderer=dx11): draws what video.c's Vulkan presenter draws, with the same
 * layout, filters and Samus Returns compositor quads (present.frag, rf.frag translated to HLSL), then the settings
 * overlay through Dear ImGui's Direct3D 11 backend. The screens, uploaded each frame, are drawn into a window-sized
 * texture, sampled into the back buffer, and the overlay is drawn on the back buffer last. FSR uses sharp bilinear
 * for now; no HDR and no stereoscopic 3D. The 3D is drawn by the software PICA renderer (pica_sw.c) until the
 * Direct3D 11 PICA renderer is in. */
#include "video_d3d11.h"
#include <vulkan/vulkan.h>
#include "rf/overlay_host.h"
#include "rf/rf.h"
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>

extern int pica_d3d11_scanout(uint32_t addr, void **handle, uint32_t *w, uint32_t *h, uint32_t *gen);
extern void pica_d3d11_scan_lock(int on);
#include <SDL_syswm.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TOP_W 400
#define BOT_W 320
#define SCR_H 240
#define RF_ATLAS_COUNT 8

static const char hlsl_present_vs[] =
"cbuffer P : register(b0) { float4 dst; float4 src; int4 mode; float4 extra; };\n"
"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
"VSOut vs_main(uint vid : SV_VertexID) {\n"
"    float2 c = float2(vid & 1, vid >> 1);\n"
"    VSOut o; o.uv = (mode.z == 1) ? float2(1.0 - c.y, 1.0 - c.x) : c;\n"
"    float2 ndc = lerp(dst.xy, dst.zw, c);\n"
"    o.pos = float4(ndc.x, -ndc.y, 0.0, 1.0);\n"
"    return o;\n"
"}\n";

static const char hlsl_present_ps[] =
"cbuffer P : register(b0) { float4 dst; float4 src; int4 mode; float4 extra; };\n"
"Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
"float3 fxaa(float2 q, float2 rcp) {\n"
"    const float3 L = float3(0.299, 0.587, 0.114);\n"
"    float3 m = tex.Sample(smp, q).rgb;\n"
"    float nw = dot(tex.Sample(smp, q + float2(-1.0, -1.0) * rcp).rgb, L);\n"
"    float ne = dot(tex.Sample(smp, q + float2(1.0, -1.0) * rcp).rgb, L);\n"
"    float sw = dot(tex.Sample(smp, q + float2(-1.0, 1.0) * rcp).rgb, L);\n"
"    float se = dot(tex.Sample(smp, q + float2(1.0, 1.0) * rcp).rgb, L);\n"
"    float lm = dot(m, L);\n"
"    float lo = min(lm, min(min(nw, ne), min(sw, se)));\n"
"    float hi = max(lm, max(max(nw, ne), max(sw, se)));\n"
"    if (hi - lo < max(0.0312, hi * 0.125)) return m;\n"
"    float2 dir = float2(-((nw + ne) - (sw + se)), (nw + sw) - (ne + se));\n"
"    float reduce = max((nw + ne + sw + se) * 0.03125, 1.0 / 128.0);\n"
"    dir = clamp(dir / (min(abs(dir.x), abs(dir.y)) + reduce), -8.0, 8.0) * rcp;\n"
"    float3 a = 0.5 * (tex.Sample(smp, q + dir * (1.0 / 3.0 - 0.5)).rgb + tex.Sample(smp, q + dir * (2.0 / 3.0 - 0.5)).rgb);\n"
"    float3 b = a * 0.5 + 0.25 * (tex.Sample(smp, q - dir * 0.5).rgb + tex.Sample(smp, q + dir * 0.5).rgb);\n"
"    float lb = dot(b, L);\n"
"    return (lb < lo || lb > hi) ? a : b;\n"
"}\n"
"float4 ps_main(VSOut i) : SV_Target {\n"
"    float2 size = src.xy, t = i.uv * size, q;\n"
"    if (mode.x == 0) q = (floor(t) + 0.5) / size;\n"
"    else if (mode.x == 2) {\n"
"        float2 scale = max(src.zw, float2(1.0, 1.0)), region = 0.5 - 0.5 / scale;\n"
"        float2 base = floor(t - 0.5), f = t - 0.5 - base;\n"
"        f = clamp((f - region) / (1.0 - 2.0 * region), 0.0, 1.0);\n"
"        q = (base + 0.5 + f) / size;\n"
"    } else q = i.uv;\n"
"    float4 o = (mode.x == 4) ? float4(fxaa(i.uv, 1.0 / size), 1.0) : tex.Sample(smp, q);\n"
"    if (mode.w == 1) {\n"
"        float3 c = o.rgb * extra.x;\n"
"        c = (c - 0.5) * extra.y + 0.5;\n"
"        float lum = dot(c, float3(0.299, 0.587, 0.114));\n"
"        c = lerp(float3(lum, lum, lum), c, extra.z);\n"
"        o.rgb = clamp(c, 0.0, 1.0);\n"
"    }\n"
"    if (mode.y == 0) o.a = 1.0;\n"
"    return o;\n"
"}\n";

static const char hlsl_rf_vs[] =
"cbuffer P : register(b0) { float4 dst; float4 src; float4 style; int4 flags; float4 color; };\n"
"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 local : TEXCOORD1; };\n"
"VSOut vs_main(uint vid : SV_VertexID) {\n"
"    float2 c = float2(vid & 1, vid >> 1);\n"
"    int turn = flags.z & 3;\n"
"    float2 t = (turn == 1) ? float2(c.y, 1.0 - c.x) : (turn == 2) ? float2(1.0, 1.0) - c : (turn == 3) ? float2(1.0 - c.y, c.x) : c;\n"
"    VSOut o; o.uv = lerp(src.xy, src.zw, t); o.local = c;\n"
"    float2 ndc = lerp(dst.xy, dst.zw, c);\n"
"    o.pos = float4(ndc.x, -ndc.y, 0.0, 1.0);\n"
"    return o;\n"
"}\n";

static const char hlsl_rf_ps[] =
"cbuffer P : register(b0) { float4 dst; float4 src; float4 style; int4 flags; float4 color; };\n"
"Texture2D tex : register(t0); SamplerState smp : register(s0);\n"
"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 local : TEXCOORD1; };\n"
"float Feather(float2 l) {\n"
"    float width = float(flags.x & 0xFF) / 100.0;\n"
"    if (width <= 0.0) return 1.0;\n"
"    float4 hard = float4((flags.x & 0x100) != 0 ? 1.0 : 0.0, (flags.x & 0x200) != 0 ? 1.0 : 0.0,\n"
"                         (flags.x & 0x400) != 0 ? 1.0 : 0.0, (flags.x & 0x800) != 0 ? 1.0 : 0.0);\n"
"    float4 edge = float4(l, 1.0 - l) + hard;\n"
"    return smoothstep(0.0, width, min(edge.x, edge.z)) * smoothstep(0.0, width, min(edge.y, edge.w));\n"
"}\n"
"float Circle(float2 l) {\n"
"    if (flags.y <= 0) return 1.0;\n"
"    float radius = float(flags.y) / 100.0;\n"
"    return 1.0 - smoothstep(radius - 0.04, radius, length(l - 0.5));\n"
"}\n"
"float4 ps_main(VSOut i) : SV_Target {\n"
"    float opacity = style.x;\n"
"    int mode = int(style.w + 0.5);\n"
"    if (mode == 2) return float4(color.rgb, color.a * opacity * Feather(i.local));\n"
"    float4 screen = tex.Sample(smp, i.uv);\n"
"    float alpha = Feather(i.local) * Circle(i.local);\n"
"    if (mode == 3) {\n"
"        float3 lit = min(screen.rgb * style.y, float3(1.0, 1.0, 1.0));\n"
"        float coverage = max(lit.r, max(lit.g, lit.b));\n"
"        float cover = pow(coverage, 0.6);\n"
"        float3 rgb = cover > 0.0 ? lit / cover : float3(0.0, 0.0, 0.0);\n"
"        return float4(rgb, alpha * cover * opacity);\n"
"    }\n"
"    if (mode == 4) {\n"
"        float3 lit = min(screen.rgb * screen.a * color.rgb * color.a * style.y, float3(1.0, 1.0, 1.0));\n"
"        float lum = dot(lit, float3(0.299, 0.587, 0.114));\n"
"        lit = lerp(lit, float3(lum, lum, lum), style.z);\n"
"        float coverage = max(lit.r, max(lit.g, lit.b));\n"
"        float cover = pow(coverage, 0.6);\n"
"        return float4(cover > 0.0 ? lit / cover : float3(0.0, 0.0, 0.0), alpha * cover * opacity);\n"
"    }\n"
"    if (mode == 5) return float4(min(screen.rgb * color.rgb, float3(1.0, 1.0, 1.0)), min(screen.a * color.a, 1.0) * alpha * opacity);\n"
"    if (mode == 6) {\n"
"        float3 lit = min(screen.rgb * screen.a * color.rgb * color.a * alpha * opacity, float3(1.0, 1.0, 1.0));\n"
"        float cover = max(lit.r, max(lit.g, lit.b));\n"
"        return float4(cover > 0.0 ? lit / cover : float3(0.0, 0.0, 0.0), cover);\n"
"    }\n"
"    if (mode == 1) {\n"
"        float brightness = max(screen.r, max(screen.g, screen.b));\n"
"        alpha *= smoothstep(style.y, style.z, brightness);\n"
"    }\n"
"    float3 rgb = screen.rgb;\n"
"    if (mode == 0 && style.y > 1.0) {\n"
"        rgb *= style.y;\n"
"        rgb /= max(1.0, max(rgb.r, max(rgb.g, rgb.b)));\n"
"    }\n"
"    return float4(rgb, alpha * opacity);\n"
"}\n";

static const char hlsl_copy_vs[] =
"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
"VSOut vs_main(uint vid : SV_VertexID) {\n"
"    float2 c = float2(vid & 1, vid >> 1);\n"
"    VSOut o; o.uv = c; o.pos = float4(c.x * 2.0 - 1.0, 1.0 - c.y * 2.0, 0.0, 1.0);\n"
"    return o;\n"
"}\n";

static const char hlsl_copy_ps[] =
"Texture2D tex : register(t0);\n"
"struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
"float4 ps_main(VSOut i) : SV_Target { return tex.Load(int3(int2(i.pos.xy), 0)); }\n";

static const char hlsl_fsr_easu[] =
#include "fsr_easu.hlsl.inc"
;
static const char hlsl_fsr_rcas[] =
#include "fsr_rcas.hlsl.inc"
;

typedef struct {
    ID3D11Texture2D *tex;
    ID3D11ShaderResourceView *srv;
    ID3D11RenderTargetView *rtv;
    int w, h, dynamic;
} DTex;
typedef struct { float dst[4], src[4]; int mode[4]; float extra[4]; } Push;
typedef struct { float dst[4], src[4], style[4]; int flags[4]; float color[4]; } RfPush;

static SDL_Window *win;
static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static IDXGISwapChain *swap;
static ID3D11RenderTargetView *back_rtv;
static ID3D11VertexShader *vs_present, *vs_rf, *vs_copy;
static ID3D11PixelShader *ps_present, *ps_rf, *ps_copy, *ps_fsr_easu, *ps_fsr_easu_rot, *ps_fsr_rcas;
static ID3D11SamplerState *smp_linear;
static ID3D11BlendState *blend_on, *blend_off;
static ID3D11RasterizerState *raster;
static ID3D11Buffer *cbuf;
static DTex tex_top, tex_bot, tex_toast, target, beam_tex, menu_tex;
static DTex hi_scr[2], fsr_tmp[2];
#define MAX_SC 32
static struct { void *handle; uint32_t gen; ID3D11Texture2D *tex; ID3D11ShaderResourceView *srv; IDXGIKeyedMutex *km; } scache[MAX_SC];
static DTex hud_atlas[RF_ATLAS_COUNT];
static unsigned hud_atlas_ver[RF_ATLAS_COUNT];
static uint8_t beam_px[BOT_W * SCR_H * 4], menu_px[BOT_W * SCR_H * 4];
static int beam_ok, menu_ok;
static int back_w, back_h, sw_sync = 1, overlay_up;

static void safe_release(void **p) { if (*p) { ((IUnknown *)*p)->lpVtbl->Release((IUnknown *)*p); *p = NULL; } }
static int scan_get(void *handle, uint32_t gen);

static void tex_destroy(DTex *t) {
    safe_release((void **)&t->srv);
    safe_release((void **)&t->rtv);
    safe_release((void **)&t->tex);
    memset(t, 0, sizeof *t);
}

static int tex_make(DTex *t, int w, int h, int dynamic, int render_target) {
    if (w < 1 || h < 1) return 0;
    if (t->tex && t->w == w && t->h == h && t->dynamic == dynamic && (!!t->rtv == !!render_target)) return 0;
    tex_destroy(t);
    D3D11_TEXTURE2D_DESC d;
    memset(&d, 0, sizeof d);
    d.Width = (UINT)w; d.Height = (UINT)h; d.MipLevels = 1; d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (render_target ? D3D11_BIND_RENDER_TARGET : 0);
    d.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
    if (FAILED(dev->lpVtbl->CreateTexture2D(dev, &d, NULL, &t->tex))) return -1;
    if (FAILED(dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)t->tex, NULL, &t->srv))) { tex_destroy(t); return -1; }
    if (render_target && FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)t->tex, NULL, &t->rtv))) { tex_destroy(t); return -1; }
    t->w = w; t->h = h; t->dynamic = dynamic;
    return 1;
}

static void tex_upload(DTex *t, int w, int h, const uint8_t *px) {
    if (tex_make(t, w, h, 1, 0) < 0) return;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)t->tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        for (int y = 0; y < h; y++) memcpy((uint8_t *)m.pData + (size_t)y * m.RowPitch, px + (size_t)y * (size_t)w * 4, (size_t)w * 4);
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)t->tex, 0);
    }
}

static DTex *hud_atlas_tex(int a) {
    const uint8_t *px; uint32_t w, h;
    const unsigned ver = rf_gui_atlas(a, &px, &w, &h);
    if (!ver) return NULL;
    if (ver != hud_atlas_ver[a] || !hud_atlas[a].tex) { hud_atlas_ver[a] = ver; tex_upload(&hud_atlas[a], (int)w, (int)h, px); }
    return hud_atlas[a].srv ? &hud_atlas[a] : NULL;
}

static ID3D11VertexShader *make_vs(const char *src, const char *entry, const char *target) {
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "video: D3D11 vertex shader %s: %s\n", entry, err ? (const char *)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        return NULL;
    }
    ID3D11VertexShader *s = NULL;
    hr = dev->lpVtbl->CreateVertexShader(dev, blob->lpVtbl->GetBufferPointer(blob), blob->lpVtbl->GetBufferSize(blob), NULL, &s);
    blob->lpVtbl->Release(blob);
    if (err) err->lpVtbl->Release(err);
    return SUCCEEDED(hr) ? s : NULL;
}
static ID3D11PixelShader *make_ps(const char *src, const char *entry, const char *target) {
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = D3DCompile(src, strlen(src), NULL, NULL, NULL, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blob, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "video: D3D11 pixel shader %s: %s\n", entry, err ? (const char *)err->lpVtbl->GetBufferPointer(err) : "?");
        if (err) err->lpVtbl->Release(err);
        return NULL;
    }
    ID3D11PixelShader *s = NULL;
    hr = dev->lpVtbl->CreatePixelShader(dev, blob->lpVtbl->GetBufferPointer(blob), blob->lpVtbl->GetBufferSize(blob), NULL, &s);
    blob->lpVtbl->Release(blob);
    if (err) err->lpVtbl->Release(err);
    return SUCCEEDED(hr) ? s : NULL;
}

/* one textured quad into the current render target */
static void draw_quad(int rf, const DTex *t, const float dst[4], const float src[4], const int mode[4], const float extra[4],
                      const float style[4], const int flags[4], const float color[4]) {
    if (!t || !t->srv) return;
    ctx->lpVtbl->VSSetShader(ctx, rf ? vs_rf : vs_present, NULL, 0);
    ctx->lpVtbl->PSSetShader(ctx, rf ? ps_rf : ps_present, NULL, 0);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &t->srv);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &smp_linear);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)cbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        if (rf) {
            RfPush p; memset(&p, 0, sizeof p);
            memcpy(p.dst, dst, sizeof p.dst); memcpy(p.src, src, sizeof p.src);
            if (style) memcpy(p.style, style, sizeof p.style);
            if (flags) memcpy(p.flags, flags, sizeof p.flags);
            if (color) memcpy(p.color, color, sizeof p.color);
            memcpy(m.pData, &p, sizeof p);
        } else {
            Push p; memset(&p, 0, sizeof p);
            memcpy(p.dst, dst, sizeof p.dst); memcpy(p.src, src, sizeof p.src);
            if (mode) memcpy(p.mode, mode, sizeof p.mode);
            if (extra) memcpy(p.extra, extra, sizeof p.extra);
            memcpy(m.pData, &p, sizeof p);
        }
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)cbuf, 0);
    }
    ctx->lpVtbl->Draw(ctx, 4, 0);
}

/* a textured quad through one of the presenter's own pixel shaders (FSR) */
static void draw_plain_ps(ID3D11PixelShader *ps, const DTex *t, const float dst[4], const float src[4],
                          const int mode[4], const float extra[4]) {
    if (!ps || !t || !t->srv) return;
    ctx->lpVtbl->VSSetShader(ctx, vs_present, NULL, 0);
    ctx->lpVtbl->PSSetShader(ctx, ps, NULL, 0);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &t->srv);
    ctx->lpVtbl->PSSetSamplers(ctx, 0, 1, &smp_linear);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ctx->lpVtbl->Map(ctx, (ID3D11Resource *)cbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        Push p; memset(&p, 0, sizeof p);
        memcpy(p.dst, dst, sizeof p.dst); memcpy(p.src, src, sizeof p.src);
        if (mode) memcpy(p.mode, mode, sizeof p.mode);
        if (extra) memcpy(p.extra, extra, sizeof p.extra);
        memcpy(m.pData, &p, sizeof p);
        ctx->lpVtbl->Unmap(ctx, (ID3D11Resource *)cbuf, 0);
    }
    ctx->lpVtbl->Draw(ctx, 4, 0);
}

static void quad_present(const DTex *t, float x, float y, float w, float h, float W, float H, int mode, int alpha,
                         const float *extra, int rot, int grade) {
    if (!t || w < 1 || h < 1) return;
    float dst[4] = { x / W * 2 - 1, y / H * 2 - 1, (x + w) / W * 2 - 1, (y + h) / H * 2 - 1 };
    float src[4] = { (float)t->w, (float)t->h, w / (float)t->w, h / (float)t->h };
    int m[4] = { mode, alpha, rot, grade };
    float ex[4] = { 0, 0, 0, 0 };
    if (extra) memcpy(ex, extra, sizeof ex);
    draw_quad(0, t, dst, src, m, ex, NULL, NULL, NULL);
}

static void draw_into(const DTex *t) {
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &t->rtv, NULL);
    D3D11_VIEWPORT vp = { 0, 0, (float)t->w, (float)t->h, 0, 1 };
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
    ctx->lpVtbl->IASetInputLayout(ctx, NULL);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->lpVtbl->RSSetState(ctx, raster);
}

/* FSR: EASU scaling of a screen into fsr_tmp[i] at the output size (video_gl.c fsr_upscale) */
static int fsr_easu_ex(const DTex *src, DTex *dst, int w, int h, int rot) {
    ID3D11PixelShader *ps = rot ? ps_fsr_easu_rot : ps_fsr_easu;
    if (!ps || !src || !src->srv || w < 1 || h < 1) return 0;
    if (tex_make(dst, w, h, 0, 1) < 0 || !dst->rtv) return 0;
    draw_into(dst);
    ctx->lpVtbl->OMSetBlendState(ctx, blend_off, NULL, 0xFFFFFFFF);
    float d[4] = { -1, -1, 1, 1 }, src4[4] = { (float)src->w, (float)src->h, 0, 0 };
    int mode[4] = { 0, 0, 0, 0 };
    float ex[4] = { (float)w, (float)h, 0, 0 };
    draw_plain_ps(ps, src, d, src4, mode, ex);
    return 1;
}
static int fsr_easu(const DTex *src, DTex *dst, int w, int h) { return fsr_easu_ex(src, dst, w, h, 0); }
/* FSR directly from the shared portrait scan-out texture, turned into the screen (pica_d3d11_scan_lock held) */
static int fsr_easu_scan(int i, uint32_t addr, int screen_w, const VidRect *r) {
    if (!addr || !r || r->w < 1 || r->h < 1 || !ps_fsr_easu_rot) return 0;
    void *h = NULL; uint32_t lw = 0, lh = 0, gen = 0;
    if (!pica_d3d11_scanout(addr, &h, &lw, &lh, &gen) || !h) return 0;
    if (lw * (uint32_t)screen_w != lh * SCR_H) return 0;
    const int k = scan_get(h, gen);
    if (k < 0) return 0;
    if (FAILED(scache[k].km->lpVtbl->AcquireSync(scache[k].km, 0, INFINITE))) return 0;
    DTex s; memset(&s, 0, sizeof s); s.srv = scache[k].srv; s.w = (int)lw; s.h = (int)lh;
    const int ok = fsr_easu_ex(&s, &fsr_tmp[i], (int)r->w, (int)r->h, 1);
    scache[k].km->lpVtbl->ReleaseSync(scache[k].km, 0);
    return ok;
}
/* FSR: RCAS of fsr_tmp[i] into its rectangle of the window */
static void fsr_rcas_quad(const DTex *t, VidRect r, float W, float H, float sharp) {
    if (!ps_fsr_rcas || !r.on || r.w < 1 || r.h < 1 || !t || !t->srv) return;
    float dst[4] = { r.x / W * 2 - 1, r.y / H * 2 - 1, (r.x + r.w) / W * 2 - 1, (r.y + r.h) / H * 2 - 1 };
    float src[4] = { (float)t->w, (float)t->h, r.w / (float)t->w, r.h / (float)t->h };
    int mode[4] = { 0, 0, 0, 0 };
    float ex[4] = { sharp, 0, r.x, r.y };
    draw_plain_ps(ps_fsr_rcas, t, dst, src, mode, ex);
}

static void rf_quad(const RfQuad *q, const DTex *bottom, float W, float H) {
    if (q->dst[2] <= 0 || q->dst[3] <= 0) return;
    float dst[4] = { q->dst[0] / W * 2 - 1, q->dst[1] / H * 2 - 1, (q->dst[0] + q->dst[2]) / W * 2 - 1, (q->dst[1] + q->dst[3]) / H * 2 - 1 };
    float src[4] = { q->src[0], q->src[1], q->src[2], q->src[3] };
    float style[4] = { q->style[0], q->style[1], q->style[2], q->style[3] };
    int flags[4] = { q->feather, q->circle, q->turn, 0 };
    float color[4] = { q->color[0], q->color[1], q->color[2], q->color[3] };
    draw_quad(1, bottom, dst, src, NULL, NULL, style, flags, color);
}

static void scan_drop(int i) {
    safe_release((void **)&scache[i].srv);
    safe_release((void **)&scache[i].tex);
    if (scache[i].km) { scache[i].km->lpVtbl->Release(scache[i].km); scache[i].km = NULL; }
    memset(&scache[i], 0, sizeof scache[i]);
}
static int scan_get(void *handle, uint32_t gen) {
    for (int i = 0; i < MAX_SC; i++) if (scache[i].handle == handle) {
        if (scache[i].gen == gen && scache[i].srv) return i;
        ctx->lpVtbl->Flush(ctx);
        scan_drop(i);
        break;
    }
    int k = -1;
    for (int i = 0; k < 0 && i < MAX_SC; i++) if (!scache[i].handle) k = i;
    for (int i = 0; k < 0 && i < MAX_SC; i++) if (scache[i].gen != gen) { ctx->lpVtbl->Flush(ctx); scan_drop(i); k = i; }
    if (k < 0) return -1;
    ID3D11Texture2D *tex = NULL;
    HRESULT _hr = dev->lpVtbl->OpenSharedResource(dev, handle, &IID_ID3D11Texture2D, (void **)&tex);
    if (FAILED(_hr) || !tex) return -1;
    ID3D11ShaderResourceView *srv = NULL;
    IDXGIKeyedMutex *km = NULL;
    HRESULT _hr2 = dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv);
    HRESULT _hr3 = _hr2;
    if (SUCCEEDED(_hr2)) _hr3 = ((IUnknown *)tex)->lpVtbl->QueryInterface((IUnknown *)tex, &IID_IDXGIKeyedMutex, (void **)&km);
    if (FAILED(_hr3)) {
        if (srv) srv->lpVtbl->Release(srv);
        if (km) km->lpVtbl->Release(km);
        tex->lpVtbl->Release(tex);
        return -1;
    }
    scache[k].handle = handle; scache[k].gen = gen; scache[k].tex = tex; scache[k].srv = srv; scache[k].km = km;
    return k;
}
static DTex *hi_screen(int i, uint32_t addr, int screen_w) {
    if (!addr) return NULL;
    void *h = NULL; uint32_t lw = 0, lh = 0, gen = 0;
    if (!pica_d3d11_scanout(addr, &h, &lw, &lh, &gen) || !h) return NULL;
    if (lw * (uint32_t)screen_w != lh * SCR_H) return NULL;
    const int k = scan_get(h, gen);
    if (k < 0) return NULL;
    if (FAILED(scache[k].km->lpVtbl->AcquireSync(scache[k].km, 0, INFINITE))) return NULL;
    DTex *t = &hi_scr[i];
    if (tex_make(t, (int)lh, (int)lw, 0, 1) < 0 || !t->rtv) { scache[k].km->lpVtbl->ReleaseSync(scache[k].km, 0); return NULL; }
    draw_into(t);
    ctx->lpVtbl->OMSetBlendState(ctx, blend_off, NULL, 0xFFFFFFFF);
    float g[4]; const int grade = rf_grade(g);
    DTex src; memset(&src, 0, sizeof src); src.srv = scache[k].srv; src.w = (int)lw; src.h = (int)lh;
    quad_present(&src, 0, 0, (float)lh, (float)lw, (float)lh, (float)lw, rf_fxaa() ? 4 : 0, 0, grade ? g : NULL, 1, grade);
    scache[k].km->lpVtbl->ReleaseSync(scache[k].km, 0);
    return t;
}
static DTex *beam_slots(DTex *sb, const VglFrame *f) {
    if (rf_beams_held()) return beam_ok ? &beam_tex : sb;
    memcpy(beam_px, f->bottom, sizeof beam_px);
    tex_upload(&beam_tex, BOT_W, SCR_H, beam_px);
    beam_ok = beam_tex.srv != NULL;
    return sb;
}
static DTex *menu_panel(DTex *sb, const VglFrame *f) {
    if (!rf_menu_live()) return menu_ok ? &menu_tex : sb;
    memcpy(menu_px, f->bottom, sizeof menu_px);
    tex_upload(&menu_tex, BOT_W, SCR_H, menu_px);
    menu_ok = menu_tex.srv != NULL;
    return sb;
}

int vdx_init(SDL_Window *window, char *err, size_t err_size) {
    win = window;
    SDL_SysWMinfo wmi;
    SDL_VERSION(&wmi.version);
    if (!SDL_GetWindowWMInfo(win, &wmi) || wmi.subsystem != SDL_SYSWM_WINDOWS) {
        snprintf(err, err_size, "no Windows window handle");
        return -1;
    }
    HWND hwnd = wmi.info.win.window;
    int ww, wh; SDL_GetWindowSize(win, &ww, &wh);
    if (ww < 1) ww = 1; if (wh < 1) wh = 1;
    DXGI_SWAP_CHAIN_DESC sd;
    memset(&sd, 0, sizeof sd);
    sd.BufferCount = 2;
    sd.BufferDesc.Width = (UINT)ww; sd.BufferDesc.Height = (UINT)wh;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60; sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hwnd;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    D3D_FEATURE_LEVEL got;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, levels, 2, D3D11_SDK_VERSION,
                                               &sd, &swap, &dev, &got, &ctx);
    if (FAILED(hr)) {
        snprintf(err, err_size, "D3D11CreateDeviceAndSwapChain failed (%#lx)", (unsigned long)hr);
        return -1;
    }
    ID3D11Texture2D *bb = NULL;
    if (FAILED(swap->lpVtbl->GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&bb)) ||
        FAILED(dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &back_rtv))) {
        safe_release((void **)&bb);
        snprintf(err, err_size, "swap chain render target failed");
        return -1;
    }
    safe_release((void **)&bb);
    back_w = ww; back_h = wh;
    vs_present = make_vs(hlsl_present_vs, "vs_main", "vs_5_0");
    ps_present = make_ps(hlsl_present_ps, "ps_main", "ps_5_0");
    vs_rf = make_vs(hlsl_rf_vs, "vs_main", "vs_5_0");
    ps_rf = make_ps(hlsl_rf_ps, "ps_main", "ps_5_0");
    vs_copy = make_vs(hlsl_copy_vs, "vs_main", "vs_5_0");
    ps_copy = make_ps(hlsl_copy_ps, "ps_main", "ps_5_0");
    ps_fsr_easu = make_ps(hlsl_fsr_easu, "ps_main", "ps_5_0");
    {
        static const char def[] = "#define FSR_ROT 1\n";
        char *src = (char *)malloc(strlen(def) + strlen(hlsl_fsr_easu) + 1);
        if (src) { strcpy(src, def); strcat(src, hlsl_fsr_easu); ps_fsr_easu_rot = make_ps(src, "ps_main", "ps_5_0"); free(src); }
    }
    ps_fsr_rcas = make_ps(hlsl_fsr_rcas, "ps_main", "ps_5_0");
    if (!vs_present || !ps_present || !vs_rf || !ps_rf || !vs_copy || !ps_copy || !ps_fsr_easu || !ps_fsr_easu_rot || !ps_fsr_rcas) {
        snprintf(err, err_size, "D3D11 shaders failed (see the log)");
        return -1;
    }
    D3D11_SAMPLER_DESC sdesc;
    memset(&sdesc, 0, sizeof sdesc);
    sdesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sdesc.AddressU = sdesc.AddressV = sdesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sdesc.MaxLOD = D3D11_FLOAT32_MAX;
    if (FAILED(dev->lpVtbl->CreateSamplerState(dev, &sdesc, &smp_linear))) {
        snprintf(err, err_size, "D3D11 sampler failed");
        return -1;
    }
    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(dev->lpVtbl->CreateBlendState(dev, &bd, &blend_off))) {
        snprintf(err, err_size, "D3D11 blend state failed");
        return -1;
    }
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    if (FAILED(dev->lpVtbl->CreateBlendState(dev, &bd, &blend_on))) {
        snprintf(err, err_size, "D3D11 blend state failed");
        return -1;
    }
    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE; rd.ScissorEnable = FALSE;
    if (FAILED(dev->lpVtbl->CreateRasterizerState(dev, &rd, &raster))) {
        snprintf(err, err_size, "D3D11 rasterizer state failed");
        return -1;
    }
    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof cbd);
    cbd.ByteWidth = 80; cbd.Usage = D3D11_USAGE_DYNAMIC; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->lpVtbl->CreateBuffer(dev, &cbd, NULL, &cbuf))) {
        snprintf(err, err_size, "D3D11 constant buffer failed");
        return -1;
    }
    ctx->lpVtbl->VSSetConstantBuffers(ctx, 0, 1, &cbuf);
    ctx->lpVtbl->PSSetConstantBuffers(ctx, 0, 1, &cbuf);
    tex_make(&tex_top, TOP_W, SCR_H, 1, 0);
    tex_make(&tex_bot, BOT_W, SCR_H, 1, 0);
    tex_make(&target, ww, wh, 0, 1);
    rf_overlay_dx11_init(dev, ctx);
    overlay_up = 1;
    fprintf(stderr, "video: presenting with Direct3D 11 (feature level %d.%d; no HDR or stereo)\n",
            (int)(got >> 12), (int)((got >> 8) & 15));
    return 0;
}

void vdx_swap_interval(int interval) { sw_sync = interval ? 1 : 0; }

static void resize_swap(int w, int h) {
    if (w == back_w && h == back_h && back_rtv && target.rtv) return;
    if (w < 1 || h < 1) return;
    safe_release((void **)&back_rtv);
    if (swap && SUCCEEDED(swap->lpVtbl->ResizeBuffers(swap, 0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0))) {
        ID3D11Texture2D *bb = NULL;
        if (SUCCEEDED(swap->lpVtbl->GetBuffer(swap, 0, &IID_ID3D11Texture2D, (void **)&bb)) && bb) {
            dev->lpVtbl->CreateRenderTargetView(dev, (ID3D11Resource *)bb, NULL, &back_rtv);
            safe_release((void **)&bb);
        }
        back_w = w; back_h = h;
        tex_make(&target, w, h, 0, 1);
    } else {
        back_w = 0; back_h = 0;
    }
}

void vdx_frame(const VglFrame *f) {
    const float W = (float)f->w, H = (float)f->h;
    if (!dev || !ctx || !swap || f->w < 1 || f->h < 1) return;
    if (f->w != back_w || f->h != back_h) resize_swap(f->w, f->h);
    if (!back_rtv || !target.rtv) return;
    tex_upload(&tex_top, TOP_W, SCR_H, f->top);
    tex_upload(&tex_bot, BOT_W, SCR_H, f->bottom);
    if (f->toast && f->toast_w > 0 && f->toast_h > 0) tex_upload(&tex_toast, f->toast_w, f->toast_h, f->toast);
    const int fsr = f->filter == 3 && ps_fsr_easu && ps_fsr_easu_rot && ps_fsr_rcas;
    float g[4]; const int grade = rf_grade(g), fx = rf_fxaa();
    VidRect rt = f->rt, rb = f->rb;
    if (fsr) {   /* the EASU outputs are integer rectangles (video_gl.c fsr_upscale) */
        if (rt.on) { rt.x = floorf(rt.x + 0.5f); rt.y = floorf(rt.y + 0.5f); rt.w = floorf(rt.w + 0.5f); rt.h = floorf(rt.h + 0.5f); if (rt.w < 1 || rt.h < 1) rt.on = 0; }
        if (rb.on) { rb.x = floorf(rb.x + 0.5f); rb.y = floorf(rb.y + 0.5f); rb.w = floorf(rb.w + 0.5f); rb.h = floorf(rb.h + 0.5f); if (rb.w < 1 || rb.h < 1) rb.on = 0; }
    }
    DTex *st = &tex_top, *sb = &tex_bot;
    int fdone[2] = { 0, 0 };
    DTex *ht = NULL, *hb = NULL;
    const int direct = fsr && !fx && !grade;
    pica_d3d11_scan_lock(1);
    if (rt.on) {
        if (direct && fsr_easu_scan(0, f->scan_top, TOP_W, &rt)) fdone[0] = 1;
        else ht = hi_screen(0, f->scan_top, TOP_W);
    }
    if (f->rb.on || (f->mf && f->mf->count)) {
        if (direct && rb.on && fsr_easu_scan(1, f->scan_bottom, BOT_W, &rb)) fdone[1] = 1;
        else hb = hi_screen(1, f->scan_bottom, BOT_W);
    }
    pica_d3d11_scan_lock(0);
    if (ht) st = ht;
    if (hb) sb = hb;
    DTex *sbeams = f->mf && f->mf->count ? beam_slots(sb, f) : sb;
    DTex *smenu = f->mf && f->mf->count ? menu_panel(sb, f) : sb;
    DTex *satlas[RF_ATLAS_COUNT];
    for (int a = 0; a < RF_ATLAS_COUNT; a++) satlas[a] = f->mf && f->mf->count ? hud_atlas_tex(a) : NULL;
    if (fsr) {
        if (rt.on && !fdone[0] && !fsr_easu(st, &fsr_tmp[0], (int)rt.w, (int)rt.h)) rt.on = 0;
        if (rb.on && !fdone[1] && !fsr_easu(sb, &fsr_tmp[1], (int)rb.w, (int)rb.h)) rb.on = 0;
    }
    draw_into(&target);
    float black[4] = { 0, 0, 0, 1 };
    ctx->lpVtbl->ClearRenderTargetView(ctx, target.rtv, black);
    ctx->lpVtbl->OMSetBlendState(ctx, blend_on, NULL, 0xFFFFFFFF);
    if (fsr) {
        fsr_rcas_quad(&fsr_tmp[0], rt, W, H, f->sharpness);
        fsr_rcas_quad(&fsr_tmp[1], rb, W, H, f->sharpness);
    } else {
        const int m = f->filter == 0 ? 0 : f->filter == 2 ? 2 : f->filter == 4 ? 4 : 1;
        if (rt.on) quad_present(st, rt.x, rt.y, rt.w, rt.h, W, H, st == &tex_top && fx ? 4 : m, 0, g, 0, grade && st == &tex_top);
        if (rb.on) quad_present(sb, rb.x, rb.y, rb.w, rb.h, W, H, sb == &tex_bot && fx ? 4 : m, 0, g, 0, grade && sb == &tex_bot);
    }
    if (f->mf && f->mf->count) {
        for (int i = 0; i < f->mf->count; i++) {
            const int source = f->mf->quads[i].source, a = f->mf->quads[i].atlas;
            DTex *atlas = source == 3 && a >= 0 && a < RF_ATLAS_COUNT ? satlas[a] : NULL;
            if (source == 3 && !atlas) continue;
            rf_quad(&f->mf->quads[i], source == 1 ? sbeams : source == 2 ? smenu : source == 3 ? atlas : sb, W, H);
        }
    }
    if (f->toast_show && tex_toast.srv)
        quad_present(&tex_toast, floorf((W - (float)tex_toast.w) / 2), 12, (float)tex_toast.w, (float)tex_toast.h, W, H, 0, 1, NULL, 0, 0);
    /* the window-sized picture into the back buffer, then the overlay on it */
    ctx->lpVtbl->OMSetRenderTargets(ctx, 1, &back_rtv, NULL);
    D3D11_VIEWPORT vp = { 0, 0, W, H, 0, 1 };
    ctx->lpVtbl->RSSetViewports(ctx, 1, &vp);
    ctx->lpVtbl->OMSetBlendState(ctx, blend_off, NULL, 0xFFFFFFFF);
    ctx->lpVtbl->IASetInputLayout(ctx, NULL);
    ctx->lpVtbl->IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ctx->lpVtbl->VSSetShader(ctx, vs_copy, NULL, 0);
    ctx->lpVtbl->PSSetShader(ctx, ps_copy, NULL, 0);
    ctx->lpVtbl->PSSetShaderResources(ctx, 0, 1, &target.srv);
    ctx->lpVtbl->Draw(ctx, 4, 0);
    rf_overlay_dx11_draw((uint32_t)f->w, (uint32_t)f->h);
    swap->lpVtbl->Present(swap, sw_sync ? 1 : 0, 0);
}

void vdx_shutdown(void) {
    if (!dev) return;
    if (overlay_up) rf_overlay_shutdown();
    overlay_up = 0;
    tex_destroy(&tex_top); tex_destroy(&tex_bot); tex_destroy(&tex_toast); tex_destroy(&target);
    tex_destroy(&hi_scr[0]); tex_destroy(&hi_scr[1]); tex_destroy(&fsr_tmp[0]); tex_destroy(&fsr_tmp[1]);
    for (int i = 0; i < MAX_SC; i++) scan_drop(i);
    tex_destroy(&beam_tex); tex_destroy(&menu_tex);
    for (int a = 0; a < RF_ATLAS_COUNT; a++) { tex_destroy(&hud_atlas[a]); hud_atlas_ver[a] = 0; }
    beam_ok = menu_ok = 0;
    safe_release((void **)&back_rtv);
    safe_release((void **)&cbuf);
    safe_release((void **)&raster);
    safe_release((void **)&blend_on); safe_release((void **)&blend_off);
    safe_release((void **)&smp_linear);
    safe_release((void **)&vs_present); safe_release((void **)&ps_present);
    safe_release((void **)&vs_rf); safe_release((void **)&ps_rf);
    safe_release((void **)&vs_copy); safe_release((void **)&ps_copy);
    safe_release((void **)&ps_fsr_easu); safe_release((void **)&ps_fsr_easu_rot); safe_release((void **)&ps_fsr_rcas);
    safe_release((void **)&swap);
    safe_release((void **)&ctx);
    safe_release((void **)&dev);
    back_w = back_h = 0; win = NULL;
}
