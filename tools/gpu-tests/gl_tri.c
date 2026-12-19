// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// gl_tri.c - headless desktop-GL draw on the NVIDIA EGL device with a per-pixel check.
//
// Opens the NVIDIA EGL device display without a window system (EGL_EXT_device
// enumeration, surfaceless OpenGL 4.5 core context), renders into a 640x480
// RGBA8 + depth framebuffer object with shaders, a vertex buffer and the depth
// test, and reads every frame back. Each frame draws a small green triangle
// near the viewer first and a red triangle covering the whole target behind
// it; the depth test must keep the green triangle on top. A uniform scales
// the colour (0.25 .. 1.0 in four steps), so every frame expects new values.
// Every pixel must be green (1/8 of the target, +-600 pixels) or red at the
// expected intensity; the blue clear colour or anything else fails the frame.
//
// Usage: gl_tri [-n FRAMES] [-o FILE.ppm] [-v] [-B FILE]
//   -n FRAMES  frames to draw and check (default 30)
//   -o FILE    write the last frame as a binary PPM
//   -v         per-frame detail and the GL strings on stderr
//   -B FILE    benchmark output ("-" = stdout); this test has no numbers
//   -h         this help
//
// CHECK names:
//   nvidia-renderer       GL_RENDERER names NVIDIA (no software fallback)
//   shader-build          both shaders compiled and the program linked
//   framebuffer-complete  the colour + depth FBO is complete
//   gl-errors             no GL error while drawing and reading back
//   frame-pixels          every frame had the expected pixels
//
// SKIP when there is no EGL device, no NVIDIA EGL display.
// Build: cc -std=gnu11 -O2 -o gl_tri gl_tri.c -lEGL -lGL

#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gpu_test.h"

#define TRI_WIDTH 640
#define TRI_HEIGHT 480
#define TRI_PIXELS (TRI_WIDTH * TRI_HEIGHT)
#define TRI_GREEN_PIXELS (TRI_PIXELS / 8)
#define TRI_GREEN_TOLERANCE 600
#define TRI_DEFAULT_FRAMES 30
#define TRI_MAX_EGL_DEVICES 8
#define TRI_VERBOSE_FRAMES 4
#define TRI_POISON_BYTE 0x5a
#define TRI_LOG_BYTES 512

static const char vertex_source[] = "#version 450\n"
                                    "layout(location = 0) in vec3 a;\n"
                                    "layout(location = 1) in vec3 c;\n"
                                    "out vec3 k;\n"
                                    "void main() {\n"
                                    "    k = c;\n"
                                    "    gl_Position = vec4(a, 1);\n"
                                    "}\n";

static const char fragment_source[] = "#version 450\n"
                                      "in vec3 k;\n"
                                      "uniform float s;\n"
                                      "out vec4 o;\n"
                                      "void main() {\n"
                                      "    o = vec4(k * s, 1);\n"
                                      "}\n";

// x, y, z, r, g, b: green near triangle in the middle (drawn first), then a
// red far triangle that covers the whole target.
static const float vertices[] = {
    -0.5f, -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, //
    0.5f,  -0.5f, -0.5f, 0.0f, 1.0f, 0.0f, //
    0.0f,  0.5f,  -0.5f, 0.0f, 1.0f, 0.0f, //
    -1.0f, -1.0f, 0.5f,  1.0f, 0.0f, 0.0f, //
    3.0f,  -1.0f, 0.5f,  1.0f, 0.0f, 0.0f, //
    -1.0f, 3.0f,  0.5f,  1.0f, 0.0f, 0.0f, //
};

struct options {
    unsigned int frames;
    const char *ppm_path;
    int verbose;
    const char *bench;
};

struct egl_state {
    EGLDisplay display;
    EGLContext context;
};

struct gl_objects {
    GLuint fbo;
    GLuint renderbuffers[2];
    GLuint program;
    GLuint vao;
    GLuint vbo;
};

struct pixel_counts {
    long green;
    long red;
    long other;
};

static void usage(FILE *f) {
    fprintf(f, "usage: gl_tri [-n FRAMES] [-o FILE.ppm] [-v] [-B FILE]\n"
               "  -n FRAMES  frames to draw and check (default 30)\n"
               "  -o FILE    write the last frame as a binary PPM\n"
               "  -v         per-frame detail on stderr\n"
               "  -B FILE    benchmark output (\"-\" = stdout)\n");
}

