// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_chain.c - frame streaming chain timing test.
//
// Models the GPU work of a multi-stream video sender: several
// sender/receiver pairs share one VkQueue. Per cycle each pair
//   1. producer: copies the application texture into its ingress frame
//      under one application mutex and signals a semaphore,
//   2. ingress: waits for it, converts the frame (RGBA -> BGRA blit) into a
//      distribution image and signals a second semaphore,
//   3. fan-out: waits for that, copies the frame into the receiver's
//      destination (memory exported from the sender device) and signals an
//      exported semaphore; the sender waits for this fence,
//   4. receiver: on a second VkDevice, waits for the imported semaphore and
//      copies the imported destination into its own image.
// Every submit uses a new fence and new command buffers unless -k is given.
// Pair 0 destroys and recreates its receiver every N cycles, the disturbance
// of a video receiver that reconnects while the others keep streaming.
//
// Each stage writes GPU timestamps, converted to CLOCK_MONOTONIC by
// bracketing timestamp writes between host clock reads before and after the
// run. A slow cycle is split on stderr into submit -> GPU start (driver and
// scheduling latency), GPU run time and GPU end -> CPU seen (completion
// notification), which shows where the time goes on bare metal and in a
// vGPU guest alike.
//
// Build: cc -std=gnu11 -O2 -Wall -Wextra -pthread -o vk_chain vk_chain.c -lvulkan
// Usage: vk_chain [-p PAIRS] [-c CYCLES] [-r EVERY] [-s SLOW_MS] [-t BUDGET_MS]
//                 [-B FILE] [-1] [-b] [-k] [-v] [-h]
//   -p  sender/receiver pairs (default 3, max 8)
//   -c  cycles per pair (default 20)
//   -r  recreate pair 0's receiver every EVERY cycles (default 10, 0 = never)
//   -s  print the stage breakdown of cycles slower than SLOW_MS on stderr
//       (default 20)
//   -t  fail a pair when a cycle takes BUDGET_MS or longer (default 0 = off)
//   -B  append benchmark lines to FILE ("-" = stdout)
//   -1  receivers on the sender's device instead of a second VkDevice
//   -b  wait for fences by blocking in vkWaitForFences (default: spin)
//   -k  keep fences and command buffers instead of creating them per cycle
//   -v  print every cycle's breakdown on stderr
//
// Checks: pair-N-cycles (every cycle of pair N completed), gpu-timestamps
// (the GPU clock calibration worked on both devices), pair-N-budget (only
// with -t).
// Benchmark keys (-B): chain_pN_{median,p90,max,first}_ms per pair and
// chain_pN_over_budget with -t.
// Exit status: 0 all checks passed, 1 a check failed, 2 setup error,
// 77 no Vulkan device.

#include <getopt.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"

#define WIDTH 1920u
#define HEIGHT 1080u
#define MAX_PAIRS 8
#define MAX_CYCLES 2000
#define STAGES 4
#define QUERIES (STAGES * 2u)
#define CAL_TRIES 16

enum stage { ST_PROD, ST_INGRESS, ST_FAN, ST_RECV };

static const char *const stage_names[STAGES] = {"prod", "ingress", "fan", "recv"};

struct options {
    int pairs;
    int cycles;
    int reconnect_every;
    double slow_ms;
    double budget_ms;
    const char *bench_path;
    int one_device;
    int blocking;
    int keep;
    int verbose;
};

// GPU tick -> CLOCK_MONOTONIC mapping from two bracketed samples.
struct calib {
    int valid;
    double gpu0;
    double host0;
    double slope;
    double err_ms;
};

struct device {
    VkDevice dev;
    VkQueue queue;
    pthread_mutex_t submit_lock;
    VkCommandPool cal_pool;
    VkCommandBuffer cal_cb;
    VkQueryPool cal_queries;
    VkFence cal_fence;
    struct calib cal;
};

struct gpu {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkPhysicalDeviceMemoryProperties mp;
    uint32_t fam;
    double ts_period;
    struct device a;
    struct device b_own;
    struct device *b;
    pthread_mutex_t app_lock;
    PFN_vkGetMemoryFdKHR get_memory_fd;
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd;
    PFN_vkImportSemaphoreFdKHR import_semaphore_fd;
    struct options opt;
};

struct image {
    VkImage img;
    VkDeviceMemory mem;
};

struct receiver {
    struct image dest_a;
    struct image dest_b;
    struct image local_b;
    VkSemaphore sem_a;
    VkSemaphore sem_b;
};

struct sample {
    double t0;
    double setup_ms;
    double teardown_ms;
    double lock_wait[STAGES];
    double submit_call[STAGES];
    double submit[STAGES];
    double seen[STAGES];
    uint64_t ticks[STAGES][2];
    double t_end;
    double reconnect_ms;
};

struct pair {
    int id;
    struct gpu *g;
    VkCommandPool pool_a;
    VkCommandPool pool_b;
    VkQueryPool queries_a;
    VkQueryPool queries_b;
    struct image app_tex;
    struct image frame;
    struct image dist;
    VkSemaphore sem_prod;
    VkSemaphore sem_dist;
    struct receiver rx;
    VkFence kept_fences[STAGES];
    VkCommandBuffer kept_cbs[STAGES];
    struct sample *samples;
    int done;
    int failed;
    pthread_t thread;
};

static double now_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

static double realtime_offset_ms(void) {
    struct timespec rt;
    double mono = now_ms();

    clock_gettime(CLOCK_REALTIME, &rt);
    return (double)rt.tv_sec * 1e3 + (double)rt.tv_nsec / 1e6 - mono;
}

