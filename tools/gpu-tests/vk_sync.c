// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_sync.c - Vulkan semaphore synchronisation: binary, timeline and shared between VkDevices.
//
// Every job runs vk_step.comp, x = x * 1664525 + k + i in place over 4 MiB (1 Mi words), so the
// final data is right only when all jobs ran in order and saw each other's writes. There are no
// pipeline barriers between the jobs: the semaphores do the work.
//
// Groups (-g, comma separated):
//   binary    jobs linked by binary semaphores on one queue and alternating over two queues
//             (graphics and async compute), and fork/join: one job signals two semaphores, two
//             queues each do half of the buffer, the next job waits for both. A control run
//             without semaphores reports how many words come out wrong (not a check).
//   timeline  GPU to GPU over one timeline semaphore (the second queue gets all its jobs first,
//             so they wait for values nobody has promised yet), and CPU writes ->
//             vkSignalSemaphore -> GPU job -> timeline value -> vkWaitSemaphores -> CPU reads,
//             with every job submitted before the CPU signals it.
//   device    two VkInstance/VkDevice pairs share GPU memory, two binary and one timeline
//             semaphore through exported and imported OPAQUE_FD handles: a binary ping-pong
//             between the devices, one shared timeline, and 64 MiB of shared memory that device A
//             fills with a new value and device B copies to its own memory, ROUNDS times.
//   process   the device group with device B in a forked second process (fds over SCM_RIGHTS).
//             It runs first, before this process touches the driver.
//
// Needs Vulkan 1.3 (synchronization2), timeline semaphores, buffer device address, shaderInt64,
// VK_KHR_external_memory_fd, VK_KHR_external_semaphore_fd, a queue family with graphics and one
// with compute but no graphics; SKIP otherwise.
//
// Usage: vk_sync [-g GROUPS] [-n JOBS] [-r ROUNDS] [-t SECONDS] [-v] [-B FILE] [-h]
//   -g GROUPS   binary,timeline,device,process or all (default binary,timeline,device)
//   -n JOBS     jobs per chain, 4..1000000 (default 200; the research tool used 1000);
//               fork/join runs JOBS/4 rounds, the CPU round trip JOBS rounds
//   -r ROUNDS   64 MiB fill and copy rounds in the device groups (default 200)
//   -t SECONDS  limit for every fence and semaphore wait (default 20). A wait that runs out
//               leaves GPU work that cannot be freed safely: the test prints
//               "CHECK gpu-wait FAIL" and exits with 1, the kernel driver reclaims the rest.
//   -v          device, queue families and the control result on stderr
//   -B FILE     benchmark lines "KEY value unit" to FILE ("-" = stdout)
//
// CHECK names: binary-one-queue, binary-two-queues, binary-fork-join, timeline-gpu-gpu,
// timeline-final-value, timeline-cpu-gpu-cpu, timeline-gpu-waits-for-cpu,
// vk-vk-devices-binary, vk-vk-devices-timeline, vk-vk-devices-64mib; with -g process
// vk-vk-processes-binary, vk-vk-processes-timeline, vk-vk-processes-64mib (printed by the second
// process) and vk-vk-second-process. A test that hits a Vulkan error prints its CHECK as FAIL.
//
// -B keys: control_no_semaphores (wrong_words), binary_one_queue, binary_two_queues,
// timeline_gpu_gpu, vk_vk_devices_binary, vk_vk_devices_timeline (us/job), binary_fork_join,
// timeline_cpu_gpu_cpu (us/round), vk_vk_devices_64MiB (GB/s, fill and copy);
// vk_vk_processes_binary, vk_vk_processes_timeline, vk_vk_processes_64MiB likewise.

#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"
#include "vk_step_spv.h"

#define STEP_WORDS (1u << 20) // 4 MiB per job: long enough to overlap when not synchronised
#define STEP_BYTES ((VkDeviceSize)STEP_WORDS * 4)
#define STEP_GROUP 256
#define STEP_MUL 1664525u
#define BIG_BYTES ((VkDeviceSize)64 << 20)
#define BIG_FILL 0xA5000000u
#define BINARY_RING 8
#define FORK_SEMAPHORES 4
#define CPU_WORDS 1024u
#define CPU_SLOTS 32u
#define CPU_PROBE_EVERY 50u
#define CPU_PROBE_US 2000
#define CPU_PROBE_WORD 5
#define CPU_PATTERN 2654435761u
#define SHARED_FDS 5
#define NAME_LEN 64
#define MAX_FAMILIES 16

#define DEFAULT_JOBS 200u
#define MIN_JOBS 4u
#define MAX_JOBS 1000000u
#define DEFAULT_ROUNDS 200u
#define MAX_ROUNDS 100000u
#define DEFAULT_LIMIT_S 20u
#define MAX_LIMIT_S 3600u

#define OPAQUE_MEMORY VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT
#define OPAQUE_SEMAPHORE VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT
#define MEM_DEVICE VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
#define MEM_HOST                                                                                   \
    (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |                  \
     VK_MEMORY_PROPERTY_HOST_CACHED_BIT)

enum queue_index {
    Q_GRAPHICS = 0,
    Q_COMPUTE = 1,
    Q_COUNT = 2,
};

enum group_bit {
    GROUP_BINARY = 1u << 0,
    GROUP_TIMELINE = 1u << 1,
    GROUP_DEVICE = 1u << 2,
    GROUP_PROCESS = 1u << 3,
    GROUP_DEFAULT = GROUP_BINARY | GROUP_TIMELINE | GROUP_DEVICE,
    GROUP_ALL = GROUP_DEFAULT | GROUP_PROCESS,
};

// How a buffer's memory is allocated.
enum mem_ext {
    MEM_PRIVATE,
    MEM_EXPORT, // exportable as an OPAQUE_FD
    MEM_IMPORT, // imported from an OPAQUE_FD
};

// What a job does around its dispatch.
enum job_sync {
    JOB_PRIVATE,
    JOB_SHARED, // the target is shared memory: acquire it from and release it to another device
    JOB_CPU,    // the CPU writes the input and reads the output: host memory barriers
};

enum chain_sync {
    CHAIN_NONE,
    CHAIN_BINARY,
    CHAIN_TIMELINE,
};

struct sync_opts {
    unsigned int groups;
    uint32_t jobs;
    uint32_t rounds;
    uint64_t limit_ns;
    int verbose;
};

// One VkInstance/VkDevice pair with a graphics and an async compute queue.
struct ctx {
    struct gt_vk vk; // instance, physical device, memory types, device; vk.pool is unused
    uint32_t family[Q_COUNT];
    VkQueue queue[Q_COUNT];
    VkCommandPool pool[Q_COUNT];
    VkPipelineLayout layout;
    VkPipeline pipeline;
    PFN_vkGetMemoryFdKHR get_memory_fd;
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd;
    PFN_vkImportSemaphoreFdKHR import_semaphore_fd;
    uint64_t limit_ns;
};

struct buf {
    VkBuffer buffer;
    VkDeviceMemory memory;
    void *map;
    VkDeviceAddress address;
};

struct step_push {
    uint64_t src;
    uint64_t dst;
    uint32_t k;
    uint32_t pad;
};

// Recorded command buffers, freed together once the device is idle.
struct job {
    struct ctx *c;
    int queue;
    VkCommandBuffer cb;
};

struct job_set {
    struct job *job;
    uint32_t count;
};

struct chain {
    const char *key;   // -B key
    const char *check; // CHECK name; NULL for the control run
    uint32_t queues;
    enum chain_sync sync;
};

struct chain_result {
    uint64_t wrong;
    double ms;
    uint64_t final_value;
};

// Objects device A exports and device B imports.
struct shared {
    struct buf data; // 4 MiB step buffer
    struct buf big;  // 64 MiB fill and copy buffer
    VkSemaphore ab;  // binary, A signals B
    VkSemaphore ba;  // binary, B signals A
    VkSemaphore timeline;
};

// Side 0 is device A, side 1 device B. c[side] is NULL when another process drives that side.
struct peer {
    struct ctx *c[2];
    struct shared *h[2];
    int sock; // -1 when this process drives both sides
};

enum exchange_part {
    PART_BINARY,
    PART_TIMELINE,
    PART_BIG,
    PART_COUNT,
};

struct exchange {
    struct peer *p;
    const char *key;   // -B key prefix
    const char *check; // CHECK name prefix
    uint32_t jobs;     // even
    uint32_t rounds;
    VkFence fence[2]; // one per local side
    struct job_set binary_jobs;
    struct job_set timeline_jobs;
    struct job_set fill_jobs; // side A
    VkCommandBuffer copy_cb;  // side B
    struct buf dst;           // side B, device memory
    struct buf host;          // side B, host memory
};

static const char *const part_check[PART_COUNT] = {"binary", "timeline", "64mib"};
static const int part_owner[PART_COUNT] = {0, 0, 1};

static const struct chain chain_control = {"control_no_semaphores", NULL, 2, CHAIN_NONE};
static const struct chain chain_binary_one = {"binary_one_queue", "binary-one-queue", 1,
                                              CHAIN_BINARY};
static const struct chain chain_binary_two = {"binary_two_queues", "binary-two-queues", 2,
                                              CHAIN_BINARY};
static const struct chain chain_timeline = {"timeline_gpu_gpu", "timeline-gpu-gpu", 2,
                                            CHAIN_TIMELINE};

// ---- waits, fences and command buffers ----

// Checks the result of a bounded wait. A timeout means GPU work is stuck behind a signal that
// never comes; its resources cannot be freed safely, so the test stops here and the kernel
// driver reclaims everything when the process exits.
static int wait_ok(const struct ctx *c, VkResult r, const char *what) {
    if (r == VK_TIMEOUT) {
        gt_check("gpu-wait", 0, "%s timed out after %.0f s", what, (double)c->limit_ns / 1e9);
        exit(GT_EXIT_FAIL);
    }
    return gt_vk_ok(r, what);
}

