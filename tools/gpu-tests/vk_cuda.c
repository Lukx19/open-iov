// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_cuda.c - Vulkan <-> CUDA interop through a shared buffer and two shared semaphores.
//
// Vulkan exports one device-local buffer (opaque fd) and two binary semaphores;
// CUDA imports all three. The CUDA kernels come from PTX embedded below and are
// JIT-compiled by the driver, so no CUDA toolkit is needed.
//
// Functional check (always runs), each round:
//   CUDA kernel "put" writes (i * k) ^ i -> CUDA signals semaphore 0 ->
//   Vulkan waits, copies the buffer to host memory, fills it with a value,
//   signals semaphore 1 -> CUDA waits, kernel "inc" adds i, CUDA reads back.
//   The host copy checks the CUDA -> Vulkan direction, the CUDA read-back
//   checks Vulkan -> CUDA.
//
// Speed mode (-s), each round:
//   CUDA memset fills the buffer -> signals -> Vulkan waits, copies it to its
//   own device buffer, signals -> CUDA waits. After 5 warm-up rounds the
//   timed rounds give the round-trip time and the rate; the last round's
//   data is checked.
//
// Usage: vk_cuda [-n ROUNDS] [-m KIB] [-s] [-r ROUNDS] [-k KIB] [-v] [-B FILE]
//   -n ROUNDS  functional rounds (default 4)
//   -m KIB     functional buffer size in KiB (default 1024)
//   -s         also run the speed mode
//   -r ROUNDS  speed-mode rounds (default 200)
//   -k KIB     speed-mode buffer size in KiB (default 65536)
//   -v         per-round detail on stderr
//   -B FILE    benchmark output ("-" = stdout)
//   -h         this help
//
// CHECK names:
//   uuid-match    CUDA device 0 is the Vulkan device (same UUID)
//   cuda-to-vk    every word CUDA wrote arrived in Vulkan, every round
//   vk-to-cuda    every word Vulkan wrote arrived in CUDA, every round
//   cuda-vk-data  speed mode: the last round's buffer reached Vulkan intact
//
// -B keys (speed mode, N = speed buffer KiB):
//   cuda_vk_<N>k_roundtrip  us    time of one CUDA -> Vulkan -> CUDA round
//   cuda_vk_<N>k_rate       GB/s  buffer bytes moved per second
//
// Needs libcuda.so.1 at run time (SKIP without it) and the Vulkan device
// extensions VK_KHR_external_memory_fd and VK_KHR_external_semaphore_fd.
// Build: cc -std=gnu11 -O2 -o vk_cuda vk_cuda.c -lvulkan -ldl

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_cuda.h"
#include "gpu_test_vk.h"

#define VC_DEFAULT_ROUNDS 4
#define VC_DEFAULT_KIB 1024
#define VC_SPEED_ROUNDS 200
#define VC_SPEED_KIB 65536
#define VC_MAX_KIB (4u * 1024 * 1024)
#define VC_WARMUP_ROUNDS 5
#define VC_WORDS_PER_KIB 256
#define VC_BLOCK_THREADS 256
#define VC_HASH_BASE 2654435761u
#define VC_FILL_BASE 0xA5000000u
#define VC_FILL_STEP 4096u
#define VC_SPEED_PATTERN 0xC0DA0000u

