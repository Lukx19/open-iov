// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_pairs.c - producers that share one Vulkan queue behind one mutex.
//
// Modelled on the video senders of a multi-sender stream isolation test:
// several producer threads share one queue, and an application mutex covers a
// whole cycle. Each cycle takes the mutex and uploads four 1920x1080 RGBA
// textures (map, memcpy, unmap, a new primary command buffer, submit, fence
// wait), then submits one signal-only batch with a fence. Per producer the test
// times the wait for the mutex, the time holding it, the whole cycle and every
// fence wait, with a new fence per submit (default) or with reused fences. It
// also times creating and destroying fences and exportable binary semaphores.
// Optional side threads:
//   load   fills a 64 MiB device-local buffer on a second graphics queue, back
//          to back, to compete with the producers
//   probe  submits a tiny fill on the producers' queue every 2 ms and times its
//          fence by spinning on vkGetFenceStatus (sees the GPU completion) or by
//          blocking in vkWaitForFences (needs the driver's wake-up); the queue
//          itself is guarded by a second mutex, which the producers' cycle
//          mutex does not cover
// Every upload writes a stamp (producer, cycle, texture) into its staging data;
// after the run each texture is read back and compared with its last upload.
//
// Usage: vk_pairs [-c CYCLES] [-p PRODUCERS] [-r] [-P spin|block] [-x] [-l]
//                 [-v] [-B FILE] [-h]
//   -c CYCLES     cycles per producer (default 24, max 200; the original used 30)
//   -p PRODUCERS  producer threads (default 2, max 4)
//   -r            reuse one fence per slot instead of a new fence per submit
//   -P MODE       run the probe thread, MODE spin or block (not with -r)
//   -x            producers use a transfer-only (copy engine) queue family
//   -l            run the competing load thread
//   -v            per-phase statistics and slow-cycle detail on stderr
//   -B FILE       append benchmark lines to FILE ("-" = stdout)
//   -h            show this help
// Fence waits over 20 ms are always summarized on stderr.
//
// CHECK lines:
//   producer<N>-cycles  producer N completed every cycle
//   producer<N>-data    producer N's textures hold the bytes of their last upload
//   probe-jobs          (-P) the probe completed its jobs without an error
//   load-jobs           (-l) the load thread completed its jobs without an error
//   fence-create        every timed fence was created
//   semaphore-create    every timed exportable semaphore was created (only when
//                       VK_KHR_external_semaphore_fd is present)
//
// -B keys, in ms unless noted; <S> is one of _mean _median _p90 _max:
//   producer<N>_lock_wait<S>   wait for the cycle mutex
//   producer<N>_held<S>        time holding the cycle mutex
//   producer<N>_cycle<S>       whole cycle
//   producer<N>_fence_wait<S>  every fence wait of the producer
//   probe_wait<S>              (-P) probe fence wait
//   load_submits (submits), load_wait_max, load_wait<S>   (-l) load submit+wait
//   fence_create<S>, fence_destroy<S>, semaphore_create<S>, semaphore_destroy<S>

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"

#define WIDTH 1920u
#define HEIGHT 1080u
#define TEX_BYTES ((VkDeviceSize)WIDTH * HEIGHT * 4u)
#define TEX_WORDS ((size_t)(TEX_BYTES / sizeof(uint32_t)))
#define TEXTURES 4
#define FENCES (TEXTURES + 1)
#define DEFAULT_CYCLES 24ul
#define MAX_CYCLES 200ul
#define DEFAULT_PRODUCERS 2ul
#define MAX_PRODUCERS 4ul
#define OBJ_SAMPLES 40
#define LOAD_BYTES (64u * 1024u * 1024u)
#define LOAD_FILLS 16
#define PROBE_BYTES 4096u
#define PROBE_GAP_NS 2000000L
#define MAX_PROBES 4000
#define SLOW_MS 20.0
#define FIRST_SHOWN 3
#define LONGEST_SHOWN 6
#define LOAD_BUCKETS 6
#define STAMP_WORDS 4
#define STAMP_MAGIC 0x50414952u
#define PATTERN_MULTIPLIER 2654435761u
#define NAME_LEN 64

enum probe_mode {
    PROBE_NONE,
    PROBE_SPIN,
    PROBE_BLOCK,
};

struct options {
    int cycles;
    int producers;
    int reuse_fences;
    int probe;
    int use_xfer;
    int with_load;
    int verbose;
    const char *bench_path;
};

// State shared by every thread. All fields are set before the threads start
// and only read afterwards, except the two mutexes. vk.queues[0] is the
// producers' queue: every submitter (producers, probe) holds submit_lock
// around it. load_queue is used by the load thread alone.
struct shared {
    struct gt_vk vk;
    VkQueue load_queue;
    uint32_t gfx_family;
    int has_export_semaphore;
    pthread_mutex_t queue_lock;
    pthread_mutex_t submit_lock;
    int queue_lock_ready;
    int submit_lock_ready;
    const struct options *opt;
    const uint32_t *src;
};

// A probe or load thread. stop is set by main; the other fields are written by
// the thread only and read by main after pthread_join.
struct side_job {
    struct shared *s;
    atomic_int stop;
    int started;
    int failed;
    long count;
    double waits[MAX_PROBES];
    double wait_max;
};

// One producer. Written by its thread only, read by main after pthread_join.
struct producer {
    struct shared *s;
    int id;
    int started;
    int failed;
    int completed;
    VkCommandPool pool;
    VkImage images[TEXTURES];
    VkDeviceMemory image_mem[TEXTURES];
    VkBuffer staging[TEXTURES];
    VkDeviceMemory staging_mem[TEXTURES];
    VkFence fences[FENCES];
    double waits[MAX_CYCLES * FENCES];
    int nwaits;
    double lock_wait[MAX_CYCLES];
    double held[MAX_CYCLES];
    double cycle[MAX_CYCLES];
};

// Command buffer of fills on a small device-local buffer (probe and load).
struct fill_job {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
};

