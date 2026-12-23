// FSR 1 EASU (AMD FidelityFX, MIT, shaders/fsr/): edge-adaptive scaling of one screen into an image of the output size.
// Direct3D 11 presenter (video_d3d11.c), the same constants as Vulkan's and OpenGL's fsr_easu.frag.
// FSR_ROT 1: read the portrait scan-out texture as the turned landscape screen without a full-size copy.
#ifndef FSR_ROT
#define FSR_ROT 0
#endif
cbuffer P : register(b0) { float4 dst; float4 src; int4 mode; float4 extra; };
Texture2D tex : register(t0); SamplerState smp : register(s0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
#define A_GPU 1
#define A_HLSL 1
#include "fsr/ffx_a.h"
#define FSR_EASU_F 1
#if FSR_ROT
AF2 fsr_uv(AF2 p) { return AF2(1.0 - p.y, 1.0 - p.x); }
AF4 FsrEasuRF(AF2 p) { AF4 v = tex.GatherRed(smp, fsr_uv(p)); return v.xwzy; }
AF4 FsrEasuGF(AF2 p) { AF4 v = tex.GatherGreen(smp, fsr_uv(p)); return v.xwzy; }
AF4 FsrEasuBF(AF2 p) { AF4 v = tex.GatherBlue(smp, fsr_uv(p)); return v.xwzy; }
#else
AF4 FsrEasuRF(AF2 p) { return tex.GatherRed(smp, p); }
AF4 FsrEasuGF(AF2 p) { return tex.GatherGreen(smp, p); }
AF4 FsrEasuBF(AF2 p) { return tex.GatherBlue(smp, p); }
#endif
#include "fsr/ffx_fsr1.h"
float4 ps_main(VSOut i) : SV_Target {
    AU4 c0, c1, c2, c3;
#if FSR_ROT
    FsrEasuCon(c0, c1, c2, c3, src.y, src.x, src.y, src.x, extra.x, extra.y);
#else
    FsrEasuCon(c0, c1, c2, c3, src.x, src.y, src.x, src.y, extra.x, extra.y);
#endif
    AF3 c; FsrEasuF(c, AU2(i.pos.xy), c0, c1, c2, c3);
    return float4(c, 1.0);
}