// put(d, k): d[i] = (i * k) ^ i.   inc(d, k): d[i] += i.
static const char vc_ptx[] =
    ".version 7.1\n"
    ".target sm_86\n"
    ".address_size 64\n"
    ".visible .entry put(.param .u64 d,.param .u32 k){"
    ".reg .u32 %r<8>;.reg .u64 %l<4>;"
    "ld.param.u64 %l0,[d];ld.param.u32 %r0,[k];"
    "mov.u32 %r1,%ctaid.x;mov.u32 %r2,%ntid.x;mov.u32 %r3,%tid.x;"
    "mad.lo.u32 %r4,%r1,%r2,%r3;mul.lo.u32 %r5,%r4,%r0;xor.b32 %r5,%r5,%r4;"
    "mul.wide.u32 %l1,%r4,4;add.u64 %l2,%l0,%l1;st.global.u32 [%l2],%r5;ret;}\n"
    ".visible .entry inc(.param .u64 d,.param .u32 k){"
    ".reg .u32 %r<8>;.reg .u64 %l<4>;"
    "ld.param.u64 %l0,[d];ld.param.u32 %r0,[k];"
    "mov.u32 %r1,%ctaid.x;mov.u32 %r2,%ntid.x;mov.u32 %r3,%tid.x;"
    "mad.lo.u32 %r4,%r1,%r2,%r3;mul.wide.u32 %l1,%r4,4;add.u64 %l2,%l0,%l1;"
    "ld.global.u32 %r5,[%l2];add.u32 %r5,%r5,%r4;st.global.u32 [%l2],%r5;ret;}\n";

struct options {
    unsigned int rounds;
    unsigned int kib;
    int speed;
    unsigned int speed_rounds;
    unsigned int speed_kib;
    int verbose;
    const char *bench;
};

// CUDA objects that live for the whole run.
struct cuda_side {
    struct gt_cuda api;
    gt_cu_device_t device;
    gt_cu_context_t ctx;
    gt_cu_module_t module;
    gt_cu_function_t put;
    gt_cu_function_t inc;
    gt_cu_stream_t stream;
};

// One shared buffer and two shared semaphores, seen from both APIs.
struct interop {
    size_t words;
    VkBuffer shared;
    VkDeviceMemory shared_memory;
    VkDeviceSize shared_alloc;
    struct gt_vk_buffer host;
    struct gt_vk_buffer local;
    VkSemaphore sems[2];
    VkCommandBuffer cb;
    VkFence fence;
    int memory_fd;
    int sem_fds[2];
    gt_cu_external_memory_t ext_memory;
    gt_cu_deviceptr_t dptr;
    gt_cu_external_semaphore_t ext_sems[2];
};

static void usage(FILE *f) {
    fprintf(f, "usage: vk_cuda [-n ROUNDS] [-m KIB] [-s] [-r ROUNDS] [-k KIB] [-v] [-B FILE]\n"
               "  -n ROUNDS  functional rounds (default 4)\n"
               "  -m KIB     functional buffer size in KiB (default 1024)\n"
               "  -s         also run the speed mode\n"
               "  -r ROUNDS  speed-mode rounds (default 200)\n"
               "  -k KIB     speed-mode buffer size in KiB (default 65536)\n"
               "  -v         per-round detail on stderr\n"
               "  -B FILE    benchmark output (\"-\" = stdout)\n");
}

// Parses a positive count no larger than max. Returns 0 on success.
static int parse_count(const char *text, unsigned int max, unsigned int *out) {
    char *end = NULL;
    unsigned long v = strtoul(text, &end, 0);

    if (end == text || *end != '\0' || v == 0 || v > max) {
        fprintf(stderr, "error: bad number '%s' (1..%u)\n", text, max);
        return -1;
    }
    *out = (unsigned int)v;
    return 0;
}

