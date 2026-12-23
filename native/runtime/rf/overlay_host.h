/* The settings overlay of the emulator-based build on recomp-force (overlay_host.cpp): src/rf/overlay.cpp's Dear ImGui
 * menu, drawn by video.c in its presentation pass. Include after SDL.h and vulkan.h. */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

/* After the settings are loaded: the display and sound settings recomp-force started with (resolution 0..10, volume %,
   anisotropic filtering 1..16, FSR or linear upscaling, power-saving waits) */
void rf_overlay_start(int fullscreen, int resolution, int vsync, int volume, int aniso, int fsr, int power_saving);
/* Once the presenter exists (video.c holds its queue lock): Vulkan and the color format it draws into */
void rf_overlay_vk_init(VkInstance instance, VkPhysicalDevice physical, VkDevice device, uint32_t family, VkQueue queue,
                         VkFormat format, uint32_t images, VkRenderPass render_pass);   /* render_pass: the Vulkan 1.1 mode's (vk_rp.h), else VK_NULL_HANDLE */
/* Or OpenGL's presenter (video_gl.c), its context current: the same menu through Dear ImGui's OpenGL 3 backend, drawn
   on the window's framebuffer (bound) */
void rf_overlay_gl_init(void);
void rf_overlay_gl_draw(uint32_t width, uint32_t height);
void rf_overlay_dx11_init(void *device, void *context);
void rf_overlay_dx11_draw(uint32_t width, uint32_t height);
void rf_overlay_shutdown(void);
/* Each presented frame: rf_overlay_frame before drawing (actions, frame count), rf_overlay_panel with the bottom
   screen's panel (x, y, w, h) or NULL, then rf_overlay_draw inside the presentation's dynamic rendering */
void rf_overlay_frame(void);
void rf_overlay_panel(const float *panel);
void rf_overlay_draw(VkCommandBuffer command, uint32_t width, uint32_t height);
/* Input: 1 when the overlay took the event (sx, sy: drawable pixels per window coordinate) */
int  rf_overlay_event(const SDL_Event *e, float sx, float sy);
int  rf_overlay_visible(void);
int  rf_overlay_capturing(void);     /* waiting for a key or pad button to bind */
int  rf_overlay_typing(void);        /* a text field is being typed in: every key is its (Select's Backspace too) */
void rf_overlay_toggle(void);        /* F1, Select */
int  rf_overlay_launcher_mode(void); /* the menu is the launcher's (no game behind it) */
void rf_overlay_fullscreen(int on);  /* fullscreen changed by a hotkey */
void rf_overlay_hdr(int option, float peak, float paper);   /* video.c: HDR possible (2), off on the display (1), absent (0); nits */

#ifdef __cplusplus
}
#endif