static void format_wall(double mono_ms, double offset_ms, char *buf, size_t len) {
    double wall = mono_ms + offset_ms;
    time_t secs = (time_t)(wall / 1e3);
    struct tm tm;

    localtime_r(&secs, &tm);
    snprintf(buf, len, "%02d:%02d:%02d.%03d", tm.tm_hour, tm.tm_min, tm.tm_sec,
             (int)(wall - (double)secs * 1e3));
}

static int check(VkResult r, const char *what) {
    if (r != VK_SUCCESS) {
        fprintf(stderr, "vk_chain: %s failed: %d\n", what, (int)r);
        return -1;
    }
    return 0;
}

static uint32_t memory_type(const struct gpu *g, uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g->mp.memoryTypeCount; i++) {
        if ((bits & (1u << i)) && (g->mp.memoryTypes[i].propertyFlags & want) == want) {
            return i;
        }
    }
    return UINT32_MAX;
}

// Brackets one GPU timestamp write between two host clock reads and keeps the
// tightest of several tries. Works on any driver; VK_EXT_calibrated_timestamps
// is not used because a vGPU guest may report a device time domain that does
// not match the timestamps the GPU writes.
static int calibrate_sample(const struct gpu *g, struct device *d, double *gpu_ns, double *host_ms,
                            double *err_ms) {
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &d->cal_cb,
    };
    double best = -1.0;

    vkBeginCommandBuffer(d->cal_cb, &bi);
    vkCmdResetQueryPool(d->cal_cb, d->cal_queries, 0, 1);
    vkCmdWriteTimestamp(d->cal_cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, d->cal_queries, 0);
    vkEndCommandBuffer(d->cal_cb);
    for (int i = 0; i < CAL_TRIES; i++) {
        uint64_t tick;
        double before;
        double after;
        VkResult r;

        if (check(vkResetFences(d->dev, 1, &d->cal_fence), "vkResetFences")) {
            return -1;
        }
        pthread_mutex_lock(&d->submit_lock);
        before = now_ms();
        r = vkQueueSubmit(d->queue, 1, &si, d->cal_fence);
        pthread_mutex_unlock(&d->submit_lock);
        if (check(r, "vkQueueSubmit (calibration)")) {
            return -1;
        }
        do {
            r = vkGetFenceStatus(d->dev, d->cal_fence);
        } while (r == VK_NOT_READY);
        after = now_ms();
        if (check(r, "calibration fence")) {
            return -1;
        }
        if (check(vkGetQueryPoolResults(d->dev, d->cal_queries, 0, 1, sizeof(tick), &tick,
                                        sizeof(tick), VK_QUERY_RESULT_64_BIT),
                  "calibration query")) {
            return -1;
        }
        if (best < 0.0 || after - before < best) {
            best = after - before;
            *gpu_ns = (double)tick * g->ts_period;
            *host_ms = before + best / 2.0;
        }
    }
    *err_ms = best / 2.0;
    return 0;
}

static void calibrate_begin(const struct gpu *g, struct device *d) {
    d->cal.valid = calibrate_sample(g, d, &d->cal.gpu0, &d->cal.host0, &d->cal.err_ms) == 0;
    d->cal.slope = 1e-6;
}

static void calibrate_end(const struct gpu *g, struct device *d) {
    double gpu1;
    double host1;
    double err1;

    if (!d->cal.valid || calibrate_sample(g, d, &gpu1, &host1, &err1) != 0) {
        return;
    }
    // Only correct the rate over a long enough run and within 0.1 %.
    if (gpu1 > d->cal.gpu0 + 1e9) {
        double slope = (host1 - d->cal.host0) / (gpu1 - d->cal.gpu0);

        if (slope > 0.999e-6 && slope < 1.001e-6) {
            d->cal.slope = slope;
        }
    }
    if (err1 > d->cal.err_ms) {
        d->cal.err_ms = err1;
    }
}

static double gpu_to_host_ms(const struct gpu *g, const struct device *d, uint64_t ticks) {
    double gpu_ns = (double)ticks * g->ts_period;

    if (!d->cal.valid) {
        return gpu_ns / 1e6;
    }
    return d->cal.host0 + (gpu_ns - d->cal.gpu0) * d->cal.slope;
}

static int make_device(struct gpu *g, struct device *d, uint32_t queues) {
    const char *exts[] = {
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    };
    float prio[2] = {1.0f, 1.0f};
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = g->fam,
        .queueCount = queues,
        .pQueuePriorities = prio,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = 2,
        .ppEnabledExtensionNames = exts,
    };
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = g->fam,
    };
    VkQueryPoolCreateInfo qpci = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = 1,
    };
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    if (check(vkCreateDevice(g->phys, &dci, NULL, &d->dev), "vkCreateDevice")) {
        return -1;
    }
    vkGetDeviceQueue(d->dev, g->fam, 0, &d->queue);
    pthread_mutex_init(&d->submit_lock, NULL);
    if (check(vkCreateCommandPool(d->dev, &pci, NULL, &d->cal_pool), "vkCreateCommandPool")) {
        return -1;
    }
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = d->cal_pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };

    if (check(vkAllocateCommandBuffers(d->dev, &cai, &d->cal_cb), "vkAllocateCommandBuffers")) {
        return -1;
    }
    if (check(vkCreateQueryPool(d->dev, &qpci, NULL, &d->cal_queries), "vkCreateQueryPool")) {
        return -1;
    }
    return check(vkCreateFence(d->dev, &fci, NULL, &d->cal_fence), "vkCreateFence");
}

