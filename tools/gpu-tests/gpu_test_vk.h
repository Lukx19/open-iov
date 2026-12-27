// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// gpu_test_vk.h - Vulkan setup shared by the guest GPU tests: one instance,
// one device on the first NVIDIA GPU (or the first GPU when there is none),
// queues of one compute-capable family, buffers and one-shot command buffers.
//
// Functions return 0 on success and -1 on an error they already reported on
// stderr. gt_vk_init() returns GT_EXIT_SKIP when the machine has no Vulkan
// GPU or lacks a required device extension, so a test can pass it through.

#ifndef _GPU_TEST_VK_H_
#define _GPU_TEST_VK_H_

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#include "gpu_test.h"

#define GT_VK_MAX_QUEUES 8
#define GT_VK_NVIDIA_VENDOR 0x10deu
#define GT_VK_NO_MEMORY_TYPE UINT32_MAX
#define GT_VK_WAIT_NS (5ull * 1000 * 1000 * 1000)

struct gt_vk_config {
    const char *app_name;
    uint32_t queue_count;
    const char *const *device_extensions;
    uint32_t device_extension_count;
    // Feature structures chained into VkDeviceCreateInfo.pNext (may be NULL).
    const void *features_next;
    // Also create one queue of a transfer-only family (copy engine) when the device has one.
    int transfer_queue;
};

struct gt_vk {
    VkInstance instance;
    VkPhysicalDevice physical;
    VkPhysicalDeviceProperties properties;
    VkPhysicalDeviceMemoryProperties memory;
    VkDevice device;
    uint32_t queue_family;
    uint32_t queue_count;
    VkQueue queues[GT_VK_MAX_QUEUES];
    VkCommandPool pool;
    // With gt_vk_config.transfer_queue: the transfer-only family, its queue and a command pool
    // for it; xfer_queue is VK_NULL_HANDLE when there is no such family.
    uint32_t xfer_family;
    VkQueue xfer_queue;
    VkCommandPool xfer_pool;
};

struct gt_vk_buffer {
    VkBuffer buffer;
    VkDeviceMemory memory;
    VkDeviceSize size;
    void *map;
};

// Reports a failed Vulkan call. Returns 0 when r is VK_SUCCESS, -1 otherwise.
static inline int gt_vk_ok(VkResult r, const char *what) {
    if (r == VK_SUCCESS) {
        return 0;
    }
    fprintf(stderr, "error: %s failed: VkResult %d\n", what, (int)r);
    return -1;
}

// Waits until the GPU no longer runs work of this device, for cleanup after a wait that failed or
// timed out. vkDeviceWaitIdle has no timeout, but on a hung device the driver's watchdog reports
// VK_ERROR_DEVICE_LOST, after which objects may be destroyed; a test runner's timeout covers the
// rest. On any other error the work may still be pending, and freeing what it uses (fence,
// command buffer, buffers, images) could let the GPU write into reused memory: the process then
// exits with GT_EXIT_FAIL at once and leaves it all to the driver's process teardown.
static inline void gt_vk_idle_or_exit(VkDevice device) {
    VkResult r = vkDeviceWaitIdle(device);

    if (r == VK_SUCCESS) {
        return;
    }
    (void)gt_vk_ok(r, "vkDeviceWaitIdle");
    if (r == VK_ERROR_DEVICE_LOST) {
        return;
    }
    fprintf(stderr, "error: GPU work may be pending; exiting without freeing its resources\n");
    fflush(NULL);
    _Exit(GT_EXIT_FAIL);
}

static inline int gt_vk_pick_physical(struct gt_vk *vk) {
    VkPhysicalDevice list[16];
    uint32_t count = 16;
    VkResult r = vkEnumeratePhysicalDevices(vk->instance, &count, list);

    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        return gt_vk_ok(r, "vkEnumeratePhysicalDevices");
    }
    if (count == 0) {
        return 1;
    }
    vk->physical = list[0];
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties p;

        vkGetPhysicalDeviceProperties(list[i], &p);
        if (p.vendorID == GT_VK_NVIDIA_VENDOR) {
            vk->physical = list[i];
            break;
        }
    }
    vkGetPhysicalDeviceProperties(vk->physical, &vk->properties);
    vkGetPhysicalDeviceMemoryProperties(vk->physical, &vk->memory);
    return 0;
}