static int parse_options(int argc, char **argv, struct options *o) {
    int c;

    o->frames = TRI_DEFAULT_FRAMES;
    o->ppm_path = NULL;
    o->verbose = 0;
    o->bench = NULL;
    while ((c = getopt(argc, argv, "n:o:vB:h")) != -1) {
        char *end = NULL;
        unsigned long v;

        switch (c) {
        case 'n':
            v = strtoul(optarg, &end, 0);
            if (end == optarg || *end != '\0' || v == 0 || v > UINT32_MAX) {
                fprintf(stderr, "error: bad frame count '%s'\n", optarg);
                return -1;
            }
            o->frames = (unsigned int)v;
            break;
        case 'o':
            o->ppm_path = optarg;
            break;
        case 'v':
            o->verbose = 1;
            break;
        case 'B':
            o->bench = optarg;
            break;
        case 'h':
            usage(stdout);
            return 1;
        default:
            usage(stderr);
            return -1;
        }
    }
    if (optind != argc) {
        usage(stderr);
        return -1;
    }
    return 0;
}

static void egl_close(struct egl_state *e) {
    if (e->display != EGL_NO_DISPLAY) {
        eglMakeCurrent(e->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        if (e->context != EGL_NO_CONTEXT) {
            eglDestroyContext(e->display, e->context);
        }
        eglTerminate(e->display);
    }
    eglReleaseThread();
    e->display = EGL_NO_DISPLAY;
    e->context = EGL_NO_CONTEXT;
}

// Initialises the first EGL device display whose vendor is NVIDIA.
// Returns 0, or GT_EXIT_SKIP after printing the SKIP line.
static int egl_find_nvidia(struct egl_state *e) {
    PFNEGLQUERYDEVICESEXTPROC query_devices =
        (PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress("eglQueryDevicesEXT");
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display =
        (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDeviceEXT devices[TRI_MAX_EGL_DEVICES];
    EGLint count = 0;

    if (query_devices == NULL || get_display == NULL) {
        return gt_skip("EGL has no device enumeration (EGL_EXT_device_enumeration)");
    }
    if (!query_devices(TRI_MAX_EGL_DEVICES, devices, &count) || count == 0) {
        return gt_skip("no EGL device");
    }
    for (EGLint i = 0; i < count; i++) {
        EGLDisplay d = get_display(EGL_PLATFORM_DEVICE_EXT, devices[i], NULL);
        EGLint major;
        EGLint minor;

        if (d == EGL_NO_DISPLAY || !eglInitialize(d, &major, &minor)) {
            continue;
        }
        const char *vendor = eglQueryString(d, EGL_VENDOR);
        if (vendor != NULL && strstr(vendor, "NVIDIA") != NULL) {
            e->display = d;
            return 0;
        }
        eglTerminate(d);
    }
    return gt_skip("no NVIDIA EGL display");
}

// Surfaceless desktop-GL core context of the given version on the NVIDIA EGL
// device. Returns 0, -1 or GT_EXIT_SKIP. On failure everything is released.
static int egl_open(struct egl_state *e, EGLint major, EGLint minor) {
    const EGLint config_attribs[] = {
        EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE,
    };
    const EGLint context_attribs[] = {
        EGL_CONTEXT_MAJOR_VERSION,
        major,
        EGL_CONTEXT_MINOR_VERSION,
        minor,
        EGL_CONTEXT_OPENGL_PROFILE_MASK,
        EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT,
        EGL_NONE,
    };
    EGLConfig config;
    EGLint configs = 0;

    e->display = EGL_NO_DISPLAY;
    e->context = EGL_NO_CONTEXT;
    int rc = egl_find_nvidia(e);
    if (rc != 0) {
        egl_close(e);
        return rc;
    }
    if (!eglBindAPI(EGL_OPENGL_API)) {
        fprintf(stderr, "error: eglBindAPI(EGL_OPENGL_API) failed: 0x%x\n", eglGetError());
        goto fail;
    }
    if (!eglChooseConfig(e->display, config_attribs, &config, 1, &configs) || configs == 0) {
        fprintf(stderr, "error: no EGL config for desktop GL\n");
        goto fail;
    }
    e->context = eglCreateContext(e->display, config, EGL_NO_CONTEXT, context_attribs);
    if (e->context == EGL_NO_CONTEXT) {
        fprintf(stderr, "error: no GL %d.%d core context: 0x%x\n", major, minor, eglGetError());
        goto fail;
    }
    if (!eglMakeCurrent(e->display, EGL_NO_SURFACE, EGL_NO_SURFACE, e->context)) {
        fprintf(stderr, "error: eglMakeCurrent failed: 0x%x\n", eglGetError());
        goto fail;
    }
    return 0;
fail:
    egl_close(e);
    return -1;
}

static void gl_objects_delete(struct gl_objects *g) {
    if (g->vbo != 0) {
        glDeleteBuffers(1, &g->vbo);
    }
    if (g->vao != 0) {
        glDeleteVertexArrays(1, &g->vao);
    }
    if (g->program != 0) {
        glDeleteProgram(g->program);
    }
    if (g->fbo != 0) {
        glDeleteFramebuffers(1, &g->fbo);
    }
    if (g->renderbuffers[0] != 0) {
        glDeleteRenderbuffers(2, g->renderbuffers);
    }
    memset(g, 0, sizeof(*g));
}

// RGBA8 colour + 24-bit depth framebuffer of TRI_WIDTH x TRI_HEIGHT.
static int make_framebuffer(struct gl_objects *g) {
    glGenFramebuffers(1, &g->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glGenRenderbuffers(2, g->renderbuffers);
    glBindRenderbuffer(GL_RENDERBUFFER, g->renderbuffers[0]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, TRI_WIDTH, TRI_HEIGHT);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
                              g->renderbuffers[0]);
    glBindRenderbuffer(GL_RENDERBUFFER, g->renderbuffers[1]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, TRI_WIDTH, TRI_HEIGHT);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                              g->renderbuffers[1]);
    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    int complete = status == GL_FRAMEBUFFER_COMPLETE;

    gt_check("framebuffer-complete", complete, "status=0x%x", status);
    return complete ? 0 : -1;
}

// Compiles one shader; logs the compiler output on failure and returns 0.
static GLuint compile_shader(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    GLint ok = GL_FALSE;

    if (shader == 0) {
        return 0;
    }
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[TRI_LOG_BYTES];

        glGetShaderInfoLog(shader, sizeof(log), NULL, log);
        fprintf(stderr, "shader: %s\n", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static int make_program(struct gl_objects *g) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vertex_source);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fragment_source);
    GLint linked = GL_FALSE;

    if (vs != 0 && fs != 0) {
        g->program = glCreateProgram();
    }
    if (g->program != 0) {
        glAttachShader(g->program, vs);
        glAttachShader(g->program, fs);
        glLinkProgram(g->program);
        glGetProgramiv(g->program, GL_LINK_STATUS, &linked);
    }
    if (vs != 0) {
        glDeleteShader(vs);
    }
    if (fs != 0) {
        glDeleteShader(fs);
    }
    if (!gt_check("shader-build", linked == GL_TRUE, "vs=%s fs=%s", vs != 0 ? "ok" : "fail",
                  fs != 0 ? "ok" : "fail")) {
        return -1;
    }
    glUseProgram(g->program);
    return 0;
}

static void make_geometry(struct gl_objects *g) {
    const GLsizei stride = 6 * sizeof(float);

    glGenVertexArrays(1, &g->vao);
    glBindVertexArray(g->vao);
    glGenBuffers(1, &g->vbo);
    glBindBuffer(GL_ARRAY_BUFFER, g->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, (const void *)0);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, stride, (const void *)(3 * sizeof(float)));
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
}