struct run {
    struct shared s;
    struct producer prod[MAX_PRODUCERS];
    struct side_job probe;
    struct side_job load;
    pthread_t prod_threads[MAX_PRODUCERS];
    pthread_t probe_thread;
    pthread_t load_thread;
    struct gt_vk_buffer readback;
};

struct stats {
    double mean;
    double median;
    double p90;
    double max;
};

static void usage(FILE *out) {
    fprintf(out, "usage: vk_pairs [-c CYCLES] [-p PRODUCERS] [-r] [-P spin|block] [-x] [-l]\n"
                 "                [-v] [-B FILE] [-h]\n"
                 "  -c CYCLES     cycles per producer (default 24, max 200)\n"
                 "  -p PRODUCERS  producer threads (default 2, max 4)\n"
                 "  -r            reuse fences (default: new fence per submit)\n"
                 "  -P MODE       probe thread, spin or block (not with -r)\n"
                 "  -x            transfer-only queue family for the producers\n"
                 "  -l            competing load on a second graphics queue\n"
                 "  -v            statistics and slow-cycle detail on stderr\n"
                 "  -B FILE       benchmark output (\"-\" = stdout)\n");
}

// Parses a decimal number in [min, max]. Returns 0 on success.
static int parse_number(const char *text, unsigned long min, unsigned long max,
                        unsigned long *out) {
    char *end = NULL;
    unsigned long value;

    errno = 0;
    value = strtoul(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') {
        return -1;
    }
    if (value < min || value > max) {
        return -1;
    }
    *out = value;
    return 0;
}

static int parse_probe(const char *text, int *mode) {
    if (strcmp(text, "spin") == 0) {
        *mode = PROBE_SPIN;
        return 0;
    }
    if (strcmp(text, "block") == 0) {
        *mode = PROBE_BLOCK;
        return 0;
    }
    return -1;
}

