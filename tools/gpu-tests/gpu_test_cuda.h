// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// gpu_test_cuda.h - CUDA driver API for the guest GPU tests, loaded at run time.
//
// Build machines have no cuda.h and guests may have no libcuda, so the tests
// do not link -lcuda. gt_cuda_load() opens libcuda.so.1 with dlopen() (on
// Windows nvcuda.dll with LoadLibrary) and fills struct gt_cuda with the entry
// points the tests use, under their exported symbol names (the _v2 names where
// the driver API has them). The few CUDA types the tests need are declared
// here with the ABI layout of cuda.h; the static asserts pin the structure
// sizes.
//
// Typical use:
//
//     struct gt_cuda cu;
//     int rc = gt_cuda_load(&cu);       // prints SKIP when libcuda is missing
//     if (rc != 0)
//         return rc == GT_EXIT_SKIP ? GT_EXIT_SKIP : GT_EXIT_ERROR;
//     rc = gt_cuda_context_create(&cu, &dev, &ctx);
//     ...
//     cu.cuCtxDestroy_v2(ctx);
//     gt_cuda_unload(&cu);
//
// Programs that include this header link with -ldl, never with -lcuda.

#ifndef _GPU_TEST_CUDA_H_
#define _GPU_TEST_CUDA_H_

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <dlfcn.h>
#endif
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "gpu_test.h"

#ifdef _WIN32
#define GT_CUDA_LIBRARY "nvcuda.dll"
#else
#define GT_CUDA_LIBRARY "libcuda.so.1"
#endif

// CUresult values the tests look at.
#define GT_CUDA_SUCCESS 0
#define GT_CUDA_ERROR_OUT_OF_MEMORY 2
#define GT_CUDA_ERROR_NO_DEVICE 100

// CUexternalMemoryHandleType / CUexternalSemaphoreHandleType values.
#define GT_CUDA_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD 1
#define GT_CUDA_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD 1

#define GT_CUDA_UUID_BYTES 16

typedef int gt_cu_result_t;
typedef int gt_cu_device_t;
typedef unsigned long long gt_cu_deviceptr_t;
typedef struct gt_cu_ctx_st *gt_cu_context_t;
typedef struct gt_cu_mod_st *gt_cu_module_t;
typedef struct gt_cu_func_st *gt_cu_function_t;
typedef struct gt_cu_stream_st *gt_cu_stream_t;
typedef struct gt_cu_extmemory_st *gt_cu_external_memory_t;
typedef struct gt_cu_extsemaphore_st *gt_cu_external_semaphore_t;

// The handle union shared by the external memory and semaphore descriptors.
union gt_cu_external_handle {
    int fd;
    struct {
        void *handle;
        const void *name;
    } win32;
    const void *nvsci_object;
};

// CUDA_EXTERNAL_MEMORY_HANDLE_DESC
struct gt_cu_external_memory_handle_desc {
    int type;
    union gt_cu_external_handle handle;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
};

// CUDA_EXTERNAL_MEMORY_BUFFER_DESC
struct gt_cu_external_memory_buffer_desc {
    unsigned long long offset;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
};

// CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC
struct gt_cu_external_semaphore_handle_desc {
    int type;
    union gt_cu_external_handle handle;
    unsigned int flags;
    unsigned int reserved[16];
};

// CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS
struct gt_cu_external_semaphore_signal_params {
    struct {
        struct {
            unsigned long long value;
        } fence;
        union {
            void *fence;
            unsigned long long reserved;
        } nvsci_sync;
        struct {
            unsigned long long key;
        } keyed_mutex;
        unsigned int reserved[12];
    } params;
    unsigned int flags;
    unsigned int reserved[16];
};

// CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS
struct gt_cu_external_semaphore_wait_params {
    struct {
        struct {
            unsigned long long value;
        } fence;
        union {
            void *fence;
            unsigned long long reserved;
        } nvsci_sync;
        struct {
            unsigned long long key;
            unsigned int timeout_ms;
        } keyed_mutex;
        unsigned int reserved[10];
    } params;
    unsigned int flags;
    unsigned int reserved[16];
};

// Sizes of the cuda.h structures on LP64.
_Static_assert(sizeof(struct gt_cu_external_memory_handle_desc) == 104,
               "CUDA_EXTERNAL_MEMORY_HANDLE_DESC layout");
_Static_assert(sizeof(struct gt_cu_external_memory_buffer_desc) == 88,
               "CUDA_EXTERNAL_MEMORY_BUFFER_DESC layout");
_Static_assert(sizeof(struct gt_cu_external_semaphore_handle_desc) == 96,
               "CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC layout");
_Static_assert(sizeof(struct gt_cu_external_semaphore_signal_params) == 144,
               "CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS layout");
_Static_assert(sizeof(struct gt_cu_external_semaphore_wait_params) == 144,
               "CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS layout");
// gt_cuda_load() stores dlsym() results into function pointers.
_Static_assert(sizeof(void *) == sizeof(void (*)(void)), "function pointer size");

// Driver API entry points; members carry the exported symbol names.
struct gt_cuda {
    void *library;

