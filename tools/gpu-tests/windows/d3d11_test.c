// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// d3d11_test.c - Direct3D 11 and its interop with Vulkan and CUDA (Windows).
//
// d3d11: a compute shader writes a pattern that is read back word by word;
//        one-dispatch round trips; an FP32 throughput kernel whose result is
//        checked; GPU copy and upload bandwidth (upload read back); a render
//        target clear read back pixel by pixel.
// vk:    a D3D11 texture and fence shared with Vulkan by NT handle. Each round
//        D3D11 clears the texture and signals the fence, Vulkan waits, reads
//        the texture, clears it red and signals, D3D11 waits and reads it.
// cuda:  a D3D11 buffer registered with CUDA. Each round a D3D11 shader writes
//        a pattern, CUDA reads and checks it and overwrites it, D3D11 reads
//        CUDA's value back.
//
// usage: d3d11_test [-t d3d11,vk,cuda] [-r ROUNDS] [-B FILE] [-v] [-h]
//   -t  tests to run, comma separated (default all)
//   -r  interop rounds (default 100)
//
// CHECK names: d3d11-feature-level, d3d11-compute, d3d11-compute-fp32,
// d3d11-upload-readback, d3d11-clear-readback, vk-d3d11-same-adapter,
// d3d11-to-vulkan-texture, vulkan-to-d3d11-texture, d3d11-vulkan-fence,
// d3d11-cuda-buffer; a test that cannot be set up reports <test>-setup FAIL.
// -B keys: d3d11_dispatch_roundtrip_us, d3d11_compute_tflops,
// d3d11_copy_gbps, d3d11_upload_gbps, d3d11_vk_roundtrip_us,
// d3d11_cuda_roundtrip_us.
//
// SKIP when there is no NVIDIA adapter. Needs d3dcompiler_47.dll (part of
// Windows 10 and 11), vulkan-1.dll and nvcuda.dll (NVIDIA driver).

#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <initguid.h>

#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>

#include <getopt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../gpu_test.h"

#define T_WORDS (1u << 20)
#define T_BIG_BYTES (256u << 20)
#define T_RT_SIZE 512u
#define T_TEX_SIZE 256u
#define T_IDLE_TIMEOUT_MS 10000.0
#define T_FLOPS_LOOPS 4096u

typedef HRESULT(WINAPI *t_compile_fn)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *,
                                      ID3DInclude *, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob **,
                                      ID3DBlob **);

struct t_d3d {
    IDXGIAdapter1 *adapter;
    ID3D11Device *dev;
    ID3D11Device5 *dev5;
    ID3D11DeviceContext *ctx;
    ID3D11DeviceContext4 *ctx4;
    ID3D11Buffer *constants;
    ID3D11Query *idle_query;
    t_compile_fn compile;
    int verbose;
    int rounds;
};

static const char t_cs_pattern[] =
    "RWByteAddressBuffer o : register(u0);\n"
    "cbuffer c : register(b0) { uint k; }\n"
    "[numthreads(256, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "    o.Store(id.x * 4, id.x * 3u + k);\n"
    "}\n";

static const char t_cs_flops[] =
    "RWByteAddressBuffer o : register(u0);\n"
    "cbuffer c : register(b0) { uint n; }\n"
    "[numthreads(256, 1, 1)] void main(uint3 id : SV_DispatchThreadID) {\n"
    "    float a = 1, b = 1, c = 1, d = 1, e = 1, f = 1, g = 1, h = 1;\n"
    "    [loop] for (uint i = 0; i < n; i++) {\n"
    "        a = a * .5 + .5; b = b * .5 + .5; c = c * .5 + .5; d = d * .5 + .5;\n"
    "        e = e * .5 + .5; f = f * .5 + .5; g = g * .5 + .5; h = h * .5 + .5;\n"
    "    }\n"
    "    o.Store(id.x * 4, asuint(a + b + c + d + e + f + g + h));\n"
    "}\n";

// Releases any COM object: every interface starts with IUnknown.
static void release(void *object) {
    if (object != NULL) {
        IUnknown_Release((IUnknown *)object);
    }
}

static int hr_ok(HRESULT hr, const char *what) {
    if (SUCCEEDED(hr)) {
        return 0;
    }
    fprintf(stderr, "error: %s failed: HRESULT 0x%08lx\n", what, (unsigned long)hr);
    return -1;
}

static int vk_ok(VkResult r, const char *what) {
    if (r == VK_SUCCESS) {
        return 0;
    }
    fprintf(stderr, "error: %s failed: VkResult %d\n", what, (int)r);
    return -1;
}

static double t_now_ms(void) {
    return gt_now_ms();
}

// ---------------------------------------------------------------- D3D11 helpers

static int make_shader(struct t_d3d *t, const char *src, ID3D11ComputeShader **out) {
    ID3DBlob *code = NULL;
    ID3DBlob *errors = NULL;
    HRESULT hr =
        t->compile(src, strlen(src), "cs", NULL, NULL, "main", "cs_5_0", 0, 0, &code, &errors);
    int rc;

    if (FAILED(hr)) {
        fprintf(stderr, "error: D3DCompile failed: 0x%08lx %s\n", (unsigned long)hr,
                errors != NULL ? (const char *)ID3D10Blob_GetBufferPointer(errors) : "");
        release(errors);
        return -1;
    }
    rc = hr_ok(ID3D11Device_CreateComputeShader(t->dev, ID3D10Blob_GetBufferPointer(code),
                                                ID3D10Blob_GetBufferSize(code), NULL, out),
               "CreateComputeShader");
    release(code);
    release(errors);
    return rc;
}

static int make_buffer(struct t_d3d *t, UINT size, UINT bind, UINT misc, D3D11_USAGE usage,
                       UINT cpu, ID3D11Buffer **out) {
    D3D11_BUFFER_DESC desc = {0};

    desc.ByteWidth = size;
    desc.Usage = usage;
    desc.BindFlags = bind;
    desc.CPUAccessFlags = cpu;
    desc.MiscFlags = misc;
    return hr_ok(ID3D11Device_CreateBuffer(t->dev, &desc, NULL, out), "CreateBuffer");
}