static int parse_options(int argc, char **argv, struct options *o) {
    int c;

    o->rounds = VC_DEFAULT_ROUNDS;
    o->kib = VC_DEFAULT_KIB;
    o->speed = 0;
    o->speed_rounds = VC_SPEED_ROUNDS;
    o->speed_kib = VC_SPEED_KIB;
    o->verbose = 0;
    o->bench = NULL;
    while ((c = getopt(argc, argv, "n:m:sr:k:vB:h")) != -1) {
        int rc = 0;

        switch (c) {
        case 'n':
            rc = parse_count(optarg, UINT32_MAX, &o->rounds);
            break;
        case 'm':
            rc = parse_count(optarg, VC_MAX_KIB, &o->kib);
            break;
        case 's':
            o->speed = 1;
            break;
        case 'r':
            rc = parse_count(optarg, UINT32_MAX / 2, &o->speed_rounds);
            break;
        case 'k':
            rc = parse_count(optarg, VC_MAX_KIB, &o->speed_kib);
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
        if (rc != 0) {
            return -1;
        }
    }
    if (optind != argc) {
        usage(stderr);
        return -1;
    }
    return 0;
}

static void cuda_close(struct cuda_side *cs) {
    if (cs->stream != NULL) {
        gt_cu_ok(cs->api.cuStreamSynchronize(cs->stream), "cuStreamSynchronize");
        gt_cu_ok(cs->api.cuStreamDestroy_v2(cs->stream), "cuStreamDestroy_v2");
    }
    if (cs->module != NULL) {
        gt_cu_ok(cs->api.cuModuleUnload(cs->module), "cuModuleUnload");
    }
    if (cs->ctx != NULL) {
        gt_cu_ok(cs->api.cuCtxDestroy_v2(cs->ctx), "cuCtxDestroy_v2");
    }
    cs->stream = NULL;
    cs->module = NULL;
    cs->ctx = NULL;
}

// Context, module with both kernels and one stream. Returns 0, -1 or
// GT_EXIT_SKIP (no CUDA device). On failure everything is released.
static int cuda_open(struct cuda_side *cs) {
    const struct gt_cuda *cu = &cs->api;
    int rc = gt_cuda_context_create(cu, &cs->device, &cs->ctx);

    if (rc != 0) {
        return rc;
    }
    if (gt_cu_ok(cu->cuModuleLoadData(&cs->module, vc_ptx), "cuModuleLoadData") != 0) {
        cs->module = NULL;
        goto fail;
    }
    if (gt_cu_ok(cu->cuModuleGetFunction(&cs->put, cs->module, "put"), "cuModuleGetFunction put") !=
        0) {
        goto fail;
    }
    if (gt_cu_ok(cu->cuModuleGetFunction(&cs->inc, cs->module, "inc"), "cuModuleGetFunction inc") !=
        0) {
        goto fail;
    }
    if (gt_cu_ok(cu->cuStreamCreate(&cs->stream, 0), "cuStreamCreate") != 0) {
        cs->stream = NULL;
        goto fail;
    }
    return 0;
fail:
    cuda_close(cs);
    return -1;
}

// Checks that CUDA device 0 is the Vulkan device.
static int check_uuid(const struct gt_vk *vk, const struct cuda_side *cs, int verbose) {
    char cuda_uuid[GT_CUDA_UUID_BYTES];
    VkPhysicalDeviceIDProperties id = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
    };
    VkPhysicalDeviceProperties2 props = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
        .pNext = &id,
    };

    vkGetPhysicalDeviceProperties2(vk->physical, &props);
    if (verbose) {
        fprintf(stderr, "VK %s\n", props.properties.deviceName);
    }
    if (gt_cu_ok(cs->api.cuDeviceGetUuid(cuda_uuid, cs->device), "cuDeviceGetUuid") != 0) {
        return -1;
    }
    int same = memcmp(cuda_uuid, id.deviceUUID, GT_CUDA_UUID_BYTES) == 0;
    gt_check("uuid-match", same, "%s", same ? "" : "CUDA device 0 is not the Vulkan device");
    return 0;
}