static int fence_create(struct ctx *c, VkFence *fence) {
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    if (gt_vk_ok(vkCreateFence(c->vk.device, &fci, NULL, fence), "vkCreateFence") != 0) {
        *fence = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static void fence_destroy(struct ctx *c, VkFence *fence) {
    if (c != NULL && *fence != VK_NULL_HANDLE) {
        vkDestroyFence(c->vk.device, *fence, NULL);
    }
    *fence = VK_NULL_HANDLE;
}

// Waits for the fence and resets it.
static int fence_wait(struct ctx *c, VkFence fence) {
    VkResult r = vkWaitForFences(c->vk.device, 1, &fence, VK_TRUE, c->limit_ns);

    if (wait_ok(c, r, "vkWaitForFences") != 0) {
        return -1;
    }
    return gt_vk_ok(vkResetFences(c->vk.device, 1, &fence), "vkResetFences");
}

// vkDeviceWaitIdle with the wait limit: an empty batch with a fence on each queue.
static void ctx_idle(struct ctx *c) {
    VkFence fence;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};

    if (c == NULL || c->vk.device == VK_NULL_HANDLE) {
        return;
    }
    for (int q = 0; q < Q_COUNT; q++) {
        if (c->queue[q] == VK_NULL_HANDLE || fence_create(c, &fence) != 0) {
            continue;
        }
        if (gt_vk_ok(vkQueueSubmit(c->queue[q], 1, &si, fence), "vkQueueSubmit") == 0) {
            VkResult r = vkWaitForFences(c->vk.device, 1, &fence, VK_TRUE, c->limit_ns);

            (void)wait_ok(c, r, "idle wait");
        }
        fence_destroy(c, &fence);
    }
}

static int cmd_begin(struct ctx *c, int q, VkCommandBufferUsageFlags flags, VkCommandBuffer *cb) {
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = c->pool[q],
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = flags,
    };

    *cb = VK_NULL_HANDLE;
    if (gt_vk_ok(vkAllocateCommandBuffers(c->vk.device, &cai, cb), "vkAllocateCommandBuffers") !=
        0) {
        *cb = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkBeginCommandBuffer(*cb, &bi), "vkBeginCommandBuffer") != 0) {
        vkFreeCommandBuffers(c->vk.device, c->pool[q], 1, cb);
        *cb = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static void cmd_free(struct ctx *c, int q, VkCommandBuffer *cb) {
    if (c != NULL && *cb != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(c->vk.device, c->pool[q], 1, cb);
    }
    *cb = VK_NULL_HANDLE;
}

static int cmd_end(VkCommandBuffer cb) {
    return gt_vk_ok(vkEndCommandBuffer(cb), "vkEndCommandBuffer");
}

static VkSemaphoreSubmitInfo sem_info(VkSemaphore semaphore, uint64_t value) {
    VkSemaphoreSubmitInfo info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO,
        .semaphore = semaphore,
        .value = value,
        .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
    };

    return info;
}

// Submits cb (may be VK_NULL_HANDLE) on queue q with the given waits and signals.
static int submit(struct ctx *c, int q, VkCommandBuffer cb, uint32_t wait_count,
                  const VkSemaphoreSubmitInfo *wait, uint32_t signal_count,
                  const VkSemaphoreSubmitInfo *signal, VkFence fence) {
    VkCommandBufferSubmitInfo cbsi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO,
        .commandBuffer = cb,
    };
    VkSubmitInfo2 si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2,
        .waitSemaphoreInfoCount = wait_count,
        .pWaitSemaphoreInfos = wait,
        .commandBufferInfoCount = cb != VK_NULL_HANDLE ? 1 : 0,
        .pCommandBufferInfos = &cbsi,
        .signalSemaphoreInfoCount = signal_count,
        .pSignalSemaphoreInfos = signal,
    };

    return gt_vk_ok(vkQueueSubmit2(c->queue[q], 1, &si, fence), "vkQueueSubmit2");
}

// Shared memory changes owner between the devices: acquire before and release after the job.
static void barrier_ownership(VkCommandBuffer cb, VkBuffer buffer, int acquire) {
    VkBufferMemoryBarrier2 bmb = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = acquire ? 0 : VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = acquire ? VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT : 0,
        .srcQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_EXTERNAL : VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = acquire ? VK_QUEUE_FAMILY_IGNORED : VK_QUEUE_FAMILY_EXTERNAL,
        .buffer = buffer,
        .size = VK_WHOLE_SIZE,
    };
    VkDependencyInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .bufferMemoryBarrierCount = 1,
        .pBufferMemoryBarriers = &bmb,
    };

    vkCmdPipelineBarrier2(cb, &di);
}

// Semaphores cover GPU work only; data that the CPU writes or reads needs this as well.
static void barrier_host(VkCommandBuffer cb, int to_cpu) {
    VkMemoryBarrier2 mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_HOST_BIT | VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_HOST_WRITE_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT,
    };
    VkDependencyInfo di = {
        .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &mb,
    };

    if (to_cpu) {
        mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    }
    vkCmdPipelineBarrier2(cb, &di);
}

// Ends cb (allocated for queue 0), runs it, waits for it and frees it.
static int run_on_queue0(struct ctx *c, VkCommandBuffer cb, VkFence fence) {
    int rc = -1;

    if (cmd_end(cb) != 0) {
        goto out;
    }
    if (submit(c, 0, cb, 0, NULL, 0, NULL, fence) != 0) {
        goto out;
    }
    if (fence_wait(c, fence) != 0) {
        goto out;
    }
    rc = 0;
out:
    cmd_free(c, 0, &cb);
    return rc;
}

// ---- buffers and semaphores ----

static void buf_destroy(struct ctx *c, struct buf *b) {
    if (c == NULL || c->vk.device == VK_NULL_HANDLE) {
        memset(b, 0, sizeof(*b));
        return;
    }
    if (b->map != NULL) {
        vkUnmapMemory(c->vk.device, b->memory);
    }
    if (b->buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(c->vk.device, b->buffer, NULL);
    }
    if (b->memory != VK_NULL_HANDLE) {
        vkFreeMemory(c->vk.device, b->memory, NULL);
    }
    memset(b, 0, sizeof(*b));
}

// Creates a buffer usable by both queue families, with a device address. For MEM_IMPORT, *fd is
// the handle to import; it is set to -1 once the driver owns it.
static int buf_create(struct ctx *c, VkDeviceSize size, VkMemoryPropertyFlags want,
                      enum mem_ext ext, int *fd, struct buf *b) {
    VkDevice d = c->vk.device;
    VkMemoryRequirements req;
    uint32_t type;
    VkExternalMemoryBufferCreateInfo ebci = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
        .handleTypes = OPAQUE_MEMORY,
    };
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .pNext = ext != MEM_PRIVATE ? &ebci : NULL,
        .size = size,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = VK_SHARING_MODE_CONCURRENT,
        .queueFamilyIndexCount = Q_COUNT,
        .pQueueFamilyIndices = c->family,
    };
    VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
    };
    VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .pNext = &dedicated,
        .handleTypes = OPAQUE_MEMORY,
    };
    VkImportMemoryFdInfoKHR import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = &dedicated,
        .handleType = OPAQUE_MEMORY,
        .fd = fd != NULL ? *fd : -1,
    };
    VkMemoryAllocateFlagsInfo flags = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
        .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &flags,
    };
    VkBufferDeviceAddressInfo bdai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};

    memset(b, 0, sizeof(*b));
    if (gt_vk_ok(vkCreateBuffer(d, &bci, NULL, &b->buffer), "vkCreateBuffer") != 0) {
        b->buffer = VK_NULL_HANDLE;
        return -1;
    }
    vkGetBufferMemoryRequirements(d, b->buffer, &req);
    type = gt_vk_memory_type(&c->vk, req.memoryTypeBits, want);
    if (type == GT_VK_NO_MEMORY_TYPE) {
        fprintf(stderr, "error: no memory type with flags 0x%x\n", (unsigned int)want);
        goto fail;
    }
    dedicated.buffer = b->buffer;
    if (ext == MEM_EXPORT) {
        flags.pNext = &export_info;
    } else if (ext == MEM_IMPORT) {
        flags.pNext = &import_info;
    }
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = type;
    if (gt_vk_ok(vkAllocateMemory(d, &mai, NULL, &b->memory), "vkAllocateMemory") != 0) {
        b->memory = VK_NULL_HANDLE;
        goto fail;
    }
    if (ext == MEM_IMPORT) {
        *fd = -1;
    }
    if (gt_vk_ok(vkBindBufferMemory(d, b->buffer, b->memory, 0), "vkBindBufferMemory") != 0) {
        goto fail;
    }
    if ((want & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
        if (gt_vk_ok(vkMapMemory(d, b->memory, 0, VK_WHOLE_SIZE, 0, &b->map), "vkMapMemory") != 0) {
            b->map = NULL;
            goto fail;
        }
    }
    bdai.buffer = b->buffer;
    b->address = vkGetBufferDeviceAddress(d, &bdai);
    return 0;
fail:
    buf_destroy(c, b);
    return -1;
}

static int buf_export_fd(struct ctx *c, const struct buf *b, int *fd) {
    VkMemoryGetFdInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
        .memory = b->memory,
        .handleType = OPAQUE_MEMORY,
    };

    if (gt_vk_ok(c->get_memory_fd(c->vk.device, &info, fd), "vkGetMemoryFdKHR") != 0) {
        *fd = -1;
        return -1;
    }
    return 0;
}

