/* The Switch has no dynamic loader: these are runtime/nx.c's. dlopen loads an AArch64 ELF shared library (the
   native code the PC builds for Android: position-independent, nothing undefined but a few C library functions) into
   memory the process maps as code; dlsym finds its exported functions. A name of the OpenGL or EGL library (or NULL)
   opens Mesa's functions instead, which dlsym takes from eglGetProcAddress (Dear ImGui's OpenGL loader). */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define RTLD_LAZY   0x0001
#define RTLD_NOW    0x0002
#define RTLD_GLOBAL 0x0100
#define RTLD_LOCAL  0x0000
#define RTLD_NOLOAD 0x0004
#define RTLD_DEFAULT ((void *)0)

void *dlopen(const char *path, int flags);
void *dlsym(void *handle, const char *name);
int dlclose(void *handle);
char *dlerror(void);

#ifdef __cplusplus
}
#endif
