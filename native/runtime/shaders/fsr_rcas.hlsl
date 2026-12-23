// FSR 1 RCAS (AMD FidelityFX, MIT, shaders/fsr/): contrast-adaptive sharpening of the EASU output, drawn into the window.
// Direct3D 11 presenter (video_d3d11.c): extra.x = sharpness (stops, 0 = most), extra.zw = output origin.
cbuffer P : register(b0) { float4 dst; float4 src; int4 mode; float4 extra; };
Texture2D tex : register(t0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
#define A_GPU 1
#define A_HLSL 1
#include "fsr/ffx_a.h"
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return tex.Load(int3(p, 0)); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "fsr/ffx_fsr1.h"
float4 ps_main(VSOut i) : SV_Target {
    AU4 con; FsrRcasCon(con, extra.x);
    AF1 r, g, b; FsrRcasF(r, g, b, AU2(int2(i.pos.xy) - int2(extra.zw)), con);
    return float4(r, g, b, 1.0);
}