static void destroy_device(struct device *d) {
    if (d->dev == VK_NULL_HANDLE) {
        return;
    }
    if (d->cal_fence != VK_NULL_HANDLE) {
        vkDestroyFence(d->dev, d->cal_fence, NULL);
    }
    if (d->cal_queries != VK_NULL_HANDLE) {
        vkDestroyQueryPool(d->dev, d->cal_queries, NULL);
    }
    if (d->cal_pool != VK_NULL_HANDLE) {
        vkDestroyCommandPool(d->dev, d->cal_pool, NULL);
    }
    vkDestroyDevice(d->dev, NULL);
}

static int create_image(struct gpu *g, VkDevice dev, VkFormat format, int exportable, int import_fd,
                        struct image *out) {
    VkExternalMemoryImageCreateInfo ext_info = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkImageCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = (exportable || import_fd >= 0) ? &ext_info : NULL,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = format,
        .extent = {WIDTH, HEIGHT, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkMemoryRequirements req;

    memset(out, 0, sizeof(*out));
    if (check(vkCreateImage(dev, &ici, NULL, &out->img), "vkCreateImage")) {
        return -1;
    }
    vkGetImageMemoryRequirements(dev, out->img, &req);
    VkMemoryDedicatedAllocateInfo dedicated = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = out->img,
    };
    VkExportMemoryAllocateInfo export_info = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO,
        .pNext = &dedicated,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkImportMemoryFdInfoKHR import_info = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
        .pNext = &dedicated,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
        .fd = import_fd,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = memory_type(g, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),
    };

    if (exportable) {
        mai.pNext = &export_info;
    } else if (import_fd >= 0) {
        mai.pNext = &import_info;
    }
    if (mai.memoryTypeIndex == UINT32_MAX) {
        fprintf(stderr, "vk_chain: no device-local memory type\n");
        vkDestroyImage(dev, out->img, NULL);
        out->img = VK_NULL_HANDLE;
        return -1;
    }
    if (check(vkAllocateMemory(dev, &mai, NULL, &out->mem), "vkAllocateMemory")) {
        vkDestroyImage(dev, out->img, NULL);
        out->img = VK_NULL_HANDLE;
        return -1;
    }
    // A successful import owns the file descriptor.
    return check(vkBindImageMemory(dev, out->img, out->mem, 0), "vkBindImageMemory");
}

static void destroy_image(VkDevice dev, struct image *im) {
    if (im->img != VK_NULL_HANDLE) {
        vkDestroyImage(dev, im->img, NULL);
    }
    if (im->mem != VK_NULL_HANDLE) {
        vkFreeMemory(dev, im->mem, NULL);
    }
    memset(im, 0, sizeof(*im));
}

static VkImageSubresourceRange full_range(void) {
    VkImageSubresourceRange r = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .levelCount = 1,
        .layerCount = 1,
    };

    return r;
}

static void barrier_all(VkCommandBuffer cb) {
    VkMemoryBarrier mb = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
    };

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &mb, 0, NULL, 0, NULL);
}

// Moves images to GENERAL, optionally clearing the first one, and waits.
static int prepare_images(struct device *d, VkCommandPool pool, VkImage *imgs, int n,
                          int clear_first) {
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkImageSubresourceRange range = full_range();
    VkCommandBuffer cb;
    VkFence fence;
    int rc = -1;

    if (check(vkAllocateCommandBuffers(d->dev, &cai, &cb), "vkAllocateCommandBuffers")) {
        return -1;
    }
    vkBeginCommandBuffer(cb, &bi);
    for (int i = 0; i < n; i++) {
        VkImageMemoryBarrier ib = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = imgs[i],
            .subresourceRange = range,
        };

        vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &ib);
    }
    if (clear_first) {
        VkClearColorValue color = {.float32 = {0.2f, 0.4f, 0.6f, 1.0f}};

        vkCmdClearColorImage(cb, imgs[0], VK_IMAGE_LAYOUT_GENERAL, &color, 1, &range);
    }
    vkEndCommandBuffer(cb);
    if (check(vkCreateFence(d->dev, &fci, NULL, &fence), "vkCreateFence")) {
        vkFreeCommandBuffers(d->dev, pool, 1, &cb);
        return -1;
    }
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };

    pthread_mutex_lock(&d->submit_lock);
    VkResult r = vkQueueSubmit(d->queue, 1, &si, fence);
    pthread_mutex_unlock(&d->submit_lock);
    if (check(r, "vkQueueSubmit (prepare)") == 0) {
        rc = check(vkWaitForFences(d->dev, 1, &fence, VK_TRUE, UINT64_MAX), "prepare wait");
    }
    vkDestroyFence(d->dev, fence, NULL);
    vkFreeCommandBuffers(d->dev, pool, 1, &cb);
    return rc;
}

static int create_semaphore(VkDevice dev, int exportable, VkSemaphore *out) {
    VkExportSemaphoreCreateInfo esci = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkSemaphoreCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = exportable ? &esci : NULL,
    };

    return check(vkCreateSemaphore(dev, &sci, NULL, out), "vkCreateSemaphore");
}

static void receiver_destroy(struct pair *p) {
    struct gpu *g = p->g;

    if (p->rx.sem_b != VK_NULL_HANDLE && g->b != &g->a) {
        vkDestroySemaphore(g->b->dev, p->rx.sem_b, NULL);
    }
    if (p->rx.sem_a != VK_NULL_HANDLE) {
        vkDestroySemaphore(g->a.dev, p->rx.sem_a, NULL);
    }
    destroy_image(g->b->dev, &p->rx.local_b);
    if (g->b != &g->a) {
        destroy_image(g->b->dev, &p->rx.dest_b);
    }
    destroy_image(g->a.dev, &p->rx.dest_a);
    memset(&p->rx, 0, sizeof(p->rx));
}