// A raw UAV buffer of `words` 32-bit words and a staging copy for readback.
static int make_uav_buffer(struct t_d3d *t, UINT words, ID3D11Buffer **buf,
                           ID3D11UnorderedAccessView **uav, ID3D11Buffer **staging) {
    D3D11_UNORDERED_ACCESS_VIEW_DESC view = {0};

    if (make_buffer(t, words * 4, D3D11_BIND_UNORDERED_ACCESS,
                    D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, D3D11_USAGE_DEFAULT, 0, buf) != 0) {
        return -1;
    }
    if (staging != NULL &&
        make_buffer(t, words * 4, 0, 0, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ, staging) != 0) {
        return -1;
    }
    view.Format = DXGI_FORMAT_R32_TYPELESS;
    view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    view.Buffer.NumElements = words;
    view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
    return hr_ok(ID3D11Device_CreateUnorderedAccessView(t->dev, (ID3D11Resource *)*buf, &view, uav),
                 "CreateUnorderedAccessView");
}

static void set_constant(struct t_d3d *t, UINT value) {
    UINT data[4] = {value, 0, 0, 0};

    ID3D11DeviceContext_UpdateSubresource(t->ctx, (ID3D11Resource *)t->constants, 0, NULL, data, 0,
                                          0);
}

// Waits until the GPU has finished all submitted work.
static int wait_idle(struct t_d3d *t) {
    BOOL done = FALSE;
    double start = t_now_ms();

    ID3D11DeviceContext_End(t->ctx, (ID3D11Asynchronous *)t->idle_query);
    ID3D11DeviceContext_Flush(t->ctx);
    while (ID3D11DeviceContext_GetData(t->ctx, (ID3D11Asynchronous *)t->idle_query, &done,
                                       sizeof(done), 0) != S_OK) {
        if (t_now_ms() - start > T_IDLE_TIMEOUT_MS) {
            fprintf(stderr, "error: GPU not idle after %.0f ms\n", T_IDLE_TIMEOUT_MS);
            return -1;
        }
        YieldProcessor();
    }
    return 0;
}

// Copies src to staging and maps it for reading; NULL on failure.
static const uint32_t *map_copy(struct t_d3d *t, ID3D11Resource *src, ID3D11Resource *staging) {
    D3D11_MAPPED_SUBRESOURCE mapped;

    ID3D11DeviceContext_CopyResource(t->ctx, staging, src);
    if (hr_ok(ID3D11DeviceContext_Map(t->ctx, staging, 0, D3D11_MAP_READ, 0, &mapped), "Map") !=
        0) {
        return NULL;
    }
    return mapped.pData;
}

// Index of the first word that differs from `base + i * step`, or `words`.
static UINT first_mismatch(const uint32_t *p, UINT words, uint32_t base, uint32_t step) {
    for (UINT i = 0; i < words; i++) {
        if (p[i] != base + i * step) {
            return i;
        }
    }
    return words;
}

// ---------------------------------------------------------------- d3d11

struct t_d3d_res {
    ID3D11ComputeShader *pattern;
    ID3D11ComputeShader *flops;
    ID3D11Buffer *out;
    ID3D11Buffer *staging;
    ID3D11UnorderedAccessView *uav;
    ID3D11Buffer *big[2];
    ID3D11Texture2D *rt;
    ID3D11Texture2D *rt_staging;
    ID3D11RenderTargetView *rtv;
    uint32_t *upload;
};

static void d3d_res_free(struct t_d3d_res *r) {
    release(r->pattern);
    release(r->flops);
    release(r->out);
    release(r->staging);
    release(r->uav);
    release(r->big[0]);
    release(r->big[1]);
    release(r->rt);
    release(r->rt_staging);
    release(r->rtv);
    free(r->upload);
}

static int d3d_compute(struct t_d3d *t, struct t_d3d_res *r) {
    ID3D11DeviceContext_CSSetUnorderedAccessViews(t->ctx, 0, 1, &r->uav, NULL);
    ID3D11DeviceContext_CSSetConstantBuffers(t->ctx, 0, 1, &t->constants);
    ID3D11DeviceContext_CSSetShader(t->ctx, r->pattern, NULL, 0);
    set_constant(t, 7);
    ID3D11DeviceContext_Dispatch(t->ctx, T_WORDS / 256, 1, 1);
    const uint32_t *p = map_copy(t, (ID3D11Resource *)r->out, (ID3D11Resource *)r->staging);
    if (p == NULL) {
        return -1;
    }
    UINT bad = first_mismatch(p, T_WORDS, 7, 3);
    if (bad == T_WORDS) {
        gt_check("d3d11-compute", 1, "%u words", T_WORDS);
    } else {
        gt_check("d3d11-compute", 0, "word %u is 0x%08x", bad, p[bad]);
    }
    ID3D11DeviceContext_Unmap(t->ctx, (ID3D11Resource *)r->staging, 0);

    // Round trip of one tiny dispatch.
    for (int i = 0; i < 20; i++) {
        ID3D11DeviceContext_Dispatch(t->ctx, 1, 1, 1);
        if (wait_idle(t) != 0) {
            return -1;
        }
    }
    double start = t_now_ms();
    for (int i = 0; i < 500; i++) {
        ID3D11DeviceContext_Dispatch(t->ctx, 1, 1, 1);
        if (wait_idle(t) != 0) {
            return -1;
        }
    }
    gt_bench("d3d11_dispatch_roundtrip_us", (t_now_ms() - start) * 1e3 / 500, "us");
    return 0;
}

static int d3d_flops(struct t_d3d *t, struct t_d3d_res *r) {
    const int iterations = 30;

    ID3D11DeviceContext_CSSetShader(t->ctx, r->flops, NULL, 0);
    set_constant(t, T_FLOPS_LOOPS);
    ID3D11DeviceContext_Dispatch(t->ctx, T_WORDS / 256, 1, 1);
    if (wait_idle(t) != 0) {
        return -1;
    }
    double start = t_now_ms();
    for (int i = 0; i < iterations; i++) {
        ID3D11DeviceContext_Dispatch(t->ctx, T_WORDS / 256, 1, 1);
    }
    if (wait_idle(t) != 0) {
        return -1;
    }
    double ms = t_now_ms() - start;
    // 8 chains x (mul + add) = 16 FLOP per loop and thread.
    gt_bench("d3d11_compute_tflops",
             iterations * (double)T_WORDS * T_FLOPS_LOOPS * 16 / (ms * 1e-3) / 1e12, "TFLOP/s");
    const uint32_t *p = map_copy(t, (ID3D11Resource *)r->out, (ID3D11Resource *)r->staging);
    if (p == NULL) {
        return -1;
    }
    UINT bad = first_mismatch(p, T_WORDS, 0x41000000u, 0); // 8.0f
    if (bad == T_WORDS) {
        gt_check("d3d11-compute-fp32", 1, "%u results are 8.0", T_WORDS);
    } else {
        gt_check("d3d11-compute-fp32", 0, "word %u is 0x%08x", bad, p[bad]);
    }
    ID3D11DeviceContext_Unmap(t->ctx, (ID3D11Resource *)r->staging, 0);
    return 0;
}

