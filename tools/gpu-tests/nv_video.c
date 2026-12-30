// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// nv_video.c - NVENC encode and NVDEC decode through the driver libraries.
//
// A CUDA kernel draws every frame into device memory (NV12: a diagonal ramp
// with a moving square, and the frame number as a bar of 16 bits on top),
// NVENC encodes it from there and NVDEC decodes each stream back into CUDA
// memory. Every decoded frame is compared with the frame that was drawn: the
// frame number must match its position in the stream and the PSNR must reach
// a minimum. Several sessions run at once, one thread and one encoder,
// decoder and CUDA stream each: all sessions encode in parallel, then all
// decode in parallel.
//
// The driver libraries are opened at run time with the nv-codec-headers
// loader (third_party/nv-codec-headers, MIT): libcuda.so.1,
// libnvidia-encode.so.1 and libnvcuvid.so.1 on Linux, nvcuda.dll,
// nvEncodeAPI64.dll and nvcuvid.dll on Windows. No video SDK, CUDA toolkit
// or FFmpeg is needed. On Windows, "-i d3d11" feeds NVENC from a D3D11 NV12
// texture instead (the frame is drawn on the CPU with the same formula).
//
// usage: nv_video [-c CODECS] [-n FRAMES] [-s SESSIONS] [-W WIDTH] [-H HEIGHT]
//                 [-q QP] [-p MIN_DB] [-i cuda|d3d11] [-o PREFIX] [-B FILE] [-v]
//   -c  codecs, comma separated: h264, hevc (default h264,hevc)
//   -n  frames per session (default 30)
//   -s  session counts to run, comma separated (default 4); "-s 1,4,8 -n 120"
//       is a longer benchmark
//   -W  width, a multiple of 64 from 256 to 4096 (default 1920)
//   -H  height, a multiple of 16 from 256 to 2304 (default 1080)
//   -q  constant QP of the encoder (default 22)
//   -p  minimum PSNR of every decoded frame in dB (default 30)
//   -i  encoder input: cuda (default) or, on Windows, d3d11
//   -o  write each session's stream to PREFIX-CODEC-sN-I.CODEC
//
// CHECK names, for every codec C and session count N:
//   C-sN-encode   every session encoded all frames
//   C-sN-frames   every stream decoded to exactly FRAMES frames
//   C-sN-order    every decoded frame carries its own frame number
//   C-sN-psnr     every decoded frame reaches the minimum PSNR
// -B keys: C_sN_encode_fps and C_sN_decode_fps (frames of all sessions per
// second of wall time; decoding includes the copy to host memory but not the
// comparison), C_sN_psnr_min_db, C_sN_kib_per_frame. Per direction D (encode
// or decode), each the longest session of that phase and only when every
// session handled every frame: C_sN_D_setup_ms (encoder initialised and
// input mapped, or decoder created), C_sN_D_frames_ms (the frames, decoding
// without the comparison), C_sN_D_teardown_ms, and C_sN_D_steady_fps (frames
// of all sessions over the longest frames phase).
//
// A codec the GPU cannot encode or decode is left out (reported on stderr);
// SKIP when the driver libraries or a CUDA device are missing or no codec
// can run.

#ifdef _WIN32
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <d3d11.h>
#include <windows.h>
#endif

#include <ffnvcodec/dynlink_loader.h>

#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_test.h"

#ifdef _WIN32
#define NV_ENC_LIBRARY "nvEncodeAPI64.dll"
#define NV_DEC_LIBRARY "nvcuvid.dll"
#else
#define NV_ENC_LIBRARY "libnvidia-encode.so.1"
#define NV_DEC_LIBRARY "libnvcuvid.so.1"
#endif

#define NV_MAX_SESSIONS 16
#define NV_MAX_RUNS 8
#define NV_BAR_ROWS 64
#define NV_BAR_BITS 16
#define NV_SQUARE 128
#define NV_SQUARE_TOP 128
#define NV_SQUARE_LUMA 220
#define NV_DECODE_SURFACES 8
#define NV_PACKET_BYTES 65536

enum nv_input { NV_INPUT_CUDA, NV_INPUT_D3D11 };

struct nv_codec {
    const char *name;
    const GUID *guid;
    cudaVideoCodec cuvid;
};

struct nv_options {
    const struct nv_codec *codecs[2];
    int codec_count;
    int sessions[NV_MAX_RUNS];
    int session_runs;
    int frames;
    int width;
    int height;
    int qp;
    double min_psnr;
    enum nv_input input;
    const char *out_prefix;
    int verbose;
};

// Driver state shared by all sessions. The context is pushed by each thread.
struct nv_driver {
    CudaFunctions *cu;
    CuvidFunctions *cuvid;
    NvencFunctions *nvenc_lib;
    NV_ENCODE_API_FUNCTION_LIST nvenc;
    CUcontext ctx;
    CUmodule module;
    CUfunction draw;
};

// Times of one session's encode or decode, from gt_now_ms(): start, end of
// setup (encoder initialised and input mapped; decoder created), last frame
// done, and end of teardown. Zero when not reached.
struct nv_phases {
    double start;
    double ready;
    double done;
    double end;
};

struct nv_session {
    const struct nv_options *opt;
    struct nv_driver *drv;
    const struct nv_codec *codec;
    int id;
    // Encoder output.
    unsigned char *stream;
    size_t stream_len;
    size_t stream_cap;
    int encoded;
    int encode_rc;
    // Decoder results.
    CUvideodecoder decoder;
    unsigned char *frame;
    int shown;
    int wrong_number;
    int first_wrong;
    double min_psnr;
    int min_psnr_frame;
    double compare_ms;
    int decode_rc;
    struct nv_phases enc;
    struct nv_phases dec;
};

static const struct nv_codec nv_codecs[] = {
    {"h264", &NV_ENC_CODEC_H264_GUID, cudaVideoCodec_H264},
    {"hevc", &NV_ENC_CODEC_HEVC_GUID, cudaVideoCodec_HEVC},
};