// Shares a semaphore of the sender device with the receiver device.
static int receiver_share_semaphore(struct pair *p) {
    struct gpu *g = p->g;
    VkSemaphoreGetFdInfoKHR gfi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = p->rx.sem_a,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    int fd = -1;

    if (check(g->get_semaphore_fd(g->a.dev, &gfi, &fd), "vkGetSemaphoreFdKHR")) {
        return -1;
    }
    if (create_semaphore(g->b->dev, 0, &p->rx.sem_b)) {
        close(fd);
        return -1;
    }
    VkImportSemaphoreFdInfoKHR ifi = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .semaphore = p->rx.sem_b,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
        .fd = fd,
    };

    if (check(g->import_semaphore_fd(g->b->dev, &ifi), "vkImportSemaphoreFdKHR")) {
        close(fd);
        return -1;
    }
    return 0;
}

// Creates the receiver's destination, exported by the sender device and
// imported by the receiver device, its own image and the shared semaphore.
static int receiver_create(struct pair *p) {
    struct gpu *g = p->g;
    int cross = g->b != &g->a;
    VkImage b_imgs[2];

    memset(&p->rx, 0, sizeof(p->rx));
    if (create_image(g, g->a.dev, VK_FORMAT_B8G8R8A8_UNORM, cross, -1, &p->rx.dest_a)) {
        return -1;
    }
    if (cross) {
        VkMemoryGetFdInfoKHR mgi = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR,
            .memory = p->rx.dest_a.mem,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT,
        };
        int fd = -1;

        if (check(g->get_memory_fd(g->a.dev, &mgi, &fd), "vkGetMemoryFdKHR")) {
            goto fail;
        }
        if (create_image(g, g->b->dev, VK_FORMAT_B8G8R8A8_UNORM, 0, fd, &p->rx.dest_b)) {
            if (p->rx.dest_b.mem == VK_NULL_HANDLE) {
                close(fd);
            }
            goto fail;
        }
    } else {
        p->rx.dest_b = p->rx.dest_a;
    }
    if (create_image(g, g->b->dev, VK_FORMAT_B8G8R8A8_UNORM, 0, -1, &p->rx.local_b)) {
        goto fail;
    }
    if (create_semaphore(g->a.dev, cross, &p->rx.sem_a)) {
        goto fail;
    }
    if (cross) {
        if (receiver_share_semaphore(p)) {
            goto fail;
        }
    } else {
        p->rx.sem_b = p->rx.sem_a;
    }
    if (prepare_images(&g->a, p->pool_a, &p->rx.dest_a.img, 1, 0)) {
        goto fail;
    }
    b_imgs[0] = p->rx.local_b.img;
    b_imgs[1] = p->rx.dest_b.img;
    if (prepare_images(g->b, p->pool_b, b_imgs, cross ? 2 : 1, 0)) {
        goto fail;
    }
    return 0;
fail:
    receiver_destroy(p);
    return -1;
}

static int create_query_pool(VkDevice dev, VkQueryPool *out) {
    VkQueryPoolCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
        .queryType = VK_QUERY_TYPE_TIMESTAMP,
        .queryCount = QUERIES,
    };

    return check(vkCreateQueryPool(dev, &qci, NULL, out), "vkCreateQueryPool");
}

static int create_pool(const struct gpu *g, VkDevice dev, VkCommandPool *out) {
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags =
            VK_COMMAND_POOL_CREATE_TRANSIENT_BIT | VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = g->fam,
    };

    return check(vkCreateCommandPool(dev, &pci, NULL, out), "vkCreateCommandPool");
}

static int create_fence(VkDevice dev, VkFence *out) {
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    return check(vkCreateFence(dev, &fci, NULL, out), "vkCreateFence");
}

static int pair_init(struct pair *p) {
    struct gpu *g = p->g;
    VkImage imgs[3];

    if (create_pool(g, g->a.dev, &p->pool_a) || create_pool(g, g->b->dev, &p->pool_b)) {
        return -1;
    }
    if (create_query_pool(g->a.dev, &p->queries_a) || create_query_pool(g->b->dev, &p->queries_b)) {
        return -1;
    }
    if (create_image(g, g->a.dev, VK_FORMAT_R8G8B8A8_UNORM, 0, -1, &p->app_tex) ||
        create_image(g, g->a.dev, VK_FORMAT_R8G8B8A8_UNORM, 0, -1, &p->frame) ||
        create_image(g, g->a.dev, VK_FORMAT_B8G8R8A8_UNORM, 0, -1, &p->dist)) {
        return -1;
    }
    imgs[0] = p->app_tex.img;
    imgs[1] = p->frame.img;
    imgs[2] = p->dist.img;
    if (prepare_images(&g->a, p->pool_a, imgs, 3, 1)) {
        return -1;
    }
    if (create_semaphore(g->a.dev, 0, &p->sem_prod) ||
        create_semaphore(g->a.dev, 0, &p->sem_dist)) {
        return -1;
    }
    if (g->opt.keep) {
        for (int s = 0; s < STAGES; s++) {
            VkDevice dev = s == ST_RECV ? g->b->dev : g->a.dev;
            VkCommandBufferAllocateInfo cai = {
                .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                .commandPool = s == ST_RECV ? p->pool_b : p->pool_a,
                .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
                .commandBufferCount = 1,
            };

            if (create_fence(dev, &p->kept_fences[s]) ||
                check(vkAllocateCommandBuffers(dev, &cai, &p->kept_cbs[s]), "cb alloc")) {
                return -1;
            }
        }
    }
    p->samples = calloc((size_t)g->opt.cycles, sizeof(*p->samples));
    if (p->samples == NULL) {
        return -1;
    }
    return receiver_create(p);
}

