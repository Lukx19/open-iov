// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// vk_semlat.c - latency from a binary semaphore signal to the completion of the job waiting on it.
//
// The waiting job (one pipeline barrier) is submitted first; after a delay the signalling job is
// submitted on another queue of the same device ("queue" mode) or on a second VkDevice that
// shares the semaphore through an exported and imported OPAQUE_FD ("device" mode), as a sender
// and a receiver device in one process do. Both fences are polled by spinning, so the times show
// GPU completion, not the wake-up of a sleeping waiter. Both devices use the queue family that
// gpu_test_vk.h picks (the graphics family on NVIDIA).
//
// Usage: vk_semlat [-m queue|device|both] [-n ITERATIONS] [-d DELAY_MS] [-v] [-B FILE] [-h]
//   -m MODE      queue, device or both (default both)
//   -n ITER      iterations per mode, 1..100000 (default 100)
//   -d DELAY_MS  delay between the waiting job's submit and the signal, 0..1000 (default 2)
//   -v           the statistics lines on stderr
//   -B FILE      benchmark lines "KEY value unit" to FILE ("-" = stdout)
// A fence that does not signal within 10 s leaves GPU work that cannot be freed safely: the
// test prints its CHECK as FAIL and exits with 1; the kernel driver reclaims the rest.
//
// CHECK names, for each mode M (queue, device):
//   M-signal-delivered  every waiting job completed after its signal (no error, no timeout)
//   M-waiter-blocked    the waiting job had not completed before the signal was submitted
//                       (added in the port; the research tool did not look)
//
// -B keys, for each mode M: semlat_M_signal_* (signal job done, after its submit) and
// semlat_M_wait_* (waiting job done, after the signal submit), each with median, p90, p99, max
// (ms) and over_20ms (count).

#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"
#include "gpu_test_vk.h"

#define DEFAULT_ITERS 100u
#define MAX_ITERS 100000u
#define DEFAULT_DELAY_MS 2.0
#define MAX_DELAY_MS 1000.0
#define SLOW_MS 20.0
#define SPIN_LIMIT_MS 10000.0
#define SPIN_CLOCK_EVERY 4096u
#define NAME_LEN 64

enum semlat_mode {
    MODE_QUEUE = 1u << 0,
    MODE_DEVICE = 1u << 1,
};

struct semlat_opts {
    unsigned int modes;
    uint32_t iters;
    double delay_ms;
    int verbose;
};

// One submitting side: a queue with a one-instruction command buffer and a fence.
struct side {
    VkDevice dev;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    VkSemaphore sem; // sig: the exported semaphore; wait: the imported one (device mode only)
};

struct semlat_result {
    double *sig_done;  // ms from the signal submit to the signal job's completion
    double *wait_done; // ms from the signal submit to the waiting job's completion
    uint32_t done;     // iterations completed
    uint32_t early;    // waiting jobs complete before their signal
    int error;
};

