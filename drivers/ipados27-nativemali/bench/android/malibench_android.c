/*
 * MaliBench Android — Exact 1-to-1 Stock Android Baseline for TB375FC (MT6897 / Mali-G615 MC5).
 * Mirrors MaliBench.ipa (iPadOS 27 NativeMetal) kernel-for-kernel using Arm's official Mali DDK
 * (OpenGL ES 3.2 Compute+Raster + Vulkan 1.3 submit probe + CPU/DRAM/DVFS introspection).
 *
 * Self-contained: zero NDK headers required. Links against on-device /system/lib64/{libc,libdl,libm}.so.
 */
#include <stddef.h>
#include <stdint.h>

/* ---- Minimal Android Bionic libc / libdl / libm ABI declarations ---- */
typedef struct __sFILE FILE;
extern int printf(const char *fmt, ...);
extern int snprintf(char *buf, size_t n, const char *fmt, ...);
extern int fflush(FILE *f);
extern void *malloc(size_t n);
extern void *calloc(size_t nm, size_t sz);
extern void free(void *p);
extern void *memset(void *dst, int c, size_t n);
extern void *memcpy(void *dst, const void *src, size_t n);
extern size_t strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern FILE *fopen(const char *path, const char *mode);
extern size_t fread(void *ptr, size_t sz, size_t nm, FILE *f);
extern int fclose(FILE *f);

struct timespec { long tv_sec; long tv_nsec; };
extern int clock_gettime(int clk_id, struct timespec *tp);
#define CLOCK_MONOTONIC 1

extern float sinf(float x);
extern float cosf(float x);

#define RTLD_NOW 2
extern void *dlopen(const char *path, int flags);
extern void *dlsym(void *handle, const char *sym);
extern const char *dlerror(void);

/* Android Bionic CRT entry */
typedef struct {
    void (**preinit_array)(void);
    void (**init_array)(void);
    void (**fini_array)(void);
} bionic_structors_t;
extern void __libc_init(void *raw_args, void (*onexit)(void),
                        int (*slingshot)(int, char **, char **),
                        const bionic_structors_t *structors);
int main(int argc, char **argv);
__attribute__((used)) static const bionic_structors_t g_empty_structors = { 0, 0, 0 };

__attribute__((naked, used)) void _start(void) {
    __asm__ volatile(
        "mov x0, sp\n"
        "mov x1, #0\n"
        "adrp x2, main\n"
        "add x2, x2, :lo12:main\n"
        "adrp x3, g_empty_structors\n"
        "add x3, x3, :lo12:g_empty_structors\n"
        "bl __libc_init\n"
    );
}

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void print_sysfs_line(const char *label, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char buf[512];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' ')) buf[--n] = '\0';
    printf("  %-26s: %s\n", label, buf);
}

/* ---- Minimal EGL + GLES 3.2 types & constants ---- */
typedef void *EGLDisplay;
typedef void *EGLConfig;
typedef void *EGLContext;
typedef void *EGLSurface;
typedef int32_t EGLint;
typedef unsigned int EGLBoolean;
typedef unsigned int EGLenum;

#define EGL_NO_DISPLAY ((EGLDisplay)0)
#define EGL_NO_CONTEXT ((EGLContext)0)
#define EGL_NO_SURFACE ((EGLSurface)0)
#define EGL_DEFAULT_DISPLAY ((void *)0)
#define EGL_NONE 0x3038
#define EGL_SURFACE_TYPE 0x3033
#define EGL_PBUFFER_BIT 0x0001
#define EGL_RENDERABLE_TYPE 0x3040
#define EGL_OPENGL_ES3_BIT 0x0040
#define EGL_RED_SIZE 0x3024
#define EGL_GREEN_SIZE 0x3023
#define EGL_BLUE_SIZE 0x3022
#define EGL_ALPHA_SIZE 0x3021
#define EGL_WIDTH 0x3057
#define EGL_HEIGHT 0x3056
#define EGL_CONTEXT_CLIENT_VERSION 0x3098
#define EGL_OPENGL_ES_API 0x30A0

typedef uint32_t GLenum;
typedef uint32_t GLuint;
typedef int32_t GLint;
typedef int32_t GLsizei;
typedef uint8_t GLboolean;
typedef uint32_t GLbitfield;
typedef intptr_t GLsizeiptr;
typedef intptr_t GLintptr;
typedef float GLfloat;
typedef char GLchar;

#define GL_FALSE 0
#define GL_TRUE 1
#define GL_VENDOR 0x1F00
#define GL_RENDERER 0x1F01
#define GL_VERSION 0x1F02
#define GL_TRIANGLES 0x0004
#define GL_FLOAT 0x1406
#define GL_UNSIGNED_BYTE 0x1401
#define GL_TEXTURE_2D 0x0DE1
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE1 0x84C1
#define GL_TEXTURE_MIN_FILTER 0x2801
#define GL_TEXTURE_MAG_FILTER 0x2800
#define GL_TEXTURE_WRAP_S 0x2802
#define GL_TEXTURE_WRAP_T 0x2803
#define GL_LINEAR 0x2601
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_RGBA 0x1908
#define GL_RGBA8 0x8058
#define GL_DEPTH_COMPONENT32F 0x8CAC
#define GL_DEPTH_COMPONENT 0x1902
#define GL_FRAMEBUFFER 0x8D40
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_COLOR_BUFFER_BIT 0x00004000
#define GL_DEPTH_BUFFER_BIT 0x00000100
#define GL_BLEND 0x0BE2
#define GL_SRC_ALPHA 0x0302
#define GL_ONE_MINUS_SRC_ALPHA 0x0303
#define GL_ONE 1
#define GL_DEPTH_TEST 0x0B71
#define GL_LESS 0x0201
#define GL_ARRAY_BUFFER 0x8892
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#define GL_STATIC_DRAW 0x88E4
#define GL_DYNAMIC_COPY 0x88EA
#define GL_COMPUTE_SHADER 0x91B9
#define GL_VERTEX_SHADER 0x8B31
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_SHADER_STORAGE_BARRIER_BIT 0x00002000
#define GL_MAP_READ_BIT 0x0001
#define GL_MAP_WRITE_BIT 0x0002

/* EGL function pointers */
static EGLDisplay (*p_eglGetDisplay)(void *);
static EGLBoolean (*p_eglInitialize)(EGLDisplay, EGLint *, EGLint *);
static EGLBoolean (*p_eglBindAPI)(EGLenum);
static EGLBoolean (*p_eglChooseConfig)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
static EGLSurface (*p_eglCreatePbufferSurface)(EGLDisplay, EGLConfig, const EGLint *);
static EGLContext (*p_eglCreateContext)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
static EGLBoolean (*p_eglMakeCurrent)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);