// The queue families of physical, in a malloc'ed array of *count entries (NULL when there are
// none or on no memory); the caller frees it.
static inline VkQueueFamilyProperties *gt_vk_families(VkPhysicalDevice physical, uint32_t *count) {
    VkQueueFamilyProperties *f;

    *count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, count, NULL);
    if (*count == 0) {
        return NULL;
    }
    f = calloc(*count, sizeof(*f));
    if (f == NULL) {
        *count = 0;
        return NULL;
    }
    vkGetPhysicalDeviceQueueFamilyProperties(physical, count, f);
    return f;
}

static inline int gt_vk_pick_family(struct gt_vk *vk, uint32_t want_queues) {
    VkQueueFamilyProperties families[16];
    uint32_t count = 16;
    const VkQueueFlags need = VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;

    vkGetPhysicalDeviceQueueFamilyProperties(vk->physical, &count, families);
    for (uint32_t i = 0; i < count; i++) {
        if ((families[i].queueFlags & need) != need) {
            continue;
        }
        vk->queue_family = i;
        vk->queue_count = want_queues;
        if (vk->queue_count > families[i].queueCount) {
            vk->queue_count = families[i].queueCount;
        }
        if (vk->queue_count > GT_VK_MAX_QUEUES) {
            vk->queue_count = GT_VK_MAX_QUEUES;
        }
        return 0;
    }
    fprintf(stderr, "error: no compute queue family\n");
    return -1;
}

// Returns 1 when every extension in cfg is supported, 0 otherwise.
static inline int gt_vk_has_extensions(const struct gt_vk *vk, const struct gt_vk_config *cfg) {
    VkExtensionProperties props[512];
    uint32_t count = 512;
    VkResult r = vkEnumerateDeviceExtensionProperties(vk->physical, NULL, &count, props);

    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        return 0;
    }
    for (uint32_t i = 0; i < cfg->device_extension_count; i++) {
        int found = 0;

        for (uint32_t j = 0; j < count && !found; j++) {
            found = strcmp(props[j].extensionName, cfg->device_extensions[i]) == 0;
        }
        if (!found) {
            fprintf(stderr, "device extension %s is missing\n", cfg->device_extensions[i]);
            return 0;
        }
    }
    return 1;
}

static inline void gt_vk_fini(struct gt_vk *vk) {
    if (vk->device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(vk->device);
        if (vk->pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(vk->device, vk->pool, NULL);
        }
        if (vk->xfer_pool != VK_NULL_HANDLE) {
            vkDestroyCommandPool(vk->device, vk->xfer_pool, NULL);
        }
        vkDestroyDevice(vk->device, NULL);
    }
    if (vk->instance != VK_NULL_HANDLE) {
        vkDestroyInstance(vk->instance, NULL);
    }
    memset(vk, 0, sizeof(*vk));
}

