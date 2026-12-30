obj-m += vgsp.o

vgsp-y := \
	main.o \
	mdev_compat.o \
	bar_init.o \
	bar_emulation.o \
	doorbell_eventfd.o \
	bar1_mmu.o \
	gsp_comm.o \
	gsp_emulation.o \
	gsp_rm_emulation.o \
	gsp_sema_service.o \
	gsp_display_engine.o \
	gsp_cuda_bridge.o \
	gsp_rpc_client.o \
	gsp_rpc_integration.o \
	memory.o \
	irq.o \
	migration.o \
	ioctl.o \
	firmware_analyzer.o \
	dynamic_rpc_dispatcher.o \
	gsp_phys_gpu.o \
	gsp_phys_boot.o \
	gsp_phys_vbios.o \
	gsp_phys_fwsec.o \
	gsp_phys_booter.o \
	gsp_phys_verbatim.o \
	architecture/architecture.o \
	version/version.o

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build
# Inside Kbuild (including multi-kernel DKMS builds where uname -r differs from
# the target kernel, and Debian split-header trees), $(srctree) points at the
# exact target kernel header tree.
_VGSP_HDR_DIR := $(if $(srctree),$(srctree),$(KDIR))

VGSP_DEBUG ?= 0
VGSP_NOVA_CORE ?= 1
VGSP_RUST ?= 0
VGSP_HOST_VIDEO ?= 1
ifdef VGSP_EXP_HOST_VIDEO
VGSP_HOST_VIDEO := $(VGSP_EXP_HOST_VIDEO)
endif
VGSP_HOST_ARCH := $(if $(ARCH),$(ARCH),$(shell uname -m))
VGSP_KVM_INTR_VIEW ?= $(if $(filter x86 x86_64 i386 i686,$(VGSP_HOST_ARCH)),1,0)

ifeq ($(VGSP_KVM_INTR_VIEW),1)
vgsp-y += intr_view.o
ccflags-y += -DCONFIG_VFIO_VGSP_KVM_INTR_VIEW=1
endif

ifeq ($(VGSP_NOVA_CORE),1)
vgsp-y += vgsp_nova_core.o
ccflags-y += -DCONFIG_VFIO_VGSP_NOVA_CORE=1
endif

ifeq ($(VGSP_RUST),1)
ifneq ($(KERNELRELEASE),)
	vgsp-y += rust/vgsp_rust_iso.o
