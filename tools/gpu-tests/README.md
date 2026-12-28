# Guest GPU tests

Small C programs that exercise the GPU paths a vGPU guest depends on:
Vulkan queues and semaphores, sharing between devices and with CUDA, uploads
and mapped memory, EGL/GL drawing, GPU memory contents and NVENC/NVDEC video.
Each program checks its own results, so the same binaries serve as regression
tests and, with `-B`, as benchmarks. They build with a C compiler and the
Vulkan/EGL/GL headers only; CUDA, NVENC and NVDEC are loaded from the driver
at run time and SPIR-V is committed. A subset, plus D3D11 tests, also runs in
Windows guests (see [Windows guests](#windows-guests)).

## Running

```bash
tools/gpu-tests/run.sh                         # inside a guest or on bare metal
tools/gpu-tests/run.sh --bench out.txt         # also collect benchmark numbers
tools/gpu-tests/run.sh --guest ubuntu@127.0.0.1 --port 2222 --key vm/id_vgsp
GPU_TEST_GUEST=ubuntu@127.0.0.1 GPU_TEST_PORT=2222 make test-gpu
tools/gpu-tests/run.sh --windows --guest vgsp@127.0.0.1 --port 2224 --key vm/id_vgsp
```

`run.sh` builds the programs (`make`), runs each with its fast defaults under
a timeout (`GPU_TEST_TIMEOUT`, default 60 s) and prints TAP: exit 0 is `ok`,
77 is `SKIP` (no Vulkan GPU, no CUDA, missing extension), anything else is
`not ok`. CHECK lines are echoed as TAP comments; full output and stderr are
in `logs/` (or `--logs DIR`). With `--guest` it copies the sources over SSH,
builds and runs them in the guest and removes its temporary directory.

## Conventions (all programs)

* stdout carries only `CHECK <name> PASS|FAIL [detail]` and `SKIP <reason>`
  lines; diagnostics go to stderr, `-v` adds detail.
* Benchmark numbers are optional: `-B FILE` (`-` = stdout) appends
  `KEY value unit` lines. Without `-B` no numbers are printed.
* Exit status: 0 all checks passed, 1 a check failed, 2 usage or setup error,
  77 SKIP. `-h` prints usage.
* Defaults are short (about 5 s or less); heavier runs are options.
* Shared code: `gpu_test.h` (reporting), `gpu_test_vk.h` (Vulkan setup),
  `gpu_test_cuda.h` (libcuda via `dlopen`, or `nvcuda.dll` on Windows).

## Programs

| Program | What it checks | Default run |
|---|---|---|
| `vk_chain` | frame streaming chain: producer, ingress blit, fan-out into memory exported to a second VkDevice, receiver; pair 0 recreates its receiver. Per-stage GPU timestamps; slow cycles are broken down on stderr. `-t MS` adds a per-cycle budget check | 3 pairs x 20 cycles |
| `vk_sync` | ordering through binary and timeline semaphores (one queue, two queues, fork/join, GPU-CPU-GPU) and between two VkDevices sharing memory and semaphores by fd; data is only right if every job ran in order. `-g process` adds a second process | 200 jobs per group |
| `vk_lat` | round trip of one tiny job, sleeping in `vkWaitForFences` and polling; the GPU-written value is checked every round. Job kinds fill, copy, disp, nop, sem, same. `-S` splits each round trip into submit to GPU start, GPU time and GPU end to the CPU seeing the fence, with GPU time stamps put on the CPU clock by `VK_EXT_calibrated_timestamps` (skips without it; the stamps add about 1-2 µs) | 1 s per mode |
| `vk_semlat` | delay from a binary semaphore signal to completion of a job that was already waiting, on another queue or another device; also checks the waiter did not run early | 100 iterations |
| `vk_pairs` | producers sharing one queue behind one mutex, each uploading 1920x1080 textures per cycle; every texture is read back. Optional probe thread and competing load | 2 producers x 24 cycles |
| `vk_upload` | per-phase timing of a frame-by-frame texture upload (allocate, map, copy, submit, wait, free); textures read back | 5 frames |
| `vk_mapbw` | CPU write/read bandwidth of every host-visible memory type; pattern read back per type | 1 MiB x 4 |
| `vk_cuda` | Vulkan-CUDA interop: shared buffer and semaphores in both directions, device UUIDs match; `-s` adds the speed mode | 4 rounds, 1 MiB |
| `vk_churn` | memory allocated right after a quiet period is usable at once, Vulkan and CUDA | 8 rounds |
| `vk_bigalloc` | after a quiet period, two fresh 256 MiB device-local buffers are allocated; the next tiny job must finish within 1 s and a fill of the new buffers must be seen. Buffers stay allocated until the end, so each round uses device memory this run has not touched yet: run it early after the guest boots, as memory used before in the same boot may hide a stall (`run.sh` and `run.ps1` run it first). Fewer rounds run when they do not fit in 3/4 of the device-local heap. A footprint phase then allocates and fills further buffers up to 75% of the heap, so a host that mirrors only part of the guest's memory fails it; it also fails when the driver refuses its first buffer | 3 rounds (1.5 GiB), then up to 75% of the heap |
| `vk_raster` | headless raster throughput on a 3840x2160 offscreen target, from GPU time stamps (wall time per submit beside it): fill (RGBA8, RGBA16F, alpha blend, 4x MSAA with resolve), depth-only fill, bilinear texture rate, tiny indexed triangles, image clears and draw calls with a push-constant change; probe pixels of every submit are checked. Rates count the work submitted, and the checks are sampled: the probes of fill, fill16f, depth, tex, msaa and clear see only checkpoints (the first, about 1/3, about 2/3 and the last layer or clear), so work dropped between two checkpoints is not seen. `-t draws -S 16` also times 16 slices of the draws apart (GPU ns per draw of the first, fastest and slowest slice), to show whether the time per draw is even along the stream. A benchmark, not in the default run: `run.sh --only vk_raster` | 9 tests x 11 submits |
| `vk_game` | costs that slow a game down but no other program here measures, each checked: GPU gap between command buffers submitted one per `vkQueueSubmit` and all in one; frame pacing of 6 submits per frame with 2 frames in flight against the GPU time of the same work; create and destroy time of fences, semaphores, events, query, command and descriptor pools, buffers, memory (64 KiB to 256 MiB, device-local and host-visible), a 1024x1024 image and a compute pipeline; copy rate of each 256 MiB chunk across most of the device-local heap (data checked), so a slow region shows; and whether compute on one queue overlaps a copy on a second queue of the same family and on a transfer-only queue. `-t submit,frames,objects,vram,overlap` picks tests, `-q` is shorter. A benchmark, not in the default run: `run.sh --only vk_game` | about 20 s |
| `vk_compr` | compressed video memory keeps its contents: each round fills a 2048x2048 RGBA8 and a D32 image with a whole-image clear to a ZBC value (black or white, 1.0 or 0.0, which the GPU may keep in the compression bits only) and 24 rectangles of other values, then reads both back right away, after a 1.5 s pause and once more; every pixel is checked. Half of the rounds draw over the previous pattern. On its own it checks the GPU path; it checks the host when the host moves the guest's video memory in the pause: on an Open-IOV host with a `VGSP_DEBUG` module, `echo 3 > /sys/module/vgsp/parameters/gddr6_demote_all` repeated during the run copies every block out of GDDR6 (and the next promotion copies it back), which must go through the compressed kind. Not in the default run: `run.sh --only vk_compr` | 6 rounds, about 12 s |
| `vk_alloc` | cost of the small allocations a renderer makes every frame or level: `vkAllocateMemory` and `vkFreeMemory` of 64 KiB, 256 KiB and 1 MiB, device-local and host-visible; `vkMapMemory` and `vkUnmapMemory` alone on one host-visible allocation of each size, with a pattern written through the first mapping and read back through an untimed mapping after the last timed one; and a command pool created, its first command buffer allocated, begun and ended, and the pool destroyed. Median and maximum of each, in µs, checked for errors. A benchmark, not in the default run: `run.sh --only vk_alloc` | 20 calls of each kind, under 1 s |
| `cu_alloc` | cost of CUDA context creation and of small CUDA allocations: `cuMemAlloc` and `cuMemFree`, `cuMemAllocHost` and `cuMemFreeHost` of 64 KiB, 256 KiB, 1 MiB and 16 MiB; one device allocation of each size is filled with `cuMemsetD32` and read back. Median and maximum of each, in µs; the first `cuInit` and the context creation are measured once, in ms. A benchmark, not in the default run: `run.sh --only cu_alloc` | 20 calls of each kind, under 1 s |
| `gl_tri` | headless desktop GL on the NVIDIA EGL device: shaders, depth test, per-pixel readback | 30 frames |
| `gl_rate` | tiny-draw frame rate, finished and flushed; last frame's pixels checked | 0.5 s per mode |
| `nv_video` | NVENC encode and NVDEC decode, H.264 and HEVC: a CUDA kernel draws 1080p NV12 frames (frame number as a bit bar, a moving square), the encoder reads them from CUDA memory, the decoder writes them back; every decoded frame must carry its own frame number and reach a minimum PSNR. All sessions encode in parallel, then decode in parallel. With `-B`, each direction also reports its setup (`*_setup_ms`: encoder initialised and input mapped, decoder created), steady frames (`*_frames_ms`, `*_steady_fps`) and teardown (`*_teardown_ms`), the longest session of each. `-s 1,4,8 -n 120` is a longer benchmark | 4 sessions x 30 frames per codec |
| `vram_scan` | Two-client isolation check (`check`): a child client fills memory and exits, then a new client takes at least as much and reads it before writing (all zero, no stale pattern) and verifies its own pattern; `fill`, `scan`, `verify` modes for tests between guests; `-m 0` covers all free memory | 256 MiB |

Each program's header comment lists its options, CHECK names and `-B` keys.

## Building

```bash
make -C tools/gpu-tests              # groups whose headers are installed
make -C tools/gpu-tests WERROR=1     # as the fast acceptance lane builds it
make -C tools/gpu-tests spv          # regenerate vk_*_spv.h (glslangValidator)
make -C tools/gpu-tests check-format # tools/.clang-format
make -C tools/gpu-tests windows      # Windows set into build/windows (mingw-w64)
```

Guest packages: `build-essential`, `libvulkan-dev`, and for the GL programs
`libegl-dev` and `libgl-dev`. `nv_video` needs the driver's video libraries at
run time (Ubuntu: `libnvidia-encode-NNN` and `libnvidia-decode-NNN` for driver
branch NNN, which the desktop driver packages pull in) and SKIPs without them.

## Third-party code

`third_party/nv-codec-headers/` holds an unmodified copy of the
[nv-codec-headers](https://git.videolan.org/?p=ffmpeg/nv-codec-headers.git)
12.1.14.0 headers (MIT; NVENC/NVDEC API and the run-time loader). Provenance,
hashes and the update procedure are in its `README.md`, the license text in
its `LICENSE`; both are listed in the repository `SBOM.md`. Everything else
here is BSD-3-Clause.

## Windows guests

`windows/` cross-compiles the portable programs on a Linux host and runs them
in a Windows 10/11 guest over SSH: `vk_lat`, `vk_semlat`, `vk_pairs`,
`vk_upload`, `vk_mapbw`, `vk_churn`, `vk_bigalloc`, `vk_raster`, `vk_game`, `vk_compr` and `vk_alloc` (the last four only with
`--only`), `cu_alloc` (only with `--only`), `nv_video` (CUDA input and, with `-i d3d11`, D3D11 input) and `d3d11_test`
(D3D11 compute, copies and clears, D3D11/Vulkan texture and fence sharing,
D3D11/CUDA buffer sharing). The other programs use Linux interfaces (file
descriptors, `fork`, EGL) and are not built for Windows. See
[windows/README.md](windows/README.md) for the guest VM setup and the host
packages.