static void interop_close(const struct gt_vk *vk, const struct cuda_side *cs, struct interop *io) {
    const struct gt_cuda *cu = &cs->api;

    vkDeviceWaitIdle(vk->device);
    if (cs->stream != NULL) {
        gt_cu_ok(cu->cuStreamSynchronize(cs->stream), "cuStreamSynchronize");
    }
    for (int i = 0; i < 2; i++) {
        if (io->ext_sems[i] != NULL) {
            gt_cu_ok(cu->cuDestroyExternalSemaphore(io->ext_sems[i]), "cuDestroyExternalSemaphore");
        }
        if (io->sem_fds[i] >= 0) {
            close(io->sem_fds[i]);
        }
        if (io->sems[i] != VK_NULL_HANDLE) {
            vkDestroySemaphore(vk->device, io->sems[i], NULL);
        }
    }
    if (io->dptr != 0) {
        gt_cu_ok(cu->cuMemFree_v2(io->dptr), "cuMemFree_v2 (mapped buffer)");
    }
    if (io->ext_memory != NULL) {
        gt_cu_ok(cu->cuDestroyExternalMemory(io->ext_memory), "cuDestroyExternalMemory");
    }
    if (io->memory_fd >= 0) {
        close(io->memory_fd);
    }
    if (io->fence != VK_NULL_HANDLE) {
        vkDestroyFence(vk->device, io->fence, NULL);
    }
    if (io->cb != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(vk->device, vk->pool, 1, &io->cb);
    }
    gt_vk_buffer_destroy(vk, &io->local);
    gt_vk_buffer_destroy(vk, &io->host);
    if (io->shared != VK_NULL_HANDLE) {
        vkDestroyBuffer(vk->device, io->shared, NULL);
    }
    if (io->shared_memory != VK_NULL_HANDLE) {
        vkFreeMemory(vk->device, io->shared_memory, NULL);
    }
    memset(io, 0, sizeof(*io));
    io->memory_fd = -1;
    io->sem_fds[0] = -1;
    io->sem_fds[1] = -1;
}

// Exportable device-local buffer of io->words 32-bit words.
static int create_shared_buffer(const struct gt_vk *vk, struct interop *io) {
    VkMemoryRequirements req;
    VkExternalMemoryBufferCreateInfo ext = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = &ext,
        .size = io->words * 4,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };

    if (gt_vk_ok(vkCreateBuffer(vk->device, &bci, NULL, &io->shared), "vkCreateBuffer shared") !=
        0) {
        io->shared = VK_NULL_HANDLE;
        return -1;
    }
    vkGetBufferMemoryRequirements(vk->device, io->shared, &req);
    uint32_t type = gt_vk_memory_type(vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (type == GT_VK_NO_MEMORY_TYPE) {
        fprintf(stderr, "error: no device-local memory type for the shared buffer\n");
        return -1;
    }
    VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &export_info,
        .allocationSize = req.size,
        .memoryTypeIndex = type,
    };
    VkResult r = vkAllocateMemory(vk->device, &mai, NULL, &io->shared_memory);
    if (gt_vk_ok(r, "vkAllocateMemory shared") != 0) {
        io->shared_memory = VK_NULL_HANDLE;
        return -1;
    }
    io->shared_alloc = req.size;
    r = vkBindBufferMemory(vk->device, io->shared, io->shared_memory, 0);
    return gt_vk_ok(r, "vkBindBufferMemory shared");
}