static void pair_fini(struct pair *p) {
    struct gpu *g = p->g;

    receiver_destroy(p);
    for (int s = 0; s < STAGES; s++) {
        VkDevice dev = s == ST_RECV ? g->b->dev : g->a.dev;

        if (p->kept_fences[s] != VK_NULL_HANDLE) {
            vkDestroyFence(dev, p->kept_fences[s], NULL);
        }
    }
    if (p->sem_dist != VK_NULL_HANDLE) {
        vkDestroySemaphore(g->a.dev, p->sem_dist, NULL);
    }
    if (p->sem_prod != VK_NULL_HANDLE) {
        vkDestroySemaphore(g->a.dev, p->sem_prod, NULL);
    }
    destroy_image(g->a.dev, &p->dist);
    destroy_image(g->a.dev, &p->frame);
    destroy_image(g->a.dev, &p->app_tex);
    if (p->queries_b != VK_NULL_HANDLE) {
        vkDestroyQueryPool(g->b->dev, p->queries_b, NULL);
    }
    if (p->queries_a != VK_NULL_HANDLE) {
        vkDestroyQueryPool(g->a.dev, p->queries_a, NULL);
    }
    if (p->pool_b != VK_NULL_HANDLE) {
        vkDestroyCommandPool(g->b->dev, p->pool_b, NULL);
    }
    if (p->pool_a != VK_NULL_HANDLE) {
        vkDestroyCommandPool(g->a.dev, p->pool_a, NULL);
    }
    free(p->samples);
}

// Records one stage: timestamps around a copy or a blit.
static void record_stage(struct pair *p, VkCommandBuffer cb, enum stage st) {
    VkImageSubresourceLayers layers = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1};
    VkQueryPool qp = st == ST_RECV ? p->queries_b : p->queries_a;
    uint32_t q = (uint32_t)st * 2u;
    VkImageCopy copy = {
        .srcSubresource = layers,
        .dstSubresource = layers,
        .extent = {WIDTH, HEIGHT, 1},
    };
    VkImageBlit blit = {
        .srcSubresource = layers,
        .srcOffsets = {{0, 0, 0}, {(int32_t)WIDTH, (int32_t)HEIGHT, 1}},
        .dstSubresource = layers,
        .dstOffsets = {{0, 0, 0}, {(int32_t)WIDTH, (int32_t)HEIGHT, 1}},
    };
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    vkBeginCommandBuffer(cb, &bi);
    if (st == ST_PROD) {
        vkCmdResetQueryPool(cb, p->queries_a, 0, QUERIES);
    } else if (st == ST_RECV) {
        vkCmdResetQueryPool(cb, p->queries_b, 0, QUERIES);
    }
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, q);
    barrier_all(cb);
    switch (st) {
    case ST_PROD:
        vkCmdCopyImage(cb, p->app_tex.img, VK_IMAGE_LAYOUT_GENERAL, p->frame.img,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        break;
    case ST_INGRESS:
        vkCmdBlitImage(cb, p->frame.img, VK_IMAGE_LAYOUT_GENERAL, p->dist.img,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
        break;
    case ST_FAN:
        vkCmdCopyImage(cb, p->dist.img, VK_IMAGE_LAYOUT_GENERAL, p->rx.dest_a.img,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        break;
    case ST_RECV:
        vkCmdCopyImage(cb, p->rx.dest_b.img, VK_IMAGE_LAYOUT_GENERAL, p->rx.local_b.img,
                       VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        break;
    }
    barrier_all(cb);
    vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, q + 1u);
    vkEndCommandBuffer(cb);
}

struct stage_submit {
    VkCommandBuffer cb;
    VkFence fence;
    VkSemaphore wait;
    VkSemaphore signal;
};

static int stage_begin(struct pair *p, enum stage st, struct stage_submit *ss) {
    struct gpu *g = p->g;
    VkDevice dev = st == ST_RECV ? g->b->dev : g->a.dev;
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = st == ST_RECV ? p->pool_b : p->pool_a,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };

    if (g->opt.keep) {
        ss->cb = p->kept_cbs[st];
        ss->fence = p->kept_fences[st];
        if (check(vkResetFences(dev, 1, &ss->fence), "vkResetFences")) {
            return -1;
        }
    } else {
        if (check(vkAllocateCommandBuffers(dev, &cai, &ss->cb), "vkAllocateCommandBuffers")) {
            return -1;
        }
        if (create_fence(dev, &ss->fence)) {
            vkFreeCommandBuffers(dev, cai.commandPool, 1, &ss->cb);
            return -1;
        }
    }
    record_stage(p, ss->cb, st);
    return 0;
}

static void stage_end(struct pair *p, enum stage st, struct stage_submit *ss) {
    struct gpu *g = p->g;
    VkDevice dev = st == ST_RECV ? g->b->dev : g->a.dev;

    if (g->opt.keep) {
        return;
    }
    vkDestroyFence(dev, ss->fence, NULL);
    vkFreeCommandBuffers(dev, st == ST_RECV ? p->pool_b : p->pool_a, 1, &ss->cb);
}

static int stage_submit(struct pair *p, enum stage st, struct stage_submit *ss, struct sample *s) {
    struct device *d = st == ST_RECV ? p->g->b : &p->g->a;
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = ss->wait != VK_NULL_HANDLE ? 1u : 0u,
        .pWaitSemaphores = &ss->wait,
        .pWaitDstStageMask = &wait_stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &ss->cb,
        .signalSemaphoreCount = ss->signal != VK_NULL_HANDLE ? 1u : 0u,
        .pSignalSemaphores = &ss->signal,
    };
    double asked = now_ms();
    VkResult r;

    pthread_mutex_lock(&d->submit_lock);
    s->submit[st] = now_ms();
    s->lock_wait[st] += s->submit[st] - asked;
    r = vkQueueSubmit(d->queue, 1, &si, ss->fence);
    s->submit_call[st] = now_ms() - s->submit[st];
    pthread_mutex_unlock(&d->submit_lock);
    return check(r, "vkQueueSubmit");
}