static void sleep_ms(double ms) {
    struct timespec ts = {
        .tv_sec = (time_t)(ms / 1e3),
        .tv_nsec = (long)((ms - (double)(time_t)(ms / 1e3) * 1e3) * 1e6),
    };

    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

// ---- setup ----

// A second device on the same physical device and queue family, for device mode.
static int make_second_device(const struct gt_vk *vk, VkDevice *dev) {
    static const char *const extensions[] = {VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = vk->queue_family,
        .queueCount = 1,
        .pQueuePriorities = &priority,
    };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &qci,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = extensions,
    };

    if (gt_vk_ok(vkCreateDevice(vk->physical, &dci, NULL, dev), "vkCreateDevice") != 0) {
        *dev = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

// Command pool, a one-instruction command buffer and a fence on queue queue_index of s->dev.
static int side_init(struct side *s, uint32_t family, uint32_t queue_index) {
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = family,
    };
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};

    vkGetDeviceQueue(s->dev, family, queue_index, &s->queue);
    if (gt_vk_ok(vkCreateCommandPool(s->dev, &pci, NULL, &s->pool), "vkCreateCommandPool") != 0) {
        s->pool = VK_NULL_HANDLE;
        return -1;
    }
    cai.commandPool = s->pool;
    if (gt_vk_ok(vkAllocateCommandBuffers(s->dev, &cai, &s->cb), "vkAllocateCommandBuffers") != 0) {
        s->cb = VK_NULL_HANDLE;
        return -1;
    }
    if (gt_vk_ok(vkBeginCommandBuffer(s->cb, &bi), "vkBeginCommandBuffer") != 0) {
        return -1;
    }
    vkCmdPipelineBarrier(s->cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 0, NULL);
    if (gt_vk_ok(vkEndCommandBuffer(s->cb), "vkEndCommandBuffer") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkCreateFence(s->dev, &fci, NULL, &s->fence), "vkCreateFence") != 0) {
        s->fence = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

// Releases what side_init and make_semaphores created; s->dev itself stays.
static void side_fini(struct side *s) {
    if (s->dev == VK_NULL_HANDLE) {
        return;
    }
    (void)gt_vk_ok(vkDeviceWaitIdle(s->dev), "vkDeviceWaitIdle");
    vkDestroySemaphore(s->dev, s->sem, NULL);
    vkDestroyFence(s->dev, s->fence, NULL);
    vkDestroyCommandPool(s->dev, s->pool, NULL);
    memset(s, 0, sizeof(*s));
}

// Moves the semaphore of sig to wait through an OPAQUE_FD.
static int import_semaphore(struct side *sig, struct side *wait) {
    PFN_vkGetSemaphoreFdKHR get_fd =
        (PFN_vkGetSemaphoreFdKHR)vkGetDeviceProcAddr(sig->dev, "vkGetSemaphoreFdKHR");
    PFN_vkImportSemaphoreFdKHR import_fd =
        (PFN_vkImportSemaphoreFdKHR)vkGetDeviceProcAddr(wait->dev, "vkImportSemaphoreFdKHR");
    VkSemaphoreGetFdInfoKHR gfi = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR,
        .semaphore = sig->sem,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkSemaphoreCreateInfo plain = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkImportSemaphoreFdInfoKHR ifi = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR,
        .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    int fd = -1;

    if (get_fd == NULL || import_fd == NULL) {
        fprintf(stderr, "error: external semaphore fd entry points are missing\n");
        return -1;
    }
    if (gt_vk_ok(get_fd(sig->dev, &gfi, &fd), "vkGetSemaphoreFdKHR") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkCreateSemaphore(wait->dev, &plain, NULL, &wait->sem), "vkCreateSemaphore") !=
        0) {
        wait->sem = VK_NULL_HANDLE;
        close(fd);
        return -1;
    }
    ifi.semaphore = wait->sem;
    ifi.fd = fd;
    if (gt_vk_ok(import_fd(wait->dev, &ifi), "vkImportSemaphoreFdKHR") != 0) {
        close(fd);
        return -1;
    }
    return 0;
}

// Creates an exportable semaphore on sig and, in device mode, imports it on wait.
static int make_semaphores(struct side *sig, struct side *wait, int cross_device) {
    VkExportSemaphoreCreateInfo esci = {
        .sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
    };
    VkSemaphoreCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &esci,
    };

    if (gt_vk_ok(vkCreateSemaphore(sig->dev, &sci, NULL, &sig->sem), "vkCreateSemaphore") != 0) {
        sig->sem = VK_NULL_HANDLE;
        return -1;
    }
    if (!cross_device) {
        return 0;
    }
    return import_semaphore(sig, wait);
}

// ---- measurement ----

// Spins until the fence signals. A fence that never signals leaves work behind that cannot be
// freed safely, so the test stops here and the kernel driver reclaims everything at exit.
static int spin(VkDevice dev, VkFence fence, const char *check) {
    double limit = gt_now_ms() + SPIN_LIMIT_MS;
    uint32_t spins = 0;
    VkResult r;

    while ((r = vkGetFenceStatus(dev, fence)) == VK_NOT_READY) {
        spins++;
        if (spins % SPIN_CLOCK_EVERY == 0 && gt_now_ms() > limit) {
            gt_check(check, 0, "fence did not signal within %.0f s", SPIN_LIMIT_MS / 1e3);
            exit(GT_EXIT_FAIL);
        }
    }
    return gt_vk_ok(r, "vkGetFenceStatus");
}

// One iteration: waiting job first, the signal delay_ms later, both fences spun on.
static int iteration(struct side *wait, struct side *sig, VkSemaphore wsem, double delay_ms,
                     const char *check, struct semlat_result *res) {
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkSubmitInfo wsi = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .waitSemaphoreCount = 1,
        .pWaitSemaphores = &wsem,
        .pWaitDstStageMask = &stage,
        .commandBufferCount = 1,
        .pCommandBuffers = &wait->cb,
    };
    VkSubmitInfo ssi = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &sig->cb,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &sig->sem,
    };
    uint32_t i = res->done;
    double t0;

    if (gt_vk_ok(vkQueueSubmit(wait->queue, 1, &wsi, wait->fence), "wait submit") != 0) {
        return -1;
    }
    sleep_ms(delay_ms);
    VkResult status = vkGetFenceStatus(wait->dev, wait->fence);

    if (status == VK_SUCCESS) {
        res->early++;
    } else if (status != VK_NOT_READY) {
        return gt_vk_ok(status, "vkGetFenceStatus");
    }
    t0 = gt_now_ms();
    if (gt_vk_ok(vkQueueSubmit(sig->queue, 1, &ssi, sig->fence), "signal submit") != 0) {
        return -1;
    }
    if (spin(sig->dev, sig->fence, check) != 0) {
        return -1;
    }
    res->sig_done[i] = gt_now_ms() - t0;
    if (spin(wait->dev, wait->fence, check) != 0) {
        return -1;
    }
    res->wait_done[i] = gt_now_ms() - t0;
    if (gt_vk_ok(vkResetFences(sig->dev, 1, &sig->fence), "vkResetFences") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkResetFences(wait->dev, 1, &wait->fence), "vkResetFences") != 0) {
        return -1;
    }
    res->done++;
    return 0;
}

