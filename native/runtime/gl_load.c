/* OpenGL functions from the current context (gl_load.h). */
#include "gl_load.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define X(ret, name, args) rf_pfn_##name rf_##name;
RF_GL_FUNCS(X)
#undef X

static int version;

int rf_gl_load(const char **missing) {
#define X(ret, name, args) \
    if (!(rf_##name = (rf_pfn_##name)SDL_GL_GetProcAddress(#name))) { if (missing) *missing = #name; return 0; }
    RF_GL_FUNCS(X)
#undef X
    GLint major = 0, minor = 0;
    glGetIntegerv(GL_MAJOR_VERSION, &major); glGetIntegerv(GL_MINOR_VERSION, &minor);
    version = major * 10 + minor;
    return 1;
}

#ifdef __SWITCH__
/* glClientWaitSync (rf_gl_lock.h): the lock held only for each look, so the other threads draw on meanwhile */
GLenum rf_gl_client_wait(GLsync sync, GLbitfield flags, GLuint64 timeout) {
    const Uint64 t0 = SDL_GetPerformanceCounter(), per_s = SDL_GetPerformanceFrequency();
    for (;;) {
        GLenum r;
        { RF_GL_HOLD(); r = (rf_glClientWaitSync)(sync, flags, 0); }
        if (r != GL_TIMEOUT_EXPIRED || !timeout) return r;
        flags = 0;   /* (flushed at the first look) */
        if ((double)(SDL_GetPerformanceCounter() - t0) / (double)per_s >= (double)timeout / 1e9) return r;
        const struct timespec nap = { 0, 100000 }; nanosleep(&nap, NULL);
    }
}
#endif

int rf_gl_version(void) { return version; }

int rf_gl_has(const char *ext) {
    GLint n = 0; glGetIntegerv(GL_NUM_EXTENSIONS, &n);
    for (GLint i = 0; i < n; i++) { const char *e = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i); if (e && !strcmp(e, ext)) return 1; }
    return 0;
}

/* loc: the varyings at their locations (VARYING(n), as Vulkan's), for separable programs (pica_gl.c: their stages are
   matched by location); else by name */
static GLuint gl_shader(const char *name, GLenum type, const char *header, const char *src, int loc) {
    const char *body = strchr(src, '\n');   /* past the source's #version line */
    body = body ? body + 1 : src;
    const char *parts[3] = { header, loc ? "\n#define VARYING(n) layout(location = n)\n#define gl_VertexIndex gl_VertexID\n#line 2\n"
                                         : "\n#define VARYING(n)\n#define gl_VertexIndex gl_VertexID\n#line 2\n", body };
    GLuint s = glCreateShader(type);
    if (header) glShaderSource(s, 3, parts, NULL);
    else glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    GLint ok = 0; glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = ""; glGetShaderInfoLog(s, sizeof log, NULL, log);
        fprintf(stderr, "video: OpenGL %s %s shader: %s\n", name, type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
        glDeleteShader(s); return 0;
    }
    return s;
}
GLuint rf_gl_shader(const char *name, GLenum type, const char *header, const char *src) { return gl_shader(name, type, header, src, 0); }
GLuint rf_gl_shader_loc(const char *name, GLenum type, const char *header, const char *src) { return gl_shader(name, type, header, src, 1); }

GLuint rf_gl_link(const char *name, GLuint vs, GLuint fs) {
    GLuint p = glCreateProgram();
    glAttachShader(p, vs); glAttachShader(p, fs);
#ifdef __SWITCH__
    /* without OpenGL's lock, as the compile thread's links (pica_gl.c): the renderer's generic programs held it 3.3 s each at
       the start, and the presenter could not draw the shader meter meanwhile. PWR_GL_LINK_LOCKED=1: held. */
    static int locked = -1; if (locked < 0) locked = getenv("PWR_GL_LINK_LOCKED") != NULL;
    if (locked) glLinkProgram(p); else (rf_glLinkProgram)(p);
#else
    glLinkProgram(p);
#endif
    GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = ""; glGetProgramInfoLog(p, sizeof log, NULL, log);
        fprintf(stderr, "video: OpenGL %s program: %s\n", name, log);
        glDeleteProgram(p); return 0;
    }
    return p;
}

GLuint rf_gl_program(const char *name, const char *header, const char *vs, const char *fs) {
    GLuint v = rf_gl_shader(name, GL_VERTEX_SHADER, header, vs), f = v ? rf_gl_shader(name, GL_FRAGMENT_SHADER, header, fs) : 0;
    GLuint p = f ? rf_gl_link(name, v, f) : 0;
    if (v) glDeleteShader(v);
    if (f) glDeleteShader(f);
    return p;
}