    gt_cu_result_t (*cuInit)(unsigned int flags);
    gt_cu_result_t (*cuDeviceGet)(gt_cu_device_t *device, int ordinal);
    gt_cu_result_t (*cuDeviceGetUuid)(char *uuid, gt_cu_device_t device);
    gt_cu_result_t (*cuCtxCreate_v2)(gt_cu_context_t *ctx, unsigned int flags,
                                     gt_cu_device_t device);
    gt_cu_result_t (*cuCtxDestroy_v2)(gt_cu_context_t ctx);

    gt_cu_result_t (*cuModuleLoadData)(gt_cu_module_t *module, const void *image);
    gt_cu_result_t (*cuModuleUnload)(gt_cu_module_t module);
    gt_cu_result_t (*cuModuleGetFunction)(gt_cu_function_t *func, gt_cu_module_t module,
                                          const char *name);
    gt_cu_result_t (*cuLaunchKernel)(gt_cu_function_t func, unsigned int grid_x,
                                     unsigned int grid_y, unsigned int grid_z, unsigned int block_x,
                                     unsigned int block_y, unsigned int block_z,
                                     unsigned int shared_bytes, gt_cu_stream_t stream,
                                     void **params, void **extra);

    gt_cu_result_t (*cuStreamCreate)(gt_cu_stream_t *stream, unsigned int flags);
    gt_cu_result_t (*cuStreamDestroy_v2)(gt_cu_stream_t stream);
    gt_cu_result_t (*cuStreamSynchronize)(gt_cu_stream_t stream);

    gt_cu_result_t (*cuMemAlloc_v2)(gt_cu_deviceptr_t *ptr, size_t bytes);
    gt_cu_result_t (*cuMemFree_v2)(gt_cu_deviceptr_t ptr);
    gt_cu_result_t (*cuMemAllocHost_v2)(void **ptr, size_t bytes);
    gt_cu_result_t (*cuMemFreeHost)(void *ptr);
    gt_cu_result_t (*cuMemsetD32_v2)(gt_cu_deviceptr_t ptr, unsigned int value, size_t count);
    gt_cu_result_t (*cuMemsetD32Async)(gt_cu_deviceptr_t ptr, unsigned int value, size_t count,
                                       gt_cu_stream_t stream);
    gt_cu_result_t (*cuMemcpyDtoH_v2)(void *dst, gt_cu_deviceptr_t src, size_t bytes);

    gt_cu_result_t (*cuImportExternalMemory)(gt_cu_external_memory_t *mem,
                                             const struct gt_cu_external_memory_handle_desc *desc);
    gt_cu_result_t (*cuExternalMemoryGetMappedBuffer)(
        gt_cu_deviceptr_t *ptr, gt_cu_external_memory_t mem,
        const struct gt_cu_external_memory_buffer_desc *desc);
    gt_cu_result_t (*cuDestroyExternalMemory)(gt_cu_external_memory_t mem);
    gt_cu_result_t (*cuImportExternalSemaphore)(
        gt_cu_external_semaphore_t *sem, const struct gt_cu_external_semaphore_handle_desc *desc);
    gt_cu_result_t (*cuSignalExternalSemaphoresAsync)(
        const gt_cu_external_semaphore_t *sems,
        const struct gt_cu_external_semaphore_signal_params *params, unsigned int count,
        gt_cu_stream_t stream);
    gt_cu_result_t (*cuWaitExternalSemaphoresAsync)(
        const gt_cu_external_semaphore_t *sems,
        const struct gt_cu_external_semaphore_wait_params *params, unsigned int count,
        gt_cu_stream_t stream);
    gt_cu_result_t (*cuDestroyExternalSemaphore)(gt_cu_external_semaphore_t sem);
};

// Reports a failed CUDA call. Returns 0 when r is CUDA_SUCCESS, -1 otherwise.
static inline int gt_cu_ok(gt_cu_result_t r, const char *what) {
    if (r == GT_CUDA_SUCCESS) {
        return 0;
    }
    fprintf(stderr, "error: %s failed: CUresult %d\n", what, (int)r);
    return -1;
}

// The three calls of the dynamic loader; LoadLibrary on Windows.
#ifdef _WIN32
static inline void *gt_cuda_lib_open(void) {
    return (void *)LoadLibraryA(GT_CUDA_LIBRARY);
}

static inline void *gt_cuda_lib_sym(void *library, const char *name) {
    FARPROC sym = GetProcAddress((HMODULE)library, name);
    void *ptr;

    memcpy(&ptr, &sym, sizeof(ptr));
    return ptr;
}

static inline void gt_cuda_lib_close(void *library) {
    FreeLibrary((HMODULE)library);
}

static inline void gt_cuda_lib_report(void) {
    fprintf(stderr, "LoadLibrary %s failed: error %lu\n", GT_CUDA_LIBRARY,
            (unsigned long)GetLastError());
}
#else
static inline void *gt_cuda_lib_open(void) {
    return dlopen(GT_CUDA_LIBRARY, RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE);
}