// Sets up the two sides of one mode, runs the iterations and releases everything.
static void run_mode(struct gt_vk *vk, int cross_device, const struct semlat_opts *o,
                     const char *check, struct semlat_result *res) {
    struct side wait = {.dev = vk->device};
    struct side sig = {.dev = vk->device};
    VkDevice second = VK_NULL_HANDLE;

    res->error = 1;
    if (cross_device) {
        if (make_second_device(vk, &second) != 0) {
            return;
        }
        sig.dev = second;
    }
    if (side_init(&wait, vk->queue_family, 0) != 0) {
        goto out;
    }
    if (side_init(&sig, vk->queue_family, cross_device ? 0 : 1) != 0) {
        goto out;
    }
    if (make_semaphores(&sig, &wait, cross_device) != 0) {
        goto out;
    }
    VkSemaphore wsem = cross_device ? wait.sem : sig.sem;

    for (uint32_t i = 0; i < o->iters; i++) {
        if (iteration(&wait, &sig, wsem, o->delay_ms, check, res) != 0) {
            goto out;
        }
    }
    res->error = 0;
out:
    side_fini(&sig);
    side_fini(&wait);
    if (second != VK_NULL_HANDLE) {
        vkDestroyDevice(second, NULL);
    }
}

// ---- report ----

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;

    return (x > y) - (x < y);
}

// Sorts v and writes the statistics of one series.
static void report_series(const char *mode, const char *series, const char *label, double *v,
                          uint32_t n, int verbose) {
    char key[NAME_LEN];
    uint32_t slow = 0;

    for (uint32_t i = 0; i < n; i++) {
        if (v[i] > SLOW_MS) {
            slow++;
        }
    }
    qsort(v, n, sizeof(v[0]), cmp_double);
    double median = v[n / 2];
    double p90 = v[((uint64_t)n * 9) / 10];
    double p99 = v[((uint64_t)n * 99) / 100];
    double max = v[n - 1];

    snprintf(key, sizeof(key), "semlat_%s_%s_median", mode, series);
    gt_bench(key, median, "ms");
    snprintf(key, sizeof(key), "semlat_%s_%s_p90", mode, series);
    gt_bench(key, p90, "ms");
    snprintf(key, sizeof(key), "semlat_%s_%s_p99", mode, series);
    gt_bench(key, p99, "ms");
    snprintf(key, sizeof(key), "semlat_%s_%s_max", mode, series);
    gt_bench(key, max, "ms");
    snprintf(key, sizeof(key), "semlat_%s_%s_over_20ms", mode, series);
    gt_bench(key, slow, "count");
    if (verbose) {
        fprintf(stderr, "  %-34s median %7.3f  p90 %7.3f  p99 %7.3f  max %7.3f ms  (>20 ms: %u)\n",
                label, median, p90, p99, max, slow);
    }
}

static void report_mode(const char *mode, int cross_device, const struct semlat_opts *o,
                        struct semlat_result *res) {
    char name[NAME_LEN];

    snprintf(name, sizeof(name), "%s-signal-delivered", mode);
    gt_check(name, !res->error, "%u of %u iterations%s", res->done, o->iters,
             res->error ? ", error, see stderr" : "");
    snprintf(name, sizeof(name), "%s-waiter-blocked", mode);
    gt_check(name, res->done > 0 && res->early == 0, "%u waiting jobs done before the signal",
             res->early);
    if (res->done == 0) {
        return;
    }
    if (o->verbose) {
        fprintf(stderr, "%s, %u iterations, signal %.1f ms after the waiting job:\n",
                cross_device ? "two devices, exported OPAQUE_FD semaphore"
                             : "one device, two queues",
                res->done, o->delay_ms);
    }
    report_series(mode, "signal", "signal job done (after its submit)", res->sig_done, res->done,
                  o->verbose);
    report_series(mode, "wait", "waiting job done (after signal)", res->wait_done, res->done,
                  o->verbose);
}

// ---- options ----