static int d3d_bandwidth(struct t_d3d *t, struct t_d3d_res *r) {
    for (int i = 0; i < 2; i++) {
        if (make_buffer(t, T_BIG_BYTES, D3D11_BIND_UNORDERED_ACCESS,
                        D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, D3D11_USAGE_DEFAULT, 0,
                        &r->big[i]) != 0) {
            return -1;
        }
    }
    ID3D11DeviceContext_CopyResource(t->ctx, (ID3D11Resource *)r->big[1],
                                     (ID3D11Resource *)r->big[0]);
    if (wait_idle(t) != 0) {
        return -1;
    }
    double start = t_now_ms();
    for (int i = 0; i < 20; i++) {
        ID3D11DeviceContext_CopyResource(t->ctx, (ID3D11Resource *)r->big[1],
                                         (ID3D11Resource *)r->big[0]);
    }
    if (wait_idle(t) != 0) {
        return -1;
    }
    gt_bench("d3d11_copy_gbps", 20.0 * 2 * T_BIG_BYTES / ((t_now_ms() - start) * 1e-3) / 1e9,
             "GB/s");

    r->upload = malloc(T_WORDS * 4);
    if (r->upload == NULL) {
        fprintf(stderr, "error: out of memory\n");
        return -1;
    }
    for (UINT i = 0; i < T_WORDS; i++) {
        r->upload[i] = i ^ 0x5a5a5a5au;
    }
    start = t_now_ms();
    for (int i = 0; i < 50; i++) {
        ID3D11DeviceContext_UpdateSubresource(t->ctx, (ID3D11Resource *)r->out, 0, NULL, r->upload,
                                              0, 0);
    }
    if (wait_idle(t) != 0) {
        return -1;
    }
    gt_bench("d3d11_upload_gbps", 50.0 * T_WORDS * 4 / ((t_now_ms() - start) * 1e-3) / 1e9, "GB/s");
    const uint32_t *p = map_copy(t, (ID3D11Resource *)r->out, (ID3D11Resource *)r->staging);
    if (p == NULL) {
        return -1;
    }
    gt_check("d3d11-upload-readback", memcmp(p, r->upload, T_WORDS * 4) == 0, "%u words", T_WORDS);
    ID3D11DeviceContext_Unmap(t->ctx, (ID3D11Resource *)r->staging, 0);
    return 0;
}