// Draws one NV12 frame; must match nv_pattern_byte(). One thread per byte:
// x over the width, y over the luma rows and then the chroma rows.
static const char nv_draw_ptx[] =
    ".version 6.0\n"
    ".target sm_52\n"
    ".address_size 64\n"
    ".visible .entry nv_draw(.param .u64 p_dst, .param .u32 p_pitch,\n"
    "    .param .u32 p_width, .param .u32 p_height, .param .u32 p_frame)\n"
    "{\n"
    "    .reg .pred %p<8>;\n"
    "    .reg .b32 %r<32>;\n"
    "    .reg .b64 %rd<8>;\n"
    "    ld.param.u64 %rd1, [p_dst];\n"
    "    ld.param.u32 %r1, [p_pitch];\n"
    "    ld.param.u32 %r2, [p_width];\n"
    "    ld.param.u32 %r3, [p_height];\n"
    "    ld.param.u32 %r4, [p_frame];\n"
    "    mov.u32 %r5, %ctaid.x;\n"
    "    mov.u32 %r6, %ntid.x;\n"
    "    mov.u32 %r7, %tid.x;\n"
    "    mad.lo.u32 %r8, %r5, %r6, %r7;\n" // x
    "    mov.u32 %r5, %ctaid.y;\n"
    "    mov.u32 %r6, %ntid.y;\n"
    "    mov.u32 %r7, %tid.y;\n"
    "    mad.lo.u32 %r9, %r5, %r6, %r7;\n" // y
    "    setp.ge.u32 %p1, %r8, %r2;\n"
    "    @%p1 bra DONE;\n"
    "    shr.u32 %r10, %r3, 1;\n"
    "    add.u32 %r10, %r10, %r3;\n" // rows of luma and chroma
    "    setp.ge.u32 %p1, %r9, %r10;\n"
    "    @%p1 bra DONE;\n"
    "    setp.ge.u32 %p1, %r9, %r3;\n"
    "    @%p1 bra CHROMA;\n"
    "    setp.ge.u32 %p1, %r9, 64;\n"
    "    @%p1 bra BODY;\n"
    // Frame number bar: bit (x / (width / 32)) % 16 of the frame number.
    "    shr.u32 %r11, %r2, 5;\n"
    "    div.u32 %r12, %r8, %r11;\n"
    "    and.b32 %r12, %r12, 15;\n"
    "    shr.u32 %r13, %r4, %r12;\n"
    "    and.b32 %r13, %r13, 1;\n"
    "    setp.ne.u32 %p2, %r13, 0;\n"
    "    mov.u32 %r14, 235;\n"
    "    mov.u32 %r15, 16;\n"
    "    selp.u32 %r20, %r14, %r15, %p2;\n"
    "    bra STORE;\n"
    // Ramp 16 + ((x + y + 4 * frame) & 127) with a moving square.
    "BODY:\n"
    "    add.u32 %r16, %r8, %r9;\n"
    "    shl.b32 %r17, %r4, 2;\n"
    "    add.u32 %r16, %r16, %r17;\n"
    "    and.b32 %r16, %r16, 127;\n"
    "    add.u32 %r20, %r16, 16;\n"
    "    mul.lo.u32 %r18, %r4, 24;\n"
    "    sub.u32 %r19, %r2, 128;\n"
    "    rem.u32 %r18, %r18, %r19;\n" // left edge of the square
    "    setp.lt.u32 %p3, %r8, %r18;\n"
    "    @%p3 bra STORE;\n"
    "    add.u32 %r18, %r18, 128;\n"
    "    setp.ge.u32 %p3, %r8, %r18;\n"
    "    @%p3 bra STORE;\n"
    "    setp.lt.u32 %p3, %r9, 128;\n"
    "    @%p3 bra STORE;\n"
    "    setp.ge.u32 %p3, %r9, 256;\n"
    "    @%p3 bra STORE;\n"
    "    mov.u32 %r20, 220;\n"
    "    bra STORE;\n"
    // Chroma: v = ((x / 2 + row + 2 * frame) & 63) / 2; U = 96 + v, V = 160 - v.
    "CHROMA:\n"
    "    sub.u32 %r21, %r9, %r3;\n"
    "    shr.u32 %r22, %r8, 1;\n"
    "    add.u32 %r22, %r22, %r21;\n"
    "    shl.b32 %r23, %r4, 1;\n"
    "    add.u32 %r22, %r22, %r23;\n"
    "    and.b32 %r22, %r22, 63;\n"
    "    shr.u32 %r22, %r22, 1;\n"
    "    add.u32 %r24, %r22, 96;\n"
    "    mov.u32 %r25, 160;\n"
    "    sub.u32 %r25, %r25, %r22;\n"
    "    and.b32 %r26, %r8, 1;\n"
    "    setp.ne.u32 %p4, %r26, 0;\n"
    "    selp.u32 %r20, %r25, %r24, %p4;\n"
    "STORE:\n"
    "    mul.wide.u32 %rd2, %r9, %r1;\n"
    "    cvt.u64.u32 %rd3, %r8;\n"
    "    add.u64 %rd2, %rd2, %rd3;\n"
    "    add.u64 %rd2, %rd1, %rd2;\n"
    "    st.global.u8 [%rd2], %r20;\n"
    "DONE:\n"
    "    ret;\n"
    "}\n";

// Byte (x, row) of frame `frame`: rows below `height` are chroma (U at even
// x, V at odd x). The CPU copy of nv_draw.
static unsigned char nv_pattern_byte(unsigned int x, unsigned int row, unsigned int frame,
                                     unsigned int width, unsigned int height) {
    if (row >= height) {
        unsigned int v = (((x >> 1) + (row - height) + 2 * frame) & 63) >> 1;

        return (unsigned char)((x & 1) ? 160 - v : 96 + v);
    }
    if (row < NV_BAR_ROWS) {
        unsigned int bit = (x / (width >> 5)) & (NV_BAR_BITS - 1);

        return ((frame >> bit) & 1) ? 235 : 16;
    }
    unsigned int left = (frame * 24) % (width - NV_SQUARE);
    if (x >= left && x < left + NV_SQUARE && row >= NV_SQUARE_TOP &&
        row < NV_SQUARE_TOP + NV_SQUARE) {
        return NV_SQUARE_LUMA;
    }
    return (unsigned char)(16 + ((x + row + 4 * frame) & 127));
}

static int cu_ok(const struct nv_driver *drv, CUresult r, const char *what) {
    const char *name = NULL;

    if (r == CUDA_SUCCESS) {
        return 0;
    }
    drv->cu->cuGetErrorName(r, &name);
    fprintf(stderr, "error: %s failed: %s (%d)\n", what, name != NULL ? name : "?", (int)r);
    return -1;
}

static int nvenc_ok(const struct nv_driver *drv, void *encoder, NVENCSTATUS st, const char *what) {
    if (st == NV_ENC_SUCCESS) {
        return 0;
    }
    fprintf(stderr, "error: %s failed: NVENCSTATUS %d %s\n", what, (int)st,
            encoder != NULL ? drv->nvenc.nvEncGetLastErrorString(encoder) : "");
    return -1;
}

static int push_ctx(const struct nv_driver *drv) {
    return cu_ok(drv, drv->cu->cuCtxPushCurrent(drv->ctx), "cuCtxPushCurrent");
}

static void pop_ctx(const struct nv_driver *drv) {
    CUcontext unused;

    cu_ok(drv, drv->cu->cuCtxPopCurrent(&unused), "cuCtxPopCurrent");
}