static void sem_destroy(struct ctx *c, VkSemaphore *semaphore) {
    if (c != NULL && c->vk.device != VK_NULL_HANDLE && *semaphore != VK_NULL_HANDLE) {
        vkDestroySemaphore(c->vk.device, *semaphore, NULL);
    }
    *semaphore = VK_NULL_HANDLE;
}

static int sem_create(struct ctx *c, int timeline, int exportable, VkSemaphore *semaphore) {
    VkExportSemaphoreCreateInfo esci = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = OPAQUE_SEMAPHORE,
    };
    VkSemaphoreTypeCreateInfo stci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
        .pNext = exportable ? &esci : NULL,
        .semaphoreType = timeline ? VK_SEMAPHORE_TYPE_TIMELINE : VK_SEMAPHORE_TYPE_BINARY,
        .initialValue = 0,
    };
    VkSemaphoreCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &stci,
    };
    VkResult r = vkCreateSemaphore(c->vk.device, &sci, NULL, semaphore);

    if (gt_vk_ok(r, "vkCreateSemaphore") != 0) {
        *semaphore = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

static int sem_export_fd(struct ctx *c, VkSemaphore semaphore, int *fd) {
    VkSemaphoreGetFdInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = semaphore,
        .handleType = OPAQUE_SEMAPHORE,
    };

    if (gt_vk_ok(c->get_semaphore_fd(c->vk.device, &info, fd), "vkGetSemaphoreFdKHR") != 0) {
        *fd = -1;
        return -1;
    }
    return 0;
}

// Creates a semaphore and imports *fd into it; *fd is set to -1 once the driver owns it.
static int sem_import(struct ctx *c, int timeline, int *fd, VkSemaphore *semaphore) {
    VkImportSemaphoreFdInfoKHR info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .handleType = OPAQUE_SEMAPHORE,
        .fd = *fd,
    };

    if (sem_create(c, timeline, 0, semaphore) != 0) {
        return -1;
    }
    info.semaphore = *semaphore;
    if (gt_vk_ok(c->import_semaphore_fd(c->vk.device, &info), "vkImportSemaphoreFdKHR") != 0) {
        sem_destroy(c, semaphore);
        return -1;
    }
    *fd = -1;
    return 0;
}

static int timeline_wait(struct ctx *c, VkSemaphore timeline, uint64_t value) {
    VkSemaphoreWaitInfo wi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
        .semaphoreCount = 1,
        .pSemaphores = &timeline,
        .pValues = &value,
    };

    return wait_ok(c, vkWaitSemaphores(c->vk.device, &wi, c->limit_ns), "vkWaitSemaphores");
}

// ---- jobs ----

// Records one step job over words words starting at offset bytes in src and dst.
static int record_job(struct ctx *c, int q, const struct buf *src, const struct buf *dst,
                      VkDeviceSize offset, uint32_t words, uint32_t k, enum job_sync sync,
                      VkCommandBuffer *out) {
    struct step_push push = {
        .src = src->address + offset,
        .dst = dst->address + offset,
        .k = k,
    };
    VkCommandBuffer cb;

    if (cmd_begin(c, q, 0, &cb) != 0) {
        return -1;
    }
    if (sync == JOB_SHARED) {
        barrier_ownership(cb, dst->buffer, 1);
    }
    if (sync == JOB_CPU) {
        barrier_host(cb, 0);
    }
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, c->pipeline);
    vkCmdPushConstants(cb, c->layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cb, words / STEP_GROUP, 1, 1);
    if (sync == JOB_SHARED) {
        barrier_ownership(cb, dst->buffer, 0);
    }
    if (sync == JOB_CPU) {
        barrier_host(cb, 1);
    }
    if (cmd_end(cb) != 0) {
        cmd_free(c, q, &cb);
        return -1;
    }
    *out = cb;
    return 0;
}

static int job_set_init(struct job_set *set, uint32_t count) {
    set->job = calloc(count, sizeof(*set->job));
    if (set->job == NULL) {
        perror("calloc");
        set->count = 0;
        return -1;
    }
    set->count = count;
    return 0;
}

// Frees the recorded command buffers; their devices must be idle.
static void job_set_fini(struct job_set *set) {
    for (uint32_t i = 0; i < set->count; i++) {
        cmd_free(set->job[i].c, set->job[i].queue, &set->job[i].cb);
    }
    free(set->job);
    set->job = NULL;
    set->count = 0;
}

static int job_set_record(struct job_set *set, uint32_t i, struct ctx *c, int q,
                          const struct buf *src, const struct buf *dst, VkDeviceSize offset,
                          uint32_t words, uint32_t k, enum job_sync sync) {
    set->job[i].c = c;
    set->job[i].queue = q;
    return record_job(c, q, src, dst, offset, words, k, sync, &set->job[i].cb);
}

static int fill_buffer(struct ctx *c, const struct buf *b, uint32_t value, VkFence fence) {
    VkCommandBuffer cb;

    if (cmd_begin(c, 0, 0, &cb) != 0) {
        return -1;
    }
    vkCmdFillBuffer(cb, b->buffer, 0, VK_WHOLE_SIZE, value);
    return run_on_queue0(c, cb, fence);
}

static int copy_to_host(struct ctx *c, const struct buf *src, const struct buf *host,
                        VkDeviceSize size, VkFence fence) {
    VkBufferCopy region = {.srcOffset = 0, .dstOffset = 0, .size = size};
    VkCommandBuffer cb;

    if (cmd_begin(c, 0, 0, &cb) != 0) {
        return -1;
    }
    vkCmdCopyBuffer(cb, src->buffer, host->buffer, 1, &region);
    barrier_host(cb, 1);
    return run_on_queue0(c, cb, fence);
}

// Brings data to the CPU and counts the words that differ from jobs ordered steps (k = 0..jobs-1)
// starting from 1: after them, word i is a + i * m.
static int verify_steps(struct ctx *c, const struct buf *data, uint32_t words, uint32_t jobs,
                        VkFence fence, uint64_t *wrong) {
    VkDeviceSize size = (VkDeviceSize)words * 4;
    struct buf host;
    uint32_t a = 1;
    uint32_t m = 0;

    if (buf_create(c, size, MEM_HOST, MEM_PRIVATE, NULL, &host) != 0) {
        return -1;
    }
    if (copy_to_host(c, data, &host, size, fence) != 0) {
        buf_destroy(c, &host);
        return -1;
    }
    for (uint32_t k = 0; k < jobs; k++) {
        a = a * STEP_MUL + k;
        m = m * STEP_MUL + 1;
    }
    const uint32_t *u = host.map;

    *wrong = 0;
    for (uint32_t i = 0; i < words; i++) {
        if (u[i] != a + i * m) {
            (*wrong)++;
        }
    }
    buf_destroy(c, &host);
    return 0;
}

// ---- device setup ----

static void ctx_close(struct ctx *c) {
    VkDevice d = c->vk.device;

    if (d != VK_NULL_HANDLE) {
        ctx_idle(c);
        vkDestroyPipeline(d, c->pipeline, NULL);
        vkDestroyPipelineLayout(d, c->layout, NULL);
        for (int q = 0; q < Q_COUNT; q++) {
            vkDestroyCommandPool(d, c->pool[q], NULL);
        }
    }
    gt_vk_fini(&c->vk);
    memset(c, 0, sizeof(*c));
}

static int ctx_create_instance(struct ctx *c, const char *name) {
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = name,
        .apiVersion = VK_API_VERSION_1_3,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkResult r = vkCreateInstance(&ici, NULL, &c->vk.instance);

    if (r == VK_ERROR_INCOMPATIBLE_DRIVER || r == VK_ERROR_INITIALIZATION_FAILED) {
        c->vk.instance = VK_NULL_HANDLE;
        return GT_EXIT_SKIP;
    }
    if (gt_vk_ok(r, "vkCreateInstance") != 0) {
        c->vk.instance = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

// family[Q_GRAPHICS]: first compute family with graphics; family[Q_COMPUTE]: first without.
static int ctx_pick_families(struct ctx *c) {
    VkQueueFamilyProperties families[MAX_FAMILIES];
    uint32_t count = MAX_FAMILIES;

    vkGetPhysicalDeviceQueueFamilyProperties(c->vk.physical, &count, families);
    c->family[Q_GRAPHICS] = UINT32_MAX;
    c->family[Q_COMPUTE] = UINT32_MAX;
    for (uint32_t i = 0; i < count; i++) {
        VkQueueFlags flags = families[i].queueFlags;
        int slot = (flags & VK_QUEUE_GRAPHICS_BIT) != 0 ? Q_GRAPHICS : Q_COMPUTE;

        if ((flags & VK_QUEUE_COMPUTE_BIT) == 0) {
            continue;
        }
        if (c->family[slot] == UINT32_MAX) {
            c->family[slot] = i;
        }
    }
    if (c->family[Q_GRAPHICS] == UINT32_MAX || c->family[Q_COMPUTE] == UINT32_MAX) {
        return -1;
    }
    return 0;
}

static int ctx_has_features(VkPhysicalDevice physical) {
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
    };
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f13,
    };
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &f12,
    };

    vkGetPhysicalDeviceFeatures2(physical, &features);
    return f13.synchronization2 && f12.timelineSemaphore && f12.bufferDeviceAddress &&
           features.features.shaderInt64;
}