// Returns 0 to run, 1 when help was printed, -1 on a usage error.
static int parse_options(int argc, char **argv, struct options *opt) {
    unsigned long value;
    int c;

    memset(opt, 0, sizeof(*opt));
    opt->cycles = (int)DEFAULT_CYCLES;
    opt->producers = (int)DEFAULT_PRODUCERS;
    while ((c = getopt(argc, argv, "c:p:rP:xlvB:h")) != -1) {
        switch (c) {
        case 'c':
            if (parse_number(optarg, 1, MAX_CYCLES, &value) != 0) {
                fprintf(stderr, "error: -c must be 1..%lu\n", MAX_CYCLES);
                return -1;
            }
            opt->cycles = (int)value;
            break;
        case 'p':
            if (parse_number(optarg, 1, MAX_PRODUCERS, &value) != 0) {
                fprintf(stderr, "error: -p must be 1..%lu\n", MAX_PRODUCERS);
                return -1;
            }
            opt->producers = (int)value;
            break;
        case 'r':
            opt->reuse_fences = 1;
            break;
        case 'P':
            if (parse_probe(optarg, &opt->probe) != 0) {
                fprintf(stderr, "error: -P must be spin or block\n");
                return -1;
            }
            break;
        case 'x':
            opt->use_xfer = 1;
            break;
        case 'l':
            opt->with_load = 1;
            break;
        case 'v':
            opt->verbose = 1;
            break;
        case 'B':
            opt->bench_path = optarg;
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
    if (opt->probe != PROBE_NONE && opt->reuse_fences) {
        fprintf(stderr, "error: the probe runs with new fences per submit; drop -r\n");
        return -1;
    }
    return 0;
}

static int lock_mutex(pthread_mutex_t *m, const char *what) {
    int rc = pthread_mutex_lock(m);

    if (rc != 0) {
        fprintf(stderr, "error: locking the %s failed: %s\n", what, strerror(rc));
        return -1;
    }
    return 0;
}

static int unlock_mutex(pthread_mutex_t *m, const char *what) {
    int rc = pthread_mutex_unlock(m);

    if (rc != 0) {
        fprintf(stderr, "error: unlocking the %s failed: %s\n", what, strerror(rc));
        return -1;
    }
    return 0;
}

// Submits on the producers' queue under submit_lock.
static int queue_submit(struct shared *s, const VkSubmitInfo *si, VkFence fence) {
    int rc;

    if (lock_mutex(&s->submit_lock, "submit lock") != 0) {
        return -1;
    }
    rc = gt_vk_ok(vkQueueSubmit(s->vk.queues[0], 1, si, fence), "vkQueueSubmit");
    if (unlock_mutex(&s->submit_lock, "submit lock") != 0) {
        rc = -1;
    }
    return rc;
}

// Waits until the producers' queue is idle, so pending objects can be freed.
static int queue_drain(struct shared *s) {
    int rc;

    if (lock_mutex(&s->submit_lock, "submit lock") != 0) {
        return -1;
    }
    rc = gt_vk_ok(vkQueueWaitIdle(s->vk.queues[0]), "vkQueueWaitIdle");
    if (unlock_mutex(&s->submit_lock, "submit lock") != 0) {
        rc = -1;
    }
    return rc;
}

// Sleeps ns nanoseconds, resuming after signals.
static int sleep_ns(long ns) {
    struct timespec left = {0, ns};

    while (nanosleep(&left, &left) != 0) {
        if (errno != EINTR) {
            perror("nanosleep");
            return -1;
        }
    }
    return 0;
}

// ---------------------------------------------------------------- device setup

static int is_transfer_only(VkQueueFlags flags) {
    const VkQueueFlags other = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT |
                               VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR |
                               VK_QUEUE_OPTICAL_FLOW_BIT_NV;

    return (flags & VK_QUEUE_TRANSFER_BIT) != 0 && (flags & other) == 0;
}

// Picks a graphics family with two queues (producers or load on queue 0, load
// on queue 1) and, with -x, a transfer-only family for the producers.
// Returns 0, or GT_EXIT_SKIP when this GPU has no such family.
static int pick_families(struct shared *s, uint32_t *producer_family) {
    VkQueueFamilyProperties fam[16];
    uint32_t count = 16;
    uint32_t xfer = UINT32_MAX;

    s->gfx_family = UINT32_MAX;
    vkGetPhysicalDeviceQueueFamilyProperties(s->vk.physical, &count, fam);
    for (uint32_t i = 0; i < count; i++) {
        int graphics = (fam[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0;

        if (s->gfx_family == UINT32_MAX && graphics && fam[i].queueCount >= 2) {
            s->gfx_family = i;
        }
        if (xfer == UINT32_MAX && is_transfer_only(fam[i].queueFlags)) {
            xfer = i;
        }
    }
    if (s->gfx_family == UINT32_MAX) {
        gt_skip("no graphics queue family with two queues");
        return GT_EXIT_SKIP;
    }
    if (s->opt->use_xfer && xfer == UINT32_MAX) {
        gt_skip("no transfer-only queue family");
        return GT_EXIT_SKIP;
    }
    *producer_family = s->opt->use_xfer ? xfer : s->gfx_family;
    return 0;
}

static int create_device(struct shared *s, uint32_t producer_family) {
    const char *exts[] = {VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    float prio[2] = {1.0f, 1.0f};
    VkDeviceQueueCreateInfo qci[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = s->gfx_family,
            .queueCount = 2,
            .pQueuePriorities = prio,
        },
        {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = producer_family,
            .queueCount = 1,
            .pQueuePriorities = prio,
        },
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = s->opt->use_xfer ? 2u : 1u,
        .pQueueCreateInfos = qci,
        .enabledExtensionCount = s->has_export_semaphore ? 1u : 0u,
        .ppEnabledExtensionNames = exts,
    };
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = producer_family,
    };
    struct gt_vk *vk = &s->vk;

    if (gt_vk_ok(vkCreateDevice(vk->physical, &dci, NULL, &vk->device), "vkCreateDevice") != 0) {
        return -1;
    }
    vk->queue_family = producer_family;
    vk->queue_count = 1;
    vkGetDeviceQueue(vk->device, producer_family, 0, &vk->queues[0]);
    vkGetDeviceQueue(vk->device, s->gfx_family, 1, &s->load_queue);
    // Pool on the producers' family for the readback after the run.
    return gt_vk_ok(vkCreateCommandPool(vk->device, &pci, NULL, &vk->pool), "vkCreateCommandPool");
}

// Creates instance and device in s->vk (released by gt_vk_fini). Returns 0,
// -1 on an error or GT_EXIT_SKIP when this machine cannot run the test.
static int device_init(struct shared *s) {
    const char *exts[] = {VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    struct gt_vk_config ext_cfg = {
        .device_extensions = exts,
        .device_extension_count = 1,
    };
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vk_pairs",
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    uint32_t producer_family = 0;
    int rc;

    VkResult r = vkCreateInstance(&ici, NULL, &s->vk.instance);
    if (r == VK_ERROR_INCOMPATIBLE_DRIVER || r == VK_ERROR_INITIALIZATION_FAILED) {
        gt_skip("no Vulkan driver");
        return GT_EXIT_SKIP;
    }
    if (gt_vk_ok(r, "vkCreateInstance") != 0) {
        return -1;
    }
    rc = gt_vk_pick_physical(&s->vk);
    if (rc == 1) {
        gt_skip("no Vulkan GPU");
        return GT_EXIT_SKIP;
    }
    if (rc != 0) {
        return -1;
    }
    rc = pick_families(s, &producer_family);
    if (rc != 0) {
        return rc;
    }
    s->has_export_semaphore = gt_vk_has_extensions(&s->vk, &ext_cfg);
    return create_device(s, producer_family);
}

static int alloc_memory(const struct gt_vk *vk, const VkMemoryRequirements *req,
                        VkMemoryPropertyFlags want, VkDeviceMemory *mem) {
    uint32_t type = gt_vk_memory_type(vk, req->memoryTypeBits, want);

    if (type == GT_VK_NO_MEMORY_TYPE) {
        fprintf(stderr, "error: no memory type with flags 0x%x\n", (unsigned int)want);
        return -1;
    }
    VkMemoryAllocateInfo ai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req->size,
        .memoryTypeIndex = type,
    };
    return gt_vk_ok(vkAllocateMemory(vk->device, &ai, NULL, mem), "vkAllocateMemory");
}

// Host-visible coherent flags for the readback buffer, cached when available.
static VkMemoryPropertyFlags host_read_flags(const struct gt_vk *vk) {
    const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                         VK_MEMORY_PROPERTY_HOST_CACHED_BIT;

    for (uint32_t i = 0; i < vk->memory.memoryTypeCount; i++) {
        if ((vk->memory.memoryTypes[i].propertyFlags & cached) == cached) {
            return cached;
        }
    }
    return VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
}

// ------------------------------------------------------------------ producers

static int producer_texture_init(struct producer *p, int t) {
    const struct gt_vk *vk = &p->s->vk;
    VkImageCreateInfo ii = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {WIDTH, HEIGHT, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                 VK_IMAGE_USAGE_SAMPLED_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = TEX_BYTES,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
    };
    const VkMemoryPropertyFlags staging_flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    VkMemoryRequirements req;

    if (gt_vk_ok(vkCreateImage(vk->device, &ii, NULL, &p->images[t]), "vkCreateImage") != 0) {
        return -1;
    }
    vkGetImageMemoryRequirements(vk->device, p->images[t], &req);
    if (alloc_memory(vk, &req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &p->image_mem[t]) != 0) {
        return -1;
    }
    VkResult r = vkBindImageMemory(vk->device, p->images[t], p->image_mem[t], 0);
    if (gt_vk_ok(r, "vkBindImageMemory") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkCreateBuffer(vk->device, &bi, NULL, &p->staging[t]), "vkCreateBuffer") != 0) {
        return -1;
    }
    vkGetBufferMemoryRequirements(vk->device, p->staging[t], &req);
    if (alloc_memory(vk, &req, staging_flags, &p->staging_mem[t]) != 0) {
        return -1;
    }
    r = vkBindBufferMemory(vk->device, p->staging[t], p->staging_mem[t], 0);
    return gt_vk_ok(r, "vkBindBufferMemory");
}

// Creates the producer's pool, textures, staging buffers and fences. On an
// error the caller releases what was created with producer_fini().
static int producer_init(struct producer *p) {
    const struct gt_vk *vk = &p->s->vk;
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = vk->queue_family,
    };
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    if (gt_vk_ok(vkCreateCommandPool(vk->device, &pci, NULL, &p->pool), "vkCreateCommandPool") !=
        0) {
        return -1;
    }
    for (int t = 0; t < TEXTURES; t++) {
        if (producer_texture_init(p, t) != 0) {
            return -1;
        }
    }
    for (int f = 0; f < FENCES; f++) {
        if (gt_vk_ok(vkCreateFence(vk->device, &fci, NULL, &p->fences[f]), "vkCreateFence") != 0) {
            return -1;
        }
    }
    return 0;
}

// Releases the producer's objects (null handles are skipped); the device
// must be idle.
static void producer_fini(VkDevice dev, struct producer *p) {
    for (int f = 0; f < FENCES; f++) {
        vkDestroyFence(dev, p->fences[f], NULL);
    }
    for (int t = 0; t < TEXTURES; t++) {
        vkDestroyBuffer(dev, p->staging[t], NULL);
        vkFreeMemory(dev, p->staging_mem[t], NULL);
        vkDestroyImage(dev, p->images[t], NULL);
        vkFreeMemory(dev, p->image_mem[t], NULL);
    }
    // Frees every upload command buffer as well.
    vkDestroyCommandPool(dev, p->pool, NULL);
}

// Submits cb (VK_NULL_HANDLE for a signal-only submit) and waits for it, with
// a new fence or the reused fence of slot. Records the fence wait time.
static int submit_wait(struct producer *p, VkCommandBuffer cb, int slot) {
    struct shared *s = p->s;
    VkDevice dev = s->vk.device;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = p->fences[slot];
    int fresh = !s->opt->reuse_fences;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = cb != VK_NULL_HANDLE ? 1u : 0u,
        .pCommandBuffers = &cb,
    };
    int rc = -1;

    if (fresh && gt_vk_ok(vkCreateFence(dev, &fci, NULL, &fence), "vkCreateFence") != 0) {
        return -1;
    }
    if (queue_submit(s, &si, fence) != 0) {
        goto out;
    }
    double t0 = gt_now_ms();
    VkResult r = vkWaitForFences(dev, 1, &fence, VK_TRUE, GT_VK_WAIT_NS);
    if (gt_vk_ok(r, "vkWaitForFences") != 0) {
        // Already failing: drain so the fence can be destroyed; errors are reported.
        (void)queue_drain(s);
        goto out;
    }
    if (p->nwaits < (int)(MAX_CYCLES * FENCES)) {
        p->waits[p->nwaits] = gt_now_ms() - t0;
        p->nwaits++;
    }
    if (!fresh && gt_vk_ok(vkResetFences(dev, 1, &fence), "vkResetFences") != 0) {
        goto out;
    }
    rc = 0;
out:
    if (fresh) {
        vkDestroyFence(dev, fence, NULL);
    }
    return rc;
}