static int append_stream(struct nv_session *s, const void *data, size_t len) {
    if (s->stream_len + len > s->stream_cap) {
        size_t cap = (s->stream_len + len) * 2;
        unsigned char *grown = realloc(s->stream, cap);

        if (grown == NULL) {
            fprintf(stderr, "error: out of memory for the stream of session %d\n", s->id);
            return -1;
        }
        s->stream = grown;
        s->stream_cap = cap;
    }
    memcpy(s->stream + s->stream_len, data, len);
    s->stream_len += len;
    return 0;
}

// ---------------------------------------------------------------- encoder

// Where a session's frames come from before NVENC reads them.
struct nv_source {
    CUdeviceptr dev;
    size_t pitch;
    CUstream stream;
#ifdef _WIN32
    ID3D11Device *d3d;
    ID3D11DeviceContext *d3d_ctx;
    ID3D11Texture2D *texture;
    unsigned char *cpu_frame;
#endif
};

static int source_open(struct nv_session *s, struct nv_source *src,
                       NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS *open) {
    const struct nv_options *opt = s->opt;
    const struct nv_driver *drv = s->drv;

    memset(src, 0, sizeof(*src));
    if (opt->input == NV_INPUT_CUDA) {
        if (cu_ok(drv, drv->cu->cuStreamCreate(&src->stream, CU_STREAM_NON_BLOCKING),
                  "cuStreamCreate") != 0) {
            return -1;
        }
        if (cu_ok(drv,
                  drv->cu->cuMemAllocPitch(&src->dev, &src->pitch, (size_t)opt->width,
                                           (size_t)opt->height * 3 / 2, 16),
                  "cuMemAllocPitch") != 0) {
            return -1;
        }
        open->deviceType = NV_ENC_DEVICE_TYPE_CUDA;
        open->device = drv->ctx;
        return 0;
    }
#ifdef _WIN32
    D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, 0, &level, 1,
                                   D3D11_SDK_VERSION, &src->d3d, NULL, &src->d3d_ctx);
    if (FAILED(hr)) {
        fprintf(stderr, "error: D3D11CreateDevice failed: 0x%08lx\n", (unsigned long)hr);
        return -1;
    }
    D3D11_TEXTURE2D_DESC desc = {0};
    desc.Width = (UINT)opt->width;
    desc.Height = (UINT)opt->height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_NV12;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    hr = ID3D11Device_CreateTexture2D(src->d3d, &desc, NULL, &src->texture);
    if (FAILED(hr)) {
        fprintf(stderr, "error: CreateTexture2D NV12 failed: 0x%08lx\n", (unsigned long)hr);
        return -1;
    }
    src->cpu_frame = malloc((size_t)opt->width * opt->height * 3 / 2);
    if (src->cpu_frame == NULL) {
        fprintf(stderr, "error: out of memory for a frame\n");
        return -1;
    }
    src->pitch = (size_t)opt->width;
    open->deviceType = NV_ENC_DEVICE_TYPE_DIRECTX;
    open->device = src->d3d;
    return 0;
#else
    fprintf(stderr, "error: d3d11 input needs Windows\n");
    return -1;
#endif
}

static void source_close(struct nv_session *s, struct nv_source *src) {
    const struct nv_driver *drv = s->drv;

    if (src->dev != 0) {
        cu_ok(drv, drv->cu->cuMemFree(src->dev), "cuMemFree");
    }
    if (src->stream != NULL) {
        cu_ok(drv, drv->cu->cuStreamDestroy(src->stream), "cuStreamDestroy");
    }
#ifdef _WIN32
    if (src->texture != NULL) {
        ID3D11Texture2D_Release(src->texture);
    }
    if (src->d3d_ctx != NULL) {
        ID3D11DeviceContext_Release(src->d3d_ctx);
    }
    if (src->d3d != NULL) {
        ID3D11Device_Release(src->d3d);
    }
    free(src->cpu_frame);
#endif
    memset(src, 0, sizeof(*src));
}

static int source_register(struct nv_session *s, struct nv_source *src,
                           NV_ENC_REGISTER_RESOURCE *reg) {
    reg->width = (uint32_t)s->opt->width;
    reg->height = (uint32_t)s->opt->height;
    reg->bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    reg->bufferUsage = NV_ENC_INPUT_IMAGE;
    if (s->opt->input == NV_INPUT_CUDA) {
        reg->resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
        reg->resourceToRegister = (void *)(uintptr_t)src->dev;
        reg->pitch = (uint32_t)src->pitch;
        return 0;
    }
#ifdef _WIN32
    reg->resourceType = NV_ENC_INPUT_RESOURCE_TYPE_DIRECTX;
    reg->resourceToRegister = src->texture;
    reg->pitch = 0;
    return 0;
#else
    return -1;
#endif
}

// Draws frame `frame` into the session's input.
static int source_draw(struct nv_session *s, struct nv_source *src, unsigned int frame) {
    const struct nv_options *opt = s->opt;
    const struct nv_driver *drv = s->drv;

    if (opt->input == NV_INPUT_CUDA) {
        unsigned int pitch = (unsigned int)src->pitch;
        unsigned int width = (unsigned int)opt->width;
        unsigned int height = (unsigned int)opt->height;
        unsigned int rows = height * 3 / 2;
        void *args[] = {&src->dev, &pitch, &width, &height, &frame};

        if (cu_ok(drv,
                  drv->cu->cuLaunchKernel(drv->draw, width / 32, (rows + 7) / 8, 1, 32, 8, 1, 0,
                                          src->stream, args, NULL),
                  "cuLaunchKernel nv_draw") != 0) {
            return -1;
        }
        return cu_ok(drv, drv->cu->cuStreamSynchronize(src->stream), "cuStreamSynchronize");
    }
#ifdef _WIN32
    unsigned int rows = (unsigned int)opt->height * 3 / 2;
    for (unsigned int row = 0; row < rows; row++) {
        unsigned char *line = src->cpu_frame + (size_t)row * opt->width;

        for (unsigned int x = 0; x < (unsigned int)opt->width; x++) {
            line[x] =
                nv_pattern_byte(x, row, frame, (unsigned int)opt->width, (unsigned int)opt->height);
        }
    }
    ID3D11DeviceContext_UpdateSubresource(src->d3d_ctx, (ID3D11Resource *)src->texture, 0, NULL,
                                          src->cpu_frame, (UINT)opt->width, 0);
    ID3D11DeviceContext_Flush(src->d3d_ctx);
    return 0;
#else
    return -1;
#endif
}

static void encoder_config(const struct nv_session *s, NV_ENC_CONFIG *cfg) {
    cfg->frameIntervalP = 1; // no B frames: one output per input
    cfg->gopLength = 30;
    cfg->rcParams.rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
    cfg->rcParams.constQP.qpInterP = (uint32_t)s->opt->qp;
    cfg->rcParams.constQP.qpInterB = (uint32_t)s->opt->qp;
    cfg->rcParams.constQP.qpIntra = (uint32_t)s->opt->qp;
    if (s->codec->cuvid == cudaVideoCodec_HEVC) {
        cfg->encodeCodecConfig.hevcConfig.idrPeriod = cfg->gopLength;
    } else {
        cfg->encodeCodecConfig.h264Config.idrPeriod = cfg->gopLength;
    }
}