static int ctx_create_device(struct ctx *c, const char *const *extensions,
                             uint32_t extension_count) {
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci[Q_COUNT];
    VkPhysicalDeviceVulkan13Features f13 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
        .synchronization2 = VK_TRUE,
    };
    VkPhysicalDeviceVulkan12Features f12 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
        .pNext = &f13,
        .timelineSemaphore = VK_TRUE,
        .bufferDeviceAddress = VK_TRUE,
    };
    VkPhysicalDeviceFeatures2 features = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
        .pNext = &f12,
        .features = {.shaderInt64 = VK_TRUE},
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = &features,
        .queueCreateInfoCount = Q_COUNT,
        .pQueueCreateInfos = qci,
        .enabledExtensionCount = extension_count,
        .ppEnabledExtensionNames = extensions,
    };

    for (int q = 0; q < Q_COUNT; q++) {
        qci[q] = (VkDeviceQueueCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = c->family[q],
            .queueCount = 1,
            .pQueuePriorities = &priority,
        };
    }
    if (gt_vk_ok(vkCreateDevice(c->vk.physical, &dci, NULL, &c->vk.device), "vkCreateDevice") !=
        0) {
        c->vk.device = VK_NULL_HANDLE;
        return -1;
    }
    for (int q = 0; q < Q_COUNT; q++) {
        VkCommandPoolCreateInfo pci = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
            .queueFamilyIndex = c->family[q],
        };

        vkGetDeviceQueue(c->vk.device, c->family[q], 0, &c->queue[q]);
        if (gt_vk_ok(vkCreateCommandPool(c->vk.device, &pci, NULL, &c->pool[q]),
                     "vkCreateCommandPool") != 0) {
            c->pool[q] = VK_NULL_HANDLE;
            return -1;
        }
    }
    return 0;
}