static int d3d_clear(struct t_d3d *t, struct t_d3d_res *r) {
    D3D11_TEXTURE2D_DESC desc = {0};
    D3D11_MAPPED_SUBRESOURCE mapped;
    const FLOAT green[4] = {0, 1, 0, 1};
    UINT bad_x = T_RT_SIZE;
    UINT bad_y = 0;

    desc.Width = T_RT_SIZE;
    desc.Height = T_RT_SIZE;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET;
    if (hr_ok(ID3D11Device_CreateTexture2D(t->dev, &desc, NULL, &r->rt), "CreateTexture2D") != 0) {
        return -1;
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (hr_ok(ID3D11Device_CreateTexture2D(t->dev, &desc, NULL, &r->rt_staging),
              "CreateTexture2D staging") != 0 ||
        hr_ok(ID3D11Device_CreateRenderTargetView(t->dev, (ID3D11Resource *)r->rt, NULL, &r->rtv),
              "CreateRenderTargetView") != 0) {
        return -1;
    }
    ID3D11DeviceContext_ClearRenderTargetView(t->ctx, r->rtv, green);
    ID3D11DeviceContext_CopyResource(t->ctx, (ID3D11Resource *)r->rt_staging,
                                     (ID3D11Resource *)r->rt);
    if (hr_ok(ID3D11DeviceContext_Map(t->ctx, (ID3D11Resource *)r->rt_staging, 0, D3D11_MAP_READ, 0,
                                      &mapped),
              "Map render target") != 0) {
        return -1;
    }
    for (UINT y = 0; y < T_RT_SIZE && bad_x == T_RT_SIZE; y++) {
        const uint32_t *row =
            (const uint32_t *)((const uint8_t *)mapped.pData + y * mapped.RowPitch);

        for (UINT x = 0; x < T_RT_SIZE; x++) {
            if (row[x] != 0xff00ff00u) {
                bad_x = x;
                bad_y = y;
                break;
            }
        }
    }
    ID3D11DeviceContext_Unmap(t->ctx, (ID3D11Resource *)r->rt_staging, 0);
    if (bad_x == T_RT_SIZE) {
        gt_check("d3d11-clear-readback", 1, "%ux%u pixels", T_RT_SIZE, T_RT_SIZE);
    } else {
        gt_check("d3d11-clear-readback", 0, "pixel %u,%u differs", bad_x, bad_y);
    }
    return 0;
}

static int test_d3d11(struct t_d3d *t) {
    struct t_d3d_res r;
    int rc = -1;

    memset(&r, 0, sizeof(r));
    if (make_shader(t, t_cs_pattern, &r.pattern) != 0 ||
        make_shader(t, t_cs_flops, &r.flops) != 0 ||
        make_uav_buffer(t, T_WORDS, &r.out, &r.uav, &r.staging) != 0) {
        goto out;
    }
    if (d3d_compute(t, &r) != 0 || d3d_flops(t, &r) != 0 || d3d_bandwidth(t, &r) != 0 ||
        d3d_clear(t, &r) != 0) {
        goto out;
    }
    rc = 0;
out:
    ID3D11DeviceContext_CSSetShader(t->ctx, NULL, NULL, 0);
    d3d_res_free(&r);
    return rc;
}

// ---------------------------------------------------------------- vulkan

struct t_vk {
    ID3D11Texture2D *tex;
    ID3D11Texture2D *staging;
    ID3D11RenderTargetView *rtv;
    ID3D11Fence *fence;
    HANDLE tex_handle;
    HANDLE fence_handle;
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    VkImage image;
    VkDeviceMemory image_mem;
    VkBuffer readback;
    VkDeviceMemory readback_mem;
    void *readback_ptr;
    VkSemaphore sem;
    VkCommandPool pool;
    VkCommandBuffer cmd[2];
    VkFence done;
};

static void vk_free(struct t_vk *v) {
    if (v->dev != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(v->dev);
        if (v->done != VK_NULL_HANDLE) {
            vkDestroyFence(v->dev, v->done, NULL);
        }
        if (v->pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(v->dev, v->pool, NULL);
        }
        if (v->sem != VK_NULL_HANDLE) {
            vkDestroySemaphore(v->dev, v->sem, NULL);
        }
        if (v->readback != VK_NULL_HANDLE) {
            vkDestroyBuffer(v->dev, v->readback, NULL);
        }
        if (v->readback_mem != VK_NULL_HANDLE) {
            vkFreeMemory(v->dev, v->readback_mem, NULL);
        }
        if (v->image != VK_NULL_HANDLE) {
            vkDestroyImage(v->dev, v->image, NULL);
        }
        if (v->image_mem != VK_NULL_HANDLE) {
            vkFreeMemory(v->dev, v->image_mem, NULL);
        }
        vkDestroyDevice(v->dev, NULL);
    }
    if (v->instance != VK_NULL_HANDLE) {
        vkDestroyInstance(v->instance, NULL);
    }
    if (v->tex_handle != NULL) {
        CloseHandle(v->tex_handle);
    }
    if (v->fence_handle != NULL) {
        CloseHandle(v->fence_handle);
    }
    release(v->fence);
    release(v->rtv);
    release(v->staging);
    release(v->tex);
}

// The shared texture, its staging copy, and the shared fence.
static int vk_d3d_objects(struct t_d3d *t, struct t_vk *v) {
    D3D11_TEXTURE2D_DESC desc = {0};
    IDXGIResource1 *shared = NULL;
    int rc;

    desc.Width = T_TEX_SIZE;
    desc.Height = T_TEX_SIZE;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
    if (hr_ok(ID3D11Device_CreateTexture2D(t->dev, &desc, NULL, &v->tex), "CreateTexture2D") != 0 ||
        hr_ok(ID3D11Device_CreateRenderTargetView(t->dev, (ID3D11Resource *)v->tex, NULL, &v->rtv),
              "CreateRenderTargetView") != 0 ||
        hr_ok(ID3D11Texture2D_QueryInterface(v->tex, &IID_IDXGIResource1, (void **)&shared),
              "QueryInterface IDXGIResource1") != 0) {
        return -1;
    }
    rc = hr_ok(IDXGIResource1_CreateSharedHandle(
                   shared, NULL, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, NULL,
                   &v->tex_handle),
               "CreateSharedHandle texture");
    release(shared);
    if (rc != 0) {
        return -1;
    }
    if (hr_ok(ID3D11Device5_CreateFence(t->dev5, 0, D3D11_FENCE_FLAG_SHARED, &IID_ID3D11Fence,
                                        (void **)&v->fence),
              "CreateFence") != 0 ||
        hr_ok(ID3D11Fence_CreateSharedHandle(v->fence, NULL, GENERIC_ALL, NULL, &v->fence_handle),
              "CreateSharedHandle fence") != 0) {
        return -1;
    }
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0;
    return hr_ok(ID3D11Device_CreateTexture2D(t->dev, &desc, NULL, &v->staging),
                 "CreateTexture2D staging");
}

// Instance and device with Win32 external memory and semaphores; checks that
// Vulkan picked the D3D11 adapter.
static int vk_device(struct t_d3d *t, struct t_vk *v) {
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                             .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo inst = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                 .pApplicationInfo = &app};
    VkPhysicalDevice devices[8];
    uint32_t count = 8;
    DXGI_ADAPTER_DESC1 adapter;
    int found = 0;

    if (vk_ok(vkCreateInstance(&inst, NULL, &v->instance), "vkCreateInstance") != 0) {
        return -1;
    }
    VkResult r = vkEnumeratePhysicalDevices(v->instance, &count, devices);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        return vk_ok(r, "vkEnumeratePhysicalDevices");
    }
    IDXGIAdapter1_GetDesc1(t->adapter, &adapter);
    for (uint32_t i = 0; i < count && !found; i++) {
        VkPhysicalDeviceIDProperties id = {.sType =
                                               VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
        VkPhysicalDeviceProperties2 props = {
            .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id};

        vkGetPhysicalDeviceProperties2(devices[i], &props);
        if (id.deviceLUIDValid &&
            memcmp(id.deviceLUID, &adapter.AdapterLuid, sizeof(adapter.AdapterLuid)) == 0) {
            v->phys = devices[i];
            found = 1;
        }
    }
    gt_check("vk-d3d11-same-adapter", found, "%u Vulkan devices", count);
    if (!found) {
        return -1;
    }

    const char *extensions[] = {"VK_KHR_external_memory_win32", "VK_KHR_external_semaphore_win32"};
    const float priority = 1.0f;
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .timelineSemaphore = 1};
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                     .queueCount = 1,
                                     .pQueuePriorities = &priority};
    VkDeviceCreateInfo dev = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                              .pNext = &f12,
                              .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &queue,
                              .enabledExtensionCount = 2,
                              .ppEnabledExtensionNames = extensions};
    if (vk_ok(vkCreateDevice(v->phys, &dev, NULL, &v->dev), "vkCreateDevice") != 0) {
        return -1;
    }
    vkGetDeviceQueue(v->dev, 0, 0, &v->queue);
    return 0;
}

