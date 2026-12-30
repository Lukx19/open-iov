# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2026 Open-IOV contributors
#
# Guest GPU tests: build in the guest (or on a bare-metal reference host)
# with only a C compiler and the Vulkan/EGL/GL development headers. CUDA,
# NVENC and NVDEC are loaded at run time (dlopen), so no CUDA toolkit or
# video SDK is needed; nv_video uses the headers in third_party/.
#
#   make            build every program whose headers are installed
#   make vk|gl|cuda build one group
#   make windows    cross-compile the Windows set (windows/build.sh, mingw-w64)
#   make spv        regenerate the SPIR-V headers (needs glslangValidator)
#   make check-format
#   make clean
#
# Binaries go to $(OUT) (default ./build). WERROR=1 adds -Werror.

CC ?= cc
OUT ?= build
CFLAGS ?= -O2
CFLAGS += -std=gnu11 -Wall -Wextra -pthread
ifeq ($(WERROR),1)
CFLAGS += -Werror
endif
CLANG_FORMAT ?= clang-format
GLSLANG ?= glslangValidator

VK_PROGS := vk_chain vk_sync vk_lat vk_semlat vk_pairs vk_upload vk_mapbw vk_cuda vk_churn \
	vk_bigalloc vk_raster vk_game vk_compr vk_alloc
GL_PROGS := gl_tri gl_rate
CUDA_PROGS := vram_scan nv_video cu_alloc
# Shader sources: NAME.comp becomes NAME_spv.h, NAME.vert and NAME.frag become
# NAME_vert_spv.h and NAME_frag_spv.h (array NAME_spv, NAME_vert_spv, ...).
SPV_SOURCES := vk_step.comp vk_flops.comp vk_raster.vert vk_raster_color.frag vk_raster_tex.frag
SPV_HEADERS := vk_step_spv.h vk_flops_spv.h vk_raster_vert_spv.h vk_raster_color_frag_spv.h \
	vk_raster_tex_frag_spv.h

HAVE_VK := $(shell test -f /usr/include/vulkan/vulkan.h && echo 1)
HAVE_GL := $(shell test -f /usr/include/EGL/egl.h -a -f /usr/include/GL/gl.h && echo 1)

ALL_GROUPS := cuda
ifeq ($(HAVE_VK),1)
ALL_GROUPS += vk
endif
ifeq ($(HAVE_GL),1)
ALL_GROUPS += gl
endif

VK_LIBS := -lvulkan -ldl -lm
GL_LIBS := -lEGL -lGL -lm
CUDA_LIBS := -ldl -lm
NV_CODEC_INCLUDE := -isystem third_party/nv-codec-headers/include

HEADERS := gpu_test.h gpu_test_vk.h gpu_test_cuda.h $(SPV_HEADERS)
SOURCES := $(wildcard *.c)
FORMAT_FILES := $(SOURCES) gpu_test.h gpu_test_vk.h gpu_test_cuda.h windows/d3d11_test.c

.PHONY: all vk gl cuda windows spv check-format clean list

all: $(ALL_GROUPS)

vk: $(addprefix $(OUT)/,$(VK_PROGS))
gl: $(addprefix $(OUT)/,$(GL_PROGS))
cuda: $(addprefix $(OUT)/,$(CUDA_PROGS))

list:
	@echo $(VK_PROGS) $(GL_PROGS) $(CUDA_PROGS)

$(OUT):
	mkdir -p $(OUT)

$(addprefix $(OUT)/,$(VK_PROGS)): $(OUT)/%: %.c $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(VK_LIBS)

$(addprefix $(OUT)/,$(GL_PROGS)): $(OUT)/%: %.c $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) -o $@ $< $(GL_LIBS)

$(addprefix $(OUT)/,$(CUDA_PROGS)): $(OUT)/%: %.c $(HEADERS) | $(OUT)
	$(CC) $(CFLAGS) $(NV_CODEC_INCLUDE) -o $@ $< $(CUDA_LIBS)

windows:
	WERROR=$(WERROR) ./windows/build.sh $(OUT)/windows

# The generated headers are committed so a build needs no shader compiler.
spv:
	for src in $(SPV_SOURCES); do \
		case $$src in \
		*.comp) name=$${src%.comp} ;; \
		*) name=$$(printf '%s' "$$src" | tr . _) ;; \
		esac; \
		tmp=$$(mktemp) || exit 1; \
		$(GLSLANG) -V --target-env vulkan1.2 --vn $${name}_spv -o "$$tmp" $$src || \
			{ rm -f "$$tmp"; exit 1; }; \
		{ printf '// SPDX-License-Identifier: BSD-3-Clause\n'; \
		  printf '// Copyright (c) 2026 Open-IOV contributors\n//\n'; \
		  printf '// Generated from %s by glslangValidator (make spv). Do not edit.\n' $$src; \
		  cat "$$tmp"; } > $${name}_spv.h; \
		rm -f "$$tmp"; \
	done

check-format:
	$(CLANG_FORMAT) --dry-run --Werror --style=file:../.clang-format $(FORMAT_FILES)

clean:
	rm -rf $(OUT)