ccflags-y += -DCONFIG_VFIO_VGSP_RUST=1
RUSTC ?= rustc
ifneq ($(CONFIG_CFI)$(CONFIG_CFI_CLANG),)
$(error VGSP_RUST=1 does not support kCFI kernels (CONFIG_CFI) yet)
endif
# The bare-metal target must be installed: its core library is needed.
_vgsp_rust_tgt = $(shell test -d "$$(MAKEFLAGS= $(RUSTC) --print sysroot)/lib/rustlib/$(1)" && echo --target=$(1))
ifeq ($(ARCH),arm64)
_VGSP_RUST_TGT := $(call _vgsp_rust_tgt,aarch64-unknown-none-softfloat)
ifeq ($(_VGSP_RUST_TGT),)
$(error VGSP_RUST=1 needs the aarch64-unknown-none-softfloat Rust target: rustup target add aarch64-unknown-none-softfloat)
endif
_VGSP_RUST_FLAGS := $(_VGSP_RUST_TGT) --edition=2021 --crate-type=lib --emit=obj -O --cfg 'feature="kernel-obj"' -C panic=abort -C code-model=small -C relocation-model=pic -C target-feature=-neon
else
_VGSP_RUST_TGT := $(call _vgsp_rust_tgt,x86_64-unknown-none)
ifeq ($(_VGSP_RUST_TGT),)
$(error VGSP_RUST=1 needs the x86_64-unknown-none Rust target: rustup target add x86_64-unknown-none)
endif
_VGSP_RUST_FLAGS := $(_VGSP_RUST_TGT) --edition=2021 --crate-type=lib --emit=obj -O --cfg 'feature="kernel-obj"' -C panic=abort -C code-model=kernel -C relocation-model=static -C no-redzone=yes
# The code generation settings the kernel uses for its own Rust code (top
# Makefile, arch/x86/Makefile), so objtool accepts the object. Headers that
# do not export the Rust variants of a flag get the same flag spelled out.
# Some are -Z flags; the kernel enables them on stable rustc the same way.
_vgsp_comma := ,
_VGSP_RUSTC_VER := $(shell MAKEFLAGS= $(RUSTC) --version 2>/dev/null | awk '{ split($$2, v, "."); print v[1] * 10000 + v[2] * 100 }')
ifdef CONFIG_MITIGATION_RETHUNK
_VGSP_RUST_FLAGS += $(or $(RETHUNK_RUSTFLAGS),-Zfunction-return=thunk-extern)
endif
ifdef CONFIG_X86_KERNEL_IBT
_VGSP_RUST_FLAGS += -Zcf-protection=branch
endif
# No jump tables: objtool rejects their indirect jumps under retpoline and
# IBT. The Rust retpoline flags would not match the prebuilt core library.
ifneq ($(CONFIG_MITIGATION_RETPOLINE)$(CONFIG_X86_KERNEL_IBT),)
_VGSP_RUST_FLAGS += $(shell MAKEFLAGS= $(RUSTC) -Cjump-tables=n --print cfg >/dev/null 2>&1 && echo -Cjump-tables=n || echo -Zno-jump-tables)
endif
ifdef CONFIG_FRAME_POINTER
_VGSP_RUST_FLAGS += -Cforce-frame-pointers=y
# rustc before 1.98 needs this as well (see the kernel's top Makefile).
_VGSP_RUST_FLAGS += $(shell test "0$(_VGSP_RUSTC_VER)" -ge 19800 || echo -Zllvm_module_flag=frame-pointer:u32:2:max)
endif
ifdef CONFIG_CALL_PADDING
_VGSP_RUST_FLAGS += $(or $(PADDING_RUSTFLAGS),-Zpatchable-function-entry=$(CONFIG_FUNCTION_PADDING_BYTES)$(_vgsp_comma)$(CONFIG_FUNCTION_PADDING_BYTES))
endif
endif
$(obj)/rust/vgsp_rust_iso.o: $(src)/rust/src/lib.rs $(src)/rust/src/rpc.rs $(src)/rust/src/gmmu.rs $(src)/rust/src/vram.rs $(src)/rust/src/nova_abi.rs FORCE
	@mkdir -p $(dir $@)
	MAKEFLAGS= RUSTC_BOOTSTRAP=1 $(RUSTC) $(_VGSP_RUST_FLAGS) -o $@ $(src)/rust/src/lib.rs $(cmd_objtool)
	@echo "cmd_$@ := $(RUSTC) $(_VGSP_RUST_FLAGS) -o $@ $(src)/rust/src/lib.rs" > $(dir $@).$(notdir $@).cmd
endif
endif

ifeq ($(VGSP_HOST_VIDEO),1)
vgsp-y += vgsp_host_video.o
ccflags-y += -DCONFIG_VFIO_VGSP_HOST_VIDEO=1 -DCONFIG_VFIO_VGSP_EXP_HOST_VIDEO=1
ifneq ($(wildcard $(_VGSP_HDR_DIR)/include/linux/irqchip/irq-msi-lib.h),)
ccflags-y += -DVGSP_HAVE_MSI_PARENT_LIB=1
endif
ifneq ($(shell grep -q "(\*map_phys)" $(_VGSP_HDR_DIR)/include/linux/dma-map-ops.h 2>/dev/null && echo 1),)
ccflags-y += -DVGSP_HAVE_DMA_MAP_PHYS=1
endif
endif

