// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// gl_rate.c - tiny-draw OpenGL frame rate on the NVIDIA EGL device, finished vs flushed.
//
// Opens the NVIDIA EGL device display without a window system (surfaceless
// OpenGL 4.6 core context) and renders into a 640x480 RGBA8 + depth
// framebuffer object. Every frame clears the target and draws one small green
// triangle (no vertex buffer; the size alternates between 0.9 and 1.0 so
// consecutive frames differ). This measures the per-frame submission cost,
// which is dominated by the driver and, in a guest, by the virtualisation
// path. Two modes run one after the other, each after 200 warm-up frames:
//   finish  glFinish() after every frame (CPU waits for the GPU each frame)
//   flush   glFlush() after every frame (frames pipeline; glFinish at the end)
// Afterwards the last frame is read back and checked pixel by pixel.
//
// Usage: gl_rate [-s SECONDS] [-n FRAMES] [-v] [-B FILE]
//   -s SECONDS  run each mode for this long (default 0.5)
//   -n FRAMES   run each mode for a fixed frame count instead (the original
//               benchmark used 20000)
//   -v          GL strings and per-mode detail on stderr
//   -B FILE     benchmark output ("-" = stdout)
//   -h          this help
//
// CHECK names:
//   shader-build   the program linked
//   frames-finish  the finish mode produced frames
//   frames-flush   the flush mode produced frames
//   gl-errors      no GL error during the run
//   gl-pixels      the last frame: green triangle of the expected area
//                  (+-600 pixels) on the blue background, nothing else
//
// -B keys:
//   gl_tiny_draw_finish  FPS  frames per second with glFinish per frame
//   gl_tiny_draw_flush   FPS  frames per second with glFlush per frame
//
// SKIP when there is no EGL device, no NVIDIA EGL display.
// Build: cc -std=gnu11 -O2 -o gl_rate gl_rate.c -lEGL -lGL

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

#define RATE_WIDTH 640
#define RATE_HEIGHT 480
#define RATE_PIXELS (RATE_WIDTH * RATE_HEIGHT)
#define RATE_FULL_GREEN_PIXELS (RATE_PIXELS / 8)
#define RATE_GREEN_TOLERANCE 600
#define RATE_DEFAULT_SECONDS 0.5
#define RATE_MAX_SECONDS 3600.0
#define RATE_WARMUP_FRAMES 200
#define RATE_MAX_EGL_DEVICES 8
#define RATE_LOG_BYTES 512

static const char vertex_source[] =
    "#version 460\n"
    "uniform float a;\n"
    "void main() {\n"
    "    vec2 q[3] = vec2[](vec2(-.5, -.5), vec2(.5, -.5), vec2(0, .5));\n"
    "    gl_Position = vec4(q[gl_VertexID] * a, 0, 1);\n"
    "}\n";

static const char fragment_source[] = "#version 460\n"
                                      "out vec4 o;\n"
                                      "void main() {\n"
                                      "    o = vec4(0, 1, 0, 1);\n"
                                      "}\n";

struct options {
    double seconds;
    unsigned int frames;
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
};

struct mode_result {
    unsigned long frames;
    double seconds;
    float last_scale;
};

static void usage(FILE *f) {
    fprintf(f, "usage: gl_rate [-s SECONDS] [-n FRAMES] [-v] [-B FILE]\n"
               "  -s SECONDS  run each mode for this long (default 0.5)\n"
               "  -n FRAMES   run each mode for a fixed frame count instead\n"
               "  -v          detail on stderr\n"
               "  -B FILE     benchmark output (\"-\" = stdout)\n");
}

