# nv-codec-headers (third party)

Unmodified copy of the headers of
[nv-codec-headers](https://git.videolan.org/?p=ffmpeg/nv-codec-headers.git)
release 12.1.14.0 (NVENC API 12.1), as packaged in Ubuntu 24.04
(`libffmpeg-nvenc-dev` 12.1.14.0-1).

| File | Copyright | License | SHA-256 |
|---|---|---|---|
| `include/ffnvcodec/nvEncodeAPI.h` | 2010-2023 NVIDIA Corporation | MIT | `dbdaa8bcbc2b9325bd24bc68b36170a8432411518040e8d4c8421608cf217425` |
| `include/ffnvcodec/dynlink_cuviddec.h` | 2010-2023 NVIDIA Corporation | MIT | `583811de4cfb34468bc39070c0db6c67e832e48c9a4496208b4cf1a7d013aedc` |
| `include/ffnvcodec/dynlink_nvcuvid.h` | 2010-2023 NVIDIA Corporation | MIT | `59790155910c3556720107385607154205983ad35c5395fcd1cb01af6673a803` |
| `include/ffnvcodec/dynlink_cuda.h` | 2016 Timo Rothenpieler | MIT | `2c74cf9b0ace0503ca18d2c43645d6cb1ec0dd7ea7163f7880bba5141586f275` |
| `include/ffnvcodec/dynlink_loader.h` | 2016 Timo Rothenpieler | MIT | `307713c9e46ab1d3fcb9c456dde8da2967a11003d951cd0efdf1329678ff0934` |

Each file keeps its own license notice; the full text is in `LICENSE`.

They define the NVENC and NVDEC (CUVID) interfaces and a loader that opens
the driver's own libraries at run time (`libcuda.so.1`,
`libnvidia-encode.so.1`, `libnvcuvid.so.1` on Linux; `nvcuda.dll`,
`nvEncodeAPI64.dll`, `nvcuvid.dll` on Windows). `nv_video.c` uses them, so
neither the NVIDIA Video Codec SDK nor FFmpeg is needed. No NVIDIA library or
binary is included.

To update, replace the five files with those of a newer release, update the
version, hashes and copyright lines here and in `LICENSE` and `SBOM.md`, and
check that the NVENC API version still works with the oldest supported guest
driver (API 12.1 needs driver R530 or newer).
