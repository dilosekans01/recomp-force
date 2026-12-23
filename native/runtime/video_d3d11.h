/* Direct3D 11 presentation (video_d3d11.c): video.c's presentation backend for Windows (--renderer=dx11). */
#ifndef PWR_VIDEO_D3D11_H
#define PWR_VIDEO_D3D11_H
#include <SDL.h>
#include <stddef.h>
#include "video_gl.h"

/* the window is a plain SDL window (SDL_SysWMinfo's HWND); 0 ok, else -1 with why in err */
int  vdx_init(SDL_Window *window, char *err, size_t err_size);
void vdx_swap_interval(int interval);
void vdx_frame(const VglFrame *f);
/* what the overlay's Graphics API row shows as in use: 3 when D3D11 is presenting */
int  video_d3d11(void);
void vdx_shutdown(void);
#endif