static int ctx_get_procs(struct ctx *c) {
    VkDevice d = c->vk.device;

    c->get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(d, "vkGetMemoryFdKHR");
    c->get_semaphore_fd = (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(d, "vkGetSemaphoreFdKHR");
    c->import_semaphore_fd =
        (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(d, "vkImportSemaphoreFdKHR");
    if (c->get_memory_fd == NULL || c->get_semaphore_fd == NULL || c->import_semaphore_fd == NULL) {
        fprintf(stderr, "error: external fd entry points are missing\n");
        return -1;
    }
    return 0;
}

static int ctx_create_pipeline(struct ctx *c) {
    VkShaderModule module = VK_NULL_HANDLE;
    VkPushConstantRange range = {
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(struct step_push),
    };
    VkPipelineLayoutCreateInfo lci = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    VkComputePipelineCreateInfo cpci = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage =
            {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                .pName = "main",
            },
    };
    VkResult r;

    r = vkCreatePipelineLayout(c->vk.device, &lci, NULL, &c->layout);
    if (gt_vk_ok(r, "vkCreatePipelineLayout") != 0) {
        c->layout = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_shader(&c->vk, vk_step_spv, sizeof(vk_step_spv), &module) != 0) {
        return -1;
    }
    cpci.stage.module = module;
    cpci.layout = c->layout;
    r = vkCreateComputePipelines(c->vk.device, VK_NULL_HANDLE, 1, &cpci, NULL, &c->pipeline);
    vkDestroyShaderModule(c->vk.device, module, NULL);
    if (gt_vk_ok(r, "vkCreateComputePipelines") != 0) {
        c->pipeline = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

// Opens one instance and device. Returns 0, -1 on an error, or GT_EXIT_SKIP with *skip set
// when this machine cannot run the test. On failure everything is released.
static int ctx_open(struct ctx *c, const char *name, const struct sync_opts *o, const char **skip) {
    static const char *const extensions[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    };
    const struct gt_vk_config cfg = {
        .device_extensions = extensions,
        .device_extension_count = 2,
    };
    int rc;

    memset(c, 0, sizeof(*c));
    c->limit_ns = o->limit_ns;
    rc = ctx_create_instance(c, name);
    if (rc != 0) {
        *skip = "no Vulkan driver";
        return rc;
    }
    rc = gt_vk_pick_physical(&c->vk);
    if (rc == 1) {
        *skip = "no Vulkan GPU";
        rc = GT_EXIT_SKIP;
        goto fail;
    }
    if (rc != 0) {
        goto fail;
    }
    rc = GT_EXIT_SKIP;
    if (c->vk.properties.apiVersion < VK_API_VERSION_1_3) {
        *skip = "needs Vulkan 1.3";
        goto fail;
    }
    if (ctx_pick_families(c) != 0) {
        *skip = "needs a graphics and an async compute queue family";
        goto fail;
    }
    if (!gt_vk_has_extensions(&c->vk, &cfg)) {
        *skip = "needs VK_KHR_external_memory_fd and VK_KHR_external_semaphore_fd";
        goto fail;
    }
    if (!ctx_has_features(c->vk.physical)) {
        *skip = "needs synchronization2, timeline semaphores, buffer device address, shaderInt64";
        goto fail;
    }
    if (o->verbose) {
        fprintf(stderr, "DEVICE %s: %s, queue families %u (graphics) and %u (compute)\n", name,
                c->vk.properties.deviceName, c->family[Q_GRAPHICS], c->family[Q_COMPUTE]);
    }
    rc = -1;
    if (ctx_create_device(c, extensions, 2) != 0) {
        goto fail;
    }
    if (ctx_get_procs(c) != 0) {
        goto fail;
    }
    if (ctx_create_pipeline(c) != 0) {
        goto fail;
    }
    return 0;
fail:
    ctx_close(c);
    return rc;
}

// ---- binary and timeline chains on one device ----

// Pass 0 and pass 1 over the jobs. The timeline chain gives the second queue all its jobs in
// pass 0, so they wait for values nobody has promised yet; the others submit in pass 0 only.
static int chain_in_pass(enum chain_sync sync, uint32_t q, int pass) {
    if (sync == CHAIN_TIMELINE) {
        return q != (uint32_t)pass;
    }
    return pass == 0;
}

static int chain_submit_all(struct ctx *c, const struct chain *ch, const struct job_set *set,
                            const VkSemaphore *ring, VkSemaphore timeline, const VkFence *fence) {
    uint32_t jobs = set->count;

    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < jobs; i++) {
            uint32_t q = i % ch->queues;
            VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            VkSemaphoreSubmitInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
            uint32_t wait_count = 0;
            uint32_t signal_count = 0;
            VkFence f = VK_NULL_HANDLE;

            if (!chain_in_pass(ch->sync, q, pass)) {
                continue;
            }
            if (ch->sync == CHAIN_BINARY) {
                wait = sem_info(ring[(i + BINARY_RING - 1) % BINARY_RING], 0);
                signal = sem_info(ring[i % BINARY_RING], 0);
                wait_count = i > 0 ? 1 : 0;
                signal_count = i < jobs - 1 ? 1 : 0;
            } else if (ch->sync == CHAIN_TIMELINE) {
                wait = sem_info(timeline, i);
                signal = sem_info(timeline, (uint64_t)i + 1);
                wait_count = i > 0 ? 1 : 0;
                signal_count = 1;
            }
            if (i == jobs - 1) {
                f = fence[0];
            } else if (i >= jobs - ch->queues) {
                f = fence[1];
            }
            if (submit(c, (int)q, set->job[i].cb, wait_count, &wait, signal_count, &signal, f) !=
                0) {
                return -1;
            }
        }
    }
    return 0;
}

// JOBS compute jobs in place, each waiting for the one before (or not at all for the control).
static int chain_run(struct ctx *c, const struct chain *ch, uint32_t jobs,
                     struct chain_result *res) {
    VkFence fence[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
    VkSemaphore ring[BINARY_RING] = {VK_NULL_HANDLE};
    VkSemaphore timeline = VK_NULL_HANDLE;
    struct buf data = {0};
    struct job_set set = {0};
    double start;
    int rc = -1;

    memset(res, 0, sizeof(*res));
    if (fence_create(c, &fence[0]) != 0 || fence_create(c, &fence[1]) != 0) {
        goto out;
    }
    if (buf_create(c, STEP_BYTES, MEM_DEVICE, MEM_PRIVATE, NULL, &data) != 0) {
        goto out;
    }
    if (fill_buffer(c, &data, 1, fence[0]) != 0) {
        goto out;
    }
    if (ch->sync == CHAIN_TIMELINE && sem_create(c, 1, 0, &timeline) != 0) {
        goto out;
    }
    for (int i = 0; i < BINARY_RING && ch->sync == CHAIN_BINARY; i++) {
        if (sem_create(c, 0, 0, &ring[i]) != 0) {
            goto out;
        }
    }
    if (job_set_init(&set, jobs) != 0) {
        goto out;
    }
    for (uint32_t i = 0; i < jobs; i++) {
        int q = (int)(i % ch->queues);

        if (job_set_record(&set, i, c, q, &data, &data, 0, STEP_WORDS, i, JOB_PRIVATE) != 0) {
            goto out;
        }
    }
    start = gt_now_ms();
    if (chain_submit_all(c, ch, &set, ring, timeline, fence) != 0) {
        goto out;
    }
    if (fence_wait(c, fence[0]) != 0) {
        goto out;
    }
    if (ch->queues == 2 && fence_wait(c, fence[1]) != 0) {
        goto out;
    }
    res->ms = gt_now_ms() - start;
    if (verify_steps(c, &data, STEP_WORDS, jobs, fence[0], &res->wrong) != 0) {
        goto out;
    }
    if (timeline != VK_NULL_HANDLE) {
        VkResult r = vkGetSemaphoreCounterValue(c->vk.device, timeline, &res->final_value);

        if (gt_vk_ok(r, "vkGetSemaphoreCounterValue") != 0) {
            goto out;
        }
    }
    rc = 0;
out:
    ctx_idle(c);
    job_set_fini(&set);
    sem_destroy(c, &timeline);
    for (int i = 0; i < BINARY_RING; i++) {
        sem_destroy(c, &ring[i]);
    }
    buf_destroy(c, &data);
    fence_destroy(c, &fence[0]);
    fence_destroy(c, &fence[1]);
    return rc;
}

static void test_chain(struct ctx *c, const struct chain *ch, uint32_t jobs, int verbose) {
    struct chain_result res;
    const char *check = ch->check != NULL ? ch->check : "control-no-semaphores";

    if (chain_run(c, ch, jobs, &res) != 0) {
        gt_check(check, 0, "Vulkan error, see stderr");
        return;
    }
    if (ch->sync == CHAIN_NONE) {
        // Not a check: shows that missing semaphores are noticed.
        gt_bench(ch->key, (double)res.wrong, "wrong_words");
        if (verbose) {
            fprintf(stderr, "%s wrong_words=%" PRIu64 " of %u (control, not a check)\n", ch->key,
                    res.wrong, STEP_WORDS);
        }
        return;
    }
    gt_bench(ch->key, res.ms * 1e3 / jobs, "us/job");
    gt_check(check, res.wrong == 0, "%" PRIu64 " of %u words wrong", res.wrong, STEP_WORDS);
    if (ch->sync == CHAIN_TIMELINE) {
        gt_check("timeline-final-value", res.final_value == jobs, "value %" PRIu64 ", expected %u",
                 res.final_value, jobs);
    }
}

// Expected words after the fork/join rounds: full jobs (even k) number the words from 0 over the
// whole buffer, the half jobs (odd k) from 0 within their half.
static uint64_t fork_join_wrong(const uint32_t *u, uint32_t steps) {
    const uint32_t half = STEP_WORDS / 2;
    uint64_t wrong = 0;

    for (uint32_t hi = 0; hi < 2; hi++) {
        uint32_t a = 1;
        uint32_t m = 0;

        for (uint32_t i = 0; i < steps; i++) {
            uint32_t add = i + (i % 2 != 0 ? 0 : hi * half);

            a = a * STEP_MUL + add;
            m = m * STEP_MUL + 1;
        }
        for (uint32_t i = 0; i < half; i++) {
            if (u[hi * half + i] != a + i * m) {
                wrong++;
            }
        }
    }
    return wrong;
}

// Records and submits one fork/join round: a full job signals two semaphores, a half job on each
// queue waits for one of them, the next round's full job waits for both halves.
static int fork_join_round(struct ctx *c, struct job_set *set, uint32_t r, const struct buf *data,
                           const VkSemaphore *sem) {
    const uint32_t half = STEP_WORDS / 2;
    uint32_t k = 2 * r;
    uint32_t base = 3 * r;
    VkSemaphoreSubmitInfo fork[2] = {sem_info(sem[0], 0), sem_info(sem[1], 0)};
    VkSemaphoreSubmitInfo join[2] = {sem_info(sem[2], 0), sem_info(sem[3], 0)};

    if (job_set_record(set, base, c, 0, data, data, 0, STEP_WORDS, k, JOB_PRIVATE) != 0) {
        return -1;
    }
    if (job_set_record(set, base + 1, c, 0, data, data, 0, half, k + 1, JOB_PRIVATE) != 0) {
        return -1;
    }
    if (job_set_record(set, base + 2, c, 1, data, data, (VkDeviceSize)half * 4, half, k + 1,
                       JOB_PRIVATE) != 0) {
        return -1;
    }
    if (submit(c, 0, set->job[base].cb, r > 0 ? 2 : 0, join, 2, fork, VK_NULL_HANDLE) != 0) {
        return -1;
    }
    if (submit(c, 0, set->job[base + 1].cb, 1, &fork[0], 1, &join[0], VK_NULL_HANDLE) != 0) {
        return -1;
    }
    return submit(c, 1, set->job[base + 2].cb, 1, &fork[1], 1, &join[1], VK_NULL_HANDLE);
}

static int fork_join_run(struct ctx *c, uint32_t rounds, uint64_t *wrong, double *ms) {
    VkFence fence = VK_NULL_HANDLE;
    VkSemaphore sem[FORK_SEMAPHORES] = {VK_NULL_HANDLE};
    struct buf data = {0};
    struct buf host = {0};
    struct job_set set = {0};
    double start;
    int rc = -1;

    if (fence_create(c, &fence) != 0) {
        goto out;
    }
    if (buf_create(c, STEP_BYTES, MEM_DEVICE, MEM_PRIVATE, NULL, &data) != 0) {
        goto out;
    }
    if (fill_buffer(c, &data, 1, fence) != 0) {
        goto out;
    }
    for (int i = 0; i < FORK_SEMAPHORES; i++) {
        if (sem_create(c, 0, 0, &sem[i]) != 0) {
            goto out;
        }
    }
    if (job_set_init(&set, 3 * rounds) != 0) {
        goto out;
    }
    start = gt_now_ms();
    for (uint32_t r = 0; r < rounds; r++) {
        if (fork_join_round(c, &set, r, &data, sem) != 0) {
            goto out;
        }
    }
    VkSemaphoreSubmitInfo join[2] = {sem_info(sem[2], 0), sem_info(sem[3], 0)};
    if (submit(c, 0, VK_NULL_HANDLE, 2, join, 0, NULL, fence) != 0) {
        goto out;
    }
    if (fence_wait(c, fence) != 0) {
        goto out;
    }
    *ms = gt_now_ms() - start;
    if (buf_create(c, STEP_BYTES, MEM_HOST, MEM_PRIVATE, NULL, &host) != 0) {
        goto out;
    }
    if (copy_to_host(c, &data, &host, STEP_BYTES, fence) != 0) {
        goto out;
    }
    *wrong = fork_join_wrong(host.map, 2 * rounds);
    rc = 0;
out:
    ctx_idle(c);
    job_set_fini(&set);
    for (int i = 0; i < FORK_SEMAPHORES; i++) {
        sem_destroy(c, &sem[i]);
    }
    buf_destroy(c, &host);
    buf_destroy(c, &data);
    fence_destroy(c, &fence);
    return rc;
}

static void test_fork_join(struct ctx *c, uint32_t rounds) {
    uint64_t wrong = 0;
    double ms = 0;

    if (fork_join_run(c, rounds, &wrong, &ms) != 0) {
        gt_check("binary-fork-join", 0, "Vulkan error, see stderr");
        return;
    }
    gt_bench("binary_fork_join", ms * 1e3 / rounds, "us/round");
    gt_check("binary-fork-join", wrong == 0, "%" PRIu64 " of %u words wrong", wrong, STEP_WORDS);
}

struct cpu_gpu {
    struct buf in;  // CPU_SLOTS input slots of CPU_WORDS words
    struct buf out; // CPU_WORDS words
    VkSemaphore timeline;
    struct job_set set;
    uint64_t wrong;
    uint64_t early;
    double ms;
};

// Submits jobs first..first+CPU_SLOTS-1 (at most rounds): job j alternates queues, reads input
// slot j % CPU_SLOTS, waits for the CPU's value 2j+1 and signals 2j+2.
static int cpu_gpu_submit_batch(struct ctx *c, struct cpu_gpu *t, uint32_t first, uint32_t rounds) {
    for (uint32_t j = first; j < first + CPU_SLOTS && j < rounds; j++) {
        int q = (int)(j & 1);
        struct buf slot = t->in;
        VkSemaphoreSubmitInfo wait = sem_info(t->timeline, 2ull * j + 1);
        VkSemaphoreSubmitInfo signal = sem_info(t->timeline, 2ull * j + 2);

        // Each job has its own input slot: when two queues reuse one buffer, the native driver
        // 595.99.02 can read a stale copy from the shader cache.
        slot.address += (VkDeviceAddress)(j % CPU_SLOTS) * CPU_WORDS * 4;
        if (job_set_record(&t->set, j, c, q, &slot, &t->out, 0, CPU_WORDS, j, JOB_CPU) != 0) {
            return -1;
        }
        if (submit(c, q, t->set.job[j].cb, 1, &wait, 1, &signal, VK_NULL_HANDLE) != 0) {
            return -1;
        }
    }
    return 0;
}

// The GPU must not run job r before the CPU signals it: the timeline stays at 2r and the output
// does not change while the CPU sleeps.
static int cpu_gpu_probe(struct ctx *c, struct cpu_gpu *t, uint32_t r) {
    volatile const uint32_t *y = t->out.map;
    uint32_t was = y[CPU_PROBE_WORD];
    uint64_t value = 0;
    VkResult res;

    usleep(CPU_PROBE_US);
    res = vkGetSemaphoreCounterValue(c->vk.device, t->timeline, &value);
    if (gt_vk_ok(res, "vkGetSemaphoreCounterValue") != 0) {
        return -1;
    }
    if (value != 2ull * r || y[CPU_PROBE_WORD] != was) {
        t->early++;
    }
    return 0;
}

// One round: the CPU writes slot r, signals 2r+1, waits for 2r+2 and checks the output.
static int cpu_gpu_round(struct ctx *c, struct cpu_gpu *t, uint32_t r) {
    uint32_t *x = (uint32_t *)t->in.map + (r % CPU_SLOTS) * CPU_WORDS;
    const uint32_t *y = t->out.map;
    VkSemaphoreSignalInfo ssi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
        .semaphore = t->timeline,
        .value = 2ull * r + 1,
    };
    double start;

    for (uint32_t i = 0; i < CPU_WORDS; i++) {
        x[i] = (r * CPU_PATTERN) ^ i;
    }
    start = gt_now_ms();
    if (gt_vk_ok(vkSignalSemaphore(c->vk.device, &ssi), "vkSignalSemaphore") != 0) {
        return -1;
    }
    if (timeline_wait(c, t->timeline, 2ull * r + 2) != 0) {
        return -1;
    }
    t->ms += gt_now_ms() - start;
    for (uint32_t i = 0; i < CPU_WORDS; i++) {
        if (y[i] != x[i] * STEP_MUL + r + i) {
            t->wrong++;
        }
    }
    return 0;
}

static int cpu_gpu_run(struct ctx *c, uint32_t rounds, struct cpu_gpu *t) {
    VkDeviceSize in_size = (VkDeviceSize)CPU_WORDS * 4 * CPU_SLOTS;
    int rc = -1;

    memset(t, 0, sizeof(*t));
    if (buf_create(c, in_size, MEM_HOST, MEM_PRIVATE, NULL, &t->in) != 0) {
        goto out;
    }
    if (buf_create(c, (VkDeviceSize)CPU_WORDS * 4, MEM_HOST, MEM_PRIVATE, NULL, &t->out) != 0) {
        goto out;
    }
    if (sem_create(c, 1, 0, &t->timeline) != 0) {
        goto out;
    }
    if (job_set_init(&t->set, rounds) != 0) {
        goto out;
    }
    memset(t->out.map, 0, (size_t)CPU_WORDS * 4);
    memset(t->in.map, 0, (size_t)in_size);
    for (uint32_t r = 0; r < rounds; r++) {
        if (r % CPU_SLOTS == 0 && cpu_gpu_submit_batch(c, t, r, rounds) != 0) {
            goto out;
        }
        if (r % CPU_PROBE_EVERY == 0 && cpu_gpu_probe(c, t, r) != 0) {
            goto out;
        }
        if (cpu_gpu_round(c, t, r) != 0) {
            goto out;
        }
    }
    rc = 0;
out:
    ctx_idle(c);
    job_set_fini(&t->set);
    sem_destroy(c, &t->timeline);
    buf_destroy(c, &t->out);
    buf_destroy(c, &t->in);
    return rc;
}

static void test_cpu_gpu(struct ctx *c, uint32_t rounds) {
    struct cpu_gpu t;

    if (cpu_gpu_run(c, rounds, &t) != 0) {
        gt_check("timeline-cpu-gpu-cpu", 0, "Vulkan error, see stderr");
        return;
    }
    gt_bench("timeline_cpu_gpu_cpu", t.ms * 1e3 / rounds, "us/round");
    gt_check("timeline-cpu-gpu-cpu", t.wrong == 0, "%" PRIu64 " words wrong", t.wrong);
    gt_check("timeline-gpu-waits-for-cpu", t.early == 0, "%" PRIu64 " probes saw the GPU early",
             t.early);
}

static int test_one_device(const struct sync_opts *o, const char **skip) {
    struct ctx c;
    int rc = ctx_open(&c, "A", o, skip);

    if (rc != 0) {
        return rc;
    }
    if ((o->groups & GROUP_BINARY) != 0) {
        test_chain(&c, &chain_control, o->jobs, o->verbose);
        test_chain(&c, &chain_binary_one, o->jobs, o->verbose);
        test_chain(&c, &chain_binary_two, o->jobs, o->verbose);
        test_fork_join(&c, o->jobs / 4);
    }
    if ((o->groups & GROUP_TIMELINE) != 0) {
        test_chain(&c, &chain_timeline, o->jobs, o->verbose);
        test_cpu_gpu(&c, o->jobs);
    }
    ctx_close(&c);
    return 0;
}

// ---- two devices ----

static void fds_close(int fd[SHARED_FDS]) {
    for (int i = 0; i < SHARED_FDS; i++) {
        if (fd[i] >= 0) {
            close(fd[i]);
        }
        fd[i] = -1;
    }
}

static void shared_free(struct ctx *c, struct shared *h) {
    ctx_idle(c);
    buf_destroy(c, &h->data);
    buf_destroy(c, &h->big);
    sem_destroy(c, &h->ab);
    sem_destroy(c, &h->ba);
    sem_destroy(c, &h->timeline);
}

// Creates the shared objects on device A and exports them: fds are memory 4 MiB, memory 64 MiB,
// binary A->B, binary B->A, timeline. On failure the caller frees h and closes fd.
static int shared_export(struct ctx *c, struct shared *h, int fd[SHARED_FDS]) {
    for (int i = 0; i < SHARED_FDS; i++) {
        fd[i] = -1;
    }
    if (buf_create(c, STEP_BYTES, MEM_DEVICE, MEM_EXPORT, NULL, &h->data) != 0) {
        return -1;
    }
    if (buf_create(c, BIG_BYTES, MEM_DEVICE, MEM_EXPORT, NULL, &h->big) != 0) {
        return -1;
    }
    if (sem_create(c, 0, 1, &h->ab) != 0 || sem_create(c, 0, 1, &h->ba) != 0) {
        return -1;
    }
    if (sem_create(c, 1, 1, &h->timeline) != 0) {
        return -1;
    }
    if (buf_export_fd(c, &h->data, &fd[0]) != 0 || buf_export_fd(c, &h->big, &fd[1]) != 0) {
        return -1;
    }
    if (sem_export_fd(c, h->ab, &fd[2]) != 0 || sem_export_fd(c, h->ba, &fd[3]) != 0) {
        return -1;
    }
    return sem_export_fd(c, h->timeline, &fd[4]);
}

// Imports the shared objects on device B. Imported fds are set to -1; on failure the caller
// frees h and closes the rest.
static int shared_import(struct ctx *c, struct shared *h, int fd[SHARED_FDS]) {
    if (buf_create(c, STEP_BYTES, MEM_DEVICE, MEM_IMPORT, &fd[0], &h->data) != 0) {
        return -1;
    }
    if (buf_create(c, BIG_BYTES, MEM_DEVICE, MEM_IMPORT, &fd[1], &h->big) != 0) {
        return -1;
    }
    if (sem_import(c, 0, &fd[2], &h->ab) != 0 || sem_import(c, 0, &fd[3], &h->ba) != 0) {
        return -1;
    }
    return sem_import(c, 1, &fd[4], &h->timeline);
}

static int peer_send(int sock) {
    char token = 1;

    if (send(sock, &token, 1, MSG_NOSIGNAL) != 1) {
        fprintf(stderr, "error: peer gone (send)\n");
        return -1;
    }
    return 0;
}

static int peer_recv(int sock) {
    char token;
    ssize_t n;

    do {
        n = read(sock, &token, 1);
    } while (n < 0 && errno == EINTR);
    if (n != 1) {
        fprintf(stderr, "error: peer gone (receive)\n");
        return -1;
    }
    return 0;
}

// Both processes reach this point before either goes on; nothing to do in one process.
static int peer_sync(const struct peer *p) {
    if (p->sock < 0) {
        return 0;
    }
    if (peer_send(p->sock) != 0) {
        return -1;
    }
    return peer_recv(p->sock);
}

static void exchange_name(const struct exchange *x, const char *suffix, int key, char *name) {
    snprintf(name, NAME_LEN, "%s%s%s", key ? x->key : x->check, key ? "_" : "-", suffix);
}

static int exchange_record_steps(struct exchange *x, struct job_set *set) {
    struct peer *p = x->p;

    if (job_set_init(set, x->jobs) != 0) {
        return -1;
    }
    for (uint32_t i = 0; i < x->jobs; i++) {
        int side = (int)(i & 1);
        struct ctx *c = p->c[side];
        const struct buf *data = c != NULL ? &p->h[side]->data : NULL;

        if (c == NULL) {
            continue;
        }
        if (job_set_record(set, i, c, side, data, data, 0, STEP_WORDS, i, JOB_SHARED) != 0) {
            return -1;
        }
    }
    return 0;
}

// Side A: waits for the last job, checks the data and reports.
static int exchange_finish_steps(struct exchange *x, const char *suffix, double start) {
    struct ctx *a = x->p->c[0];
    char name[NAME_LEN];
    uint64_t wrong = 0;
    double ms = gt_now_ms() - start;

    if (verify_steps(a, &x->p->h[0]->data, STEP_WORDS, x->jobs, x->fence[0], &wrong) != 0) {
        return -1;
    }
    exchange_name(x, suffix, 1, name);
    gt_bench(name, ms * 1e3 / x->jobs, "us/job");
    exchange_name(x, suffix, 0, name);
    gt_check(name, wrong == 0, "%" PRIu64 " of %u words wrong", wrong, STEP_WORDS);
    return 0;
}

// Part 1: jobs alternate between the devices over two binary semaphores. A binary wait needs
// its signal submitted first, so two processes pass a token after every submit.
static int exchange_binary(struct exchange *x) {
    struct peer *p = x->p;
    struct ctx *a = p->c[0];
    double start;

    if (a != NULL && fill_buffer(a, &p->h[0]->data, 1, x->fence[0]) != 0) {
        return -1;
    }
    if (exchange_record_steps(x, &x->binary_jobs) != 0) {
        return -1;
    }
    if (peer_sync(p) != 0) {
        return -1;
    }
    start = gt_now_ms();
    for (uint32_t i = 0; i < x->jobs; i++) {
        int side = (int)(i & 1);
        struct ctx *c = p->c[side];
        struct shared *h = p->h[side];

        if (c == NULL) {
            if (peer_recv(p->sock) != 0) {
                return -1;
            }
            continue;
        }
        VkSemaphoreSubmitInfo wait = sem_info(side ? h->ab : h->ba, 0);
        VkSemaphoreSubmitInfo signal = sem_info(side ? h->ba : h->ab, 0);
        VkCommandBuffer cb = x->binary_jobs.job[i].cb;

        if (submit(c, side, cb, i > 0 ? 1 : 0, &wait, 1, &signal, VK_NULL_HANDLE) != 0) {
            return -1;
        }
        if (p->sock >= 0 && peer_send(p->sock) != 0) {
            return -1;
        }
    }
    if (a == NULL) {
        return 0;
    }
    VkSemaphoreSubmitInfo last = sem_info(p->h[0]->ba, 0);
    if (submit(a, 0, VK_NULL_HANDLE, 1, &last, 0, NULL, x->fence[0]) != 0) {
        return -1;
    }
    if (fence_wait(a, x->fence[0]) != 0) {
        return -1;
    }
    if (exchange_finish_steps(x, "binary", start) != 0) {
        return -1;
    }
    return fill_buffer(a, &p->h[0]->data, 1, x->fence[0]);
}

// Waits for timeline value v on queue side and signals v + 1.
static int timeline_submit(struct ctx *c, struct shared *h, int side, VkCommandBuffer cb,
                           uint64_t v) {
    VkSemaphoreSubmitInfo wait = sem_info(h->timeline, v);
    VkSemaphoreSubmitInfo signal = sem_info(h->timeline, v + 1);

    return submit(c, side, cb, 1, &wait, 1, &signal, VK_NULL_HANDLE);
}

// Part 2: one shared timeline. B submits everything first; no other contact between the sides.
static int exchange_timeline(struct exchange *x) {
    struct peer *p = x->p;
    double start;

    if (exchange_record_steps(x, &x->timeline_jobs) != 0) {
        return -1;
    }
    if (peer_sync(p) != 0) {
        return -1;
    }
    start = gt_now_ms();
    for (int side = 1; side >= 0; side--) {
        if (p->c[side] == NULL) {
            continue;
        }
        for (uint32_t i = (uint32_t)side; i < x->jobs; i += 2) {
            VkCommandBuffer cb = x->timeline_jobs.job[i].cb;

            if (timeline_submit(p->c[side], p->h[side], side, cb, i) != 0) {
                return -1;
            }
        }
    }
    for (int side = 0; side < 2; side++) {
        if (p->c[side] != NULL && timeline_wait(p->c[side], p->h[side]->timeline, x->jobs) != 0) {
            return -1;
        }
    }
    if (p->c[0] == NULL) {
        return 0;
    }
    return exchange_finish_steps(x, "timeline", start);
}

// Side A: one command buffer per round fills the shared 64 MiB with BIG_FILL + round.
static int exchange_record_fills(struct exchange *x) {
    struct ctx *a = x->p->c[0];
    VkBuffer big = x->p->h[0]->big.buffer;

    if (job_set_init(&x->fill_jobs, x->rounds) != 0) {
        return -1;
    }
    for (uint32_t i = 0; i < x->rounds; i++) {
        struct job *j = &x->fill_jobs.job[i];

        j->c = a;
        j->queue = 0;
        if (cmd_begin(a, 0, 0, &j->cb) != 0) {
            return -1;
        }
        barrier_ownership(j->cb, big, 1);
        vkCmdFillBuffer(j->cb, big, 0, BIG_BYTES, BIG_FILL + i);
        barrier_ownership(j->cb, big, 0);
        if (cmd_end(j->cb) != 0) {
            return -1;
        }
    }
    return 0;
}

// Side B: one command buffer, submitted every round, copies the shared 64 MiB to its own memory.
static int exchange_record_copy(struct exchange *x) {
    struct ctx *b = x->p->c[1];
    const struct buf *big = &x->p->h[1]->big;
    VkBufferCopy region = {.srcOffset = 0, .dstOffset = 0, .size = BIG_BYTES};

    if (buf_create(b, BIG_BYTES, MEM_DEVICE, MEM_PRIVATE, NULL, &x->dst) != 0) {
        return -1;
    }
    if (buf_create(b, BIG_BYTES, MEM_HOST, MEM_PRIVATE, NULL, &x->host) != 0) {
        return -1;
    }
    if (cmd_begin(b, 1, VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT, &x->copy_cb) != 0) {
        return -1;
    }
    barrier_ownership(x->copy_cb, big->buffer, 1);
    vkCmdCopyBuffer(x->copy_cb, big->buffer, x->dst.buffer, 1, &region);
    barrier_ownership(x->copy_cb, big->buffer, 0);
    return cmd_end(x->copy_cb);
}

// Side B: brings the last copy to the CPU; every word must hold the last round's value.
static int exchange_finish_big(struct exchange *x, double ms) {
    struct ctx *b = x->p->c[1];
    const uint32_t expect = BIG_FILL + x->rounds - 1;
    const uint64_t words = BIG_BYTES / 4;
    char name[NAME_LEN];
    uint64_t wrong = 0;

    if (copy_to_host(b, &x->dst, &x->host, BIG_BYTES, x->fence[1]) != 0) {
        return -1;
    }
    const uint32_t *u = x->host.map;

    for (uint64_t i = 0; i < words; i++) {
        if (u[i] != expect) {
            wrong++;
        }
    }
    exchange_name(x, "64MiB", 1, name);
    gt_bench(name, (double)BIG_BYTES * x->rounds / ms / 1e6, "GB/s");
    exchange_name(x, part_check[PART_BIG], 0, name);
    gt_check(name, wrong == 0, "%" PRIu64 " of %" PRIu64 " words wrong", wrong, words);
    return 0;
}

// Part 3: A fills 64 MiB of shared memory with a new value, B copies it to its own memory, in
// turns over the shared timeline; B checks the last copy.
static int exchange_big(struct exchange *x) {
    struct peer *p = x->p;
    uint64_t base = x->jobs;
    double start;
    double ms;

    if (p->c[0] != NULL && exchange_record_fills(x) != 0) {
        return -1;
    }
    if (p->c[1] != NULL && exchange_record_copy(x) != 0) {
        return -1;
    }
    if (peer_sync(p) != 0) {
        return -1;
    }
    start = gt_now_ms();
    for (int side = 1; side >= 0; side--) {
        if (p->c[side] == NULL) {
            continue;
        }
        for (uint32_t i = 0; i < x->rounds; i++) {
            VkCommandBuffer cb = side ? x->copy_cb : x->fill_jobs.job[i].cb;
            uint64_t v = base + 2ull * i + (uint64_t)side;

            if (timeline_submit(p->c[side], p->h[side], side, cb, v) != 0) {
                return -1;
            }
        }
    }
    for (int side = 0; side < 2; side++) {
        uint64_t last = base + 2ull * x->rounds;

        if (p->c[side] != NULL && timeline_wait(p->c[side], p->h[side]->timeline, last) != 0) {
            return -1;
        }
    }
    ms = gt_now_ms() - start;
    if (p->c[1] != NULL && exchange_finish_big(x, ms) != 0) {
        return -1;
    }
    return peer_sync(p);
}

static int exchange_part(struct exchange *x, enum exchange_part part) {
    switch (part) {
    case PART_BINARY:
        return exchange_binary(x);
    case PART_TIMELINE:
        return exchange_timeline(x);
    case PART_BIG:
        return exchange_big(x);
    default:
        return -1;
    }
}

static void exchange_fini(struct exchange *x) {
    struct peer *p = x->p;

    for (int side = 0; side < 2; side++) {
        ctx_idle(p->c[side]);
    }
    job_set_fini(&x->binary_jobs);
    job_set_fini(&x->timeline_jobs);
    job_set_fini(&x->fill_jobs);
    cmd_free(p->c[1], 1, &x->copy_cb);
    buf_destroy(p->c[1], &x->dst);
    buf_destroy(p->c[1], &x->host);
    for (int side = 0; side < 2; side++) {
        fence_destroy(p->c[side], &x->fence[side]);
    }
}

// Runs the three exchanges between device A and device B. The side that owns a part's check
// reports it; after an error the remaining parts are reported as not run.
static void exchange_run(struct peer *p, const struct sync_opts *o, const char *key,
                         const char *check) {
    struct exchange x = {
        .p = p,
        .key = key,
        .check = check,
        .jobs = o->jobs & ~1u,
        .rounds = o->rounds,
    };
    const char *detail = NULL;
    char name[NAME_LEN];

    for (int side = 0; side < 2; side++) {
        if (p->c[side] != NULL && fence_create(p->c[side], &x.fence[side]) != 0) {
            detail = "Vulkan error, see stderr";
        }
    }
    for (int part = 0; part < PART_COUNT; part++) {
        if (detail == NULL && exchange_part(&x, (enum exchange_part)part) == 0) {
            continue;
        }
        if (detail == NULL) {
            detail = "Vulkan or peer error, see stderr";
            // Wake the other process at once instead of after its wait limit.
            if (p->sock >= 0) {
                shutdown(p->sock, SHUT_RDWR);
            }
        }
        if (p->c[part_owner[part]] != NULL) {
            exchange_name(&x, part_check[part], 0, name);
            gt_check(name, 0, "%s", detail);
        }
        detail = "not run after an earlier error";
    }
    exchange_fini(&x);
}

static int test_device(const struct sync_opts *o, const char **skip) {
    struct ctx a;
    struct ctx b;
    struct shared ha = {0};
    struct shared hb = {0};
    int fd[SHARED_FDS] = {-1, -1, -1, -1, -1};
    int rc = ctx_open(&a, "A", o, skip);

    if (rc != 0) {
        return rc;
    }
    rc = ctx_open(&b, "B", o, skip);
    if (rc != 0) {
        ctx_close(&a);
        return rc;
    }
    rc = -1;
    if (shared_export(&a, &ha, fd) != 0) {
        goto out;
    }
    if (shared_import(&b, &hb, fd) != 0) {
        goto out;
    }
    struct peer p = {
        .c = {&a, &b},
        .h = {&ha, &hb},
        .sock = -1,
    };
    exchange_run(&p, o, "vk_vk_devices", "vk-vk-devices");
    rc = 0;
out:
    fds_close(fd);
    shared_free(&b, &hb);
    shared_free(&a, &ha);
    ctx_close(&b);
    ctx_close(&a);
    return rc;
}

// ---- two processes ----

union fd_control {
    char buf[CMSG_SPACE(sizeof(int) * SHARED_FDS)];
    struct cmsghdr align;
};

static int send_fds(int sock, const int fd[SHARED_FDS]) {
    union fd_control control;
    char byte = 0;
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = control.buf,
        .msg_controllen = sizeof(control.buf),
    };
    struct cmsghdr *cm;

    memset(&control, 0, sizeof(control));
    cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * SHARED_FDS);
    memcpy(CMSG_DATA(cm), fd, sizeof(int) * SHARED_FDS);
    if (sendmsg(sock, &msg, MSG_NOSIGNAL) != 1) {
        perror("sendmsg");
        return -1;
    }
    return 0;
}