// Copies the source into staging t and stamps it with producer, cycle, texture.
static int fill_staging(struct producer *p, int cycle, int t) {
    VkDevice dev = p->s->vk.device;
    void *map = NULL;

    VkResult r = vkMapMemory(dev, p->staging_mem[t], 0, TEX_BYTES, 0, &map);
    if (gt_vk_ok(r, "vkMapMemory") != 0) {
        return -1;
    }
    memcpy(map, p->s->src, TEX_BYTES);

    uint32_t *words = map;
    words[0] = STAMP_MAGIC;
    words[1] = (uint32_t)p->id;
    words[2] = (uint32_t)cycle;
    words[3] = (uint32_t)t;
    vkUnmapMemory(dev, p->staging_mem[t]);
    return 0;
}

static int upload(struct producer *p, int cycle, int t) {
    VkDevice dev = p->s->vk.device;
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = p->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VkImageMemoryBarrier to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = p->images[t],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {WIDTH, HEIGHT, 1},
    };
    VkCommandBuffer cb;

    if (fill_staging(p, cycle, t) != 0) {
        return -1;
    }
    // A new command buffer per upload that is not freed before the pool is
    // destroyed, as the video sender does.
    if (gt_vk_ok(vkAllocateCommandBuffers(dev, &cai, &cb), "vkAllocateCommandBuffers") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkBeginCommandBuffer(cb, &bi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &to_dst);
    vkCmdCopyBufferToImage(cb, p->staging[t], p->images[t], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                           &region);
    if (gt_vk_ok(vkEndCommandBuffer(cb), "vkEndCommandBuffer") != 0) {
        return -1;
    }
    return submit_wait(p, cb, t);
}

// One cycle under the held cycle mutex: four uploads and one signal.
static int producer_cycle(struct producer *p, int cycle) {
    for (int t = 0; t < TEXTURES; t++) {
        if (upload(p, cycle, t) != 0) {
            return -1;
        }
    }
    return submit_wait(p, VK_NULL_HANDLE, TEXTURES);
}

static void *producer_run(void *arg) {
    struct producer *p = arg;
    struct shared *s = p->s;

    for (int c = 0; c < s->opt->cycles; c++) {
        double t0 = gt_now_ms();

        if (lock_mutex(&s->queue_lock, "cycle mutex") != 0) {
            p->failed = 1;
            break;
        }
        double t1 = gt_now_ms();
        int rc = producer_cycle(p, c);
        double t2 = gt_now_ms();

        if (unlock_mutex(&s->queue_lock, "cycle mutex") != 0 || rc != 0) {
            p->failed = 1;
            break;
        }
        p->lock_wait[c] = t1 - t0;
        p->held[c] = t2 - t1;
        p->cycle[c] = t2 - t0;
        p->completed++;
    }
    return NULL;
}