// Exportable semaphores and the fds of the semaphores and the shared memory.
static int export_handles(const struct gt_vk *vk, struct interop *io) {
    PFN_vkGetMemoryFdKHR get_memory_fd =
        (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(vk->device, "vkGetMemoryFdKHR");
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd =
        (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(vk->device, "vkGetSemaphoreFdKHR");

    if (get_memory_fd == NULL || get_semaphore_fd == NULL) {
        fprintf(stderr, "error: vkGetMemoryFdKHR/vkGetSemaphoreFdKHR not available\n");
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        VkExportSemaphoreCreateInfo export_info = {
            .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
            .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
        };
        VkSemaphoreCreateInfo sci = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
            .pNext = &export_info,
        };
        VkSemaphoreGetFdInfoKHR fd_info = {
            .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
        };

        VkResult r = vkCreateSemaphore(vk->device, &sci, NULL, &io->sems[i]);
        if (gt_vk_ok(r, "vkCreateSemaphore") != 0) {
            io->sems[i] = VK_NULL_HANDLE;
            return -1;
        }
        fd_info.semaphore = io->sems[i];
        if (gt_vk_ok(get_semaphore_fd(vk->device, &fd_info, &io->sem_fds[i]),
                     "vkGetSemaphoreFdKHR") != 0) {
            io->sem_fds[i] = -1;
            return -1;
        }
    }
    VkMemoryGetFdInfoKHR mem_info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = io->shared_memory,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    if (gt_vk_ok(get_memory_fd(vk->device, &mem_info, &io->memory_fd), "vkGetMemoryFdKHR") != 0) {
        io->memory_fd = -1;
        return -1;
    }
    return 0;
}

// Imports the shared memory and both semaphores into CUDA. A successful
// import takes ownership of the fd.
static int import_handles(const struct cuda_side *cs, struct interop *io) {
    const struct gt_cuda *cu = &cs->api;
    struct gt_cu_external_memory_handle_desc mem_desc = {
        .type = GT_CUDA_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD,
        .size = io->shared_alloc,
    };
    struct gt_cu_external_memory_buffer_desc buf_desc = {
        .offset = 0,
        .size = io->words * 4,
    };

    mem_desc.handle.fd = io->memory_fd;
    gt_cu_result_t r = cu->cuImportExternalMemory(&io->ext_memory, &mem_desc);
    if (gt_cu_ok(r, "cuImportExternalMemory") != 0) {
        io->ext_memory = NULL;
        return -1;
    }
    io->memory_fd = -1;
    r = cu->cuExternalMemoryGetMappedBuffer(&io->dptr, io->ext_memory, &buf_desc);
    if (gt_cu_ok(r, "cuExternalMemoryGetMappedBuffer") != 0) {
        io->dptr = 0;
        return -1;
    }
    for (int i = 0; i < 2; i++) {
        struct gt_cu_external_semaphore_handle_desc sem_desc = {
            .type = GT_CUDA_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD,
        };

        sem_desc.handle.fd = io->sem_fds[i];
        r = cu->cuImportExternalSemaphore(&io->ext_sems[i], &sem_desc);
        if (gt_cu_ok(r, "cuImportExternalSemaphore") != 0) {
            io->ext_sems[i] = NULL;
            return -1;
        }
        io->sem_fds[i] = -1;
    }
    return 0;
}

// Sets up the shared objects for buffers of words 32-bit words; with_local
// adds the Vulkan-only device buffer of the speed mode.
static int interop_open(const struct gt_vk *vk, const struct cuda_side *cs, struct interop *io,
                        size_t words, int with_local) {
    const VkBufferUsageFlags usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                     VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                     VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    const VkMemoryPropertyFlags host_props = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                             VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    memset(io, 0, sizeof(*io));
    io->memory_fd = -1;
    io->sem_fds[0] = -1;
    io->sem_fds[1] = -1;
    io->words = words;
    if (create_shared_buffer(vk, io) != 0) {
        goto fail;
    }
    if (gt_vk_buffer_create(vk, words * 4, usage, host_props, &io->host) != 0) {
        goto fail;
    }
    if (with_local) {
        VkMemoryPropertyFlags local_props = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

        if (gt_vk_buffer_create(vk, words * 4, usage, local_props, &io->local) != 0) {
            goto fail;
        }
    }
    if (export_handles(vk, io) != 0) {
        goto fail;
    }
    if (gt_vk_ok(vkAllocateCommandBuffers(vk->device, &cai, &io->cb), "vkAllocateCommandBuffers") !=
        0) {
        io->cb = VK_NULL_HANDLE;
        goto fail;
    }
    if (gt_vk_ok(vkCreateFence(vk->device, &fci, NULL, &io->fence), "vkCreateFence") != 0) {
        io->fence = VK_NULL_HANDLE;
        goto fail;
    }
    if (import_handles(cs, io) != 0) {
        goto fail;
    }
    return 0;
fail:
    interop_close(vk, cs, io);
    return -1;
}

static void barrier(VkCommandBuffer cb, VkAccessFlags src_access, VkAccessFlags dst_access,
                    VkPipelineStageFlags dst_stage) {
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
    };

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, dst_stage, 0, 1, &mb, 0, NULL, 0,
                         NULL);
}