static int near_value(int actual, int expected) {
    return abs(actual - expected) < 2;
}

// Classifies RGBA pixels as green or red at intensity level, or other.
static void count_pixels(const unsigned char *px, int level, struct pixel_counts *c) {
    memset(c, 0, sizeof(*c));
    for (long i = 0; i < TRI_PIXELS; i++) {
        const unsigned char *p = px + i * 4;

        if (near_value(p[1], level) && p[0] == 0 && p[2] == 0) {
            c->green++;
        } else if (near_value(p[0], level) && p[1] == 0 && p[2] == 0) {
            c->red++;
        } else {
            c->other++;
        }
    }
}

// Draws frame i and reads it into px. Returns the GL error (GL_NO_ERROR = 0).
static GLenum draw_frame(GLint scale_location, unsigned int i, unsigned char *px, int *level) {
    float scale = 0.25f + 0.75f * (float)(i % 4) / 3.0f;

    *level = (int)(scale * 255.0f + 0.5f);
    glClearColor(0.0f, 0.0f, 1.0f, 1.0f);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUniform1f(scale_location, scale);
    glDrawArrays(GL_TRIANGLES, 0, 6);
    memset(px, TRI_POISON_BYTE, (size_t)TRI_PIXELS * 4);
    glReadPixels(0, 0, TRI_WIDTH, TRI_HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, px);
    return glGetError();
}