/* GLES 3.2 function pointers */
static const char *(*p_glGetString)(GLenum);
static GLenum (*p_glGetError)(void);
static void (*p_glFinish)(void);
static void (*p_glFlush)(void);
static void (*p_glViewport)(GLint, GLint, GLsizei, GLsizei);
static void (*p_glClearColor)(GLfloat, GLfloat, GLfloat, GLfloat);
static void (*p_glClearDepthf)(GLfloat);
static void (*p_glClear)(GLbitfield);
static void (*p_glEnable)(GLenum);
static void (*p_glDisable)(GLenum);
static void (*p_glBlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
static void (*p_glDepthFunc)(GLenum);
static void (*p_glDepthMask)(GLboolean);
static GLuint (*p_glCreateShader)(GLenum);
static void (*p_glShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *);
static void (*p_glCompileShader)(GLuint);
static void (*p_glGetShaderiv)(GLuint, GLenum, GLint *);
static void (*p_glGetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
static void (*p_glDeleteShader)(GLuint);
static GLuint (*p_glCreateProgram)(void);
static void (*p_glAttachShader)(GLuint, GLuint);
static void (*p_glLinkProgram)(GLuint);
static void (*p_glGetProgramiv)(GLuint, GLenum, GLint *);
static void (*p_glGetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *);
static void (*p_glUseProgram)(GLuint);
static GLint (*p_glGetUniformLocation)(GLuint, const GLchar *);
static void (*p_glUniform1ui)(GLint, GLuint);
static void (*p_glUniform1i)(GLint, GLint);
static void (*p_glUniform4f)(GLint, GLfloat, GLfloat, GLfloat, GLfloat);
static void (*p_glUniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat *);
static void (*p_glGenBuffers)(GLsizei, GLuint *);
static void (*p_glDeleteBuffers)(GLsizei, const GLuint *);
static void (*p_glBindBuffer)(GLenum, GLuint);
static void (*p_glBindBufferBase)(GLenum, GLuint, GLuint);
static void (*p_glBufferData)(GLenum, GLsizeiptr, const void *, GLenum);
static void *(*p_glMapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield);
static GLboolean (*p_glUnmapBuffer)(GLenum);
static void (*p_glDispatchCompute)(GLuint, GLuint, GLuint);
static void (*p_glMemoryBarrier)(GLbitfield);
static void (*p_glGenVertexArrays)(GLsizei, GLuint *);
static void (*p_glBindVertexArray)(GLuint);
static void (*p_glEnableVertexAttribArray)(GLuint);
static void (*p_glVertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
static void (*p_glDrawArrays)(GLenum, GLint, GLsizei);
static void (*p_glGenTextures)(GLsizei, GLuint *);
static void (*p_glDeleteTextures)(GLsizei, const GLuint *);
static void (*p_glActiveTexture)(GLenum);
static void (*p_glBindTexture)(GLenum, GLuint);
static void (*p_glTexParameteri)(GLenum, GLenum, GLint);
static void (*p_glTexStorage2D)(GLenum, GLsizei, GLenum, GLsizei, GLsizei);
static void (*p_glTexSubImage2D)(GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *);
static void (*p_glGenFramebuffers)(GLsizei, GLuint *);
static void (*p_glDeleteFramebuffers)(GLsizei, const GLuint *);
static void (*p_glBindFramebuffer)(GLenum, GLuint);
static void (*p_glFramebufferTexture2D)(GLenum, GLenum, GLenum, GLuint, GLint);
static GLenum (*p_glCheckFramebufferStatus)(GLenum);

#define LOAD(lib, fn) do { p_##fn = dlsym(lib, #fn); if (!p_##fn) { printf("MISSING SYM: %s\n", #fn); return 0; } } while (0)

static int load_egl_gles(void) {
    void *egl = dlopen("libEGL.so", RTLD_NOW);
    void *gles = dlopen("libGLESv3.so", RTLD_NOW);
    if (!egl || !gles) {
        printf("dlopen EGL/GLES failed: %s\n", dlerror());
        return 0;
    }
    LOAD(egl, eglGetDisplay);
    LOAD(egl, eglInitialize);
    LOAD(egl, eglBindAPI);
    LOAD(egl, eglChooseConfig);
    LOAD(egl, eglCreatePbufferSurface);
    LOAD(egl, eglCreateContext);
    LOAD(egl, eglMakeCurrent);

    LOAD(gles, glGetString);
    LOAD(gles, glGetError);
    LOAD(gles, glFinish);
    LOAD(gles, glFlush);
    LOAD(gles, glViewport);
    LOAD(gles, glClearColor);
    LOAD(gles, glClearDepthf);
    LOAD(gles, glClear);
    LOAD(gles, glEnable);
    LOAD(gles, glDisable);
    LOAD(gles, glBlendFuncSeparate);
    LOAD(gles, glDepthFunc);
    LOAD(gles, glDepthMask);
    LOAD(gles, glCreateShader);
    LOAD(gles, glShaderSource);
    LOAD(gles, glCompileShader);
    LOAD(gles, glGetShaderiv);
    LOAD(gles, glGetShaderInfoLog);
    LOAD(gles, glDeleteShader);
    LOAD(gles, glCreateProgram);
    LOAD(gles, glAttachShader);
    LOAD(gles, glLinkProgram);
    LOAD(gles, glGetProgramiv);
    LOAD(gles, glGetProgramInfoLog);
    LOAD(gles, glUseProgram);
    LOAD(gles, glGetUniformLocation);
    LOAD(gles, glUniform1ui);
    LOAD(gles, glUniform1i);
    LOAD(gles, glUniform4f);
    LOAD(gles, glUniformMatrix4fv);
    LOAD(gles, glGenBuffers);
    LOAD(gles, glDeleteBuffers);
    LOAD(gles, glBindBuffer);
    LOAD(gles, glBindBufferBase);
    LOAD(gles, glBufferData);
    LOAD(gles, glMapBufferRange);
    LOAD(gles, glUnmapBuffer);
    LOAD(gles, glDispatchCompute);
    LOAD(gles, glMemoryBarrier);
    LOAD(gles, glGenVertexArrays);
    LOAD(gles, glBindVertexArray);
    LOAD(gles, glEnableVertexAttribArray);
    LOAD(gles, glVertexAttribPointer);
    LOAD(gles, glDrawArrays);
    LOAD(gles, glGenTextures);
    LOAD(gles, glDeleteTextures);
    LOAD(gles, glActiveTexture);
    LOAD(gles, glBindTexture);
    LOAD(gles, glTexParameteri);
    LOAD(gles, glTexStorage2D);
    LOAD(gles, glTexSubImage2D);
    LOAD(gles, glGenFramebuffers);
    LOAD(gles, glDeleteFramebuffers);
    LOAD(gles, glBindFramebuffer);
    LOAD(gles, glFramebufferTexture2D);
    LOAD(gles, glCheckFramebufferStatus);
    return 1;
}

static GLuint compile_shader(GLenum type, const char *src) {
    GLuint s = p_glCreateShader(type);
    p_glShaderSource(s, 1, &src, 0);
    p_glCompileShader(s);
    GLint ok = 0;
    p_glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetShaderInfoLog(s, sizeof(log), 0, log);
        printf("SHADER COMPILE FAIL (type=0x%x): %s\n", type, log);
        return 0;
    }
    return s;
}

static GLuint link_compute(const char *src) {
    GLuint cs = compile_shader(GL_COMPUTE_SHADER, src);
    if (!cs) return 0;
    GLuint prog = p_glCreateProgram();
    p_glAttachShader(prog, cs);
    p_glLinkProgram(prog);
    p_glDeleteShader(cs);
    GLint ok = 0;
    p_glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetProgramInfoLog(prog, sizeof(log), 0, log);
        printf("COMPUTE LINK FAIL: %s\n", log);
        return 0;
    }
    return prog;
}

static GLuint link_gfx(const char *vsrc, const char *fsrc) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vsrc);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fsrc);
    if (!vs || !fs) return 0;
    GLuint prog = p_glCreateProgram();
    p_glAttachShader(prog, vs);
    p_glAttachShader(prog, fs);
    p_glLinkProgram(prog);
    p_glDeleteShader(vs);
    p_glDeleteShader(fs);
    GLint ok = 0;
    p_glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        p_glGetProgramInfoLog(prog, sizeof(log), 0, log);
        printf("GFX LINK FAIL: %s\n", log);
        return 0;
    }
    return prog;
}