static void usage(FILE *out) {
    fprintf(out,
            "usage: vk_semlat [-m queue|device|both] [-n ITERATIONS] [-d DELAY_MS] [-v] [-B FILE]"
            " [-h]\n"
            "  -m MODE      queue, device or both (default both)\n"
            "  -n ITER      iterations per mode, 1..%u (default %u)\n"
            "  -d DELAY_MS  signal delay after the waiting job, 0..%.0f (default %.0f)\n"
            "  -v           statistics on stderr\n"
            "  -B FILE      benchmark lines to FILE (- = stdout)\n",
            MAX_ITERS, DEFAULT_ITERS, MAX_DELAY_MS, DEFAULT_DELAY_MS);
}

static int parse_modes(const char *arg, unsigned int *modes) {
    if (strcmp(arg, "queue") == 0) {
        *modes = MODE_QUEUE;
    } else if (strcmp(arg, "device") == 0) {
        *modes = MODE_DEVICE;
    } else if (strcmp(arg, "both") == 0) {
        *modes = MODE_QUEUE | MODE_DEVICE;
    } else {
        fprintf(stderr, "error: unknown mode '%s'\n", arg);
        return -1;
    }
    return 0;
}

static int parse_iters(const char *arg, uint32_t *iters) {
    char *end = NULL;
    unsigned long v;

    errno = 0;
    v = strtoul(arg, &end, 10);
    if (errno != 0 || end == arg || *end != '\0' || v < 1 || v > MAX_ITERS) {
        fprintf(stderr, "error: ITERATIONS must be in 1..%u\n", MAX_ITERS);
        return -1;
    }
    *iters = (uint32_t)v;
    return 0;
}

static int parse_delay(const char *arg, double *delay_ms) {
    char *end = NULL;

    errno = 0;
    *delay_ms = strtod(arg, &end);
    if (errno != 0 || end == arg || *end != '\0' || !(*delay_ms >= 0) || *delay_ms > MAX_DELAY_MS) {
        fprintf(stderr, "error: DELAY_MS must be in 0..%.0f\n", MAX_DELAY_MS);
        return -1;
    }
    return 0;
}

// Returns 0, 1 after -h, -1 on bad usage.
static int parse_args(int argc, char **argv, struct semlat_opts *o, const char **bench) {
    int opt;

    o->modes = MODE_QUEUE | MODE_DEVICE;
    o->iters = DEFAULT_ITERS;
    o->delay_ms = DEFAULT_DELAY_MS;
    o->verbose = 0;
    while ((opt = getopt(argc, argv, "m:n:d:vB:h")) != -1) {
        int rc = 0;

        switch (opt) {
        case 'm':
            rc = parse_modes(optarg, &o->modes);
            break;
        case 'n':
            rc = parse_iters(optarg, &o->iters);
            break;
        case 'd':
            rc = parse_delay(optarg, &o->delay_ms);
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
    return 0;
}

int main(int argc, char **argv) {
    static const char *const extensions[] = {VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME};
    const struct gt_vk_config cfg = {
        .app_name = "vk_semlat",
        .queue_count = 2,
        .device_extensions = extensions,
        .device_extension_count = 1,
    };
    struct semlat_opts o;
    struct semlat_result res;
    struct gt_vk vk;
    const char *bench = NULL;
    double *times;
    int rc = parse_args(argc, argv, &o, &bench);

    if (rc != 0) {
        return rc > 0 ? GT_EXIT_PASS : GT_EXIT_ERROR;
    }
    if (gt_bench_open(bench) != 0) {
        return GT_EXIT_ERROR;
    }
    times = calloc(2 * (size_t)o.iters, sizeof(*times));
    if (times == NULL) {
        perror("calloc");
        return GT_EXIT_ERROR;
    }
    rc = gt_vk_init(&vk, &cfg);
    if (rc != 0) {
        free(times);
        return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
    }
    if ((o.modes & MODE_QUEUE) != 0 && vk.queue_count < 2) {
        gt_vk_fini(&vk);
        free(times);
        return gt_skip("queue mode needs two queues in one family");
    }
    for (int cross = 0; cross < 2; cross++) {
        const char *mode = cross ? "device" : "queue";
        char check[NAME_LEN];

        if ((o.modes & (cross ? MODE_DEVICE : MODE_QUEUE)) == 0) {
            continue;
        }
        memset(&res, 0, sizeof(res));
        res.sig_done = times;
        res.wait_done = times + o.iters;
        snprintf(check, sizeof(check), "%s-signal-delivered", mode);
        run_mode(&vk, cross, &o, check, &res);
        report_mode(mode, cross, &o, &res);
    }
    gt_vk_fini(&vk);
    free(times);
    return gt_exit_code();
}