// Encodes one frame (or, with frame < 0, the end of the stream) and appends
// the output to the session's stream.
static int encode_frame(struct nv_session *s, void *encoder, NV_ENC_MAP_INPUT_RESOURCE *map,
                        NV_ENC_OUTPUT_PTR bitstream, int frame) {
    const struct nv_driver *drv = s->drv;
    NV_ENC_PIC_PARAMS pic = {.version = NV_ENC_PIC_PARAMS_VER};
    NV_ENC_LOCK_BITSTREAM lock = {.version = NV_ENC_LOCK_BITSTREAM_VER};

    if (frame < 0) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_EOS;
        return nvenc_ok(drv, encoder, drv->nvenc.nvEncEncodePicture(encoder, &pic), "EOS");
    }
    pic.inputWidth = (uint32_t)s->opt->width;
    pic.inputHeight = (uint32_t)s->opt->height;
    pic.inputBuffer = map->mappedResource;
    pic.bufferFmt = map->mappedBufferFmt;
    pic.outputBitstream = bitstream;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.inputTimeStamp = (uint64_t)frame;
    if (nvenc_ok(drv, encoder, drv->nvenc.nvEncEncodePicture(encoder, &pic),
                 "nvEncEncodePicture") != 0) {
        return -1;
    }
    lock.outputBitstream = bitstream;
    if (nvenc_ok(drv, encoder, drv->nvenc.nvEncLockBitstream(encoder, &lock),
                 "nvEncLockBitstream") != 0) {
        return -1;
    }
    int rc = append_stream(s, lock.bitstreamBufferPtr, lock.bitstreamSizeInBytes);
    if (nvenc_ok(drv, encoder, drv->nvenc.nvEncUnlockBitstream(encoder, bitstream),
                 "nvEncUnlockBitstream") != 0) {
        rc = -1;
    }
    return rc;
}

// Opens an encoder for the session, encodes all frames and closes it.
static int encode_session(struct nv_session *s) {
    const struct nv_options *opt = s->opt;
    const struct nv_driver *drv = s->drv;
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {.version =
                                                     NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER};
    NV_ENC_PRESET_CONFIG preset = {.version = NV_ENC_PRESET_CONFIG_VER,
                                   .presetCfg = {.version = NV_ENC_CONFIG_VER}};
    NV_ENC_INITIALIZE_PARAMS init = {.version = NV_ENC_INITIALIZE_PARAMS_VER};
    NV_ENC_CREATE_BITSTREAM_BUFFER bitstream = {.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER};
    NV_ENC_REGISTER_RESOURCE reg = {.version = NV_ENC_REGISTER_RESOURCE_VER};
    NV_ENC_MAP_INPUT_RESOURCE map = {.version = NV_ENC_MAP_INPUT_RESOURCE_VER};
    struct nv_source src;
    NV_ENC_CONFIG cfg;
    void *encoder = NULL;
    int rc = -1;

    s->enc.start = gt_now_ms();
    if (push_ctx(drv) != 0) {
        return -1;
    }
    if (source_open(s, &src, &open) != 0) {
        goto out;
    }
    open.apiVersion = NVENCAPI_VERSION;
    if (nvenc_ok(drv, NULL, drv->nvenc.nvEncOpenEncodeSessionEx(&open, &encoder),
                 "nvEncOpenEncodeSessionEx") != 0) {
        encoder = NULL;
        goto out;
    }
    if (nvenc_ok(drv, encoder,
                 drv->nvenc.nvEncGetEncodePresetConfigEx(encoder, *s->codec->guid,
                                                         NV_ENC_PRESET_P4_GUID,
                                                         NV_ENC_TUNING_INFO_HIGH_QUALITY, &preset),
                 "nvEncGetEncodePresetConfigEx") != 0) {
        goto out;
    }
    cfg = preset.presetCfg;
    cfg.version = NV_ENC_CONFIG_VER;
    encoder_config(s, &cfg);
    init.encodeGUID = *s->codec->guid;
    init.presetGUID = NV_ENC_PRESET_P4_GUID;
    init.tuningInfo = NV_ENC_TUNING_INFO_HIGH_QUALITY;
    init.encodeWidth = (uint32_t)opt->width;
    init.encodeHeight = (uint32_t)opt->height;
    init.darWidth = (uint32_t)opt->width;
    init.darHeight = (uint32_t)opt->height;
    init.frameRateNum = 60;
    init.frameRateDen = 1;
    init.enablePTD = 1;
    init.encodeConfig = &cfg;
    if (nvenc_ok(drv, encoder, drv->nvenc.nvEncInitializeEncoder(encoder, &init),
                 "nvEncInitializeEncoder") != 0) {
        goto out;
    }
    if (nvenc_ok(drv, encoder, drv->nvenc.nvEncCreateBitstreamBuffer(encoder, &bitstream),
                 "nvEncCreateBitstreamBuffer") != 0) {
        goto out;
    }
    if (source_register(s, &src, &reg) != 0 ||
        nvenc_ok(drv, encoder, drv->nvenc.nvEncRegisterResource(encoder, &reg),
                 "nvEncRegisterResource") != 0) {
        reg.registeredResource = NULL;
        goto out;
    }
    map.registeredResource = reg.registeredResource;
    if (nvenc_ok(drv, encoder, drv->nvenc.nvEncMapInputResource(encoder, &map),
                 "nvEncMapInputResource") != 0) {
        map.mappedResource = NULL;
        goto out;
    }
    s->enc.ready = gt_now_ms();
    for (int i = 0; i < opt->frames; i++) {
        if (source_draw(s, &src, (unsigned int)i) != 0 ||
            encode_frame(s, encoder, &map, bitstream.bitstreamBuffer, i) != 0) {
            fprintf(stderr, "error: session %d stopped at frame %d\n", s->id, i);
            goto out;
        }
        s->encoded++;
    }
    rc = encode_frame(s, encoder, &map, bitstream.bitstreamBuffer, -1);
    s->enc.done = gt_now_ms();

out:
    if (map.mappedResource != NULL) {
        nvenc_ok(drv, encoder, drv->nvenc.nvEncUnmapInputResource(encoder, map.mappedResource),
                 "nvEncUnmapInputResource");
    }
    if (reg.registeredResource != NULL) {
        nvenc_ok(drv, encoder, drv->nvenc.nvEncUnregisterResource(encoder, reg.registeredResource),
                 "nvEncUnregisterResource");
    }
    if (bitstream.bitstreamBuffer != NULL) {
        nvenc_ok(drv, encoder,
                 drv->nvenc.nvEncDestroyBitstreamBuffer(encoder, bitstream.bitstreamBuffer),
                 "nvEncDestroyBitstreamBuffer");
    }
    if (encoder != NULL && nvenc_ok(drv, encoder, drv->nvenc.nvEncDestroyEncoder(encoder),
                                    "nvEncDestroyEncoder") != 0) {
        rc = -1;
    }
    source_close(s, &src);
    pop_ctx(drv);
    s->enc.end = gt_now_ms();
    return rc;
}