static int stage_wait(struct pair *p, enum stage st, struct stage_submit *ss, double *seen) {
    VkDevice dev = st == ST_RECV ? p->g->b->dev : p->g->a.dev;
    VkResult r;

    if (p->g->opt.blocking) {
        r = vkWaitForFences(dev, 1, &ss->fence, VK_TRUE, 5000000000ull);
    } else {
        do {
            r = vkGetFenceStatus(dev, ss->fence);
        } while (r == VK_NOT_READY);
    }
    *seen = now_ms();
    return check(r, "fence wait");
}

static int read_gpu_times(struct pair *p, struct sample *s) {
    struct gpu *g = p->g;
    uint64_t ts_a[QUERIES];
    uint64_t ts_b[QUERIES];
    VkQueryResultFlags flags = VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT;

    // The sender pool holds the first three stages, the receiver pool the last.
    if (check(vkGetQueryPoolResults(g->a.dev, p->queries_a, 0, ST_RECV * 2u,
                                    ST_RECV * 2u * sizeof(uint64_t), ts_a, sizeof(uint64_t), flags),
              "query results A")) {
        return -1;
    }
    if (check(vkGetQueryPoolResults(g->b->dev, p->queries_b, ST_RECV * 2u, 2u,
                                    2u * sizeof(uint64_t), &ts_b[ST_RECV * 2], sizeof(uint64_t),
                                    flags),
              "query results B")) {
        return -1;
    }
    for (int st = 0; st < STAGES; st++) {
        const uint64_t *ts = st == ST_RECV ? ts_b : ts_a;

        s->ticks[st][0] = ts[st * 2];
        s->ticks[st][1] = ts[st * 2 + 1];
    }
    return 0;
}

// One sender/receiver cycle: the sender half, then the receiver half.
static int run_cycle(struct pair *p, struct sample *s) {
    struct gpu *g = p->g;
    struct stage_submit ss[STAGES];
    double teardown;
    int rc = -1;
    int begun = 0;

    memset(ss, 0, sizeof(ss));
    s->t0 = now_ms();
    for (int st = 0; st < STAGES; st++) {
        if (stage_begin(p, (enum stage)st, &ss[st])) {
            goto out;
        }
        begun++;
    }
    s->setup_ms = now_ms() - s->t0;
    ss[ST_PROD].signal = p->sem_prod;
    ss[ST_INGRESS].wait = p->sem_prod;
    ss[ST_INGRESS].signal = p->sem_dist;
    ss[ST_FAN].wait = p->sem_dist;
    ss[ST_FAN].signal = p->rx.sem_a;
    ss[ST_RECV].wait = p->rx.sem_b;

    double asked = now_ms();

    pthread_mutex_lock(&g->app_lock);
    s->lock_wait[ST_PROD] = now_ms() - asked;
    rc = stage_submit(p, ST_PROD, &ss[ST_PROD], s);
    pthread_mutex_unlock(&g->app_lock);
    if (rc) {
        goto out;
    }
    rc = stage_submit(p, ST_INGRESS, &ss[ST_INGRESS], s);
    if (rc == 0) {
        rc = stage_submit(p, ST_FAN, &ss[ST_FAN], s);
    }
    if (rc == 0) {
        rc = stage_wait(p, ST_FAN, &ss[ST_FAN], &s->seen[ST_FAN]);
    }
    if (rc == 0) {
        rc = stage_submit(p, ST_RECV, &ss[ST_RECV], s);
    }
    if (rc == 0) {
        rc = stage_wait(p, ST_RECV, &ss[ST_RECV], &s->seen[ST_RECV]);
    }
    for (int st = ST_PROD; rc == 0 && st <= ST_INGRESS; st++) {
        rc = stage_wait(p, (enum stage)st, &ss[st], &s->seen[st]);
    }
    if (rc == 0) {
        rc = read_gpu_times(p, s);
    }
out:
    // The cycle ends after the fences are destroyed, as the sender's does.
    teardown = now_ms();
    for (int st = 0; st < begun; st++) {
        stage_end(p, (enum stage)st, &ss[st]);
    }
    s->t_end = now_ms();
    s->teardown_ms = s->t_end - teardown;
    return rc;
}

static void *pair_thread(void *arg) {
    struct pair *p = arg;
    int every = p->g->opt.reconnect_every;

    for (int c = 0; c < p->g->opt.cycles; c++) {
        struct sample *s = &p->samples[c];

        if (p->id == 0 && every > 0 && c > 0 && c % every == 0) {
            double t0 = now_ms();

            receiver_destroy(p);
            if (receiver_create(p)) {
                p->failed = 1;
                break;
            }
            s->reconnect_ms = now_ms() - t0;
        }
        if (run_cycle(p, s)) {
            p->failed = 1;
            break;
        }
        p->done = c + 1;
    }
    return NULL;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x > y) - (x < y);
}