static uint32_t memory_type(struct t_vk *v, uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties props;

    vkGetPhysicalDeviceMemoryProperties(v->phys, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; i++) {
        if ((bits >> i & 1) && (props.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return UINT32_MAX;
}

// Imports the D3D11 texture and fence; creates a host-visible readback buffer.
static int vk_import(struct t_vk *v) {
    PFN_vkGetMemoryWin32HandlePropertiesKHR get_props =
        (PFN_vkGetMemoryWin32HandlePropertiesKHR)vkGetDeviceProcAddr(
            v->dev, "vkGetMemoryWin32HandlePropertiesKHR");
    PFN_vkImportSemaphoreWin32HandleKHR import_sem =
        (PFN_vkImportSemaphoreWin32HandleKHR)vkGetDeviceProcAddr(v->dev,
                                                                 "vkImportSemaphoreWin32HandleKHR");
    VkExternalMemoryImageCreateInfo ext = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT};
    VkImageCreateInfo image = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                               .pNext = &ext,
                               .imageType = VK_IMAGE_TYPE_2D,
                               .format = VK_FORMAT_R8G8B8A8_UNORM,
                               .extent = {T_TEX_SIZE, T_TEX_SIZE, 1},
                               .mipLevels = 1,
                               .arrayLayers = 1,
                               .samples = VK_SAMPLE_COUNT_1_BIT,
                               .tiling = VK_IMAGE_TILING_OPTIMAL,
                               .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    VkMemoryWin32HandlePropertiesKHR handle_props = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_WIN32_HANDLE_PROPERTIES_KHR};
    VkMemoryRequirements req;

    if (get_props == NULL || import_sem == NULL) {
        fprintf(stderr, "error: Win32 external memory or semaphore functions missing\n");
        return -1;
    }
    if (vk_ok(vkCreateImage(v->dev, &image, NULL, &v->image), "vkCreateImage") != 0) {
        return -1;
    }
    vkGetImageMemoryRequirements(v->dev, v->image, &req);
    if (vk_ok(get_props(v->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT, v->tex_handle,
                        &handle_props),
              "vkGetMemoryWin32HandlePropertiesKHR") != 0) {
        return -1;
    }
    VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, .image = v->image};
    VkImportMemoryWin32HandleInfoKHR import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR,
        .pNext = &dedicated,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT,
        .handle = v->tex_handle};
    VkMemoryAllocateInfo alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &import,
        .allocationSize = req.size,
        .memoryTypeIndex = memory_type(v, req.memoryTypeBits & handle_props.memoryTypeBits, 0)};
    if (alloc.memoryTypeIndex == UINT32_MAX) {
        fprintf(stderr, "error: no memory type for the imported texture\n");
        return -1;
    }
    if (vk_ok(vkAllocateMemory(v->dev, &alloc, NULL, &v->image_mem), "vkAllocateMemory import") !=
            0 ||
        vk_ok(vkBindImageMemory(v->dev, v->image, v->image_mem, 0), "vkBindImageMemory") != 0) {
        return -1;
    }

    VkBufferCreateInfo buf = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              .size = T_TEX_SIZE * T_TEX_SIZE * 4,
                              .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vk_ok(vkCreateBuffer(v->dev, &buf, NULL, &v->readback), "vkCreateBuffer") != 0) {
        return -1;
    }
    vkGetBufferMemoryRequirements(v->dev, v->readback, &req);
    VkMemoryAllocateInfo host = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                 .allocationSize = req.size,
                                 .memoryTypeIndex =
                                     memory_type(v, req.memoryTypeBits,
                                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    if (host.memoryTypeIndex == UINT32_MAX ||
        vk_ok(vkAllocateMemory(v->dev, &host, NULL, &v->readback_mem), "vkAllocateMemory") != 0 ||
        vk_ok(vkBindBufferMemory(v->dev, v->readback, v->readback_mem, 0), "vkBindBufferMemory") !=
            0 ||
        vk_ok(vkMapMemory(v->dev, v->readback_mem, 0, VK_WHOLE_SIZE, 0, &v->readback_ptr),
              "vkMapMemory") != 0) {
        return -1;
    }

    VkSemaphoreTypeCreateInfo timeline = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                          .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    VkSemaphoreCreateInfo sem = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
                                 .pNext = &timeline};
    if (vk_ok(vkCreateSemaphore(v->dev, &sem, NULL, &v->sem), "vkCreateSemaphore") != 0) {
        return -1;
    }
    VkImportSemaphoreWin32HandleInfoKHR sem_import = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR,
        .semaphore = v->sem,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D11_FENCE_BIT,
        .handle = v->fence_handle};
    return vk_ok(import_sem(v->dev, &sem_import), "vkImportSemaphoreWin32HandleKHR");
}

// cmd[0]: acquire the image from D3D11 and copy it into the readback buffer.
// cmd[1]: clear it red and release it back to D3D11.
static int vk_record(struct t_vk *v) {
    VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    VkCommandBufferAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                         .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                                         .commandBufferCount = 2};
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkFenceCreateInfo fence = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    if (vk_ok(vkCreateCommandPool(v->dev, &pool, NULL, &v->pool), "vkCreateCommandPool") != 0) {
        return -1;
    }
    alloc.commandPool = v->pool;
    if (vk_ok(vkAllocateCommandBuffers(v->dev, &alloc, v->cmd), "vkAllocateCommandBuffers") != 0 ||
        vk_ok(vkCreateFence(v->dev, &fence, NULL, &v->done), "vkCreateFence") != 0 ||
        vk_ok(vkBeginCommandBuffer(v->cmd[0], &begin), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    VkImageMemoryBarrier acquire = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                                    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                                    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
                                    .dstQueueFamilyIndex = 0,
                                    .image = v->image,
                                    .subresourceRange = range};
    vkCmdPipelineBarrier(v->cmd[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &acquire);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .imageExtent = {T_TEX_SIZE, T_TEX_SIZE, 1}};
    vkCmdCopyImageToBuffer(v->cmd[0], v->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, v->readback,
                           1, &copy);
    VkBufferMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                     .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                     .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                                     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                     .buffer = v->readback,
                                     .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(v->cmd[0], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                         0, NULL, 1, &to_host, 0, NULL);
    if (vk_ok(vkEndCommandBuffer(v->cmd[0]), "vkEndCommandBuffer") != 0 ||
        vk_ok(vkBeginCommandBuffer(v->cmd[1], &begin), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    VkImageMemoryBarrier to_dst = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                   .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                   .image = v->image,
                                   .subresourceRange = range};
    vkCmdPipelineBarrier(v->cmd[1], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &to_dst);
    VkClearColorValue red = {.float32 = {1, 0, 0, 1}};
    vkCmdClearColorImage(v->cmd[1], v->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1,
                         &range);
    VkImageMemoryBarrier release_img = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                                        .srcQueueFamilyIndex = 0,
                                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
                                        .image = v->image,
                                        .subresourceRange = range};
    vkCmdPipelineBarrier(v->cmd[1], VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1,
                         &release_img);
    return vk_ok(vkEndCommandBuffer(v->cmd[1]), "vkEndCommandBuffer");
}