// Writes the RGB part of px as a binary PPM. Returns 0 on success.
static int write_ppm(const char *path, const unsigned char *px) {
    FILE *f = fopen(path, "wb");
    int rc = 0;

    if (f == NULL) {
        perror(path);
        return -1;
    }
    if (fprintf(f, "P6\n%d %d\n255\n", TRI_WIDTH, TRI_HEIGHT) < 0) {
        rc = -1;
    }
    for (long i = 0; i < TRI_PIXELS && rc == 0; i++) {
        if (fwrite(px + i * 4, 1, 3, f) != 3) {
            rc = -1;
        }
    }
    if (fclose(f) != 0) {
        rc = -1;
    }
    if (rc != 0) {
        fprintf(stderr, "error: writing %s failed\n", path);
    }
    return rc;
}

// Draws and checks every frame. Returns 0, or -1 when writing the PPM failed.
static int run_frames(const struct gl_objects *g, const struct options *o, unsigned char *px) {
    GLint scale_location = glGetUniformLocation(g->program, "s");
    GLenum error = GL_NO_ERROR;
    unsigned int bad = 0;
    unsigned int drawn = 0;

    glViewport(0, 0, TRI_WIDTH, TRI_HEIGHT);
    glEnable(GL_DEPTH_TEST);
    for (unsigned int i = 0; i < o->frames; i++) {
        struct pixel_counts c;
        int level;

        error = draw_frame(scale_location, i, px, &level);
        if (error != GL_NO_ERROR) {
            fprintf(stderr, "GL error 0x%x in frame %u\n", error, i);
            break;
        }
        drawn++;
        count_pixels(px, level, &c);
        int ok = labs(c.green - TRI_GREEN_PIXELS) < TRI_GREEN_TOLERANCE && c.other == 0;
        if (!ok) {
            bad++;
        }
        if (!ok || (o->verbose && i < TRI_VERBOSE_FRAMES)) {
            fprintf(stderr, "FRAME %u scale=%d green=%ld red=%ld other=%ld %s\n", i, level, c.green,
                    c.red, c.other, ok ? "ok" : "BAD");
        }
    }
    gt_check("gl-errors", error == GL_NO_ERROR, "error=0x%x frames=%u", error, drawn);
    gt_check("frame-pixels", drawn == o->frames && bad == 0, "frames=%u bad=%u", drawn, bad);
    if (o->ppm_path != NULL && drawn > 0) {
        return write_ppm(o->ppm_path, px);
    }
    return 0;
}

int main(int argc, char **argv) {
    struct options o;
    struct egl_state egl;
    struct gl_objects g;
    unsigned char *px = NULL;
    int status = GT_EXIT_ERROR;
    int rc = parse_options(argc, argv, &o);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(o.bench) != 0) {
        return GT_EXIT_ERROR;
    }
    rc = egl_open(&egl, 4, 5);
    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    memset(&g, 0, sizeof(g));
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    const char *version = (const char *)glGetString(GL_VERSION);
    if (o.verbose) {
        fprintf(stderr, "GL_RENDERER %s\nGL_VERSION %s\n", renderer ? renderer : "?",
                version ? version : "?");
    }
    int nvidia = renderer != NULL && strstr(renderer, "NVIDIA") != NULL;
    if (!gt_check("nvidia-renderer", nvidia, "%s", renderer ? renderer : "(none)")) {
        status = GT_EXIT_PASS;
        goto out;
    }
    px = malloc((size_t)TRI_PIXELS * 4);
    if (px == NULL) {
        fprintf(stderr, "error: out of host memory\n");
        goto out;
    }
    if (make_framebuffer(&g) != 0 || make_program(&g) != 0) {
        status = GT_EXIT_PASS;
        goto out;
    }
    make_geometry(&g);
    if (run_frames(&g, &o, px) != 0) {
        goto out;
    }
    status = GT_EXIT_PASS;
out:
    free(px);
    gl_objects_delete(&g);
    egl_close(&egl);
    if (status != GT_EXIT_PASS) {
        return status;
    }
    return gt_exit_code();
}