static void print_breakdown(const struct pair *p, int c, double rt_offset) {
    const struct gpu *g = p->g;
    const struct sample *s = &p->samples[c];
    char wall[32];

    format_wall(s->t0, rt_offset, wall, sizeof(wall));
    fprintf(stderr, "pair %d cycle %3d @%s  cycle %7.2f ms  fan wait %7.2f ms", p->id, c, wall,
            s->t_end - s->t0, s->seen[ST_FAN] - s->submit[ST_FAN]);
    if (s->reconnect_ms > 0.0) {
        fprintf(stderr, "  (receiver recreated in %.2f ms)", s->reconnect_ms);
    }
    fprintf(stderr, "\n    fence and command buffer setup %.3f ms, teardown %.3f ms\n", s->setup_ms,
            s->teardown_ms);
    for (int st = 0; st < STAGES; st++) {
        const struct device *d = st == ST_RECV ? g->b : &g->a;
        double start = gpu_to_host_ms(g, d, s->ticks[st][0]);
        double end = gpu_to_host_ms(g, d, s->ticks[st][1]);

        fprintf(stderr,
                "    %-8s lock wait %7.3f  vkQueueSubmit %7.3f  submit->gpu start %8.3f  "
                "gpu run %7.3f",
                stage_names[st], s->lock_wait[st], s->submit_call[st], start - s->submit[st],
                end - start);
        // The producer and ingress fences are only checked after the cycle.
        if (st == ST_FAN || st == ST_RECV) {
            fprintf(stderr, "  gpu end->seen %7.3f", s->seen[st] - end);
        }
        fprintf(stderr, " ms\n");
    }
}

static void bench_pair(int id, const char *what, double ms) {
    char key[64];

    snprintf(key, sizeof(key), "chain_p%d_%s", id, what);
    gt_bench(key, ms, "ms");
}

// Prints slow cycles on stderr, records the pair's benchmark numbers and its
// checks. Returns -1 when memory for the statistics cannot be allocated.
static int report_pair(const struct pair *p, const struct options *o, double rt_offset) {
    char name[64];
    double *v;
    int n = p->done;
    int over = 0;

    for (int c = 0; c < n; c++) {
        double cyc = p->samples[c].t_end - p->samples[c].t0;

        if (o->verbose || cyc >= o->slow_ms) {
            print_breakdown(p, c, rt_offset);
        }
        if (o->budget_ms > 0.0 && cyc >= o->budget_ms) {
            over++;
        }
    }
    snprintf(name, sizeof(name), "pair-%d-cycles", p->id);
    gt_check(name, !p->failed && n == o->cycles, "%d/%d cycles", n, o->cycles);
    if (n <= 0) {
        return 0;
    }
    v = calloc((size_t)n, sizeof(*v));
    if (v == NULL) {
        fprintf(stderr, "vk_chain: out of memory\n");
        return -1;
    }
    for (int c = 0; c < n; c++) {
        v[c] = p->samples[c].t_end - p->samples[c].t0;
    }
    qsort(v, (size_t)n, sizeof(*v), cmp_double);
    bench_pair(p->id, "median_ms", v[n / 2]);
    bench_pair(p->id, "p90_ms", v[(n * 9) / 10]);
    bench_pair(p->id, "max_ms", v[n - 1]);
    bench_pair(p->id, "first_ms", p->samples[0].t_end - p->samples[0].t0);
    if (o->budget_ms > 0.0) {
        char key[64];

        snprintf(key, sizeof(key), "chain_p%d_over_budget", p->id);
        gt_bench(key, over, "cycles");
        snprintf(name, sizeof(name), "pair-%d-budget", p->id);
        gt_check(name, over == 0, "%d cycles >= %.0f ms, max %.2f ms", over, o->budget_ms,
                 v[n - 1]);
    }
    free(v);
    return 0;
}

static int report(const struct gpu *g, const struct pair *pairs, int count, double rt_offset) {
    for (int i = 0; i < count; i++) {
        if (report_pair(&pairs[i], &g->opt, rt_offset) != 0) {
            return -1;
        }
    }
    return 0;
}

static void usage(void) {
    fprintf(stderr, "usage: vk_chain [-p PAIRS] [-c CYCLES] [-r EVERY] [-s SLOW_MS] "
                    "[-t BUDGET_MS] [-B FILE] [-1] [-b] [-k] [-v] [-h]\n");
}

// Returns 0 to run, 1 when only help was asked for, -1 on bad usage.
static int parse_options(int argc, char **argv, struct options *o) {
    int ch;

    o->pairs = 3;
    o->cycles = 20;
    o->reconnect_every = 10;
    o->slow_ms = 20.0;
    o->budget_ms = 0.0;
    while ((ch = getopt(argc, argv, "p:c:r:s:t:B:1bkvh")) != -1) {
        switch (ch) {
        case 'p':
            o->pairs = atoi(optarg);
            break;
        case 'c':
            o->cycles = atoi(optarg);
            break;
        case 'r':
            o->reconnect_every = atoi(optarg);
            break;
        case 's':
            o->slow_ms = atof(optarg);
            break;
        case 't':
            o->budget_ms = atof(optarg);
            break;
        case 'B':
            o->bench_path = optarg;
            break;
        case '1':
            o->one_device = 1;
            break;
        case 'b':
            o->blocking = 1;
            break;
        case 'k':
            o->keep = 1;
            break;
        case 'v':
            o->verbose = 1;
            break;
        case 'h':
            return 1;
        default:
            return -1;
        }
    }
    if (o->pairs < 1 || o->pairs > MAX_PAIRS || o->cycles < 1 || o->cycles > MAX_CYCLES ||
        o->reconnect_every < 0 || o->budget_ms < 0.0) {
        return -1;
    }
    return 0;
}