static int recv_fds(int sock, int fd[SHARED_FDS]) {
    union fd_control control;
    char byte;
    struct iovec iov = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = control.buf,
        .msg_controllen = sizeof(control.buf),
    };
    struct cmsghdr *cm;
    ssize_t n;

    for (int i = 0; i < SHARED_FDS; i++) {
        fd[i] = -1;
    }
    do {
        n = recvmsg(sock, &msg, 0);
    } while (n < 0 && errno == EINTR);
    if (n != 1) {
        fprintf(stderr, "error: no handles from the first process\n");
        return -1;
    }
    cm = CMSG_FIRSTHDR(&msg);
    if (cm == NULL || cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) {
        fprintf(stderr, "error: message without handles\n");
        return -1;
    }
    size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);

    if (count > SHARED_FDS) {
        count = SHARED_FDS;
    }
    memcpy(fd, CMSG_DATA(cm), count * sizeof(int));
    if (count != SHARED_FDS || (msg.msg_flags & MSG_CTRUNC) != 0) {
        fprintf(stderr, "error: expected %d handles, got %zu\n", SHARED_FDS, count);
        fds_close(fd);
        return -1;
    }
    return 0;
}

// Device A in the first process: exports the shared objects, sends the fds, runs side A.
static int process_parent(int sock, const struct sync_opts *o, const char **skip) {
    struct ctx a;
    struct shared h = {0};
    int fd[SHARED_FDS] = {-1, -1, -1, -1, -1};
    int rc = ctx_open(&a, "A (first process)", o, skip);

    if (rc != 0) {
        return rc;
    }
    rc = -1;
    if (shared_export(&a, &h, fd) != 0) {
        goto out;
    }
    if (send_fds(sock, fd) != 0) {
        goto out;
    }
    fds_close(fd);
    struct peer p = {
        .c = {&a, NULL},
        .h = {&h, NULL},
        .sock = sock,
    };
    exchange_run(&p, o, "vk_vk_processes", "vk-vk-processes");
    rc = 0;
out:
    fds_close(fd);
    shared_free(&a, &h);
    ctx_close(&a);
    return rc;
}