// ------------------------------------------------------------ probe and load

static void fill_job_fini(const struct shared *s, struct fill_job *j) {
    VkDevice dev = s->vk.device;

    vkDestroyFence(dev, j->fence, NULL);
    vkDestroyCommandPool(dev, j->pool, NULL);
    vkDestroyBuffer(dev, j->buffer, NULL);
    vkFreeMemory(dev, j->memory, NULL);
    memset(j, 0, sizeof(*j));
}

// Records fills fills of a bytes-sized device-local buffer for a queue of
// family, values first_value, first_value + 1, ... On an error the caller
// releases the job with fill_job_fini().
static int fill_job_init(const struct shared *s, uint32_t family, VkDeviceSize bytes, int fills,
                         uint32_t first_value, struct fill_job *j) {
    const struct gt_vk *vk = &s->vk;
    VkBufferCreateInfo bi = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    };
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family,
    };
    VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkMemoryRequirements req;

    memset(j, 0, sizeof(*j));
    if (gt_vk_ok(vkCreateBuffer(vk->device, &bi, NULL, &j->buffer), "vkCreateBuffer") != 0) {
        return -1;
    }
    vkGetBufferMemoryRequirements(vk->device, j->buffer, &req);
    if (alloc_memory(vk, &req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &j->memory) != 0) {
        return -1;
    }
    VkResult r = vkBindBufferMemory(vk->device, j->buffer, j->memory, 0);
    if (gt_vk_ok(r, "vkBindBufferMemory") != 0) {
        return -1;
    }
    r = vkCreateCommandPool(vk->device, &pci, NULL, &j->pool);
    if (gt_vk_ok(r, "vkCreateCommandPool") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkCreateFence(vk->device, &fci, NULL, &j->fence), "vkCreateFence") != 0) {
        return -1;
    }
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = j->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    r = vkAllocateCommandBuffers(vk->device, &cai, &j->cb);
    if (gt_vk_ok(r, "vkAllocateCommandBuffers") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkBeginCommandBuffer(j->cb, &cbi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    for (int i = 0; i < fills; i++) {
        vkCmdFillBuffer(j->cb, j->buffer, 0, VK_WHOLE_SIZE, first_value + (uint32_t)i);
    }
    return gt_vk_ok(vkEndCommandBuffer(j->cb), "vkEndCommandBuffer");
}

static void side_job_record(struct side_job *job, double wait_ms) {
    if (wait_ms > job->wait_max) {
        job->wait_max = wait_ms;
    }
    if (job->count < MAX_PROBES) {
        job->waits[job->count] = wait_ms;
    }
    job->count++;
}

// Competing GPU work: fills of a 64 MiB device-local buffer on the second
// graphics queue, submitted and waited for back to back until told to stop.
static void *load_run(void *arg) {
    struct side_job *job = arg;
    struct shared *s = job->s;
    VkDevice dev = s->vk.device;
    struct fill_job fj;

    if (fill_job_init(s, s->gfx_family, LOAD_BYTES, LOAD_FILLS, 0u, &fj) != 0) {
        job->failed = 1;
        fill_job_fini(s, &fj);
        return NULL;
    }
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &fj.cb,
    };
    while (!atomic_load(&job->stop)) {
        double t0 = gt_now_ms();

        if (gt_vk_ok(vkQueueSubmit(s->load_queue, 1, &si, fj.fence), "vkQueueSubmit") != 0) {
            job->failed = 1;
            break;
        }
        VkResult r = vkWaitForFences(dev, 1, &fj.fence, VK_TRUE, GT_VK_WAIT_NS);
        if (gt_vk_ok(r, "vkWaitForFences") != 0) {
            job->failed = 1;
            break;
        }
        if (gt_vk_ok(vkResetFences(dev, 1, &fj.fence), "vkResetFences") != 0) {
            job->failed = 1;
            break;
        }
        side_job_record(job, gt_now_ms() - t0);
    }
    // The load queue is used by this thread only.
    if (gt_vk_ok(vkQueueWaitIdle(s->load_queue), "vkQueueWaitIdle") != 0) {
        job->failed = 1;
    }
    fill_job_fini(s, &fj);
    return NULL;
}

// Waits for the probe's fence by spinning on its status or by blocking.
static int probe_wait(const struct shared *s, VkFence fence) {
    VkDevice dev = s->vk.device;

    if (s->opt->probe == PROBE_BLOCK) {
        VkResult r = vkWaitForFences(dev, 1, &fence, VK_TRUE, GT_VK_WAIT_NS);

        return gt_vk_ok(r, "vkWaitForFences");
    }
    double deadline = gt_now_ms() + (double)GT_VK_WAIT_NS / 1e6;
    VkResult r = vkGetFenceStatus(dev, fence);

    while (r == VK_NOT_READY && gt_now_ms() < deadline) {
        r = vkGetFenceStatus(dev, fence);
    }
    if (r == VK_NOT_READY) {
        r = VK_TIMEOUT;
    }
    return gt_vk_ok(r, "vkGetFenceStatus");
}

// A tiny fill on the producers' queue every 2 ms, its fence wait timed.
static void *probe_run(void *arg) {
    struct side_job *job = arg;
    struct shared *s = job->s;
    VkDevice dev = s->vk.device;
    struct fill_job fj;

    if (fill_job_init(s, s->vk.queue_family, PROBE_BYTES, 1, 1u, &fj) != 0) {
        job->failed = 1;
        fill_job_fini(s, &fj);
        return NULL;
    }
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &fj.cb,
    };
    while (!atomic_load(&job->stop) && job->count < MAX_PROBES) {
        if (queue_submit(s, &si, fj.fence) != 0) {
            job->failed = 1;
            break;
        }
        double t0 = gt_now_ms();

        if (probe_wait(s, fj.fence) != 0) {
            job->failed = 1;
            break;
        }
        side_job_record(job, gt_now_ms() - t0);
        if (gt_vk_ok(vkResetFences(dev, 1, &fj.fence), "vkResetFences") != 0) {
            job->failed = 1;
            break;
        }
        if (sleep_ns(PROBE_GAP_NS) != 0) {
            job->failed = 1;
            break;
        }
    }
    if (queue_drain(s) != 0) {
        job->failed = 1;
    }
    fill_job_fini(s, &fj);
    return NULL;
}