/* ---- Shaders (1-to-1 mirror of MaliBench.ipa BenchShaders.swift) ---- */
static const char *CS_FP32 =
"#version 320 es\n"
"layout(local_size_x = 256) in;\n"
"layout(std430, binding = 0) buffer OutBuf { vec4 data[]; } outBuf;\n"
"uniform uint uIters;\n"
"uniform vec4 uM1;\n"
"uniform vec4 uK1;\n"
"uniform vec4 uM2;\n"
"uniform vec4 uK2;\n"
"void main() {\n"
"    uint tid = gl_GlobalInvocationID.x;\n"
"    vec4 seed = fract(outBuf.data[tid]) * 0.25;\n"
"    vec4 a = seed + vec4(0.11, 0.12, 0.13, 0.14);\n"
"    vec4 b = seed + vec4(0.15, 0.16, 0.17, 0.18);\n"
"    vec4 c = seed + vec4(0.19, 0.20, 0.21, 0.22);\n"
"    vec4 d = seed + vec4(0.23, 0.24, 0.25, 0.26);\n"
"    vec4 m1 = uM1, k1 = uK1, m2 = uM2, k2 = uK2;\n"
"    for (uint i = 0u; i < uIters; ++i) {\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"    }\n"
"    outBuf.data[tid] = a + b + c + d;\n"
"}\n";

static const char *CS_FP16 =
"#version 320 es\n"
"precision mediump float;\n"
"layout(local_size_x = 256) in;\n"
"layout(std430, binding = 0) buffer OutBuf { highp vec4 data[]; } outBuf;\n"
"uniform highp uint uIters;\n"
"uniform mediump vec4 uM1;\n"
"uniform mediump vec4 uK1;\n"
"uniform mediump vec4 uM2;\n"
"uniform mediump vec4 uK2;\n"
"void main() {\n"
"    highp uint tid = gl_GlobalInvocationID.x;\n"
"    mediump vec4 seed = fract(vec4(outBuf.data[tid])) * 0.25;\n"
"    mediump vec4 a = seed + vec4(0.11, 0.12, 0.13, 0.14);\n"
"    mediump vec4 b = seed + vec4(0.15, 0.16, 0.17, 0.18);\n"
"    mediump vec4 c = seed + vec4(0.19, 0.20, 0.21, 0.22);\n"
"    mediump vec4 d = seed + vec4(0.23, 0.24, 0.25, 0.26);\n"
"    mediump vec4 m1 = uM1, k1 = uK1, m2 = uM2, k2 = uK2;\n"
"    for (highp uint i = 0u; i < uIters; ++i) {\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"        a = fma(a, b, k1); b = fma(b, c, k2); c = fma(c, d, k1); d = fma(d, a, k2);\n"
"        a = fma(a, m1, k2); b = fma(b, m2, k1); c = fma(c, m1, k1); d = fma(d, m2, k2);\n"
"    }\n"
"    outBuf.data[tid] = vec4(a + b + c + d);\n"
"}\n";

static const char *CS_MEMBW =
"#version 320 es\n"
"layout(local_size_x = 256) in;\n"
"layout(std430, binding = 0) readonly buffer SrcBuf { vec4 data[]; } srcBuf;\n"
"layout(std430, binding = 1) writeonly buffer DstBuf { vec4 data[]; } dstBuf;\n"
"void main() {\n"
"    uint base = gl_GlobalInvocationID.x * 4u;\n"
"    vec4 v0 = srcBuf.data[base + 0u];\n"
"    vec4 v1 = srcBuf.data[base + 1u];\n"
"    vec4 v2 = srcBuf.data[base + 2u];\n"
"    vec4 v3 = srcBuf.data[base + 3u];\n"
"    dstBuf.data[base + 0u] = v0;\n"
"    dstBuf.data[base + 1u] = v1;\n"
"    dstBuf.data[base + 2u] = v2;\n"
"    dstBuf.data[base + 3u] = v3;\n"
"}\n";

static const char *VS_QUAD =
"#version 320 es\n"
"uniform vec4 uRect;\n"
"uniform vec4 uTint;\n"
"out vec2 vUV;\n"
"out vec4 vTint;\n"
"void main() {\n"
"    const vec2 corners[6] = vec2[6](\n"
"        vec2(0.0,0.0), vec2(1.0,0.0), vec2(0.0,1.0),\n"
"        vec2(1.0,0.0), vec2(1.0,1.0), vec2(0.0,1.0));\n"
"    vec2 c = corners[gl_VertexID % 6];\n"
"    gl_Position = vec4(uRect.xy + c * uRect.zw, 0.0, 1.0);\n"
"    vUV = c;\n"
"    vTint = uTint;\n"
"}\n";

static const char *FS_TEX_BLEND =
"#version 320 es\n"
"precision mediump float;\n"
"uniform sampler2D uTex0;\n"
"in vec2 vUV;\n"
"in vec4 vTint;\n"
"out vec4 oCol;\n"
"void main() {\n"
"    vec4 c = texture(uTex0, vUV);\n"
"    oCol = vec4(c.rgb * vTint.rgb, vTint.a);\n"
"}\n";

static const char *FS_BLUR9 =
"#version 320 es\n"
"precision mediump float;\n"
"uniform sampler2D uTex0;\n"
"uniform vec4 uParams;\n"
"in vec2 vUV;\n"
"out vec4 oCol;\n"
"void main() {\n"
"    const float w[5] = float[5](0.22702703, 0.19459459, 0.12162162, 0.05405405, 0.01621622);\n"
"    vec2 s = uParams.xy;\n"
"    vec4 acc = texture(uTex0, vUV) * w[0];\n"
"    for (int i = 1; i < 5; ++i) {\n"
"        vec2 off = s * float(i);\n"
"        acc += texture(uTex0, vUV + off) * w[i];\n"
"        acc += texture(uTex0, vUV - off) * w[i];\n"
"    }\n"
"    oCol = vec4(acc.rgb, 1.0);\n"
"}\n";

static const char *FS_FROSTED =
"#version 320 es\n"
"precision mediump float;\n"
"uniform sampler2D uTex0;\n"
"uniform sampler2D uTex1;\n"
"in vec2 vUV;\n"
"in vec4 vTint;\n"
"out vec4 oCol;\n"
"void main() {\n"
"    vec2 p = abs(vUV - 0.5) - vec2(0.46, 0.46);\n"
"    float d = length(max(p, 0.0)) - 0.03;\n"
"    float mask = 1.0 - smoothstep(-0.006, 0.006, d);\n"
"    vec4 bg = texture(uTex0, vUV);\n"
"    vec4 fg = texture(uTex1, vUV);\n"
"    vec3 glass = mix(bg.rgb, fg.rgb, 0.42) + vTint.rgb * 0.12;\n"
"    float rim = smoothstep(0.012, 0.0, abs(d)) * 0.25;\n"
"    oCol = vec4(glass + rim, mask * vTint.a);\n"
"}\n";

static const char *VS_MESH =
"#version 320 es\n"
"layout(location = 0) in vec4 aPos;\n"
"layout(location = 1) in vec4 aNrm;\n"
"uniform mat4 uMVP;\n"
"uniform vec4 uBaseColor;\n"
"out vec3 vNrm;\n"
"out vec3 vCol;\n"
"void main() {\n"
"    gl_Position = uMVP * vec4(aPos.xyz, 1.0);\n"
"    vNrm = aNrm.xyz;\n"
"    vCol = mix(uBaseColor.rgb, vec3(0.25, 0.72, 0.98), aPos.w);\n"
"}\n";

