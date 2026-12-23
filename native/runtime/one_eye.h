/* One eye drawn instead of two while stereoscopic 3D is off (one_eye.c). On the GX worker, but one_eye_shown. */
#pragma once
#include <stdint.h>
void one_eye_shown(uint32_t left, uint32_t right);            /* the framebuffers of a top-screen swap */
void one_eye_reset(void);                                     /* a save state loaded: learned anew */
int  one_eye_of(uint32_t target, uint32_t w, uint32_t h);     /* a draw into this target is an eye's */
int  one_eye_draw(uint32_t target, uint64_t sum);             /* ...summed up in sum: 1 when it is to be left out */
void one_eye_texture(uint32_t addr);                          /* a texture a draw reads */
extern uint64_t one_eye_part[4];                              /* (the sum after a draw's state, constants, vertices, all: which part differed) */
int  one_eye_check(void);                                     /* PWR_EYE_CHECK: sum up all of a draw */
/* a copy by the GPU (DisplayTransfer, w x h its source's size; TextureCopy: w and h 0): what it is to read; *nothing: it is
   not needed at all */
uint32_t one_eye_source(uint32_t in, uint32_t out, uint32_t w, uint32_t h, int *nothing);