// Device B in the second process. Returns its exit code.
static int process_child(int sock, const struct sync_opts *o) {
    struct ctx b;
    struct shared h = {0};
    int fd[SHARED_FDS] = {-1, -1, -1, -1, -1};
    const char *skip = NULL;
    int rc = ctx_open(&b, "B (second process)", o, &skip);

    if (rc != 0) {
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    rc = GT_EXIT_ERROR;
    if (recv_fds(sock, fd) != 0) {
        goto out;
    }
    if (shared_import(&b, &h, fd) != 0) {
        goto out;
    }
    struct peer p = {
        .c = {NULL, &b},
        .h = {NULL, &h},
        .sock = sock,
    };
    exchange_run(&p, o, "vk_vk_processes", "vk-vk-processes");
    rc = 0;
out:
    fds_close(fd);
    shared_free(&b, &h);
    ctx_close(&b);
    if (rc == 0) {
        rc = gt_exit_code();
    }
    return rc;
}

static int wait_child(pid_t pid, int *status) {
    pid_t r;

    do {
        r = waitpid(pid, status, 0);
    } while (r < 0 && errno == EINTR);
    if (r != pid) {
        perror("waitpid");
        return -1;
    }
    return 0;
}

// Forks first, before this process touches the driver; the child drives device B.
static int test_process(const struct sync_opts *o, const char **skip) {
    int sv[2];
    int status = 0;
    pid_t pid;
    int rc;

    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        perror("socketpair");
        return -1;
    }
    fflush(NULL);
    pid = fork();
    if (pid < 0) {
        perror("fork");
        close(sv[0]);
        close(sv[1]);
        return -1;
    }
    if (pid == 0) {
        close(sv[0]);
        rc = process_child(sv[1], o);
        close(sv[1]);
        fflush(NULL);
        _exit(rc);
    }
    close(sv[1]);
    rc = process_parent(sv[0], o, skip);
    close(sv[0]);
    if (wait_child(pid, &status) != 0) {
        return -1;
    }
    if (rc != 0) {
        return rc;
    }
    int ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;

    gt_check("vk-vk-second-process", ok, "exit status %d",
             WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return 0;
}

// ---- options ----

static void usage(FILE *out) {
    fprintf(out,
            "usage: vk_sync [-g GROUPS] [-n JOBS] [-r ROUNDS] [-t SECONDS] [-v] [-B FILE] [-h]\n"
            "  -g GROUPS   binary,timeline,device,process or all (default "
            "binary,timeline,device)\n"
            "  -n JOBS     jobs per chain, %u..%u (default %u)\n"
            "  -r ROUNDS   64 MiB fill and copy rounds, 1..%u (default %u)\n"
            "  -t SECONDS  limit for every wait, 1..%u (default %u)\n"
            "  -v          details on stderr\n"
            "  -B FILE     benchmark lines to FILE (- = stdout)\n",
            MIN_JOBS, MAX_JOBS, DEFAULT_JOBS, MAX_ROUNDS, DEFAULT_ROUNDS, MAX_LIMIT_S,
            DEFAULT_LIMIT_S);
}

static int parse_u32(const char *arg, uint32_t min, uint32_t max, uint32_t *out) {
    char *end = NULL;
    unsigned long v;

    errno = 0;
    v = strtoul(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0' || v < min || v > max) {
        fprintf(stderr, "error: '%s' is not a number in %u..%u\n", arg, min, max);
        return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static unsigned int group_bit(const char *name, size_t len) {
    static const struct {
        const char *name;
        unsigned int bit;
    } groups[] = {
        {"binary", GROUP_BINARY},   {"timeline", GROUP_TIMELINE}, {"device", GROUP_DEVICE},
        {"process", GROUP_PROCESS}, {"all", GROUP_ALL},
    };

    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        if (strlen(groups[i].name) == len && strncmp(groups[i].name, name, len) == 0) {
            return groups[i].bit;
        }
    }
    return 0;
}

static int parse_groups(const char *arg, unsigned int *out) {
    *out = 0;
    while (*arg != '\0') {
        size_t len = strcspn(arg, ",");
        unsigned int bit = group_bit(arg, len);

        if (bit == 0) {
            fprintf(stderr, "error: unknown group '%.*s'\n", (int)len, arg);
            return -1;
        }
        *out |= bit;
        arg += len;
        if (*arg == ',') {
            arg++;
        }
    }
    if (*out == 0) {
        fprintf(stderr, "error: no group given\n");
        return -1;
    }
    return 0;
}

static int parse_args(int argc, char **argv, struct sync_opts *o, const char **bench) {
    uint32_t limit_s = DEFAULT_LIMIT_S;
    int opt;

    o->groups = GROUP_DEFAULT;
    o->jobs = DEFAULT_JOBS;
    o->rounds = DEFAULT_ROUNDS;
    o->verbose = 0;
    while ((opt = getopt(argc, argv, "g:n:r:t:vB:h")) != -1) {
        int rc = 0;

        switch (opt) {
        case 'g':
            rc = parse_groups(optarg, &o->groups);
            break;
        case 'n':
            rc = parse_u32(optarg, MIN_JOBS, MAX_JOBS, &o->jobs);
            break;
        case 'r':
            rc = parse_u32(optarg, 1, MAX_ROUNDS, &o->rounds);
            break;
        case 't':
            rc = parse_u32(optarg, 1, MAX_LIMIT_S, &limit_s);
            break;
        case 'v':
            o->verbose = 1;
            break;
        case 'B':
            *bench = optarg;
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
    o->limit_ns = (uint64_t)limit_s * 1000000000ull;
    return 0;
}

struct group_run {
    unsigned int bits;
    int (*run)(const struct sync_opts *o, const char **skip);
};

int main(int argc, char **argv) {
    // The process group comes first: it forks before this process touches the driver.
    static const struct group_run runs[] = {
        {GROUP_PROCESS, test_process},
        {GROUP_BINARY | GROUP_TIMELINE, test_one_device},
        {GROUP_DEVICE, test_device},
    };
    struct sync_opts o;
    const char *bench = NULL;
    int ran = 0;
    int rc = parse_args(argc, argv, &o, &bench);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(bench) != 0) {
        return GT_EXIT_ERROR;
    }
    for (size_t i = 0; i < sizeof(runs) / sizeof(runs[0]); i++) {
        const char *skip = "not supported";

        if ((o.groups & runs[i].bits) == 0) {
            continue;
        }
        rc = runs[i].run(&o, &skip);
        if (rc == GT_EXIT_SKIP && !ran) {
            return gt_skip(skip);
        }
        if (rc == GT_EXIT_SKIP) {
            fprintf(stderr, "error: %s, after other groups ran\n", skip);
            return GT_EXIT_ERROR;
        }
        if (rc != 0) {
            fprintf(stderr, "error: setup failed\n");
            return GT_EXIT_ERROR;
        }
        ran = 1;
    }
    return gt_exit_code();
}