// ------------------------------------------------------------ run and verify

static int start_thread(pthread_t *thread, void *(*fn)(void *), void *arg, const char *what) {
    int rc = pthread_create(thread, NULL, fn, arg);

    if (rc != 0) {
        fprintf(stderr, "error: starting the %s thread failed: %s\n", what, strerror(rc));
        return 0;
    }
    return 1;
}

static void join_thread(pthread_t thread, const char *what) {
    int rc = pthread_join(thread, NULL);

    if (rc != 0) {
        fprintf(stderr, "error: joining the %s thread failed: %s\n", what, strerror(rc));
    }
}

static void stop_side_job(struct side_job *job, pthread_t thread, const char *what) {
    if (!job->started) {
        return;
    }
    atomic_store(&job->stop, 1);
    join_thread(thread, what);
}

// Starts load, probe and producers as the original did, and joins them:
// producers first, then the probe, then the load.
static void run_threads(struct run *run) {
    const struct options *o = run->s.opt;

    if (o->with_load) {
        run->load.started = start_thread(&run->load_thread, load_run, &run->load, "load");
    }
    if (o->probe != PROBE_NONE) {
        run->probe.started = start_thread(&run->probe_thread, probe_run, &run->probe, "probe");
    }
    for (int i = 0; i < o->producers; i++) {
        struct producer *p = &run->prod[i];

        p->started = start_thread(&run->prod_threads[i], producer_run, p, "producer");
    }
    for (int i = 0; i < o->producers; i++) {
        if (run->prod[i].started) {
            join_thread(run->prod_threads[i], "producer");
        }
    }
    stop_side_job(&run->probe, run->probe_thread, "probe");
    stop_side_job(&run->load, run->load_thread, "load");
}

// Copies texture t of producer p into the readback buffer and waits.
static int read_texture(struct run *run, const struct producer *p, int t) {
    VkImageMemoryBarrier to_src = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = p->images[t],
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkBufferMemoryBarrier to_host = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = run->readback.buffer,
        .size = VK_WHOLE_SIZE,
    };
    VkBufferImageCopy region = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {WIDTH, HEIGHT, 1},
    };
    VkCommandBuffer cb;

    if (gt_vk_cmd_begin(&run->s.vk, &cb) != 0) {
        return -1;
    }
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         NULL, 0, NULL, 1, &to_src);
    vkCmdCopyImageToBuffer(cb, p->images[t], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           run->readback.buffer, 1, &region);
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL,
                         1, &to_host, 0, NULL);
    return gt_vk_cmd_submit_wait(&run->s.vk, 0, cb);
}

// Index of the first word of got that differs from the upload of texture t in
// the given cycle, or TEX_WORDS when the texture matches.
static size_t texture_mismatch(const uint32_t *got, const uint32_t *src, int id, int cycle, int t) {
    const uint32_t stamp[STAMP_WORDS] = {STAMP_MAGIC, (uint32_t)id, (uint32_t)cycle, (uint32_t)t};

    for (size_t i = 0; i < STAMP_WORDS; i++) {
        if (got[i] != stamp[i]) {
            return i;
        }
    }
    for (size_t i = STAMP_WORDS; i < TEX_WORDS; i++) {
        if (got[i] != src[i]) {
            return i;
        }
    }
    return TEX_WORDS;
}

static void check_producer_data(struct run *run, const struct producer *p) {
    const uint32_t *got = run->readback.map;
    int last = run->s.opt->cycles - 1;
    char name[NAME_LEN];

    snprintf(name, sizeof(name), "producer%d-data", p->id);
    for (int t = 0; t < TEXTURES; t++) {
        if (read_texture(run, p, t) != 0) {
            gt_check(name, 0, "readback of texture %d failed", t);
            return;
        }
        size_t bad = texture_mismatch(got, run->s.src, p->id, last, t);
        if (bad != TEX_WORDS) {
            gt_check(name, 0, "texture %d word %zu is 0x%08x", t, bad, got[bad]);
            return;
        }
    }
    gt_check(name, 1, "%d textures of cycle %d", TEXTURES, last);
}

static void check_side_job(const char *name, const struct side_job *job) {
    if (!job->started) {
        gt_check(name, 0, "thread not started");
        return;
    }
    gt_check(name, !job->failed && job->count > 0, "%ld completed%s", job->count,
             job->failed ? ", then an error" : "");
}

static void check_results(struct run *run) {
    const struct options *o = run->s.opt;
    char name[NAME_LEN];

    for (int i = 0; i < o->producers; i++) {
        struct producer *p = &run->prod[i];

        snprintf(name, sizeof(name), "producer%d-cycles", i);
        if (!p->started) {
            gt_check(name, 0, "thread not started");
            continue;
        }
        gt_check(name, p->completed == o->cycles, "%d of %d cycles", p->completed, o->cycles);
        if (p->completed == o->cycles) {
            check_producer_data(run, p);
        }
    }
    if (o->probe != PROBE_NONE) {
        check_side_job("probe-jobs", &run->probe);
    }
    if (o->with_load) {
        check_side_job("load-jobs", &run->load);
    }
}

// ------------------------------------------------------------------ reporting

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x > y) - (x < y);
}

// Sorts v (n > 0 values) in place and computes its statistics.
static void stats_of(double *v, int n, struct stats *st) {
    double sum = 0.0;

    for (int i = 0; i < n; i++) {
        sum += v[i];
    }
    qsort(v, (size_t)n, sizeof(double), cmp_double);
    st->mean = sum / n;
    st->median = v[n / 2];
    st->p90 = v[(n * 9) / 10];
    st->max = v[n - 1];
}