// Index of the first pixel of the mapped D3D11 texture that is not red, or
// the pixel count.
static UINT d3d_first_not_red(const D3D11_MAPPED_SUBRESOURCE *mapped) {
    for (UINT y = 0; y < T_TEX_SIZE; y++) {
        const uint32_t *row =
            (const uint32_t *)((const uint8_t *)mapped->pData + y * mapped->RowPitch);

        for (UINT x = 0; x < T_TEX_SIZE; x++) {
            if (row[x] != 0xff0000ffu) {
                return y * T_TEX_SIZE + x;
            }
        }
    }
    return T_TEX_SIZE * T_TEX_SIZE;
}

// One round: D3D11 clears (value depends on the round) and signals `wait`,
// Vulkan reads and clears red and signals `signal`, D3D11 reads red.
static int vk_round(struct t_d3d *t, struct t_vk *v, int round, uint64_t wait, uint64_t signal,
                    int *vk_good, int *d3d_good) {
    FLOAT color[4] = {(float)(round & 0xff) / 255.0f, 128 / 255.0f, 191 / 255.0f, 1.0f};
    uint32_t want = 0xffbf8000u | (uint32_t)(round & 0xff);
    D3D11_MAPPED_SUBRESOURCE mapped;
    const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TRANSFER_BIT;

    ID3D11DeviceContext_ClearRenderTargetView(t->ctx, v->rtv, color);
    if (hr_ok(ID3D11DeviceContext4_Signal(t->ctx4, v->fence, wait), "Signal") != 0) {
        return -1;
    }
    ID3D11DeviceContext_Flush(t->ctx);
    VkTimelineSemaphoreSubmitInfo values = {.sType =
                                                VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO,
                                            .waitSemaphoreValueCount = 1,
                                            .pWaitSemaphoreValues = &wait,
                                            .signalSemaphoreValueCount = 1,
                                            .pSignalSemaphoreValues = &signal};
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                           .pNext = &values,
                           .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &v->sem,
                           .pWaitDstStageMask = &stage,
                           .commandBufferCount = 2,
                           .pCommandBuffers = v->cmd,
                           .signalSemaphoreCount = 1,
                           .pSignalSemaphores = &v->sem};
    if (vk_ok(vkQueueSubmit(v->queue, 1, &submit, v->done), "vkQueueSubmit") != 0 ||
        hr_ok(ID3D11DeviceContext4_Wait(t->ctx4, v->fence, signal), "Wait") != 0) {
        return -1;
    }
    ID3D11DeviceContext_CopyResource(t->ctx, (ID3D11Resource *)v->staging,
                                     (ID3D11Resource *)v->tex);
    if (hr_ok(ID3D11DeviceContext_Map(t->ctx, (ID3D11Resource *)v->staging, 0, D3D11_MAP_READ, 0,
                                      &mapped),
              "Map") != 0) {
        return -1;
    }
    if (vk_ok(vkWaitForFences(v->dev, 1, &v->done, VK_TRUE, 10000000000ull), "vkWaitForFences") !=
            0 ||
        vk_ok(vkResetFences(v->dev, 1, &v->done), "vkResetFences") != 0) {
        ID3D11DeviceContext_Unmap(t->ctx, (ID3D11Resource *)v->staging, 0);
        return -1;
    }
    const uint32_t *vk_pixels = v->readback_ptr;
    for (UINT i = 0; i < T_TEX_SIZE * T_TEX_SIZE && *vk_good; i++) {
        if (vk_pixels[i] != want) {
            fprintf(stderr, "round %d: Vulkan read 0x%08x at %u, want 0x%08x\n", round,
                    vk_pixels[i], i, want);
            *vk_good = 0;
        }
    }
    UINT bad = d3d_first_not_red(&mapped);
    if (bad != T_TEX_SIZE * T_TEX_SIZE && *d3d_good) {
        fprintf(stderr, "round %d: D3D11 read another value at pixel %u\n", round, bad);
        *d3d_good = 0;
    }
    ID3D11DeviceContext_Unmap(t->ctx, (ID3D11Resource *)v->staging, 0);
    return 0;
}

static int test_vk(struct t_d3d *t) {
    struct t_vk v;
    int vk_good = 1;
    int d3d_good = 1;
    uint64_t value = 0;
    int rc = -1;

    memset(&v, 0, sizeof(v));
    if (t->dev5 == NULL || t->ctx4 == NULL) {
        fprintf(stderr, "error: no ID3D11Device5 or ID3D11DeviceContext4\n");
        goto out;
    }
    if (vk_d3d_objects(t, &v) != 0 || vk_device(t, &v) != 0 || vk_import(&v) != 0 ||
        vk_record(&v) != 0) {
        goto out;
    }
    double start = t_now_ms();
    int round = 0;
    for (; round < t->rounds && vk_good && d3d_good; round++) {
        uint64_t wait = ++value;
        uint64_t signal = ++value;

        if (vk_round(t, &v, round, wait, signal, &vk_good, &d3d_good) != 0) {
            goto out;
        }
    }
    gt_bench("d3d11_vk_roundtrip_us", (t_now_ms() - start) * 1e3 / round, "us");
    gt_check("d3d11-to-vulkan-texture", vk_good, "%d rounds", round);
    gt_check("vulkan-to-d3d11-texture", d3d_good, "%d rounds", round);
    UINT64 completed = ID3D11Fence_GetCompletedValue(v.fence);
    gt_check("d3d11-vulkan-fence", completed == value, "completed %llu, last signal %llu",
             (unsigned long long)completed, (unsigned long long)value);
    rc = 0;
out:
    vk_free(&v);
    return rc;
}

// ---------------------------------------------------------------- cuda

typedef int t_cu_result;
typedef int t_cu_device;
typedef void *t_cu_context;
typedef void *t_cu_resource;
typedef unsigned long long t_cu_ptr;