// Creates the instance, device, queues and a resettable command pool.
// Returns 0, -1 on an error, or GT_EXIT_SKIP when this machine cannot run the
// test (no GPU, missing extension). On failure everything is released.
static inline int gt_vk_init(struct gt_vk *vk, const struct gt_vk_config *cfg) {
    float priorities[GT_VK_MAX_QUEUES];
    int rc;

    memset(vk, 0, sizeof(*vk));
    VkApplicationInfo app = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = cfg->app_name,
        .apiVersion = VK_API_VERSION_1_2,
    };
    VkInstanceCreateInfo ici = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pApplicationInfo = &app,
    };
    VkResult r = vkCreateInstance(&ici, NULL, &vk->instance);
    if (r == VK_ERROR_INCOMPATIBLE_DRIVER || r == VK_ERROR_INITIALIZATION_FAILED) {
        vk->instance = VK_NULL_HANDLE;
        gt_skip("no Vulkan driver");
        return GT_EXIT_SKIP;
    }
    if (gt_vk_ok(r, "vkCreateInstance") != 0) {
        vk->instance = VK_NULL_HANDLE;
        return -1;
    }
    rc = gt_vk_pick_physical(vk);
    if (rc == 1) {
        gt_vk_fini(vk);
        gt_skip("no Vulkan GPU");
        return GT_EXIT_SKIP;
    }
    if (rc != 0 || gt_vk_pick_family(vk, cfg->queue_count ? cfg->queue_count : 1) != 0) {
        gt_vk_fini(vk);
        return -1;
    }
    if (!gt_vk_has_extensions(vk, cfg)) {
        gt_vk_fini(vk);
        gt_skip("required Vulkan device extension missing");
        return GT_EXIT_SKIP;
    }
    for (uint32_t i = 0; i < GT_VK_MAX_QUEUES; i++) {
        priorities[i] = 1.0f;
    }
    VkDeviceQueueCreateInfo qci[2] = {
        {
            .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = vk->queue_family,
            .queueCount = vk->queue_count,
            .pQueuePriorities = priorities,
        },
    };
    uint32_t nqci = 1;
    vk->xfer_family = UINT32_MAX;
    if (cfg->transfer_queue) {
        uint32_t count = 0;
        VkQueueFamilyProperties *families = gt_vk_families(vk->physical, &count);
        const VkQueueFlags gc = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;

        for (uint32_t i = 0; families != NULL && i < count && vk->xfer_family == UINT32_MAX; i++) {
            if ((families[i].queueFlags & VK_QUEUE_TRANSFER_BIT) != 0 &&
                (families[i].queueFlags & gc) == 0 && families[i].queueCount > 0) {
                vk->xfer_family = i;
            }
        }
        free(families);
        if (vk->xfer_family != UINT32_MAX) {
            qci[1] = qci[0];
            qci[1].queueFamilyIndex = vk->xfer_family;
            qci[1].queueCount = 1;
            nqci = 2;
        }
    }
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .pNext = cfg->features_next,
        .queueCreateInfoCount = nqci,
        .pQueueCreateInfos = qci,
        .enabledExtensionCount = cfg->device_extension_count,
        .ppEnabledExtensionNames = cfg->device_extensions,
    };
    if (gt_vk_ok(vkCreateDevice(vk->physical, &dci, NULL, &vk->device), "vkCreateDevice") != 0) {
        vk->device = VK_NULL_HANDLE;
        gt_vk_fini(vk);
        return -1;
    }
    for (uint32_t i = 0; i < vk->queue_count; i++) {
        vkGetDeviceQueue(vk->device, vk->queue_family, i, &vk->queues[i]);
    }
    VkCommandPoolCreateInfo pci = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = vk->queue_family,
    };
    if (gt_vk_ok(vkCreateCommandPool(vk->device, &pci, NULL, &vk->pool), "vkCreateCommandPool") !=
        0) {
        vk->pool = VK_NULL_HANDLE;
        gt_vk_fini(vk);
        return -1;
    }
    if (vk->xfer_family != UINT32_MAX) {
        pci.queueFamilyIndex = vk->xfer_family;
        vkGetDeviceQueue(vk->device, vk->xfer_family, 0, &vk->xfer_queue);
        if (gt_vk_ok(vkCreateCommandPool(vk->device, &pci, NULL, &vk->xfer_pool),
                     "vkCreateCommandPool") != 0) {
            vk->xfer_pool = VK_NULL_HANDLE;
            gt_vk_fini(vk);
            return -1;
        }
    }
    return 0;
}

// Index of a memory type in bits with every flag of want, or GT_VK_NO_MEMORY_TYPE.
static inline uint32_t gt_vk_memory_type(const struct gt_vk *vk, uint32_t bits,
                                         VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < vk->memory.memoryTypeCount; i++) {
        int allowed = (bits & (1u << i)) != 0;
        int matches = (vk->memory.memoryTypes[i].propertyFlags & want) == want;

        if (allowed && matches) {
            return i;
        }
    }
    return GT_VK_NO_MEMORY_TYPE;
}

static inline void gt_vk_buffer_destroy(const struct gt_vk *vk, struct gt_vk_buffer *b) {
    if (b->map != NULL) {
        vkUnmapMemory(vk->device, b->memory);
    }
    if (b->buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(vk->device, b->buffer, NULL);
    }
    if (b->memory != VK_NULL_HANDLE) {
        vkFreeMemory(vk->device, b->memory, NULL);
    }
    memset(b, 0, sizeof(*b));
}