static const char *FS_MESH =
"#version 320 es\n"
"precision mediump float;\n"
"uniform vec4 uLightDir;\n"
"in vec3 vNrm;\n"
"in vec3 vCol;\n"
"out vec4 oCol;\n"
"void main() {\n"
"    vec3 N = normalize(vNrm);\n"
"    vec3 L = normalize(uLightDir.xyz);\n"
"    vec3 V = vec3(0.0, 0.0, 1.0);\n"
"    vec3 H = normalize(L + V);\n"
"    float diff = max(dot(N, L), 0.0);\n"
"    float spec = pow(max(dot(N, H), 0.0), 24.0) * 0.45;\n"
"    oCol = vec4(vCol * (0.18 + 0.82 * diff) + vec3(spec), 1.0);\n"
"}\n";

static GLuint make_checker_tex(int w, int h) {
    uint8_t *px = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            size_t i = ((size_t)y * (size_t)w + (size_t)x) * 4u;
            int chk = ((x >> 5) ^ (y >> 5)) & 1;
            px[i + 0] = (uint8_t)((x * 255) / w);
            px[i + 1] = (uint8_t)((y * 255) / h);
            px[i + 2] = chk ? 64 : 220;
            px[i + 3] = 255;
        }
    }
    GLuint t = 0;
    p_glGenTextures(1, &t);
    p_glBindTexture(GL_TEXTURE_2D, t);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);
    p_glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
    free(px);
    return t;
}

static void make_rt(int w, int h, int with_depth, GLuint *out_fbo, GLuint *out_tex, GLuint *out_depth) {
    GLuint tex = 0, fbo = 0, dep = 0;
    p_glGenTextures(1, &tex);
    p_glBindTexture(GL_TEXTURE_2D, tex);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    p_glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, w, h);

    p_glGenFramebuffers(1, &fbo);
    p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    if (with_depth) {
        p_glGenTextures(1, &dep);
        p_glBindTexture(GL_TEXTURE_2D, dep);
        p_glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT32F, w, h);
        p_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, dep, 0);
    }
    *out_fbo = fbo;
    *out_tex = tex;
    if (out_depth) *out_depth = dep;
}

/* ---- Minimal Vulkan 1.3 Submit Roundtrip & Device Properties Probe ---- */
typedef struct { uint32_t sType; const void *pNext; uint32_t flags; const void *pAppInfo; uint32_t enLayers; const char *const *ppLayers; uint32_t enExts; const char *const *ppExts; } VkInstanceCreateInfo;
typedef struct {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    uint32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t rest[1024];
} VkPhysicalDeviceProperties;
typedef struct { uint32_t sType; const void *pNext; uint32_t flags; uint32_t queueFamilyIndex; uint32_t queueCount; const float *pQueuePriorities; } VkDeviceQueueCreateInfo;
typedef struct { uint32_t sType; const void *pNext; uint32_t flags; uint32_t queueCreateInfoCount; const VkDeviceQueueCreateInfo *pQueueCreateInfos; uint32_t enL; const void *ppL; uint32_t enE; const void *ppE; const void *pFeat; } VkDeviceCreateInfo;
typedef struct { uint32_t sType; const void *pNext; uint32_t flags; uint32_t queueFamilyIndex; } VkCommandPoolCreateInfo;
typedef struct { uint32_t sType; const void *pNext; uint64_t commandPool; uint32_t level; uint32_t commandBufferCount; } VkCommandBufferAllocateInfo;
typedef struct { uint32_t sType; const void *pNext; uint32_t flags; const void *pInh; } VkCommandBufferBeginInfo;
typedef struct { uint32_t sType; const void *pNext; uint32_t waitCnt; const void *pWaits; const void *pStages; uint32_t cbCnt; const void *const *pCBs; uint32_t sigCnt; const void *pSigs; } VkSubmitInfo;

static void probe_vulkan(void) {
    void *vk = dlopen("libvulkan.so", RTLD_NOW);
    if (!vk) { printf("[VK] libvulkan.so unavailable\n"); return; }
    int (*vkCreateInstance)(const VkInstanceCreateInfo *, const void *, void **) = dlsym(vk, "vkCreateInstance");
    int (*vkEnumeratePhysicalDevices)(void *, uint32_t *, void **) = dlsym(vk, "vkEnumeratePhysicalDevices");
    void (*vkGetPhysicalDeviceProperties)(void *, VkPhysicalDeviceProperties *) = dlsym(vk, "vkGetPhysicalDeviceProperties");
    int (*vkCreateDevice)(void *, const VkDeviceCreateInfo *, const void *, void **) = dlsym(vk, "vkCreateDevice");
    void (*vkGetDeviceQueue)(void *, uint32_t, uint32_t, void **) = dlsym(vk, "vkGetDeviceQueue");
    int (*vkCreateCommandPool)(void *, const VkCommandPoolCreateInfo *, const void *, uint64_t *) = dlsym(vk, "vkCreateCommandPool");
    int (*vkAllocateCommandBuffers)(void *, const VkCommandBufferAllocateInfo *, void **) = dlsym(vk, "vkAllocateCommandBuffers");
    int (*vkBeginCommandBuffer)(void *, const VkCommandBufferBeginInfo *) = dlsym(vk, "vkBeginCommandBuffer");
    int (*vkEndCommandBuffer)(void *) = dlsym(vk, "vkEndCommandBuffer");
    int (*vkQueueSubmit)(void *, uint32_t, const VkSubmitInfo *, uint64_t) = dlsym(vk, "vkQueueSubmit");
    int (*vkQueueWaitIdle)(void *) = dlsym(vk, "vkQueueWaitIdle");
    if (!vkCreateInstance || !vkEnumeratePhysicalDevices || !vkGetPhysicalDeviceProperties) return;

    VkInstanceCreateInfo ici; memset(&ici, 0, sizeof(ici)); ici.sType = 1;
    void *inst = 0;
    if (vkCreateInstance(&ici, 0, &inst) != 0 || !inst) { printf("[VK] vkCreateInstance failed\n"); return; }
    uint32_t cnt = 4; void *pdevs[4] = {0};
    if (vkEnumeratePhysicalDevices(inst, &cnt, pdevs) != 0 || cnt == 0) { printf("[VK] no physical device\n"); return; }
    VkPhysicalDeviceProperties props; memset(&props, 0, sizeof(props));
    vkGetPhysicalDeviceProperties(pdevs[0], &props);
    printf("  Vulkan Device             : %s (vendor=0x%x dev=0x%x api=%u.%u.%u drv=0x%x)\n",
           props.deviceName, props.vendorID, props.deviceID,
           (props.apiVersion >> 22) & 0x7f, (props.apiVersion >> 12) & 0x3ff, props.apiVersion & 0xfff,
           props.driverVersion);

    if (vkCreateDevice && vkGetDeviceQueue && vkCreateCommandPool && vkAllocateCommandBuffers &&
        vkBeginCommandBuffer && vkEndCommandBuffer && vkQueueSubmit && vkQueueWaitIdle) {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci; memset(&qci, 0, sizeof(qci));
        qci.sType = 2; qci.queueFamilyIndex = 0; qci.queueCount = 1; qci.pQueuePriorities = &prio;
        VkDeviceCreateInfo dci; memset(&dci, 0, sizeof(dci));
        dci.sType = 3; dci.queueCreateInfoCount = 1; dci.pQueueCreateInfos = &qci;
        void *dev = 0;
        if (vkCreateDevice(pdevs[0], &dci, 0, &dev) == 0 && dev) {
            void *queue = 0; vkGetDeviceQueue(dev, 0, 0, &queue);
            VkCommandPoolCreateInfo cpci; memset(&cpci, 0, sizeof(cpci)); cpci.sType = 39; cpci.queueFamilyIndex = 0;
            uint64_t pool = 0;
            if (vkCreateCommandPool(dev, &cpci, 0, &pool) == 0) {
                VkCommandBufferAllocateInfo cbai; memset(&cbai, 0, sizeof(cbai));
                cbai.sType = 40; cbai.commandPool = pool; cbai.level = 0; cbai.commandBufferCount = 1;
                void *cb = 0;
                if (vkAllocateCommandBuffers(dev, &cbai, &cb) == 0 && cb) {
                    VkCommandBufferBeginInfo cbbi; memset(&cbbi, 0, sizeof(cbbi)); cbbi.sType = 42;
                    vkBeginCommandBuffer(cb, &cbbi);
                    vkEndCommandBuffer(cb);
                    VkSubmitInfo si; memset(&si, 0, sizeof(si)); si.sType = 4; si.cbCnt = 1; si.pCBs = (const void *const *)&cb;
                    for (int w = 0; w < 5; ++w) { vkQueueSubmit(queue, 1, &si, 0); vkQueueWaitIdle(queue); }
                    double t0 = now_sec();
                    for (int i = 0; i < 100; ++i) { vkQueueSubmit(queue, 1, &si, 0); vkQueueWaitIdle(queue); }
                    double dt_us = ((now_sec() - t0) * 1e6) / 100.0;
                    printf("  B6v Vulkan Empty CB RT    : %8.2f us/CB (100x vkQueueSubmit+WaitIdle)\n", dt_us);
                }
            }
        }
    }
}