struct t_cuda {
    HMODULE library;
    t_cu_result (*cuInit)(unsigned int);
    t_cu_result (*cuD3D11GetDevice)(t_cu_device *, IDXGIAdapter *);
    t_cu_result (*cuCtxCreate_v2)(t_cu_context *, unsigned int, t_cu_device);
    t_cu_result (*cuCtxDestroy_v2)(t_cu_context);
    t_cu_result (*cuGraphicsD3D11RegisterResource)(t_cu_resource *, ID3D11Resource *, unsigned int);
    t_cu_result (*cuGraphicsUnregisterResource)(t_cu_resource);
    t_cu_result (*cuGraphicsMapResources)(unsigned int, t_cu_resource *, void *);
    t_cu_result (*cuGraphicsUnmapResources)(unsigned int, t_cu_resource *, void *);
    t_cu_result (*cuGraphicsResourceGetMappedPointer_v2)(t_cu_ptr *, size_t *, t_cu_resource);
    t_cu_result (*cuMemcpyDtoH_v2)(void *, t_cu_ptr, size_t);
    t_cu_result (*cuMemsetD32_v2)(t_cu_ptr, unsigned int, size_t);
};

static int cu_ok(t_cu_result r, const char *what) {
    if (r == 0) {
        return 0;
    }
    fprintf(stderr, "error: %s failed: CUresult %d\n", what, r);
    return -1;
}

static int cuda_load(struct t_cuda *cu) {
    struct {
        const char *name;
        void *slot;
    } symbols[] = {
        {"cuInit", &cu->cuInit},
        {"cuD3D11GetDevice", &cu->cuD3D11GetDevice},
        {"cuCtxCreate_v2", &cu->cuCtxCreate_v2},
        {"cuCtxDestroy_v2", &cu->cuCtxDestroy_v2},
        {"cuGraphicsD3D11RegisterResource", &cu->cuGraphicsD3D11RegisterResource},
        {"cuGraphicsUnregisterResource", &cu->cuGraphicsUnregisterResource},
        {"cuGraphicsMapResources", &cu->cuGraphicsMapResources},
        {"cuGraphicsUnmapResources", &cu->cuGraphicsUnmapResources},
        {"cuGraphicsResourceGetMappedPointer_v2", &cu->cuGraphicsResourceGetMappedPointer_v2},
        {"cuMemcpyDtoH_v2", &cu->cuMemcpyDtoH_v2},
        {"cuMemsetD32_v2", &cu->cuMemsetD32_v2},
    };

    cu->library = LoadLibraryA("nvcuda.dll");
    if (cu->library == NULL) {
        fprintf(stderr, "error: LoadLibrary nvcuda.dll failed: %lu\n",
                (unsigned long)GetLastError());
        return -1;
    }
    for (size_t i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++) {
        FARPROC sym = GetProcAddress(cu->library, symbols[i].name);

        if (sym == NULL) {
            fprintf(stderr, "error: nvcuda.dll has no %s\n", symbols[i].name);
            return -1;
        }
        memcpy(symbols[i].slot, &sym, sizeof(sym));
    }
    return 0;
}

// One round: D3D11 writes base + 3 * i, CUDA checks it and writes a constant,
// D3D11 reads the constant back.
static int cuda_round(struct t_d3d *t, struct t_cuda *cu, t_cu_resource res, ID3D11Buffer *buf,
                      ID3D11Buffer *staging, uint32_t *host, int round, int *good) {
    t_cu_ptr ptr = 0;
    size_t size = 0;
    uint32_t mark = 0xc0ffee00u + (uint32_t)round;

    set_constant(t, (UINT)round);
    ID3D11DeviceContext_Dispatch(t->ctx, T_WORDS / 256, 1, 1);
    if (cu_ok(cu->cuGraphicsMapResources(1, &res, NULL), "cuGraphicsMapResources") != 0) {
        return -1;
    }
    int rc = cu_ok(cu->cuGraphicsResourceGetMappedPointer_v2(&ptr, &size, res),
                   "cuGraphicsResourceGetMappedPointer");
    if (rc == 0) {
        rc = cu_ok(cu->cuMemcpyDtoH_v2(host, ptr, T_WORDS * 4), "cuMemcpyDtoH");
    }
    if (rc == 0) {
        UINT bad = first_mismatch(host, T_WORDS, (uint32_t)round, 3);

        if (bad != T_WORDS && *good) {
            fprintf(stderr, "round %d: CUDA read 0x%08x at word %u\n", round, host[bad], bad);
            *good = 0;
        }
        rc = cu_ok(cu->cuMemsetD32_v2(ptr, mark, T_WORDS), "cuMemsetD32");
    }
    if (cu_ok(cu->cuGraphicsUnmapResources(1, &res, NULL), "cuGraphicsUnmapResources") != 0) {
        rc = -1;
    }
    if (rc != 0) {
        return -1;
    }
    const uint32_t *p = map_copy(t, (ID3D11Resource *)buf, (ID3D11Resource *)staging);
    if (p == NULL) {
        return -1;
    }
    UINT bad = first_mismatch(p, T_WORDS, mark, 0);
    if (bad != T_WORDS && *good) {
        fprintf(stderr, "round %d: D3D11 read 0x%08x at word %u\n", round, p[bad], bad);
        *good = 0;
    }
    ID3D11DeviceContext_Unmap(t->ctx, (ID3D11Resource *)staging, 0);
    return 0;
}

static int test_cuda(struct t_d3d *t) {
    struct t_cuda cu;
    ID3D11ComputeShader *pattern = NULL;
    ID3D11Buffer *buf = NULL;
    ID3D11Buffer *staging = NULL;
    ID3D11UnorderedAccessView *uav = NULL;
    t_cu_device device;
    t_cu_context ctx = NULL;
    t_cu_resource res = NULL;
    uint32_t *host = NULL;
    int good = 1;
    int rc = -1;

    memset(&cu, 0, sizeof(cu));
    host = malloc(T_WORDS * 4);
    if (host == NULL || cuda_load(&cu) != 0 || cu_ok(cu.cuInit(0), "cuInit") != 0 ||
        cu_ok(cu.cuD3D11GetDevice(&device, (IDXGIAdapter *)t->adapter), "cuD3D11GetDevice") != 0 ||
        cu_ok(cu.cuCtxCreate_v2(&ctx, 0, device), "cuCtxCreate") != 0) {
        goto out;
    }
    if (make_shader(t, t_cs_pattern, &pattern) != 0 ||
        make_uav_buffer(t, T_WORDS, &buf, &uav, &staging) != 0 ||
        cu_ok(cu.cuGraphicsD3D11RegisterResource(&res, (ID3D11Resource *)buf, 0),
              "cuGraphicsD3D11RegisterResource") != 0) {
        res = NULL;
        goto out;
    }
    ID3D11DeviceContext_CSSetUnorderedAccessViews(t->ctx, 0, 1, &uav, NULL);
    ID3D11DeviceContext_CSSetConstantBuffers(t->ctx, 0, 1, &t->constants);
    ID3D11DeviceContext_CSSetShader(t->ctx, pattern, NULL, 0);
    double start = t_now_ms();
    int round = 0;
    for (; round < t->rounds && good; round++) {
        if (cuda_round(t, &cu, res, buf, staging, host, round, &good) != 0) {
            goto out;
        }
    }
    gt_bench("d3d11_cuda_roundtrip_us", (t_now_ms() - start) * 1e3 / round, "us");
    gt_check("d3d11-cuda-buffer", good, "%d rounds of %u words", round, T_WORDS);
    rc = 0;
out:
    ID3D11DeviceContext_CSSetShader(t->ctx, NULL, NULL, 0);
    if (res != NULL) {
        cu_ok(cu.cuGraphicsUnregisterResource(res), "cuGraphicsUnregisterResource");
    }
    if (ctx != NULL) {
        cu_ok(cu.cuCtxDestroy_v2(ctx), "cuCtxDestroy");
    }
    if (cu.library != NULL) {
        FreeLibrary(cu.library);
    }
    release(uav);
    release(staging);
    release(buf);
    release(pattern);
    free(host);
    return rc;
}