ifneq ($(shell grep -qw "zap_special_vma_range" $(_VGSP_HDR_DIR)/include/linux/mm.h 2>/dev/null && echo 1),)
ccflags-y += -DVGSP_HAVE_ZAP_SPECIAL_VMA_RANGE=1
endif
ifneq ($(shell grep -q "struct file \*kvm;" $(_VGSP_HDR_DIR)/include/linux/vfio.h 2>/dev/null && echo 1),)
ccflags-y += -DVGSP_HAVE_VFIO_KVM_FILE=1
endif
ifneq ($(shell grep -q "kvm_write_track_add_gfn.struct file \*" $(_VGSP_HDR_DIR)/arch/x86/include/asm/kvm_page_track.h 2>/dev/null && echo 1),)
ccflags-y += -DVGSP_HAVE_KVM_PAGE_TRACK_FILE=1
endif
ifneq ($(shell grep -qw "support_driver_override" $(_VGSP_HDR_DIR)/include/linux/device/driver.h 2>/dev/null && echo 1),)
ccflags-y += -DVGSP_HAVE_DRIVER_SUPPORT_OVERRIDE=1
endif
ifneq ($(shell grep -qw "hrtimer_setup" $(_VGSP_HDR_DIR)/include/linux/hrtimer.h 2>/dev/null && echo 1),)
ccflags-y += -DVGSP_HAVE_HRTIMER_SETUP=1
endif

ccflags-y += -I$(src)/include -I$(src)/architecture -I$(src)/version -DVGSP_DEBUG=$(VGSP_DEBUG) -Wall -Wextra -Wno-error -Wno-unused-parameter -Wno-unused-function

# mdev dependencies
KBUILD_MODPOST_WARN := 1

# Use symbols from host nvidia.ko when the optional OpenRM submodule is built
_NV_SYMVERS := $(abspath $(src)/../nvidia-open-gpu-kernel-modules/kernel-open/Module.symvers)
ifneq ($(wildcard $(_NV_SYMVERS)),)
KBUILD_EXTRA_SYMBOLS := $(_NV_SYMVERS)
endif

# Use $(CURDIR), NOT $(PWD): when invoked via the top-level Makefile
# (make -C kernel), $(PWD) still points at the caller's directory and kbuild
# silently builds nothing (the "stale .ko" trap).
all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules_install
	depmod -a $(KVER)

# Verify release builds (VGSP_DEBUG=0) strip arbitrary guest memory, fault
# injection, and diagnostic debugfs/module_param attack surfaces.
# Debug info is stripped first: member names of kernel headers (for example
# kvm_x86_ops.inject_irq) are not hooks of this module.
elf-audit: vgsp.ko
	@echo "Auditing vgsp.ko (VGSP_DEBUG=$(VGSP_DEBUG))..."
	@if [ "$(VGSP_DEBUG)" != "0" ]; then \
		echo "SKIP: elf-audit enforces release surface (VGSP_DEBUG=0)"; \
	else \
		objcopy --strip-debug --remove-section=.BTF vgsp.ko vgsp-audit.ko || exit 1; \
		BAD=$$(strings vgsp-audit.ko | grep -E '^(parm=)?(poke_guest|dump_guest|scan_guest_ram|scan_vidmem|scan_seq|shadow_dump|shadow_scan|poke_fill|poke_vidmem|fill_vidmem|dump_vidmem|dump_bar0|scan_bar0|gsp_phys_fault_inject|grfaultpoke|oserrlog|inject_irq|rmpost|vgsp-vdisp|gsp-phys-va-read|gsp-phys-pgraph-rw|gsp-phys-gr-raw|gsp-phys-gr-override|gsp-phys-mme-dump|gsp-phys-ds-spy|gsp-phys-ctx-read|gsp-phys-ctx-dump|gsp-phys-pbdma|gsp-phys-userd-set)(:|$$)' | sort -u); \
		rm -f vgsp-audit.ko; \
		if [ -n "$$BAD" ]; then \
			echo "ELF AUDIT FAIL: forbidden debug hooks present in release vgsp.ko:"; \
			echo "$$BAD"; \
			exit 1; \
		fi; \
		NPARAMS=$$(modinfo -p vgsp.ko | wc -l); \
		echo "ELF AUDIT PASS: 0 forbidden debug hooks, $$NPARAMS operational module_params"; \
	fi

.PHONY: all clean install elf-audit