static inline void *gt_cuda_lib_sym(void *library, const char *name) {
    return dlsym(library, name);
}

static inline void gt_cuda_lib_close(void *library) {
    dlclose(library);
}

static inline void gt_cuda_lib_report(void) {
    fprintf(stderr, "%s\n", dlerror());
}
#endif

// Closes the library opened by gt_cuda_load(). Safe on a zeroed struct.
static inline void gt_cuda_unload(struct gt_cuda *cu) {
    if (cu->library != NULL) {
        gt_cuda_lib_close(cu->library);
    }
    memset(cu, 0, sizeof(*cu));
}

// Opens libcuda.so.1 and resolves every entry point of struct gt_cuda.
// Returns 0, -1 when a symbol is missing (reported on stderr), or
// GT_EXIT_SKIP after printing the SKIP line when libcuda.so.1 is not
// installed. On failure nothing stays open. The library is opened with
// RTLD_NODELETE: the driver keeps exit handlers that must stay mapped.
static inline int gt_cuda_load(struct gt_cuda *cu) {
    struct gt_cuda_symbol {
        const char *name;
        void *slot;
    };

    memset(cu, 0, sizeof(*cu));
    const struct gt_cuda_symbol symbols[] = {
        {"cuInit", &cu->cuInit},
        {"cuDeviceGet", &cu->cuDeviceGet},
        {"cuDeviceGetUuid", &cu->cuDeviceGetUuid},
        {"cuCtxCreate_v2", &cu->cuCtxCreate_v2},
        {"cuCtxDestroy_v2", &cu->cuCtxDestroy_v2},
        {"cuModuleLoadData", &cu->cuModuleLoadData},
        {"cuModuleUnload", &cu->cuModuleUnload},
        {"cuModuleGetFunction", &cu->cuModuleGetFunction},
        {"cuLaunchKernel", &cu->cuLaunchKernel},
        {"cuStreamCreate", &cu->cuStreamCreate},
        {"cuStreamDestroy_v2", &cu->cuStreamDestroy_v2},
        {"cuStreamSynchronize", &cu->cuStreamSynchronize},
        {"cuMemAlloc_v2", &cu->cuMemAlloc_v2},
        {"cuMemFree_v2", &cu->cuMemFree_v2},
        {"cuMemAllocHost_v2", &cu->cuMemAllocHost_v2},
        {"cuMemFreeHost", &cu->cuMemFreeHost},
        {"cuMemsetD32_v2", &cu->cuMemsetD32_v2},
        {"cuMemsetD32Async", &cu->cuMemsetD32Async},
        {"cuMemcpyDtoH_v2", &cu->cuMemcpyDtoH_v2},
        {"cuImportExternalMemory", &cu->cuImportExternalMemory},
        {"cuExternalMemoryGetMappedBuffer", &cu->cuExternalMemoryGetMappedBuffer},
        {"cuDestroyExternalMemory", &cu->cuDestroyExternalMemory},
        {"cuImportExternalSemaphore", &cu->cuImportExternalSemaphore},
        {"cuSignalExternalSemaphoresAsync", &cu->cuSignalExternalSemaphoresAsync},
        {"cuWaitExternalSemaphoresAsync", &cu->cuWaitExternalSemaphoresAsync},
        {"cuDestroyExternalSemaphore", &cu->cuDestroyExternalSemaphore},
    };

    cu->library = gt_cuda_lib_open();
    if (cu->library == NULL) {
        gt_cuda_lib_report();
        gt_skip("no CUDA driver (" GT_CUDA_LIBRARY " not found)");
        return GT_EXIT_SKIP;
    }
    for (size_t i = 0; i < sizeof(symbols) / sizeof(symbols[0]); i++) {
        void *sym = gt_cuda_lib_sym(cu->library, symbols[i].name);

        if (sym == NULL) {
            fprintf(stderr, "error: %s has no %s\n", GT_CUDA_LIBRARY, symbols[i].name);
            gt_cuda_unload(cu);
            return -1;
        }
        memcpy(symbols[i].slot, &sym, sizeof(sym));
    }
    return 0;
}

// cuInit(), device 0 and a new context on it. Returns 0, -1 on an error, or
// GT_EXIT_SKIP after printing the SKIP line when CUDA sees no device.
static inline int gt_cuda_context_create(const struct gt_cuda *cu, gt_cu_device_t *device,
                                         gt_cu_context_t *ctx) {
    gt_cu_result_t r = cu->cuInit(0);

    *ctx = NULL;
    if (r == GT_CUDA_ERROR_NO_DEVICE) {
        gt_skip("no CUDA device");
        return GT_EXIT_SKIP;
    }
    if (gt_cu_ok(r, "cuInit") != 0) {
        return -1;
    }
    if (gt_cu_ok(cu->cuDeviceGet(device, 0), "cuDeviceGet") != 0) {
        return -1;
    }
    if (gt_cu_ok(cu->cuCtxCreate_v2(ctx, 0, *device), "cuCtxCreate_v2") != 0) {
        *ctx = NULL;
        return -1;
    }
    return 0;
}

#endif // _GPU_TEST_CUDA_H_