static int parse_options(int argc, char **argv, struct options *o) {
    int c;

    o->seconds = RATE_DEFAULT_SECONDS;
    o->frames = 0;
    o->verbose = 0;
    o->bench = NULL;
    while ((c = getopt(argc, argv, "s:n:vB:h")) != -1) {
        char *end = NULL;
        unsigned long count;

        switch (c) {
        case 's':
            o->seconds = strtod(optarg, &end);
            if (end == optarg || *end != '\0' || !(o->seconds > 0.0) ||
                o->seconds > RATE_MAX_SECONDS) {
                fprintf(stderr, "error: bad duration '%s'\n", optarg);
                return -1;
            }
            break;
        case 'n':
            count = strtoul(optarg, &end, 0);
            if (end == optarg || *end != '\0' || count == 0 || count > INT32_MAX) {
                fprintf(stderr, "error: bad frame count '%s'\n", optarg);
                return -1;
            }
            o->frames = (unsigned int)count;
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
    EGLDeviceEXT devices[RATE_MAX_EGL_DEVICES];
    EGLint count = 0;

    if (query_devices == NULL || get_display == NULL) {
        return gt_skip("EGL has no device enumeration (EGL_EXT_device_enumeration)");
    }
    if (!query_devices(RATE_MAX_EGL_DEVICES, devices, &count) || count == 0) {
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

// RGBA8 colour + 24-bit depth framebuffer of RATE_WIDTH x RATE_HEIGHT.
static void make_framebuffer(struct gl_objects *g) {
    glGenFramebuffers(1, &g->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g->fbo);
    glGenRenderbuffers(2, g->renderbuffers);
    glBindRenderbuffer(GL_RENDERBUFFER, g->renderbuffers[0]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, RATE_WIDTH, RATE_HEIGHT);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
                              g->renderbuffers[0]);
    glBindRenderbuffer(GL_RENDERBUFFER, g->renderbuffers[1]);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, RATE_WIDTH, RATE_HEIGHT);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
                              g->renderbuffers[1]);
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
        char log[RATE_LOG_BYTES];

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

// Returns 1 while the timed part of a mode should go on.
static int keep_going(const struct options *o, long frame, double start_ms) {
    if (o->frames != 0) {
        return frame < (long)o->frames;
    }
    return gt_now_ms() - start_ms < o->seconds * 1e3;
}

// One mode: 200 warm-up frames, then timed frames. flush_only selects
// glFlush instead of glFinish after each frame.
static void run_mode(const struct options *o, GLint scale_location, int flush_only,
                     struct mode_result *res) {
    double start = 0.0;
    long frame = -RATE_WARMUP_FRAMES;

    res->last_scale = 1.0f;
    while (frame < 0 || keep_going(o, frame, start)) {
        float scale = (frame & 1) != 0 ? 1.0f : 0.9f;

        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        glUniform1f(scale_location, scale);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        if (flush_only) {
            glFlush();
        } else {
            glFinish();
        }
        res->last_scale = scale;
        frame++;
        if (frame == 0) {
            glFinish();
            start = gt_now_ms();
        }
    }
    glFinish();
    res->seconds = (gt_now_ms() - start) / 1e3;
    res->frames = (unsigned long)frame;
}

// Reads the target back and checks the last frame (triangle scaled by scale).
static void check_last_frame(float scale) {
    unsigned char *px = malloc((size_t)RATE_PIXELS * 4);
    long expected = (long)((double)RATE_FULL_GREEN_PIXELS * scale * scale + 0.5);
    long green = 0;
    long other = 0;

    if (px == NULL) {
        gt_check("gl-pixels", 0, "out of host memory");
        return;
    }
    glReadPixels(0, 0, RATE_WIDTH, RATE_HEIGHT, GL_RGBA, GL_UNSIGNED_BYTE, px);
    for (long i = 0; i < RATE_PIXELS; i++) {
        const unsigned char *p = px + i * 4;
        int is_green = p[1] == 255 && p[2] == 0;
        int is_blue = p[1] == 0 && p[2] == 255;

        if (is_green) {
            green++;
        } else if (!is_blue) {
            other++;
        }
    }
    free(px);
    int ok = labs(green - expected) < RATE_GREEN_TOLERANCE && other == 0;
    gt_check("gl-pixels", ok, "green=%ld expected=%ld other=%ld", green, expected, other);
}

static void report_mode(const char *key, const char *check, const struct mode_result *res,
                        int verbose) {
    double fps = res->seconds > 0.0 ? (double)res->frames / res->seconds : 0.0;

    if (verbose) {
        fprintf(stderr, "%s: %lu frames in %.3f s, %.0f FPS\n", key, res->frames, res->seconds,
                fps);
    }
    gt_bench(key, fps, "FPS");
    gt_check(check, res->frames > 0, "frames=%lu", res->frames);
}

int main(int argc, char **argv) {
    struct options o;
    struct egl_state egl;
    struct gl_objects g;
    struct mode_result finish;
    struct mode_result flush;
    int rc = parse_options(argc, argv, &o);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(o.bench) != 0) {
        return GT_EXIT_ERROR;
    }
    rc = egl_open(&egl, 4, 6);
    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    memset(&g, 0, sizeof(g));
    if (o.verbose) {
        const char *renderer = (const char *)glGetString(GL_RENDERER);
        const char *version = (const char *)glGetString(GL_VERSION);

        fprintf(stderr, "GL %s | %s\n", renderer ? renderer : "?", version ? version : "?");
    }
    make_framebuffer(&g);
    if (make_program(&g) != 0) {
        goto out;
    }
    glGenVertexArrays(1, &g.vao);
    glBindVertexArray(g.vao);
    glViewport(0, 0, RATE_WIDTH, RATE_HEIGHT);
    glEnable(GL_DEPTH_TEST);
    glClearColor(0.0f, 0.0f, 1.0f, 1.0f);

    GLint scale_location = glGetUniformLocation(g.program, "a");
    run_mode(&o, scale_location, 0, &finish);
    report_mode("gl_tiny_draw_finish", "frames-finish", &finish, o.verbose);
    run_mode(&o, scale_location, 1, &flush);
    report_mode("gl_tiny_draw_flush", "frames-flush", &flush, o.verbose);
    check_last_frame(flush.last_scale);
    GLenum error = glGetError();
    gt_check("gl-errors", error == GL_NO_ERROR, "error=0x%x", error);
out:
    gl_objects_delete(&g);
    egl_close(&egl);
    return gt_exit_code();
}