// Sorts v in place and writes <prefix>_mean/_median/_p90/_max; with -v also
// the statistics line of the original on stderr.
static void report_stats(const struct options *o, const char *prefix, const char *label, double *v,
                         int n) {
    char key[NAME_LEN];
    struct stats st;

    if (n <= 0) {
        return;
    }
    stats_of(v, n, &st);
    snprintf(key, sizeof(key), "%s_mean", prefix);
    gt_bench(key, st.mean, "ms");
    snprintf(key, sizeof(key), "%s_median", prefix);
    gt_bench(key, st.median, "ms");
    snprintf(key, sizeof(key), "%s_p90", prefix);
    gt_bench(key, st.p90, "ms");
    snprintf(key, sizeof(key), "%s_max", prefix);
    gt_bench(key, st.max, "ms");
    if (o->verbose) {
        fprintf(stderr, "    %-10s mean %7.2f  median %7.2f  p90 %7.2f  max %7.2f ms\n", label,
                st.mean, st.median, st.p90, st.max);
    }
}

// Reports waits over SLOW_MS and the longest waits of sorted (ascending) on
// stderr: always when there are slow ones, otherwise only with -v.
static void report_slow(const struct options *o, const char *who, const char *what,
                        const double *sorted, int n) {
    int slow = 0;

    for (int i = 0; i < n; i++) {
        slow += sorted[i] > SLOW_MS;
    }
    if (n <= 0 || (slow == 0 && !o->verbose)) {
        return;
    }
    fprintf(stderr, "  %s: %s over %.0f ms: %d of %d; longest:", who, what, SLOW_MS, slow, n);
    for (int i = n - 1; i >= 0 && i >= n - LONGEST_SHOWN; i--) {
        fprintf(stderr, " %.1f", sorted[i]);
    }
    fprintf(stderr, " ms\n");
}

// The first cycles and the slowest later cycle (stderr, -v); needs the
// cycle times in run order, so call it before they are sorted.
static void report_cycle_detail(const struct producer *p, int n) {
    double later_max = 0.0;
    int later_at = -1;

    fprintf(stderr, "    first cycles:");
    for (int c = 0; c < n && c < FIRST_SHOWN; c++) {
        fprintf(stderr, " %.1f", p->cycle[c]);
    }
    for (int c = 1; c < n; c++) {
        if (p->cycle[c] > later_max) {
            later_max = p->cycle[c];
            later_at = c;
        }
    }
    fprintf(stderr, " ms; slowest later cycle %.1f ms (cycle %d)\n", later_max, later_at);
}

static void report_producer(const struct options *o, struct producer *p) {
    char key[NAME_LEN];
    char who[NAME_LEN];
    int n = p->completed;

    if (n <= 0) {
        return;
    }
    snprintf(who, sizeof(who), "producer %d", p->id);
    if (o->verbose) {
        fprintf(stderr, "  %s:\n", who);
    }
    snprintf(key, sizeof(key), "producer%d_lock_wait", p->id);
    report_stats(o, key, "lock wait", p->lock_wait, n);
    snprintf(key, sizeof(key), "producer%d_held", p->id);
    report_stats(o, key, "held", p->held, n);
    if (o->verbose) {
        report_cycle_detail(p, n);
    }
    snprintf(key, sizeof(key), "producer%d_cycle", p->id);
    report_stats(o, key, "cycle", p->cycle, n);
    snprintf(key, sizeof(key), "producer%d_fence_wait", p->id);
    report_stats(o, key, "fence wait", p->waits, p->nwaits);
    report_slow(o, who, "fence waits", p->waits, p->nwaits);
}

static void report_probe(const struct options *o, struct side_job *job) {
    int n = job->count < MAX_PROBES ? (int)job->count : MAX_PROBES;

    if (o->verbose) {
        fprintf(stderr, "  probe (%s), tiny job on the producers' queue:\n",
                o->probe == PROBE_SPIN ? "spin on vkGetFenceStatus" : "block in vkWaitForFences");
    }
    report_stats(o, "probe_wait", "wait", job->waits, n);
    report_slow(o, "probe", "probes", job->waits, n);
}

static void report_load(const struct options *o, struct side_job *job) {
    static const double edges[LOAD_BUCKETS - 1] = {5.0, 10.0, 20.0, 35.0, 50.0};
    int n = job->count < MAX_PROBES ? (int)job->count : MAX_PROBES;
    int buckets[LOAD_BUCKETS] = {0};

    gt_bench("load_submits", (double)job->count, "submits");
    gt_bench("load_wait_max", job->wait_max, "ms");
    if (o->verbose) {
        fprintf(stderr, "  load: %ld submits, longest submit+wait %.2f ms\n", job->count,
                job->wait_max);
    }
    for (int w = 0; w < n; w++) {
        int b = 0;

        while (b < LOAD_BUCKETS - 1 && job->waits[w] >= edges[b]) {
            b++;
        }
        buckets[b]++;
    }
    report_stats(o, "load_wait", "load wait", job->waits, n);
    if (o->verbose && n > 0) {
        fprintf(stderr, "    load waits <5:%d 5-10:%d 10-20:%d 20-35:%d 35-50:%d >=50:%d ms\n",
                buckets[0], buckets[1], buckets[2], buckets[3], buckets[4], buckets[5]);
    }
}

static void report_run(struct run *run) {
    const struct options *o = run->s.opt;

    if (o->verbose) {
        fprintf(stderr,
                "%d producers, %s fences, %s queue%s, %d cycles (4 uploads + 1 signal per "
                "cycle):\n",
                o->producers, o->reuse_fences ? "reused" : "fresh",
                o->use_xfer ? "transfer" : "graphics",
                o->with_load ? ", competing graphics load" : "", o->cycles);
    }
    if (o->probe != PROBE_NONE) {
        report_probe(o, &run->probe);
    }
    if (o->with_load) {
        report_load(o, &run->load);
    }
    for (int i = 0; i < o->producers; i++) {
        report_producer(o, &run->prod[i]);
    }
}