static int gpu_init(struct gpu *g) {
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vk_chain",
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkPhysicalDeviceProperties props;
    VkQueueFamilyProperties fams[16];
    VkPhysicalDevice list[16];
    uint32_t n = 16;
    uint32_t nf = 16;

    if (check(vkCreateInstance(&ici, NULL, &g->inst), "vkCreateInstance")) {
        return -1;
    }
    if (vkEnumeratePhysicalDevices(g->inst, &n, list) < 0 || n == 0) {
        return GT_EXIT_SKIP;
    }
    // The NVIDIA GPU, as the other tests pick it: a host with an integrated
    // GPU lists that one first.
    g->phys = list[0];
    for (uint32_t i = 0; i < n; i++) {
        vkGetPhysicalDeviceProperties(list[i], &props);
        if (props.vendorID == 0x10deu) {
            g->phys = list[i];
            break;
        }
    }
    vkGetPhysicalDeviceProperties(g->phys, &props);
    vkGetPhysicalDeviceMemoryProperties(g->phys, &g->mp);
    g->ts_period = (double)props.limits.timestampPeriod;
    g->fam = UINT32_MAX;
    vkGetPhysicalDeviceQueueFamilyProperties(g->phys, &nf, fams);
    for (uint32_t i = 0; i < nf; i++) {
        if (fams[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            g->fam = i;
            break;
        }
    }
    if (g->fam == UINT32_MAX) {
        fprintf(stderr, "vk_chain: no graphics queue family\n");
        return -1;
    }
    fprintf(stderr, "vk_chain: device %s, driver 0x%x, timestamp period %.3f ns\n",
            props.deviceName, props.driverVersion, g->ts_period);
    if (make_device(g, &g->a, 1)) {
        return -1;
    }
    if (g->opt.one_device) {
        g->b = &g->a;
    } else {
        if (make_device(g, &g->b_own, 1)) {
            return -1;
        }
        g->b = &g->b_own;
    }
    g->get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(g->a.dev, "vkGetMemoryFdKHR");
    g->get_semaphore_fd =
        (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(g->a.dev, "vkGetSemaphoreFdKHR");
    g->import_semaphore_fd =
        (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(g->b->dev, "vkImportSemaphoreFdKHR");
    if (g->get_memory_fd == NULL || g->get_semaphore_fd == NULL || g->import_semaphore_fd == NULL) {
        fprintf(stderr, "vk_chain: external memory/semaphore fd entry points missing\n");
        return -1;
    }
    pthread_mutex_init(&g->app_lock, NULL);
    return 0;
}

static void gpu_fini(struct gpu *g) {
    destroy_device(&g->b_own);
    destroy_device(&g->a);
    if (g->inst != VK_NULL_HANDLE) {
        vkDestroyInstance(g->inst, NULL);
    }
}

static int run_pairs(struct gpu *g, struct pair *pairs, int *started) {
    for (int i = 0; i < g->opt.pairs; i++) {
        pairs[i].id = i;
        pairs[i].g = g;
        if (pair_init(&pairs[i])) {
            fprintf(stderr, "vk_chain: pair %d setup failed\n", i);
            return -1;
        }
    }
    calibrate_begin(g, &g->a);
    if (g->b != &g->a) {
        calibrate_begin(g, g->b);
    }
    for (int i = 0; i < g->opt.pairs; i++) {
        if (pthread_create(&pairs[i].thread, NULL, pair_thread, &pairs[i]) != 0) {
            fprintf(stderr, "vk_chain: pthread_create failed\n");
            break;
        }
        (*started)++;
    }
    for (int i = 0; i < *started; i++) {
        pthread_join(pairs[i].thread, NULL);
    }
    calibrate_end(g, &g->a);
    if (g->b != &g->a) {
        calibrate_end(g, g->b);
    }
    return *started == g->opt.pairs ? 0 : -1;
}

static void release_pairs(struct gpu *g, struct pair *pairs) {
    if (g->a.dev != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(g->a.dev);
    }
    if (g->b != NULL && g->b != &g->a && g->b->dev != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(g->b->dev);
    }
    for (int i = 0; i < g->opt.pairs; i++) {
        if (pairs[i].g != NULL) {
            pair_fini(&pairs[i]);
        }
    }
}

int main(int argc, char **argv) {
    static struct gpu g;
    static struct pair pairs[MAX_PAIRS];
    int started = 0;
    int rc;

    rc = parse_options(argc, argv, &g.opt);
    if (rc != 0) {
        usage();
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(g.opt.bench_path) != 0) {
        return GT_EXIT_ERROR;
    }
    rc = gpu_init(&g);
    if (rc == GT_EXIT_SKIP) {
        gpu_fini(&g);
        gt_bench_close();
        return gt_skip("no Vulkan device");
    }
    if (rc != 0) {
        gpu_fini(&g);
        gt_bench_close();
        return GT_EXIT_ERROR;
    }
    fprintf(stderr,
            "vk_chain: %d pairs, %d cycles, receiver %s, recreate pair 0's receiver every %d "
            "cycles, %s fences, %s waits\n",
            g.opt.pairs, g.opt.cycles,
            g.opt.one_device ? "on the sender device" : "on a 2nd device", g.opt.reconnect_every,
            g.opt.keep ? "kept" : "new", g.opt.blocking ? "blocking" : "spin");
    rc = run_pairs(&g, pairs, &started);
    if (rc == 0) {
        gt_check("gpu-timestamps", g.a.cal.valid && g.b->cal.valid,
                 "sender +-%.3f ms, receiver +-%.3f ms", g.a.cal.err_ms, g.b->cal.err_ms);
        rc = report(&g, pairs, started, realtime_offset_ms());
    }
    release_pairs(&g, pairs);
    gpu_fini(&g);
    if (rc != 0) {
        gt_bench_close();
        return GT_EXIT_ERROR;
    }
    return gt_exit_code();
}
