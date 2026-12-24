/* OpenGL 3.3 core functions, from the context through SDL_GL_GetProcAddress (gl_load.c): no OpenGL library is linked, so
 * the program starts where there is none. Types and constants come from SDL's headers. Include this, not SDL_opengl.h. */
#ifndef PWR_GL_LOAD_H
#define PWR_GL_LOAD_H
#include <SDL_opengl.h>

/* X(return type, name, (parameters)) */
#define RF_GL_FUNCS(X) \
    X(const GLubyte *, glGetString, (GLenum name)) \
    X(const GLubyte *, glGetStringi, (GLenum name, GLuint index)) \
    X(void, glGetIntegerv, (GLenum pname, GLint *data)) \
    X(GLenum, glGetError, (void)) \
    X(void, glViewport, (GLint x, GLint y, GLsizei w, GLsizei h)) \
    X(void, glScissor, (GLint x, GLint y, GLsizei w, GLsizei h)) \
    X(void, glEnable, (GLenum cap)) \
    X(void, glDisable, (GLenum cap)) \
    X(void, glBlendFunc, (GLenum s, GLenum d)) \
    X(void, glBlendFuncSeparate, (GLenum sc, GLenum dc, GLenum sa, GLenum da)) \
    X(void, glBlendEquationSeparate, (GLenum c, GLenum a)) \
    X(void, glBlendColor, (GLfloat r, GLfloat g, GLfloat b, GLfloat a)) \
    X(void, glColorMask, (GLboolean r, GLboolean g, GLboolean b, GLboolean a)) \
    X(void, glDepthMask, (GLboolean flag)) \
    X(void, glDepthFunc, (GLenum func)) \
    X(void, glStencilFunc, (GLenum func, GLint ref, GLuint mask)) \
    X(void, glStencilOp, (GLenum sfail, GLenum dpfail, GLenum dppass)) \
    X(void, glStencilMask, (GLuint mask)) \
    X(void, glCullFace, (GLenum mode)) \
    X(void, glFrontFace, (GLenum mode)) \
    X(void, glClearColor, (GLfloat r, GLfloat g, GLfloat b, GLfloat a)) \
    X(void, glClearDepth, (GLdouble d)) \
    X(void, glClearStencil, (GLint s)) \
    X(void, glClear, (GLbitfield mask)) \
    X(void, glClearBufferfv, (GLenum buffer, GLint drawbuffer, const GLfloat *value)) \
    X(void, glClearBufferfi, (GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil)) \
    X(void, glFinish, (void)) \
    X(void, glFlush, (void)) \
    X(void, glPixelStorei, (GLenum pname, GLint param)) \
    X(void, glReadPixels, (GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *pixels)) \
    X(void, glReadBuffer, (GLenum src)) \
    X(void, glDrawBuffer, (GLenum buf)) \
    X(void, glDrawArrays, (GLenum mode, GLint first, GLsizei count)) \
    X(void, glDrawElements, (GLenum mode, GLsizei count, GLenum type, const void *indices)) \
    X(void, glDrawElementsBaseVertex, (GLenum mode, GLsizei count, GLenum type, const void *indices, GLint basevertex)) \
    /* textures */ \
    X(void, glGenTextures, (GLsizei n, GLuint *textures)) \
    X(void, glDeleteTextures, (GLsizei n, const GLuint *textures)) \
    X(void, glBindTexture, (GLenum target, GLuint texture)) \
    X(void, glActiveTexture, (GLenum texture)) \
    X(void, glTexImage2D, (GLenum target, GLint level, GLint internalformat, GLsizei w, GLsizei h, GLint border, GLenum format, GLenum type, const void *pixels)) \
    X(void, glTexSubImage2D, (GLenum target, GLint level, GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, const void *pixels)) \
    X(void, glCompressedTexImage2D, (GLenum target, GLint level, GLenum internalformat, GLsizei w, GLsizei h, GLint border, GLsizei size, const void *data)) \
    X(void, glTexParameteri, (GLenum target, GLenum pname, GLint param)) \
    X(void, glTexParameterf, (GLenum target, GLenum pname, GLfloat param)) \
    X(void, glTexParameterfv, (GLenum target, GLenum pname, const GLfloat *params)) \
    X(void, glTexBuffer, (GLenum target, GLenum internalformat, GLuint buffer)) \
    X(void, glGenerateMipmap, (GLenum target)) \
    X(void, glCopyTexSubImage2D, (GLenum target, GLint level, GLint x, GLint y, GLint sx, GLint sy, GLsizei w, GLsizei h)) \
    X(void, glGenSamplers, (GLsizei n, GLuint *samplers)) \
    X(void, glDeleteSamplers, (GLsizei n, const GLuint *samplers)) \
    X(void, glBindSampler, (GLuint unit, GLuint sampler)) \
    X(void, glSamplerParameteri, (GLuint sampler, GLenum pname, GLint param)) \
    X(void, glSamplerParameterf, (GLuint sampler, GLenum pname, GLfloat param)) \
    /* framebuffers */ \
    X(void, glGenFramebuffers, (GLsizei n, GLuint *framebuffers)) \
    X(void, glDeleteFramebuffers, (GLsizei n, const GLuint *framebuffers)) \
    X(void, glBindFramebuffer, (GLenum target, GLuint framebuffer)) \
    X(void, glFramebufferTexture2D, (GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level)) \
    X(GLenum, glCheckFramebufferStatus, (GLenum target)) \
    X(void, glBlitFramebuffer, (GLint sx0, GLint sy0, GLint sx1, GLint sy1, GLint dx0, GLint dy0, GLint dx1, GLint dy1, GLbitfield mask, GLenum filter)) \
    X(void, glDrawBuffers, (GLsizei n, const GLenum *bufs)) \
    /* buffers, vertex arrays */ \
    X(void, glGenBuffers, (GLsizei n, GLuint *buffers)) \
    X(void, glDeleteBuffers, (GLsizei n, const GLuint *buffers)) \
    X(void, glBindBuffer, (GLenum target, GLuint buffer)) \
    X(void, glBindBufferBase, (GLenum target, GLuint index, GLuint buffer)) \
    X(void, glBindBufferRange, (GLenum target, GLuint index, GLuint buffer, GLintptr offset, GLsizeiptr size)) \
    X(void, glBufferData, (GLenum target, GLsizeiptr size, const void *data, GLenum usage)) \
    X(void, glBufferSubData, (GLenum target, GLintptr offset, GLsizeiptr size, const void *data)) \
    X(void *, glMapBufferRange, (GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access)) \
    X(GLboolean, glUnmapBuffer, (GLenum target)) \
    X(void, glGenVertexArrays, (GLsizei n, GLuint *arrays)) \
    X(void, glDeleteVertexArrays, (GLsizei n, const GLuint *arrays)) \
    X(void, glBindVertexArray, (GLuint array)) \
    X(void, glEnableVertexAttribArray, (GLuint index)) \
    X(void, glDisableVertexAttribArray, (GLuint index)) \
    X(void, glVertexAttribPointer, (GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer)) \
    X(void, glVertexAttribIPointer, (GLuint index, GLint size, GLenum type, GLsizei stride, const void *pointer)) \
    /* shaders */ \
    X(GLuint, glCreateShader, (GLenum type)) \
    X(void, glShaderSource, (GLuint shader, GLsizei count, const GLchar *const *string, const GLint *length)) \
    X(void, glCompileShader, (GLuint shader)) \
    X(void, glGetShaderiv, (GLuint shader, GLenum pname, GLint *params)) \
    X(void, glGetShaderInfoLog, (GLuint shader, GLsizei size, GLsizei *length, GLchar *log)) \
    X(void, glDeleteShader, (GLuint shader)) \
    X(GLuint, glCreateProgram, (void)) \
    X(void, glAttachShader, (GLuint program, GLuint shader)) \
    X(void, glBindAttribLocation, (GLuint program, GLuint index, const GLchar *name)) \
    X(void, glLinkProgram, (GLuint program)) \
    X(void, glGetProgramiv, (GLuint program, GLenum pname, GLint *params)) \
    X(void, glGetProgramInfoLog, (GLuint program, GLsizei size, GLsizei *length, GLchar *log)) \
    X(void, glDeleteProgram, (GLuint program)) \
    X(void, glUseProgram, (GLuint program)) \
    X(GLint, glGetUniformLocation, (GLuint program, const GLchar *name)) \
    X(GLuint, glGetUniformBlockIndex, (GLuint program, const GLchar *name)) \
    X(void, glUniformBlockBinding, (GLuint program, GLuint index, GLuint binding)) \
    X(void, glUniform1i, (GLint location, GLint v)) \
    X(void, glUniform4fv, (GLint location, GLsizei count, const GLfloat *v)) \
    /* sync */ \
    X(GLsync, glFenceSync, (GLenum condition, GLbitfield flags)) \
    X(GLenum, glClientWaitSync, (GLsync sync, GLbitfield flags, GLuint64 timeout)) \
    X(void, glWaitSync, (GLsync sync, GLbitfield flags, GLuint64 timeout)) \
    X(void, glDeleteSync, (GLsync sync)) \
    /* timer queries (core 3.3) */ \
    X(void, glGenQueries, (GLsizei n, GLuint *ids)) \
    X(void, glDeleteQueries, (GLsizei n, const GLuint *ids)) \
    X(void, glBeginQuery, (GLenum target, GLuint id)) \
    X(void, glEndQuery, (GLenum target)) \
    X(void, glGetQueryObjectiv, (GLuint id, GLenum pname, GLint *params)) \
    X(void, glGetQueryObjectui64v, (GLuint id, GLenum pname, GLuint64 *params))