/* ---- CPU & Memory Bandwidth (Single-Thread) ---- */
static void run_cpu_mem_bench(void) {
    /* 21.6 MiB memcpy (same size as 2944x1840x4 display surface) */
    const size_t sz = 2944u * 1840u * 4u;
    uint8_t *a = (uint8_t *)malloc(sz);
    uint8_t *b = (uint8_t *)malloc(sz);
    memset(a, 0x5a, sz);
    memset(b, 0x00, sz);
    memcpy(b, a, sz);
    double t0 = now_sec();
    for (int i = 0; i < 20; ++i) memcpy(b, a, sz);
    double dt = now_sec() - t0;
    double gbps = ((double)sz * 2.0 * 20.0 / dt) / 1e9;
    printf("  CPU 1T 21.6MiB memcpy     : %8.2f GB/s (%.2f ms/copy, R+W)\n", gbps, (dt * 1000.0) / 20.0);

    /* Single-thread CPU dc cvac on 21.6 MiB: BOTH clean-cache and all-dirty! */
    uintptr_t start = (uintptr_t)b & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)b + sz;
    t0 = now_sec();
    for (int r = 0; r < 10; ++r) {
        b[0] = (uint8_t)r;
        for (uintptr_t p = start; p < end; p += 256u) {
            __asm__ volatile("dc cvac, %0\n\tdc cvac, %1\n\tdc cvac, %2\n\tdc cvac, %3"
                             : : "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u) : "memory");
        }
        __asm__ volatile("dsb sy" : : : "memory");
    }
    dt = now_sec() - t0;
    printf("  CPU 1T 21.6MiB dc cvac(CL): %8.2f ms   (%.2f GB/s clean lines)\n",
           (dt * 1000.0) / 10.0, ((double)sz * 10.0 / dt) / 1e9);

    double dirty_flush = 0.0;
    for (int r = 0; r < 10; ++r) {
        memset(b, (int)(r + 1), sz);
        double tf0 = now_sec();
        for (uintptr_t p = start; p < end; p += 256u) {
            __asm__ volatile("dc cvac, %0\n\tdc cvac, %1\n\tdc cvac, %2\n\tdc cvac, %3"
                             : : "r"(p), "r"(p + 64u), "r"(p + 128u), "r"(p + 192u) : "memory");
        }
        __asm__ volatile("dsb sy" : : : "memory");
        dirty_flush += now_sec() - tf0;
    }
    printf("  CPU 1T 21.6MiB dc cvac(DR): %8.2f ms   (%.2f GB/s all-dirty)\n",
           (dirty_flush * 1000.0) / 10.0, ((double)sz * 10.0 / dirty_flush) / 1e9);

    /* Single-thread FP32 CPU ALU (runtime volatile inputs -> 0 constant folding!) */
    volatile float vm = 0.999999f, vk = 0.000001f;
    volatile uint32_t vn = 50000000u;
    float m = vm, k = vk;
    uint32_t n = vn;
    float x0 = 1.001f, x1 = 1.002f, x2 = 1.003f, x3 = 1.004f;
    t0 = now_sec();
    for (uint32_t i = 0; i < n; ++i) {
        __asm__ volatile(
            "fmadd %s0, %s0, %s4, %s5\n\t"
            "fmadd %s1, %s1, %s4, %s5\n\t"
            "fmadd %s2, %s2, %s4, %s5\n\t"
            "fmadd %s3, %s3, %s4, %s5\n\t"
            : "+w"(x0), "+w"(x1), "+w"(x2), "+w"(x3)
            : "w"(m), "w"(k));
    }
    dt = now_sec() - t0;
    volatile float sink = x0 + x1 + x2 + x3;
    printf("  CPU 1T FP32 400M FLOPs    : %8.2f ms   (%.2f GFLOPS, chk=%.2f)\n",
           dt * 1000.0, 0.4 / dt, (double)sink);
    free(a); free(b);
}

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    printf("===================================================================\n");
    printf("  MaliBench Android — TB375FC Stock Android Baseline (MT6897)\n");
    printf("===================================================================\n");

    print_sysfs_line("CPU0 (A510) max/cur kHz", "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq");
    print_sysfs_line("CPU4 (A715) max/cur kHz", "/sys/devices/system/cpu/cpu4/cpufreq/cpuinfo_max_freq");
    print_sysfs_line("CPU7 (Prime) max/cur kHz", "/sys/devices/system/cpu/cpu7/cpufreq/cpuinfo_max_freq");
    probe_vulkan();
    run_cpu_mem_bench();
    fflush(0);

    if (!load_egl_gles()) return 1;

    EGLDisplay dpy = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (dpy == EGL_NO_DISPLAY || !p_eglInitialize(dpy, &maj, &min)) {
        printf("eglInitialize failed\n"); return 2;
    }
    p_eglBindAPI(EGL_OPENGL_ES_API);
    const EGLint cfgAttr[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
        EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
        EGL_NONE
    };
    EGLConfig cfg = 0; EGLint ncfg = 0;
    if (!p_eglChooseConfig(dpy, cfgAttr, &cfg, 1, &ncfg) || ncfg == 0) {
        printf("eglChooseConfig failed\n"); return 3;
    }
    const EGLint pbAttr[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    EGLSurface surf = p_eglCreatePbufferSurface(dpy, cfg, pbAttr);
    const EGLint ctxAttr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
    EGLContext ctx = p_eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxAttr);
    if (ctx == EGL_NO_CONTEXT || !p_eglMakeCurrent(dpy, surf, surf, ctx)) {
        printf("eglMakeCurrent failed\n"); return 4;
    }

    printf("  GL_VENDOR                 : %s\n", p_glGetString(GL_VENDOR));
    printf("  GL_RENDERER               : %s\n", p_glGetString(GL_RENDERER));
    printf("  GL_VERSION                : %s\n", p_glGetString(GL_VERSION));
    printf("-------------------------------------------------------------------\n");
    fflush(0);

    /* B9: Compile all 8 shaders */
    double tComp0 = now_sec();
    GLuint pFP32 = link_compute(CS_FP32);
    GLuint pFP16 = link_compute(CS_FP16);
    GLuint pMem  = link_compute(CS_MEMBW);
    GLuint pBlend = link_gfx(VS_QUAD, FS_TEX_BLEND);
    GLuint pBlur  = link_gfx(VS_QUAD, FS_BLUR9);
    GLuint pGlass = link_gfx(VS_QUAD, FS_FROSTED);
    GLuint pMesh  = link_gfx(VS_MESH, FS_MESH);
    double compileMs = (now_sec() - tComp0) * 1000.0;
    if (!pFP32 || !pFP16 || !pMem || !pBlend || !pBlur || !pGlass || !pMesh) {
        printf("Shader build failed!\n"); return 5;
    }

    GLuint emptyVao = 0;
    p_glGenVertexArrays(1, &emptyVao);
    p_glBindVertexArray(emptyVao);

    /* ---- B1: FP32 Compute Peak (runtime uniforms -> zero constant folding) ---- */
    {
        const uint32_t threads = 262144u, iters = 128u, dispatches = 8u;
        float *seed = (float *)malloc((size_t)threads * 16u);
        for (uint32_t i = 0; i < threads * 4u; ++i) seed[i] = 0.5f + (float)(i & 1023u) * 0.0001f;
        GLuint ssbo = 0; p_glGenBuffers(1, &ssbo);
        p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(threads * 16u), seed, GL_DYNAMIC_COPY);
        free(seed);
        p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
        p_glUseProgram(pFP32);
        GLint uIt = p_glGetUniformLocation(pFP32, "uIters");
        p_glUniform4f(p_glGetUniformLocation(pFP32, "uM1"), 0.491f, 0.493f, 0.495f, 0.497f);
        p_glUniform4f(p_glGetUniformLocation(pFP32, "uK1"), 0.13f, 0.17f, 0.19f, 0.23f);
        p_glUniform4f(p_glGetUniformLocation(pFP32, "uM2"), 0.489f, 0.487f, 0.483f, 0.479f);
        p_glUniform4f(p_glGetUniformLocation(pFP32, "uK2"), 0.29f, 0.31f, 0.37f, 0.41f);
        /* Warmup (~300ms to ramp dynamic DVFS to peak OPP) */
        p_glUniform1ui(uIt, 64u);
        for (int w = 0; w < 6; ++w) { p_glDispatchCompute(threads / 256u, 1, 1); p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); }
        p_glFinish();

        double t0 = now_sec();
        p_glUniform1ui(uIt, iters);
        for (uint32_t d = 0; d < dispatches; ++d) {
            p_glDispatchCompute(threads / 256u, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
        p_glFinish();
        double dt = now_sec() - t0;
        float *m = (float *)p_glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, 16, GL_MAP_READ_BIT);
        float chk = m ? m[0] : 0.0f;
        if (m) p_glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        double totalFlops = (double)threads * (double)iters * 512.0 * (double)dispatches;
        printf("  B1  FP32 Compute Peak     : %8.2f GFLOPS   (%.1f ms, chk=%.2f)\n",
               (totalFlops / dt) / 1e9, dt * 1000.0, (double)chk);
        p_glDeleteBuffers(1, &ssbo);
        fflush(0);
    }

    /* ---- B2: FP16 Compute Peak (runtime uniforms -> zero constant folding) ---- */
    {
        const uint32_t threads = 262144u, iters = 128u, dispatches = 8u;
        float *seed = (float *)malloc((size_t)threads * 16u);
        for (uint32_t i = 0; i < threads * 4u; ++i) seed[i] = 0.5f + (float)(i & 255u) * 0.001f;
        GLuint ssbo = 0; p_glGenBuffers(1, &ssbo);
        p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, ssbo);
        p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)(threads * 16u), seed, GL_DYNAMIC_COPY);
        free(seed);
        p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, ssbo);
        p_glUseProgram(pFP16);
        GLint uIt = p_glGetUniformLocation(pFP16, "uIters");
        p_glUniform4f(p_glGetUniformLocation(pFP16, "uM1"), 0.496f, 0.495f, 0.494f, 0.493f);
        p_glUniform4f(p_glGetUniformLocation(pFP16, "uK1"), 0.14f, 0.15f, 0.16f, 0.17f);
        p_glUniform4f(p_glGetUniformLocation(pFP16, "uM2"), 0.492f, 0.491f, 0.490f, 0.489f);
        p_glUniform4f(p_glGetUniformLocation(pFP16, "uK2"), 0.18f, 0.19f, 0.20f, 0.21f);
        p_glUniform1ui(uIt, 64u);
        for (int w = 0; w < 6; ++w) { p_glDispatchCompute(threads / 256u, 1, 1); p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT); }
        p_glFinish();

        double t0 = now_sec();
        p_glUniform1ui(uIt, iters);
        for (uint32_t d = 0; d < dispatches; ++d) {
            p_glDispatchCompute(threads / 256u, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
        p_glFinish();
        double dt = now_sec() - t0;
        float *m = (float *)p_glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, 16, GL_MAP_READ_BIT);
        float chk = m ? m[0] : 0.0f;
        if (m) p_glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
        double totalFlops = (double)threads * (double)iters * 512.0 * (double)dispatches;
        printf("  B2  FP16 Compute Peak     : %8.2f GFLOPS   (%.1f ms, chk=%.2f)\n",
               (totalFlops / dt) / 1e9, dt * 1000.0, (double)chk);
        p_glDeleteBuffers(1, &ssbo);
        fflush(0);
    }

    /* ---- B3: GPU Global Memory Bandwidth (32 MiB x 2, 16 dispatches = 1 GiB) ---- */
    {
        const size_t bufBytes = 64u * 1024u * 1024u;
        const uint32_t threads = (uint32_t)(bufBytes / 64u);
        const uint32_t dispatches = 8u;
        GLuint bufs[2] = {0, 0}; p_glGenBuffers(2, bufs);
        for (int i = 0; i < 2; ++i) {
            p_glBindBuffer(GL_SHADER_STORAGE_BUFFER, bufs[i]);
            p_glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)bufBytes, 0, GL_DYNAMIC_COPY);
        }
        uint32_t *sm = (uint32_t *)p_glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, 64, GL_MAP_WRITE_BIT);
        if (sm) { sm[0] = 0x3f800000u; p_glUnmapBuffer(GL_SHADER_STORAGE_BUFFER); }

        p_glUseProgram(pMem);
        p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufs[0]);
        p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufs[1]);
        p_glDispatchCompute(threads / 256u, 1, 1);
        p_glFinish();

        double t0 = now_sec();
        for (uint32_t i = 0; i < dispatches; ++i) {
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, bufs[i & 1u]);
            p_glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, bufs[(i + 1u) & 1u]);
            p_glDispatchCompute(threads / 256u, 1, 1);
            p_glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
        p_glFinish();
        double dt = now_sec() - t0;
        double gbps = ((double)bufBytes * 2.0 * (double)dispatches / dt) / 1e9;
        printf("  B3  GPU Memory Bandwidth  : %8.2f GB/s     (1024 MiB in %.1f ms)\n", gbps, dt * 1000.0);
        p_glDeleteBuffers(2, bufs);
        fflush(0);
    }

    GLuint texWall = make_checker_tex(1024, 1024);
    GLuint texWin  = make_checker_tex(1024, 768);

    /* ---- B4: 2944x1840 Alpha-Blend Fillrate (16 layers x 6 passes) ---- */
    {
        const int W = 2944, H = 1840, layers = 16, passes = 6;
        GLuint fbo = 0, tex = 0;
        make_rt(W, H, 0, &fbo, &tex, 0);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        p_glViewport(0, 0, W, H);
        p_glDisable(GL_DEPTH_TEST);
        p_glEnable(GL_BLEND);
        p_glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        p_glUseProgram(pBlend);
        p_glActiveTexture(GL_TEXTURE0);
        p_glBindTexture(GL_TEXTURE_2D, texWall);
        p_glUniform1i(p_glGetUniformLocation(pBlend, "uTex0"), 0);
        GLint uRect = p_glGetUniformLocation(pBlend, "uRect");
        GLint uTint = p_glGetUniformLocation(pBlend, "uTint");

        p_glClear(GL_COLOR_BUFFER_BIT);
        p_glUniform4f(uRect, -1, -1, 2, 2); p_glUniform4f(uTint, 0.95f, 0.92f, 1.0f, 0.45f);
        p_glDrawArrays(GL_TRIANGLES, 0, 6);
        p_glFinish();

        double t0 = now_sec();
        for (int p = 0; p < passes; ++p) {
            if (p == 0) p_glClear(GL_COLOR_BUFFER_BIT);
            for (int l = 0; l < layers; ++l) {
                p_glUniform4f(uTint, 0.85f + 0.01f * (float)l, 0.92f, 1.0f, 0.45f);
                p_glDrawArrays(GL_TRIANGLES, 0, 6);
            }
        }
        p_glFinish();
        double dt = now_sec() - t0;
        double gpix = ((double)W * (double)H * (double)(layers * passes) / dt) / 1e9;
        printf("  B4  Fillrate 2944x1840    : %8.2f GPix/s   (%.2f ms/pass, %.1f ms total)\n",
               gpix, (dt * 1000.0) / passes, dt * 1000.0);
        p_glDeleteFramebuffers(1, &fbo); p_glDeleteTextures(1, &tex);
        fflush(0);
    }

    /* ---- B5: Stage Manager 13-Pass Glass Blur Compositor Replica ---- */
    {
        const int W = 2944, H = 1840, BW = 736, BH = 460, frames = 20;
        GLuint fboA = 0, texA = 0, fboB = 0, texB = 0, fboFin = 0, texFin = 0;
        make_rt(BW, BH, 0, &fboA, &texA, 0);
        make_rt(BW, BH, 0, &fboB, &texB, 0);
        make_rt(W, H, 0, &fboFin, &texFin, 0);

        GLint bRect = p_glGetUniformLocation(pBlend, "uRect");
        GLint bTint = p_glGetUniformLocation(pBlend, "uTint");
        GLint bTex0 = p_glGetUniformLocation(pBlend, "uTex0");
        GLint blRect = p_glGetUniformLocation(pBlur, "uRect");
        GLint blPar  = p_glGetUniformLocation(pBlur, "uParams");
        GLint blTex0 = p_glGetUniformLocation(pBlur, "uTex0");
        GLint gRect = p_glGetUniformLocation(pGlass, "uRect");
        GLint gTint = p_glGetUniformLocation(pGlass, "uTint");
        GLint gTex0 = p_glGetUniformLocation(pGlass, "uTex0");
        GLint gTex1 = p_glGetUniformLocation(pGlass, "uTex1");

        const float rects[8][4] = {
            {-1.0f, -1.0f, 2.0f, 2.0f},
            {-0.55f, -0.68f, 1.05f, 1.42f},
            {-0.10f, -0.58f, 1.02f, 1.32f},
            {-0.96f,  0.42f, 0.30f, 0.34f},
            {-0.96f,  0.02f, 0.30f, 0.34f},
            {-0.96f, -0.38f, 0.30f, 0.34f},
            {-0.96f, -0.78f, 0.30f, 0.34f},
            {-0.62f, -0.97f, 1.24f, 0.16f},
        };

        double cpuSum = 0.0, totSum = 0.0;
        for (int f = -2; f < frames; ++f) {
            double t0 = now_sec();
            p_glDisable(GL_BLEND);
            p_glBindFramebuffer(GL_FRAMEBUFFER, fboA); p_glViewport(0, 0, BW, BH);
            p_glUseProgram(pBlend); p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, texWall);
            p_glUniform1i(bTex0, 0); p_glUniform4f(bRect, -1, -1, 2, 2); p_glUniform4f(bTint, 1, 1, 1, 1);
            p_glDrawArrays(GL_TRIANGLES, 0, 6);

            p_glUseProgram(pBlur); p_glUniform1i(blTex0, 0); p_glUniform4f(blRect, -1, -1, 2, 2);
            for (int b = 0; b < 2; ++b) {
                p_glBindFramebuffer(GL_FRAMEBUFFER, fboB);
                p_glBindTexture(GL_TEXTURE_2D, texA);
                p_glUniform4f(blPar, 1.5f / (float)BW, 0, 0, 0);
                p_glDrawArrays(GL_TRIANGLES, 0, 6);
                p_glBindFramebuffer(GL_FRAMEBUFFER, fboA);
                p_glBindTexture(GL_TEXTURE_2D, texB);
                p_glUniform4f(blPar, 0, 1.5f / (float)BH, 0, 0);
                p_glDrawArrays(GL_TRIANGLES, 0, 6);
            }

            p_glBindFramebuffer(GL_FRAMEBUFFER, fboFin); p_glViewport(0, 0, W, H);
            p_glUseProgram(pBlend); p_glBindTexture(GL_TEXTURE_2D, texWall);
            p_glUniform4f(bRect, -1, -1, 2, 2); p_glUniform4f(bTint, 1, 1, 1, 1);
            p_glDrawArrays(GL_TRIANGLES, 0, 6);

            p_glEnable(GL_BLEND);
            p_glUseProgram(pGlass);
            p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, texA); p_glUniform1i(gTex0, 0);
            p_glActiveTexture(GL_TEXTURE1); p_glBindTexture(GL_TEXTURE_2D, texWin); p_glUniform1i(gTex1, 1);
            float dx = (float)((f + 2) % 10) * 0.004f;
            for (int r = 1; r < 8; ++r) {
                p_glUniform4f(gRect, rects[r][0] + (r == 2 ? dx : 0.0f), rects[r][1], rects[r][2], rects[r][3]);
                p_glUniform4f(gTint, 0.9f, 0.94f, 1.0f, 0.92f);
                p_glDrawArrays(GL_TRIANGLES, 0, 6);
            }
            double tEnc = (now_sec() - t0) * 1000.0;
            p_glFinish();
            double tTot = (now_sec() - t0) * 1000.0;
            if (f >= 0) { cpuSum += tEnc; totSum += tTot; }
        }
        double avgTot = totSum / frames, avgCpu = cpuSum / frames;
        printf("  B5  StageMgr 13-Pass      : %8.2f ms/frame (CPU=%.2f + GPU=%.2f ms, %.0f FPS eq)\n",
               avgTot, avgCpu, avgTot - avgCpu, 1000.0 / avgTot);
        p_glDeleteFramebuffers(1, &fboA); p_glDeleteTextures(1, &texA);
        p_glDeleteFramebuffers(1, &fboB); p_glDeleteTextures(1, &texB);
        p_glDeleteFramebuffers(1, &fboFin); p_glDeleteTextures(1, &texFin);
        fflush(0);
    }

    /* ---- B6a & B6b: Draw Call Encode (500x) & Sync Submit Roundtrip (50x) ---- */
    {
        GLuint fbo = 0, tex = 0; make_rt(256, 256, 0, &fbo, &tex, 0);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo); p_glViewport(0, 0, 256, 256);
        p_glDisable(GL_BLEND); p_glUseProgram(pBlend);
        p_glActiveTexture(GL_TEXTURE0); p_glBindTexture(GL_TEXTURE_2D, texWall);
        p_glUniform1i(p_glGetUniformLocation(pBlend, "uTex0"), 0);
        GLint uRect = p_glGetUniformLocation(pBlend, "uRect");
        GLint uTint = p_glGetUniformLocation(pBlend, "uTint");
        p_glUniform4f(uTint, 1, 1, 1, 1);

        double encSum = 0, totSum = 0;
        for (int run = 0; run < 10; ++run) {
            double t0 = now_sec();
            p_glClear(GL_COLOR_BUFFER_BIT);
            for (int d = 0; d < 500; ++d) {
                float x = (float)(d % 25) * 0.08f - 1.0f;
                float y = (float)(d / 25) * 0.08f - 1.0f;
                p_glUniform4f(uRect, x, y, 0.06f, 0.06f);
                p_glDrawArrays(GL_TRIANGLES, 0, 6);
            }
            double tEnc = (now_sec() - t0) * 1000.0;
            p_glFinish();
            double tTot = (now_sec() - t0) * 1000.0;
            encSum += tEnc; totSum += tTot;
        }
        printf("  B6a Draw Call Encode 500x : %8.2f us/draw  (CPU=%.2f ms, Total=%.2f ms)\n",
               (encSum / 10.0) * 1000.0 / 500.0, encSum / 10.0, totSum / 10.0);

        double tB0 = now_sec();
        for (int i = 0; i < 50; ++i) {
            p_glClear(GL_COLOR_BUFFER_BIT);
            p_glUniform4f(uRect, -0.1f, -0.1f, 0.2f, 0.2f);
            p_glDrawArrays(GL_TRIANGLES, 0, 6);
            p_glFinish();
        }
        double usPerCB = ((now_sec() - tB0) * 1e6) / 50.0;
        printf("  B6b GL Finish Roundtrip   : %8.2f us/CB    (50x tiny draw+glFinish)\n", usPerCB);
        p_glDeleteFramebuffers(1, &fbo); p_glDeleteTextures(1, &tex);
        fflush(0);
    }

    /* ---- B8: 3D Lit Mesh (65,536 Tris + Depth32F @ 2944x1840) ---- */
    {
        const int W = 2944, H = 1840, nu = 128, nv = 256, frames = 20;
        const int vcnt = nu * nv * 6;
        float *vb = (float *)malloc((size_t)vcnt * 8u * sizeof(float));
        int idx = 0;
        const float PI2 = 6.283185307f;
        for (int i = 0; i < nu; ++i) {
            for (int j = 0; j < nv; ++j) {
                int ii[6] = {i, i+1, i+1, i, i+1, i};
                int jj[6] = {j, j,   j+1, j, j+1, j+1};
                for (int k = 0; k < 6; ++k) {
                    float u = (float)ii[k] / (float)nu * PI2;
                    float v = (float)jj[k] / (float)nv * PI2;
                    float R = 0.65f, r = 0.25f + 0.04f * sinf(v * 6.0f);
                    float cu = cosf(u), su = sinf(u), cv = cosf(v), sv = sinf(v);
                    vb[idx++] = (R + r * cv) * cu;
                    vb[idx++] = (R + r * cv) * su;
                    vb[idx++] = r * sv;
                    vb[idx++] = (float)ii[k] / (float)nu;
                    vb[idx++] = cv * cu;
                    vb[idx++] = cv * su;
                    vb[idx++] = sv;
                    vb[idx++] = 0.0f;
                }
            }
        }
        GLuint vao = 0, vbo = 0;
        p_glGenVertexArrays(1, &vao); p_glBindVertexArray(vao);
        p_glGenBuffers(1, &vbo); p_glBindBuffer(GL_ARRAY_BUFFER, vbo);
        p_glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)vcnt * 32u), vb, GL_STATIC_DRAW);
        free(vb);
        p_glEnableVertexAttribArray(0); p_glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, 32, (const void *)0);
        p_glEnableVertexAttribArray(1); p_glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 32, (const void *)16);

        GLuint fbo = 0, col = 0, dep = 0;
        make_rt(W, H, 1, &fbo, &col, &dep);
        p_glBindFramebuffer(GL_FRAMEBUFFER, fbo); p_glViewport(0, 0, W, H);
        p_glDisable(GL_BLEND); p_glEnable(GL_DEPTH_TEST); p_glDepthFunc(GL_LESS); p_glDepthMask(GL_TRUE);
        p_glUseProgram(pMesh);
        GLint uMVP = p_glGetUniformLocation(pMesh, "uMVP");
        GLint uCol = p_glGetUniformLocation(pMesh, "uBaseColor");
        GLint uLgt = p_glGetUniformLocation(pMesh, "uLightDir");
        p_glUniform4f(uCol, 0.95f, 0.42f, 0.25f, 1.0f);
        p_glUniform4f(uLgt, 0.4f, 0.7f, 0.9f, 0.0f);
        float aspect = (float)W / (float)H;

        double totSum = 0, cpuSum = 0;
        for (int f = -2; f < frames; ++f) {
            float ang = (float)(f + 2) * 0.12f;
            float ca = cosf(ang), sa = sinf(ang), cb = cosf(ang * 0.7f), sb = sinf(ang * 0.7f);
            float sx = 0.8f / aspect, sy = 0.8f, sz = 0.3f;
            float m[16] = {
                sx * ca,            sy * (sb * sa),  sz * (cb * sa),  0.0f,
                0.0f,               sy * cb,         sz * (-sb),      0.0f,
                sx * (-sa),         sy * (sb * ca),  sz * (cb * ca),  0.0f,
                0.0f,               0.0f,            0.5f,            1.0f
            };
            double t0 = now_sec();
            p_glClearColor(0.05f, 0.06f, 0.08f, 1.0f); p_glClearDepthf(1.0f);
            p_glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            p_glUniformMatrix4fv(uMVP, 1, GL_FALSE, m);
            p_glDrawArrays(GL_TRIANGLES, 0, vcnt);
            double tEnc = (now_sec() - t0) * 1000.0;
            p_glFinish();
            double tTot = (now_sec() - t0) * 1000.0;
            if (f >= 0) { cpuSum += tEnc; totSum += tTot; }
        }
        double avgTot = totSum / frames;
        double fps = 1000.0 / avgTot;
        printf("  B8  3D Lit Mesh 65K Tris  : %8.2f FPS      (%.2f ms/f, %.1f MTris/s, CPU=%.2f ms)\n",
               fps, avgTot, ((double)(vcnt / 3) * fps) / 1e6, cpuSum / frames);
        p_glDeleteFramebuffers(1, &fbo); p_glDeleteTextures(1, &col); p_glDeleteTextures(1, &dep);
        p_glDeleteBuffers(1, &vbo);
        fflush(0);
    }

    printf("  B9  Shader Compile (8x)   : %8.2f ms       (Arm Mali GLSL->Valhall)\n", compileMs);
    printf("===================================================================\n");
    fflush(0);
    return 0;
}