static void *encode_thread(void *arg) {
    struct nv_session *s = arg;

    s->encode_rc = encode_session(s);
    return NULL;
}

// ---------------------------------------------------------------- decoder

static int CUDAAPI on_sequence(void *user, CUVIDEOFORMAT *fmt) {
    struct nv_session *s = user;
    CUVIDDECODECREATEINFO info = {0};

    if (s->decoder != NULL) {
        return NV_DECODE_SURFACES;
    }
    info.ulWidth = fmt->coded_width;
    info.ulHeight = fmt->coded_height;
    info.ulNumDecodeSurfaces = NV_DECODE_SURFACES;
    info.CodecType = fmt->codec;
    info.ChromaFormat = fmt->chroma_format;
    info.ulCreationFlags = cudaVideoCreate_PreferCUVID;
    info.bitDepthMinus8 = fmt->bit_depth_luma_minus8;
    info.OutputFormat = cudaVideoSurfaceFormat_NV12;
    info.DeinterlaceMode = cudaVideoDeinterlaceMode_Weave;
    info.ulTargetWidth = (unsigned long)s->opt->width;
    info.ulTargetHeight = (unsigned long)s->opt->height;
    info.ulNumOutputSurfaces = 2;
    info.display_area.right = (short)fmt->display_area.right;
    info.display_area.bottom = (short)fmt->display_area.bottom;
    if (cu_ok(s->drv, s->drv->cuvid->cuvidCreateDecoder(&s->decoder, &info),
              "cuvidCreateDecoder") != 0) {
        s->decoder = NULL;
        s->decode_rc = -1;
        return 0;
    }
    s->dec.ready = gt_now_ms();
    return NV_DECODE_SURFACES;
}

static int CUDAAPI on_decode(void *user, CUVIDPICPARAMS *pic) {
    struct nv_session *s = user;

    if (cu_ok(s->drv, s->drv->cuvid->cuvidDecodePicture(s->decoder, pic), "cuvidDecodePicture") !=
        0) {
        s->decode_rc = -1;
        return 0;
    }
    return 1;
}

// The frame number in the bar of a decoded frame: the middle of each block.
static unsigned int read_frame_number(const unsigned char *frame, int width) {
    int block = width >> 5;
    unsigned int number = 0;

    for (int bit = 0; bit < NV_BAR_BITS; bit++) {
        unsigned int sum = 0;
        unsigned int count = 0;

        for (int row = NV_BAR_ROWS / 4; row < NV_BAR_ROWS * 3 / 4; row++) {
            const unsigned char *line = frame + (size_t)row * width;

            for (int x = bit * block + block / 4; x < bit * block + block * 3 / 4; x++) {
                sum += line[x];
                count++;
            }
        }
        if (sum > count * 125) {
            number |= 1u << bit;
        }
    }
    return number;
}

static double frame_psnr(const unsigned char *frame, unsigned int number, int width, int height) {
    double sum = 0;
    size_t count = 0;
    unsigned int rows = (unsigned int)height * 3 / 2;

    for (unsigned int row = 0; row < rows; row++) {
        const unsigned char *line = frame + (size_t)row * width;

        for (unsigned int x = 0; x < (unsigned int)width; x++) {
            int want = nv_pattern_byte(x, row, number, (unsigned int)width, (unsigned int)height);
            int diff = (int)line[x] - want;

            sum += (double)(diff * diff);
        }
        count += (size_t)width;
    }
    if (sum == 0) {
        return 99.0;
    }
    return 10.0 * log10(255.0 * 255.0 * (double)count / sum);
}

static void compare_frame(struct nv_session *s) {
    const struct nv_options *opt = s->opt;
    unsigned int want = (unsigned int)s->shown & ((1u << NV_BAR_BITS) - 1);
    unsigned int got = read_frame_number(s->frame, opt->width);

    if (got != want) {
        if (s->wrong_number == 0) {
            s->first_wrong = s->shown;
        }
        s->wrong_number++;
        if (opt->verbose) {
            fprintf(stderr, "session %d: frame %d carries number %u\n", s->id, s->shown, got);
        }
    }
    double psnr = frame_psnr(s->frame, (unsigned int)s->shown, opt->width, opt->height);
    if (s->shown == 0 || psnr < s->min_psnr) {
        s->min_psnr = psnr;
        s->min_psnr_frame = s->shown;
    }
}

static int CUDAAPI on_display(void *user, CUVIDPARSERDISPINFO *disp) {
    struct nv_session *s = user;
    const struct nv_options *opt = s->opt;
    const struct nv_driver *drv = s->drv;
    CUVIDPROCPARAMS proc = {0};
    CUdeviceptr surface = 0;
    unsigned int pitch = 0;
    CUDA_MEMCPY2D copy = {0};

    if (disp == NULL) {
        return 1;
    }
    proc.progressive_frame = disp->progressive_frame;
    proc.top_field_first = disp->top_field_first;
    if (cu_ok(drv,
              drv->cuvid->cuvidMapVideoFrame(s->decoder, disp->picture_index, &surface, &pitch,
                                             &proc),
              "cuvidMapVideoFrame") != 0) {
        s->decode_rc = -1;
        return 0;
    }
    // Luma rows, then chroma rows: the decoder's output surface is
    // ulTargetHeight rows of luma followed by the chroma plane.
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = surface;
    copy.srcPitch = pitch;
    copy.dstMemoryType = CU_MEMORYTYPE_HOST;
    copy.dstHost = s->frame;
    copy.dstPitch = (size_t)opt->width;
    copy.WidthInBytes = (size_t)opt->width;
    copy.Height = (size_t)opt->height * 3 / 2;
    int rc = cu_ok(drv, drv->cu->cuMemcpy2D(&copy), "cuMemcpy2D");
    if (cu_ok(drv, drv->cuvid->cuvidUnmapVideoFrame(s->decoder, surface), "cuvidUnmapVideoFrame") !=
        0) {
        rc = -1;
    }
    if (rc != 0) {
        s->decode_rc = -1;
        return 0;
    }
    double start = gt_now_ms();
    compare_frame(s);
    s->compare_ms += gt_now_ms() - start;
    s->shown++;
    return 1;
}