#define X(ret, name, args) typedef ret (APIENTRY *rf_pfn_##name) args; extern rf_pfn_##name rf_##name;
RF_GL_FUNCS(X)
#undef X
/* the calls below go through the table */
#define glGetString rf_glGetString
#define glGetStringi rf_glGetStringi
#define glGetIntegerv rf_glGetIntegerv
#define glGetError rf_glGetError
#define glViewport rf_glViewport
#define glScissor rf_glScissor
#define glEnable rf_glEnable
#define glDisable rf_glDisable
#define glBlendFunc rf_glBlendFunc
#define glBlendFuncSeparate rf_glBlendFuncSeparate
#define glBlendEquationSeparate rf_glBlendEquationSeparate
#define glBlendColor rf_glBlendColor
#define glColorMask rf_glColorMask
#define glDepthMask rf_glDepthMask
#define glDepthFunc rf_glDepthFunc
#define glStencilFunc rf_glStencilFunc
#define glStencilOp rf_glStencilOp
#define glStencilMask rf_glStencilMask
#define glCullFace rf_glCullFace
#define glFrontFace rf_glFrontFace
#define glClearColor rf_glClearColor
#define glClearDepth rf_glClearDepth
#define glClearStencil rf_glClearStencil
#define glClear rf_glClear
#define glClearBufferfv rf_glClearBufferfv
#define glClearBufferfi rf_glClearBufferfi
#define glFinish rf_glFinish
#define glFlush rf_glFlush
#define glPixelStorei rf_glPixelStorei
#define glReadPixels rf_glReadPixels
#define glReadBuffer rf_glReadBuffer
#define glDrawBuffer rf_glDrawBuffer
#define glDrawArrays rf_glDrawArrays
#define glDrawElements rf_glDrawElements
#define glDrawElementsBaseVertex rf_glDrawElementsBaseVertex
#define glGenTextures rf_glGenTextures
#define glDeleteTextures rf_glDeleteTextures
#define glBindTexture rf_glBindTexture
#define glActiveTexture rf_glActiveTexture
#define glTexImage2D rf_glTexImage2D
#define glTexSubImage2D rf_glTexSubImage2D
#define glCompressedTexImage2D rf_glCompressedTexImage2D
#define glTexParameteri rf_glTexParameteri
#define glTexParameterf rf_glTexParameterf
#define glTexParameterfv rf_glTexParameterfv
#define glTexBuffer rf_glTexBuffer
#define glGenerateMipmap rf_glGenerateMipmap
#define glCopyTexSubImage2D rf_glCopyTexSubImage2D
#define glGenSamplers rf_glGenSamplers
#define glDeleteSamplers rf_glDeleteSamplers
#define glBindSampler rf_glBindSampler
#define glSamplerParameteri rf_glSamplerParameteri
#define glSamplerParameterf rf_glSamplerParameterf
#define glGenFramebuffers rf_glGenFramebuffers
#define glDeleteFramebuffers rf_glDeleteFramebuffers
#define glBindFramebuffer rf_glBindFramebuffer
#define glFramebufferTexture2D rf_glFramebufferTexture2D
#define glCheckFramebufferStatus rf_glCheckFramebufferStatus
#define glBlitFramebuffer rf_glBlitFramebuffer
#define glDrawBuffers rf_glDrawBuffers
#define glGenBuffers rf_glGenBuffers
#define glDeleteBuffers rf_glDeleteBuffers
#define glBindBuffer rf_glBindBuffer
#define glBindBufferBase rf_glBindBufferBase
#define glBindBufferRange rf_glBindBufferRange
#define glBufferData rf_glBufferData
#define glBufferSubData rf_glBufferSubData
#define glMapBufferRange rf_glMapBufferRange
#define glUnmapBuffer rf_glUnmapBuffer
#define glGenVertexArrays rf_glGenVertexArrays
#define glDeleteVertexArrays rf_glDeleteVertexArrays
#define glBindVertexArray rf_glBindVertexArray
#define glEnableVertexAttribArray rf_glEnableVertexAttribArray
#define glDisableVertexAttribArray rf_glDisableVertexAttribArray
#define glVertexAttribPointer rf_glVertexAttribPointer
#define glVertexAttribIPointer rf_glVertexAttribIPointer
#define glCreateShader rf_glCreateShader
#define glShaderSource rf_glShaderSource
#define glCompileShader rf_glCompileShader
#define glGetShaderiv rf_glGetShaderiv
#define glGetShaderInfoLog rf_glGetShaderInfoLog
#define glDeleteShader rf_glDeleteShader
#define glCreateProgram rf_glCreateProgram
#define glAttachShader rf_glAttachShader
#define glBindAttribLocation rf_glBindAttribLocation
#define glLinkProgram rf_glLinkProgram
#define glGetProgramiv rf_glGetProgramiv
#define glGetProgramInfoLog rf_glGetProgramInfoLog
#define glDeleteProgram rf_glDeleteProgram
#define glUseProgram rf_glUseProgram
#define glGetUniformLocation rf_glGetUniformLocation
#define glGetUniformBlockIndex rf_glGetUniformBlockIndex
#define glUniformBlockBinding rf_glUniformBlockBinding
#define glUniform1i rf_glUniform1i
#define glUniform4fv rf_glUniform4fv
#define glFenceSync rf_glFenceSync
#define glClientWaitSync rf_glClientWaitSync
#define glWaitSync rf_glWaitSync
#define glDeleteSync rf_glDeleteSync
#define glGenQueries rf_glGenQueries
#define glDeleteQueries rf_glDeleteQueries
#define glBeginQuery rf_glBeginQuery
#define glEndQuery rf_glEndQuery
#define glGetQueryObjectiv rf_glGetQueryObjectiv
#define glGetQueryObjectui64v rf_glGetQueryObjectui64v

/* every function from the current context; 0 when one is missing (its name in *missing) */
int rf_gl_load(const char **missing);
/* the context's version (e.g. 33, 46) and whether it has an extension */
int rf_gl_version(void);
int rf_gl_has(const char *ext);
/* a program from vertex and fragment GLSL written for Vulkan (shaders/): their #version line is replaced by `header`
   (e.g. "#version 330 core"), VARYING(n) is defined empty (GLSL 3.30 matches varyings by name) and gl_VertexIndex is
   gl_VertexID. 0 on failure, logged with `name`. */
GLuint rf_gl_program(const char *name, const char *header, const char *vs, const char *fs);
/* the same in steps: one shader (header NULL: src as it is, its own #version line kept), and a program of two */
GLuint rf_gl_shader(const char *name, GLenum type, const char *header, const char *src);
GLuint rf_gl_shader_loc(const char *name, GLenum type, const char *header, const char *src);   /* (the varyings at their locations) */
GLuint rf_gl_link(const char *name, GLuint vs, GLuint fs);
#ifdef __SWITCH__
#include "rf_gl_lock.h"   /* its driver takes one thread at a time: each call under a lock */
#endif
#endif