// Times OBJ_SAMPLES fence create/destroy pairs. Returns how many succeeded.
static int time_fences(const struct shared *s, double *create, double *destroy) {
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    for (int i = 0; i < OBJ_SAMPLES; i++) {
        VkFence f;
        double t0 = gt_now_ms();

        if (gt_vk_ok(vkCreateFence(s->vk.device, &fci, NULL, &f), "vkCreateFence") != 0) {
            return i;
        }
        double t1 = gt_now_ms();
        vkDestroyFence(s->vk.device, f, NULL);
        create[i] = t1 - t0;
        destroy[i] = gt_now_ms() - t1;
    }
    return OBJ_SAMPLES;
}

// Times OBJ_SAMPLES exportable (OPAQUE_FD) binary semaphores the same way.
static int time_semaphores(const struct shared *s, double *create, double *destroy) {
    VkExportSemaphoreCreateInfo esci = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkSemaphoreCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &esci,
    };

    for (int i = 0; i < OBJ_SAMPLES; i++) {
        VkSemaphore sem;
        double t0 = gt_now_ms();

        if (gt_vk_ok(vkCreateSemaphore(s->vk.device, &sci, NULL, &sem), "vkCreateSemaphore") != 0) {
            return i;
        }
        double t1 = gt_now_ms();
        vkDestroySemaphore(s->vk.device, sem, NULL);
        create[i] = t1 - t0;
        destroy[i] = gt_now_ms() - t1;
    }
    return OBJ_SAMPLES;
}

// Times creating and destroying fences and exportable binary semaphores.
static void object_costs(const struct shared *s) {
    const struct options *o = s->opt;
    double create[OBJ_SAMPLES];
    double destroy[OBJ_SAMPLES];
    int n = time_fences(s, create, destroy);

    gt_check("fence-create", n == OBJ_SAMPLES, "%d of %d", n, OBJ_SAMPLES);
    if (o->verbose) {
        fprintf(stderr, "  fence, %d samples:\n", n);
    }
    report_stats(o, "fence_create", "create", create, n);
    report_stats(o, "fence_destroy", "destroy", destroy, n);
    if (!s->has_export_semaphore) {
        fprintf(stderr, "note: no VK_KHR_external_semaphore_fd, exportable semaphores not timed\n");
        return;
    }
    n = time_semaphores(s, create, destroy);
    gt_check("semaphore-create", n == OBJ_SAMPLES, "%d of %d exportable", n, OBJ_SAMPLES);
    if (o->verbose) {
        fprintf(stderr, "  exportable binary semaphore (OPAQUE_FD), %d samples:\n", n);
    }
    report_stats(o, "semaphore_create", "create", create, n);
    report_stats(o, "semaphore_destroy", "destroy", destroy, n);
}

// ------------------------------------------------------------- setup, main

static int init_mutexes(struct shared *s) {
    int rc = pthread_mutex_init(&s->queue_lock, NULL);

    if (rc != 0) {
        fprintf(stderr, "error: pthread_mutex_init failed: %s\n", strerror(rc));
        return -1;
    }
    s->queue_lock_ready = 1;
    rc = pthread_mutex_init(&s->submit_lock, NULL);
    if (rc != 0) {
        fprintf(stderr, "error: pthread_mutex_init failed: %s\n", strerror(rc));
        return -1;
    }
    s->submit_lock_ready = 1;
    return 0;
}

// Returns 0, -1 on an error or GT_EXIT_SKIP. teardown() releases everything.
static int setup(struct run *run) {
    struct shared *s = &run->s;
    int rc = device_init(s);

    if (rc != 0) {
        return rc;
    }
    if (init_mutexes(s) != 0) {
        return -1;
    }
    atomic_init(&run->probe.stop, 0);
    atomic_init(&run->load.stop, 0);
    run->probe.s = s;
    run->load.s = s;
    for (int i = 0; i < s->opt->producers; i++) {
        run->prod[i].s = s;
        run->prod[i].id = i;
        if (producer_init(&run->prod[i]) != 0) {
            fprintf(stderr, "error: producer %d setup failed\n", i);
            return -1;
        }
    }
    return gt_vk_buffer_create(&s->vk, TEX_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               host_read_flags(&s->vk), &run->readback);
}

static void teardown(struct run *run) {
    struct shared *s = &run->s;

    if (s->vk.device != VK_NULL_HANDLE) {
        gt_vk_ok(vkDeviceWaitIdle(s->vk.device), "vkDeviceWaitIdle");
        for (int i = 0; i < s->opt->producers; i++) {
            producer_fini(s->vk.device, &run->prod[i]);
        }
        gt_vk_buffer_destroy(&s->vk, &run->readback);
    }
    gt_vk_fini(&s->vk);
    if (s->submit_lock_ready) {
        pthread_mutex_destroy(&s->submit_lock);
    }
    if (s->queue_lock_ready) {
        pthread_mutex_destroy(&s->queue_lock);
    }
}

int main(int argc, char **argv) {
    struct options opt;
    struct run *run = NULL;
    uint32_t *src = NULL;
    int rc;

    rc = parse_options(argc, argv, &opt);
    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    run = calloc(1, sizeof(*run));
    src = malloc(TEX_BYTES);
    if (run == NULL || src == NULL) {
        fprintf(stderr, "error: out of memory\n");
        free(run);
        free(src);
        return GT_EXIT_ERROR;
    }
    for (size_t i = 0; i < TEX_WORDS; i++) {
        src[i] = (uint32_t)i * PATTERN_MULTIPLIER;
    }
    run->s.opt = &opt;
    run->s.src = src;

    rc = setup(run);
    if (rc == 0 && gt_bench_open(opt.bench_path) != 0) {
        rc = -1;
    }
    if (rc != 0) {
        teardown(run);
        free(run);
        free(src);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    run_threads(run);
    check_results(run);
    report_run(run);
    object_costs(&run->s);

    teardown(run);
    free(run);
    free(src);
    return gt_exit_code();
}