static int decode_session(struct nv_session *s) {
    const struct nv_driver *drv = s->drv;
    CUVIDPARSERPARAMS params = {0};
    CUvideoparser parser = NULL;
    int rc = -1;

    s->dec.start = gt_now_ms();
    s->frame = malloc((size_t)s->opt->width * s->opt->height * 3 / 2);
    if (s->frame == NULL) {
        fprintf(stderr, "error: out of memory for a decoded frame\n");
        return -1;
    }
    if (push_ctx(drv) != 0) {
        return -1;
    }
    params.CodecType = s->codec->cuvid;
    params.ulMaxNumDecodeSurfaces = NV_DECODE_SURFACES;
    params.ulMaxDisplayDelay = 0;
    params.pUserData = s;
    params.pfnSequenceCallback = on_sequence;
    params.pfnDecodePicture = on_decode;
    params.pfnDisplayPicture = on_display;
    if (cu_ok(drv, drv->cuvid->cuvidCreateVideoParser(&parser, &params),
              "cuvidCreateVideoParser") != 0) {
        parser = NULL;
        goto out;
    }
    for (size_t off = 0; off < s->stream_len && s->decode_rc == 0; off += NV_PACKET_BYTES) {
        CUVIDSOURCEDATAPACKET packet = {0};
        size_t left = s->stream_len - off;

        packet.payload = s->stream + off;
        packet.payload_size = (unsigned long)(left < NV_PACKET_BYTES ? left : NV_PACKET_BYTES);
        if (cu_ok(drv, drv->cuvid->cuvidParseVideoData(parser, &packet), "cuvidParseVideoData") !=
            0) {
            goto out;
        }
    }
    CUVIDSOURCEDATAPACKET end = {0};
    end.flags = CUVID_PKT_ENDOFSTREAM;
    if (cu_ok(drv, drv->cuvid->cuvidParseVideoData(parser, &end), "cuvidParseVideoData EOS") != 0) {
        goto out;
    }
    s->dec.done = gt_now_ms();
    rc = s->decode_rc;

out:
    if (parser != NULL) {
        cu_ok(drv, drv->cuvid->cuvidDestroyVideoParser(parser), "cuvidDestroyVideoParser");
    }
    if (s->decoder != NULL &&
        cu_ok(drv, drv->cuvid->cuvidDestroyDecoder(s->decoder), "cuvidDestroyDecoder") != 0) {
        rc = -1;
    }
    s->decoder = NULL;
    pop_ctx(drv);
    s->dec.end = gt_now_ms();
    return rc;
}

static void *decode_thread(void *arg) {
    struct nv_session *s = arg;

    s->decode_rc = decode_session(s);
    return NULL;
}

// ---------------------------------------------------------------- driver

static int encoder_supports(struct nv_driver *drv, const struct nv_codec *codec) {
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS open = {.version =
                                                     NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER};
    GUID guids[16];
    uint32_t count = 0;
    void *encoder = NULL;
    int found = 0;

    if (push_ctx(drv) != 0) {
        return 0;
    }
    open.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    open.device = drv->ctx;
    open.apiVersion = NVENCAPI_VERSION;
    if (nvenc_ok(drv, NULL, drv->nvenc.nvEncOpenEncodeSessionEx(&open, &encoder),
                 "nvEncOpenEncodeSessionEx") == 0) {
        if (nvenc_ok(drv, encoder, drv->nvenc.nvEncGetEncodeGUIDs(encoder, guids, 16, &count),
                     "nvEncGetEncodeGUIDs") == 0) {
            for (uint32_t i = 0; i < count && i < 16; i++) {
                found |= memcmp(&guids[i], codec->guid, sizeof(GUID)) == 0;
            }
        }
        nvenc_ok(drv, encoder, drv->nvenc.nvEncDestroyEncoder(encoder), "nvEncDestroyEncoder");
    }
    pop_ctx(drv);
    return found;
}

static int decoder_supports(struct nv_driver *drv, const struct nv_codec *codec,
                            const struct nv_options *opt) {
    CUVIDDECODECAPS caps = {0};
    int ok = 0;

    if (push_ctx(drv) != 0) {
        return 0;
    }
    caps.eCodecType = codec->cuvid;
    caps.eChromaFormat = cudaVideoChromaFormat_420;
    caps.nBitDepthMinus8 = 0;
    if (cu_ok(drv, drv->cuvid->cuvidGetDecoderCaps(&caps), "cuvidGetDecoderCaps") == 0) {
        ok = caps.bIsSupported && caps.nMaxWidth >= (unsigned int)opt->width &&
             caps.nMaxHeight >= (unsigned int)opt->height;
    }
    pop_ctx(drv);
    return ok;
}

// Loads the libraries and creates the context and the draw kernel. Returns
// 0, -1 on an error or GT_EXIT_SKIP after printing the SKIP line.
static int driver_open(struct nv_driver *drv, int verbose) {
    CUcontext unused;
    CUdevice device;
    int count = 0;
    char name[128];

    memset(drv, 0, sizeof(*drv));
    if (cuda_load_functions(&drv->cu, NULL) != 0) {
        return gt_skip("no CUDA driver library");
    }
    if (nvenc_load_functions(&drv->nvenc_lib, NULL) != 0) {
        return gt_skip("no NVENC driver library (" NV_ENC_LIBRARY ")");
    }
    if (cuvid_load_functions(&drv->cuvid, NULL) != 0) {
        return gt_skip("no NVDEC driver library (" NV_DEC_LIBRARY ")");
    }
    drv->nvenc.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (nvenc_ok(drv, NULL, drv->nvenc_lib->NvEncodeAPICreateInstance(&drv->nvenc),
                 "NvEncodeAPICreateInstance") != 0) {
        return -1;
    }
    if (drv->cu->cuInit(0) != CUDA_SUCCESS || drv->cu->cuDeviceGetCount(&count) != CUDA_SUCCESS ||
        count == 0) {
        return gt_skip("no CUDA device");
    }
    if (cu_ok(drv, drv->cu->cuDeviceGet(&device, 0), "cuDeviceGet") != 0 ||
        cu_ok(drv, drv->cu->cuCtxCreate(&drv->ctx, 0, device), "cuCtxCreate") != 0) {
        return -1;
    }
    if (verbose && drv->cu->cuDeviceGetName(name, (int)sizeof(name), device) == CUDA_SUCCESS) {
        fprintf(stderr, "device: %s\n", name);
    }
    if (cu_ok(drv, drv->cu->cuModuleLoadData(&drv->module, nv_draw_ptx), "cuModuleLoadData") != 0 ||
        cu_ok(drv, drv->cu->cuModuleGetFunction(&drv->draw, drv->module, "nv_draw"),
              "cuModuleGetFunction") != 0) {
        return -1;
    }
    return cu_ok(drv, drv->cu->cuCtxPopCurrent(&unused), "cuCtxPopCurrent");
}