// Creates a buffer bound to its own allocation; host-visible memory is mapped.
// On failure b holds no handle, so gt_vk_buffer_destroy(b) is safe.
static inline int gt_vk_buffer_create(const struct gt_vk *vk, VkDeviceSize size,
                                      VkBufferUsageFlags usage, VkMemoryPropertyFlags props,
                                      struct gt_vk_buffer *b) {
    VkMemoryRequirements req;

    memset(b, 0, sizeof(*b));
    b->size = size;
    VkBufferCreateInfo bci = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = size,
        .usage = usage,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    // The output handle of a failed vkCreate* or vkAllocate* call is undefined.
    if (gt_vk_ok(vkCreateBuffer(vk->device, &bci, NULL, &b->buffer), "vkCreateBuffer") != 0) {
        b->buffer = VK_NULL_HANDLE;
        gt_vk_buffer_destroy(vk, b);
        return -1;
    }
    vkGetBufferMemoryRequirements(vk->device, b->buffer, &req);
    uint32_t type = gt_vk_memory_type(vk, req.memoryTypeBits, props);
    if (type == GT_VK_NO_MEMORY_TYPE) {
        fprintf(stderr, "error: no memory type with flags 0x%x\n", (unsigned int)props);
        gt_vk_buffer_destroy(vk, b);
        return -1;
    }
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = req.size,
        .memoryTypeIndex = type,
    };
    if (gt_vk_ok(vkAllocateMemory(vk->device, &mai, NULL, &b->memory), "vkAllocateMemory") != 0) {
        b->memory = VK_NULL_HANDLE;
        gt_vk_buffer_destroy(vk, b);
        return -1;
    }
    if (gt_vk_ok(vkBindBufferMemory(vk->device, b->buffer, b->memory, 0), "vkBindBufferMemory") !=
        0) {
        gt_vk_buffer_destroy(vk, b);
        return -1;
    }
    if ((props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0) {
        VkResult r = vkMapMemory(vk->device, b->memory, 0, VK_WHOLE_SIZE, 0, &b->map);

        if (gt_vk_ok(r, "vkMapMemory") != 0) {
            b->map = NULL;
            gt_vk_buffer_destroy(vk, b);
            return -1;
        }
    }
    return 0;
}

// Allocates a primary command buffer from the shared pool and begins it.
static inline int gt_vk_cmd_begin(const struct gt_vk *vk, VkCommandBuffer *cb) {
    VkCommandBufferAllocateInfo cai = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = vk->pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBufferBeginInfo bi = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };

    if (gt_vk_ok(vkAllocateCommandBuffers(vk->device, &cai, cb), "vkAllocateCommandBuffers") != 0) {
        return -1;
    }
    if (gt_vk_ok(vkBeginCommandBuffer(*cb, &bi), "vkBeginCommandBuffer") != 0) {
        vkFreeCommandBuffers(vk->device, vk->pool, 1, cb);
        return -1;
    }
    return 0;
}

// Ends cb, submits it on queue index q, waits for it and frees it. When the wait fails (timeout,
// device lost), or the submit reports a device loss, it waits for the whole device before it frees
// anything, so on return the GPU no
// longer uses cb or the caller's buffers, also after an error; when that cannot be established,
// the process exits (gt_vk_idle_or_exit).
static inline int gt_vk_cmd_submit_wait(const struct gt_vk *vk, uint32_t q, VkCommandBuffer cb) {
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkSubmitInfo si = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    int rc = -1;

    if (gt_vk_ok(vkEndCommandBuffer(cb), "vkEndCommandBuffer") != 0) {
        goto out;
    }
    if (gt_vk_ok(vkCreateFence(vk->device, &fci, NULL, &fence), "vkCreateFence") != 0) {
        fence = VK_NULL_HANDLE;
        goto out;
    }
    VkResult r = vkQueueSubmit(vk->queues[q], 1, &si, fence);
    if (gt_vk_ok(r, "vkQueueSubmit") != 0) {
        // After a device loss the submission still counts as made (Vulkan spec, "Lost
        // Device"), so its work may hold cb.
        if (r == VK_ERROR_DEVICE_LOST) {
            gt_vk_idle_or_exit(vk->device);
        }
        goto out;
    }
    r = vkWaitForFences(vk->device, 1, &fence, VK_TRUE, GT_VK_WAIT_NS);
    if (gt_vk_ok(r, "vkWaitForFences") != 0) {
        // The work may still be running.
        gt_vk_idle_or_exit(vk->device);
        goto out;
    }
    rc = 0;
out:
    if (fence != VK_NULL_HANDLE) {
        vkDestroyFence(vk->device, fence, NULL);
    }
    vkFreeCommandBuffers(vk->device, vk->pool, 1, &cb);
    return rc;
}

// Creates a shader module from SPIR-V words (code_size in bytes).
static inline int gt_vk_shader(const struct gt_vk *vk, const uint32_t *code, size_t code_size,
                               VkShaderModule *out) {
    VkShaderModuleCreateInfo smci = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = code_size,
        .pCode = code,
    };

    if (gt_vk_ok(vkCreateShaderModule(vk->device, &smci, NULL, out), "vkCreateShaderModule") != 0) {
        *out = VK_NULL_HANDLE;
        return -1;
    }
    return 0;
}

#endif // _GPU_TEST_VK_H_