// Vulkan side of a functional round: shared -> host copy, then fill shared.
static int record_functional(const struct interop *io, uint32_t fill) {
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VkBufferCopy region = {.srcOffset = 0, .dstOffset = 0, .size = io->words * 4};

    if (gt_vk_ok(vkBeginCommandBuffer(io->cb, &bi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    vkCmdCopyBuffer(io->cb, io->shared, io->host.buffer, 1, &region);
    barrier(io->cb, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdFillBuffer(io->cb, io->shared, 0, io->words * 4, fill);
    barrier(io->cb, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT,
            VK_PIPELINE_STAGE_HOST_BIT);
    return gt_vk_ok(vkEndCommandBuffer(io->cb), "vkEndCommandBuffer");
}

// Submits io->cb: waits for semaphore 0, signals semaphore 1 and the fence.
static int submit_between_semaphores(const struct gt_vk *vk, const struct interop *io) {
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &io->sems[0],
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &io->cb,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &io->sems[1],
    };

    return gt_vk_ok(vkQueueSubmit(vk->queues[0], 1, &si, io->fence), "vkQueueSubmit");
}

static int wait_and_reset_fence(const struct gt_vk *vk, const struct interop *io) {
    VkResult r = vkWaitForFences(vk->device, 1, &io->fence, VK_TRUE, GT_VK_WAIT_NS);

    if (gt_vk_ok(r, "vkWaitForFences") != 0) {
        return -1;
    }
    return gt_vk_ok(vkResetFences(vk->device, 1, &io->fence), "vkResetFences");
}

static int signal_vulkan(const struct cuda_side *cs, const struct interop *io) {
    struct gt_cu_external_semaphore_signal_params params;

    memset(&params, 0, sizeof(params));
    gt_cu_result_t r =
        cs->api.cuSignalExternalSemaphoresAsync(&io->ext_sems[0], &params, 1, cs->stream);
    return gt_cu_ok(r, "cuSignalExternalSemaphoresAsync");
}

static int wait_for_vulkan(const struct cuda_side *cs, const struct interop *io) {
    struct gt_cu_external_semaphore_wait_params params;

    memset(&params, 0, sizeof(params));
    gt_cu_result_t r =
        cs->api.cuWaitExternalSemaphoresAsync(&io->ext_sems[1], &params, 1, cs->stream);
    return gt_cu_ok(r, "cuWaitExternalSemaphoresAsync");
}

static int launch(const struct cuda_side *cs, gt_cu_function_t func, const char *what,
                  const struct interop *io, unsigned int k) {
    gt_cu_deviceptr_t dptr = io->dptr;
    void *args[] = {&dptr, &k};
    unsigned int blocks = (unsigned int)(io->words / VC_BLOCK_THREADS);
    gt_cu_result_t r = cs->api.cuLaunchKernel(func, blocks, 1, 1, VC_BLOCK_THREADS, 1, 1, 0,
                                              cs->stream, args, NULL);

    return gt_cu_ok(r, what);
}

// One functional round; adds the wrong words of each direction to the counters.
static int functional_round(const struct gt_vk *vk, const struct cuda_side *cs,
                            const struct interop *io, unsigned int round, uint32_t *out,
                            long *bad_to_vk, long *bad_to_cuda, int verbose) {
    const struct gt_cuda *cu = &cs->api;
    unsigned int k = VC_HASH_BASE + round * 2u;
    uint32_t fill = VC_FILL_BASE + round * VC_FILL_STEP;
    const uint32_t *host = io->host.map;
    long to_vk = 0;
    long to_cuda = 0;

    if (record_functional(io, fill) != 0) {
        return -1;
    }
    if (launch(cs, cs->put, "cuLaunchKernel put", io, k) != 0) {
        return -1;
    }
    if (signal_vulkan(cs, io) != 0) {
        return -1;
    }
    if (submit_between_semaphores(vk, io) != 0) {
        return -1;
    }
    if (wait_for_vulkan(cs, io) != 0) {
        return -1;
    }
    if (launch(cs, cs->inc, "cuLaunchKernel inc", io, k) != 0) {
        return -1;
    }
    if (gt_cu_ok(cu->cuStreamSynchronize(cs->stream), "cuStreamSynchronize") != 0) {
        return -1;
    }
    if (wait_and_reset_fence(vk, io) != 0) {
        return -1;
    }
    if (gt_cu_ok(cu->cuMemcpyDtoH_v2(out, io->dptr, io->words * 4), "cuMemcpyDtoH_v2") != 0) {
        return -1;
    }
    for (uint32_t i = 0; i < io->words; i++) {
        to_vk += host[i] != ((i * k) ^ i);
        to_cuda += out[i] != fill + i;
    }
    if (verbose) {
        fprintf(stderr, "ROUND %u cuda->vk bad=%ld vk->cuda bad=%ld\n", round, to_vk, to_cuda);
    }
    *bad_to_vk += to_vk;
    *bad_to_cuda += to_cuda;
    return 0;
}

static int run_functional(const struct gt_vk *vk, const struct cuda_side *cs,
                          const struct options *o) {
    struct interop io;
    size_t words = (size_t)o->kib * VC_WORDS_PER_KIB;
    uint32_t *out = malloc(words * 4);
    long bad_to_vk = 0;
    long bad_to_cuda = 0;
    int rc = -1;

    if (out == NULL) {
        fprintf(stderr, "error: out of host memory (%zu bytes)\n", words * 4);
        return -1;
    }
    if (interop_open(vk, cs, &io, words, 0) != 0) {
        free(out);
        return -1;
    }
    if (o->verbose) {
        fprintf(stderr, "VK exports and CUDA imports ok (%u KiB)\n", o->kib);
    }
    for (unsigned int r = 0; r < o->rounds; r++) {
        if (functional_round(vk, cs, &io, r, out, &bad_to_vk, &bad_to_cuda, o->verbose) != 0) {
            goto out;
        }
    }
    gt_check("cuda-to-vk", bad_to_vk == 0, "rounds=%u words=%zu bad=%ld", o->rounds, words,
             bad_to_vk);
    gt_check("vk-to-cuda", bad_to_cuda == 0, "rounds=%u words=%zu bad=%ld", o->rounds, words,
             bad_to_cuda);
    rc = 0;
out:
    interop_close(vk, cs, &io);
    free(out);
    return rc;
}

// Records the speed-mode copy shared -> local (reused every round).
static int record_speed_copy(const struct interop *io) {
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkBufferCopy region = {.srcOffset = 0, .dstOffset = 0, .size = io->words * 4};

    if (gt_vk_ok(vkBeginCommandBuffer(io->cb, &bi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    vkCmdCopyBuffer(io->cb, io->shared, io->local.buffer, 1, &region);
    return gt_vk_ok(vkEndCommandBuffer(io->cb), "vkEndCommandBuffer");
}

static int speed_round(const struct gt_vk *vk, const struct cuda_side *cs, const struct interop *io,
                       uint32_t value) {
    const struct gt_cuda *cu = &cs->api;
    gt_cu_result_t r = cu->cuMemsetD32Async(io->dptr, value, io->words, cs->stream);

    if (gt_cu_ok(r, "cuMemsetD32Async") != 0) {
        return -1;
    }
    if (signal_vulkan(cs, io) != 0) {
        return -1;
    }
    if (submit_between_semaphores(vk, io) != 0) {
        return -1;
    }
    if (wait_for_vulkan(cs, io) != 0) {
        return -1;
    }
    if (gt_cu_ok(cu->cuStreamSynchronize(cs->stream), "cuStreamSynchronize") != 0) {
        return -1;
    }
    return wait_and_reset_fence(vk, io);
}

// Copies the local buffer to host memory and counts words that are not value.
static int check_local(const struct gt_vk *vk, const struct interop *io, uint32_t value,
                       long *bad) {
    VkCommandBuffer cb;
    VkBufferCopy region = {.srcOffset = 0, .dstOffset = 0, .size = io->words * 4};
    const uint32_t *host = io->host.map;

    if (gt_vk_cmd_begin(vk, &cb) != 0) {
        return -1;
    }
    vkCmdCopyBuffer(cb, io->local.buffer, io->host.buffer, 1, &region);
    barrier(cb, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT, VK_PIPELINE_STAGE_HOST_BIT);
    if (gt_vk_cmd_submit_wait(vk, 0, cb) != 0) {
        return -1;
    }
    *bad = 0;
    for (size_t i = 0; i < io->words; i++) {
        *bad += host[i] != value;
    }
    return 0;
}

static int run_speed(const struct gt_vk *vk, const struct cuda_side *cs, const struct options *o) {
    struct interop io;
    size_t words = (size_t)o->speed_kib * VC_WORDS_PER_KIB;
    double start = 0.0;
    long bad = 0;
    int rc = -1;

    if (interop_open(vk, cs, &io, words, 1) != 0) {
        return -1;
    }
    if (record_speed_copy(&io) != 0) {
        goto out;
    }
    for (int r = -VC_WARMUP_ROUNDS; r < (int)o->speed_rounds; r++) {
        if (r == 0) {
            start = gt_now_ms();
        }
        if (speed_round(vk, cs, &io, VC_SPEED_PATTERN + (uint32_t)r) != 0) {
            goto out;
        }
    }
    double elapsed_s = (gt_now_ms() - start) / 1e3;
    if (check_local(vk, &io, VC_SPEED_PATTERN + o->speed_rounds - 1, &bad) != 0) {
        goto out;
    }

    char key[64];
    double bytes = (double)words * 4.0 * o->speed_rounds;

    snprintf(key, sizeof(key), "cuda_vk_%uk_roundtrip", o->speed_kib);
    gt_bench(key, elapsed_s / o->speed_rounds * 1e6, "us");
    snprintf(key, sizeof(key), "cuda_vk_%uk_rate", o->speed_kib);
    gt_bench(key, bytes / elapsed_s / 1e9, "GB/s");
    gt_check("cuda-vk-data", bad == 0, "rounds=%u words=%zu bad=%ld", o->speed_rounds, words, bad);
    rc = 0;
out:
    interop_close(vk, cs, &io);
    return rc;
}

int main(int argc, char **argv) {
    static const char *const extensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    };
    const struct gt_vk_config cfg = {
        .app_name = "vk_cuda",
        .queue_count = 1,
        .device_extensions = extensions,
        .device_extension_count = 2,
    };
    struct options o;
    struct cuda_side cs;
    struct gt_vk vk;
    int status = GT_EXIT_ERROR;
    int rc = parse_options(argc, argv, &o);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(o.bench) != 0) {
        return GT_EXIT_ERROR;
    }
    memset(&cs, 0, sizeof(cs));
    rc = gt_cuda_load(&cs.api);
    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    rc = gt_vk_init(&vk, &cfg);
    if (rc != 0) {
        gt_cuda_unload(&cs.api);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    rc = cuda_open(&cs);
    if (rc != 0) {
        status = rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
        goto out_vk;
    }
    if (check_uuid(&vk, &cs, o.verbose) != 0) {
        goto out_cuda;
    }
    if (run_functional(&vk, &cs, &o) != 0) {
        goto out_cuda;
    }
    if (o.speed && run_speed(&vk, &cs, &o) != 0) {
        goto out_cuda;
    }
    status = GT_EXIT_PASS;
out_cuda:
    cuda_close(&cs);
out_vk:
    gt_vk_fini(&vk);
    gt_cuda_unload(&cs.api);
    if (status != GT_EXIT_PASS) {
        return status;
    }
    return gt_exit_code();
}