// ---------------------------------------------------------------- main

// Creates the D3D11 device on the first NVIDIA adapter. Returns 0, -1 or
// GT_EXIT_SKIP.
static int d3d_open(struct t_d3d *t) {
    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0,
                                        D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    D3D_FEATURE_LEVEL level;
    IDXGIFactory1 *factory = NULL;
    IDXGIAdapter1 *adapter = NULL;
    HMODULE compiler = LoadLibraryA("d3dcompiler_47.dll");
    D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
    FARPROC compile;

    if (compiler == NULL || (compile = GetProcAddress(compiler, "D3DCompile")) == NULL) {
        fprintf(stderr, "error: d3dcompiler_47.dll or D3DCompile missing\n");
        return -1;
    }
    memcpy(&t->compile, &compile, sizeof(compile));
    if (hr_ok(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory), "CreateDXGIFactory1") !=
        0) {
        return -1;
    }
    for (UINT i = 0; IDXGIFactory1_EnumAdapters1(factory, i, &adapter) == S_OK; i++) {
        DXGI_ADAPTER_DESC1 desc;

        IDXGIAdapter1_GetDesc1(adapter, &desc);
        if (t->verbose) {
            fprintf(stderr, "adapter %u: %ls vendor 0x%04x, %llu MiB\n", i, desc.Description,
                    desc.VendorId, (unsigned long long)desc.DedicatedVideoMemory >> 20);
        }
        if (desc.VendorId == 0x10de && t->adapter == NULL) {
            t->adapter = adapter;
        } else {
            release(adapter);
        }
    }
    release(factory);
    if (t->adapter == NULL) {
        return gt_skip("no NVIDIA adapter");
    }
    if (hr_ok(D3D11CreateDevice((IDXGIAdapter *)t->adapter, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0,
                                levels, 4, D3D11_SDK_VERSION, &t->dev, &level, &t->ctx),
              "D3D11CreateDevice") != 0) {
        return -1;
    }
    gt_check("d3d11-feature-level", level >= D3D_FEATURE_LEVEL_11_1, "%x.%x", level >> 12,
             (level >> 8) & 0xf);
    ID3D11Device_QueryInterface(t->dev, &IID_ID3D11Device5, (void **)&t->dev5);
    ID3D11DeviceContext_QueryInterface(t->ctx, &IID_ID3D11DeviceContext4, (void **)&t->ctx4);
    if (make_buffer(t, 16, D3D11_BIND_CONSTANT_BUFFER, 0, D3D11_USAGE_DEFAULT, 0, &t->constants) !=
        0) {
        return -1;
    }
    return hr_ok(ID3D11Device_CreateQuery(t->dev, &query, &t->idle_query), "CreateQuery");
}

static void d3d_close(struct t_d3d *t) {
    release(t->idle_query);
    release(t->constants);
    release(t->ctx4);
    release(t->dev5);
    release(t->ctx);
    release(t->dev);
    release(t->adapter);
}

static void usage(FILE *out) {
    fprintf(out, "usage: d3d11_test [-t d3d11,vk,cuda] [-r ROUNDS] [-B FILE] [-v] [-h]\n");
}

static int wants(const char *list, const char *name) {
    size_t len = strlen(name);

    for (const char *p = list; p != NULL && *p != '\0';) {
        const char *comma = strchr(p, ',');
        size_t n = comma != NULL ? (size_t)(comma - p) : strlen(p);

        if (n == len && strncmp(p, name, len) == 0) {
            return 1;
        }
        p = comma != NULL ? comma + 1 : NULL;
    }
    return 0;
}

int main(int argc, char **argv) {
    struct t_d3d t;
    const char *tests = "d3d11,vk,cuda";
    const char *bench = NULL;
    int c;

    memset(&t, 0, sizeof(t));
    t.rounds = 100;
    while ((c = getopt(argc, argv, "t:r:B:vh")) != -1) {
        switch (c) {
        case 't':
            tests = optarg;
            break;
        case 'r':
            t.rounds = atoi(optarg);
            if (t.rounds < 1) {
                usage(stderr);
                return GT_EXIT_ERROR;
            }
            break;
        case 'B':
            bench = optarg;
            break;
        case 'v':
            t.verbose = 1;
            break;
        case 'h':
            usage(stdout);
            return GT_EXIT_PASS;
        default:
            usage(stderr);
            return GT_EXIT_ERROR;
        }
    }
    if (optind != argc || gt_bench_open(bench) != 0) {
        usage(stderr);
        return GT_EXIT_ERROR;
    }
    int rc = d3d_open(&t);
    if (rc != 0) {
        d3d_close(&t);
        gt_bench_close();
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    if (wants(tests, "d3d11") && test_d3d11(&t) != 0) {
        gt_check("d3d11-setup", 0, "see stderr");
    }
    if (wants(tests, "vk") && test_vk(&t) != 0) {
        gt_check("vk-setup", 0, "see stderr");
    }
    if (wants(tests, "cuda") && test_cuda(&t) != 0) {
        gt_check("cuda-setup", 0, "see stderr");
    }
    d3d_close(&t);
    return gt_exit_code();
}