static void driver_close(struct nv_driver *drv) {
    if (drv->module != NULL && push_ctx(drv) == 0) {
        cu_ok(drv, drv->cu->cuModuleUnload(drv->module), "cuModuleUnload");
        pop_ctx(drv);
    }
    if (drv->ctx != NULL) {
        cu_ok(drv, drv->cu->cuCtxDestroy(drv->ctx), "cuCtxDestroy");
    }
    cuvid_free_functions(&drv->cuvid);
    nvenc_free_functions(&drv->nvenc_lib);
    cuda_free_functions(&drv->cu);
}

// ---------------------------------------------------------------- runs

static void write_streams(const struct nv_options *opt, const struct nv_session *s, int count) {
    for (int i = 0; i < count; i++) {
        char path[512];
        FILE *f;

        snprintf(path, sizeof(path), "%s-%s-s%d-%d.%s", opt->out_prefix, s[i].codec->name, count, i,
                 s[i].codec->name);
        f = fopen(path, "wb");
        if (f == NULL || fwrite(s[i].stream, 1, s[i].stream_len, f) != s[i].stream_len) {
            fprintf(stderr, "warning: cannot write %s: %s\n", path, strerror(errno));
        }
        if (f != NULL) {
            fclose(f);
        }
    }
}

// Starts fn on every session and waits for all. Returns 0 when all started.
static int run_threads(struct nv_session *s, int count, void *(*fn)(void *)) {
    pthread_t threads[NV_MAX_SESSIONS];
    int started = 0;
    int rc = 0;

    for (int i = 0; i < count; i++) {
        int err = pthread_create(&threads[i], NULL, fn, &s[i]);

        if (err != 0) {
            fprintf(stderr, "error: pthread_create: %s\n", strerror(err));
            rc = -1;
            break;
        }
        started++;
    }
    for (int i = 0; i < started; i++) {
        pthread_join(threads[i], NULL);
    }
    return rc;
}

// Setup, steady frames and teardown of one direction: the longest session
// of each phase (the sessions run at once), and the steady frame rate over
// the longest frames phase. Decode frame times leave out the host-side frame
// compare. Nothing when a session did not reach the end of a phase or a
// direction did not handle every frame (@complete is 0).
static void report_phases(const struct nv_codec *codec, const struct nv_session *s, int count,
                          int frames, int decode, int complete) {
    const char *dir = decode ? "decode" : "encode";
    double setup = 0, steady = 0, teardown = 0;
    char key[64];

    if (!complete) {
        return;
    }
    for (int i = 0; i < count; i++) {
        const struct nv_phases *p = decode ? &s[i].dec : &s[i].enc;
        double f;

        if (p->start == 0 || p->ready == 0 || p->done == 0 || p->end == 0) {
            return;
        }
        f = p->done - p->ready - (decode ? s[i].compare_ms : 0);
        setup = p->ready - p->start > setup ? p->ready - p->start : setup;
        steady = f > steady ? f : steady;
        teardown = p->end - p->done > teardown ? p->end - p->done : teardown;
    }
    snprintf(key, sizeof(key), "%s_s%d_%s_setup_ms", codec->name, count, dir);
    gt_bench(key, setup, "ms");
    snprintf(key, sizeof(key), "%s_s%d_%s_frames_ms", codec->name, count, dir);
    gt_bench(key, steady, "ms");
    snprintf(key, sizeof(key), "%s_s%d_%s_teardown_ms", codec->name, count, dir);
    gt_bench(key, teardown, "ms");
    snprintf(key, sizeof(key), "%s_s%d_%s_steady_fps", codec->name, count, dir);
    gt_bench(key, steady > 0 ? (double)frames * count * 1e3 / steady : 0, "fps");
}

static void report_run(const struct nv_options *opt, const struct nv_codec *codec,
                       const struct nv_session *s, int count, double encode_ms, double decode_ms) {
    char name[64];
    char key[64];
    int encoded = 0;
    int all_frames = 1;
    int wrong = 0;
    int wrong_session = -1;
    double min_psnr = 99.0;
    int min_session = 0;
    size_t bytes = 0;
    double compare_ms = 0;

    for (int i = 0; i < count; i++) {
        encoded += s[i].encode_rc == 0 && s[i].encoded == opt->frames;
        all_frames &= s[i].decode_rc == 0 && s[i].shown == opt->frames;
        if (s[i].wrong_number != 0 && wrong_session < 0) {
            wrong_session = i;
        }
        wrong += s[i].wrong_number;
        if (s[i].shown > 0 && s[i].min_psnr < min_psnr) {
            min_psnr = s[i].min_psnr;
            min_session = i;
        }
        if (s[i].shown == 0) {
            min_psnr = 0;
        }
        bytes += s[i].stream_len;
        if (s[i].compare_ms > compare_ms) {
            compare_ms = s[i].compare_ms;
        }
    }
    snprintf(name, sizeof(name), "%s-s%d-encode", codec->name, count);
    gt_check(name, encoded == count, "%d of %d sessions encoded %d frames, %s input", encoded,
             count, opt->frames, opt->input == NV_INPUT_CUDA ? "cuda" : "d3d11");
    snprintf(name, sizeof(name), "%s-s%d-frames", codec->name, count);
    gt_check(name, all_frames, "session 0 decoded %d of %d frames", s[0].shown, opt->frames);
    snprintf(name, sizeof(name), "%s-s%d-order", codec->name, count);
    if (wrong == 0) {
        gt_check(name, 1, "every frame number matched");
    } else {
        gt_check(name, 0, "%d frames carry another number, first: session %d frame %d", wrong,
                 wrong_session, s[wrong_session].first_wrong);
    }
    snprintf(name, sizeof(name), "%s-s%d-psnr", codec->name, count);
    gt_check(name, min_psnr >= opt->min_psnr, "minimum %.1f dB (session %d frame %d), limit %.1f",
             min_psnr, min_session, s[min_session].min_psnr_frame, opt->min_psnr);

    double frames = (double)opt->frames * count;
    snprintf(key, sizeof(key), "%s_s%d_encode_fps", codec->name, count);
    gt_bench(key, encode_ms > 0 ? frames * 1e3 / encode_ms : 0, "fps");
    snprintf(key, sizeof(key), "%s_s%d_decode_fps", codec->name, count);
    double decode_only_ms = decode_ms - compare_ms;
    gt_bench(key, decode_only_ms > 0 ? frames * 1e3 / decode_only_ms : 0, "fps");
    snprintf(key, sizeof(key), "%s_s%d_psnr_min_db", codec->name, count);
    gt_bench(key, min_psnr, "dB");
    snprintf(key, sizeof(key), "%s_s%d_kib_per_frame", codec->name, count);
    gt_bench(key, frames > 0 ? (double)bytes / 1024.0 / frames : 0, "KiB");
    report_phases(codec, s, count, opt->frames, 0, encoded == count);
    report_phases(codec, s, count, opt->frames, 1, all_frames);
}

static void run_codec(const struct nv_options *opt, struct nv_driver *drv,
                      const struct nv_codec *codec, int count) {
    struct nv_session s[NV_MAX_SESSIONS];

    memset(s, 0, sizeof(s));
    for (int i = 0; i < count; i++) {
        s[i].opt = opt;
        s[i].drv = drv;
        s[i].codec = codec;
        s[i].id = i;
    }
    double start = gt_now_ms();
    int rc = run_threads(s, count, encode_thread);
    double encode_ms = gt_now_ms() - start;
    if (rc == 0) {
        start = gt_now_ms();
        rc = run_threads(s, count, decode_thread);
    }
    double decode_ms = gt_now_ms() - start;
    if (rc != 0) {
        for (int i = 0; i < count; i++) {
            s[i].decode_rc = -1;
        }
    }
    if (opt->out_prefix != NULL) {
        write_streams(opt, s, count);
    }
    report_run(opt, codec, s, count, encode_ms, decode_ms);
    for (int i = 0; i < count; i++) {
        free(s[i].stream);
        free(s[i].frame);
    }
}

// ---------------------------------------------------------------- options

static void usage(FILE *out) {
    fprintf(out,
            "usage: nv_video [-c h264,hevc] [-n FRAMES] [-s 1,4,8] [-W WIDTH] [-H HEIGHT]\n"
            "                [-q QP] [-p MIN_DB] [-i cuda|d3d11] [-o PREFIX] [-B FILE] [-v]\n");
}

static int parse_int(const char *text, int min, int max, int *out) {
    char *end = NULL;
    long v;

    errno = 0;
    v = strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || v < min || v > max) {
        return -1;
    }
    *out = (int)v;
    return 0;
}

static int parse_codecs(const char *text, struct nv_options *opt) {
    char buf[64];
    char *save = NULL;

    snprintf(buf, sizeof(buf), "%s", text);
    opt->codec_count = 0;
    for (char *tok = strtok_r(buf, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        const struct nv_codec *found = NULL;

        for (size_t i = 0; i < sizeof(nv_codecs) / sizeof(nv_codecs[0]); i++) {
            if (strcmp(tok, nv_codecs[i].name) == 0) {
                found = &nv_codecs[i];
            }
        }
        if (found == NULL || opt->codec_count == 2) {
            return -1;
        }
        opt->codecs[opt->codec_count++] = found;
    }
    return opt->codec_count > 0 ? 0 : -1;
}

static int parse_sessions(const char *text, struct nv_options *opt) {
    char buf[64];
    char *save = NULL;

    snprintf(buf, sizeof(buf), "%s", text);
    opt->session_runs = 0;
    for (char *tok = strtok_r(buf, ",", &save); tok != NULL; tok = strtok_r(NULL, ",", &save)) {
        if (opt->session_runs == NV_MAX_RUNS ||
            parse_int(tok, 1, NV_MAX_SESSIONS, &opt->sessions[opt->session_runs]) != 0) {
            return -1;
        }
        opt->session_runs++;
    }
    return opt->session_runs > 0 ? 0 : -1;
}

static int parse_options(int argc, char **argv, struct nv_options *opt, const char **bench) {
    int c;

    memset(opt, 0, sizeof(*opt));
    opt->codecs[0] = &nv_codecs[0];
    opt->codecs[1] = &nv_codecs[1];
    opt->codec_count = 2;
    opt->sessions[0] = 4;
    opt->session_runs = 1;
    opt->frames = 30;
    opt->width = 1920;
    opt->height = 1080;
    opt->qp = 22;
    opt->min_psnr = 30.0;
    opt->input = NV_INPUT_CUDA;
    while ((c = getopt(argc, argv, "c:n:s:W:H:q:p:i:o:B:vh")) != -1) {
        int min_db;

        switch (c) {
        case 'c':
            if (parse_codecs(optarg, opt) != 0) {
                return -1;
            }
            break;
        case 'n':
            if (parse_int(optarg, 1, 100000, &opt->frames) != 0) {
                return -1;
            }
            break;
        case 's':
            if (parse_sessions(optarg, opt) != 0) {
                return -1;
            }
            break;
        case 'W':
            if (parse_int(optarg, 256, 4096, &opt->width) != 0 || opt->width % 64 != 0) {
                return -1;
            }
            break;
        case 'H':
            if (parse_int(optarg, 256, 2304, &opt->height) != 0 || opt->height % 16 != 0) {
                return -1;
            }
            break;
        case 'q':
            if (parse_int(optarg, 0, 51, &opt->qp) != 0) {
                return -1;
            }
            break;
        case 'p':
            if (parse_int(optarg, 0, 99, &min_db) != 0) {
                return -1;
            }
            opt->min_psnr = min_db;
            break;
        case 'i':
            if (strcmp(optarg, "cuda") == 0) {
                opt->input = NV_INPUT_CUDA;
            } else if (strcmp(optarg, "d3d11") == 0) {
                opt->input = NV_INPUT_D3D11;
            } else {
                return -1;
            }
            break;
        case 'o':
            opt->out_prefix = optarg;
            break;
        case 'B':
            *bench = optarg;
            break;
        case 'v':
            opt->verbose = 1;
            break;
        case 'h':
            usage(stdout);
            exit(GT_EXIT_PASS);
        default:
            return -1;
        }
    }
    return optind == argc ? 0 : -1;
}

int main(int argc, char **argv) {
    struct nv_options opt;
    struct nv_driver drv;
    const char *bench = NULL;
    int ran = 0;
    int rc;

    if (parse_options(argc, argv, &opt, &bench) != 0) {
        usage(stderr);
        return GT_EXIT_ERROR;
    }
#ifndef _WIN32
    if (opt.input == NV_INPUT_D3D11) {
        fprintf(stderr, "error: -i d3d11 needs Windows\n");
        return GT_EXIT_ERROR;
    }
#endif
    if (gt_bench_open(bench) != 0) {
        return GT_EXIT_ERROR;
    }
    rc = driver_open(&drv, opt.verbose);
    if (rc != 0) {
        driver_close(&drv);
        gt_bench_close();
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    for (int c = 0; c < opt.codec_count; c++) {
        const struct nv_codec *codec = opt.codecs[c];

        if (!encoder_supports(&drv, codec) || !decoder_supports(&drv, codec, &opt)) {
            fprintf(stderr, "%s: not supported by this GPU at %dx%d, left out\n", codec->name,
                    opt.width, opt.height);
            continue;
        }
        for (int r = 0; r < opt.session_runs; r++) {
            run_codec(&opt, &drv, codec, opt.sessions[r]);
            ran++;
        }
    }
    driver_close(&drv);
    if (ran == 0) {
        gt_bench_close();
        return gt_skip("no requested codec can be encoded and decoded on this GPU");
    }
    return gt_exit_code();
}
