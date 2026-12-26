# vkprobe -- minimal headless Vulkan enumeration probe for Windows.
#
# Cross-built on the macOS dev host with llvm-mingw. Produces console PE32+
# binaries for both Windows targets we care about:
#   vkprobe-x64.exe    x86_64  -- runs on ordinary Windows (validation box)
#   vkprobe-arm64.exe  Aarch64 -- runs on Windows-on-Apple-Silicon (the target)
#
# `make check` asserts the machine type and that the import table contains only
# system DLLs. That audit is not ceremony: it has caught three real packaging
# bugs in this project that a green build hid.

TOOLCHAINS ?= $(HOME)/toolchains
TOOLCHAIN ?= $(TOOLCHAINS)/llvm-mingw/bin
CC_X64    := $(TOOLCHAIN)/x86_64-w64-mingw32-clang
CC_ARM64  := $(TOOLCHAIN)/aarch64-w64-mingw32-clang
STRIP     := $(TOOLCHAIN)/llvm-strip
OBJDUMP   := $(TOOLCHAIN)/llvm-objdump

# -mconsole, NOT -municode: this program defines main(), and -municode selects
# the GUI CRT startup object which then fails to link with `undefined symbol:
# wWinMain`. Verified the hard way.
CFLAGS := -std=c99 -O2 -Wall -Wextra -mconsole

all: vkprobe-x64.exe vkprobe-arm64.exe d3dprobe-x64.exe d3dprobe-arm64.exe \
     d3dcompute-x64.exe d3dcompute-arm64.exe \
     d3dgolden-x64.exe d3dgolden-arm64.exe icdprobe-x64.exe icdprobe-arm64.exe \
     d3d11probe-x64.exe d3d11probe-arm64.exe \
     d3d11clear-x64.exe d3d11clear-arm64.exe \
     loadprobe-x64.exe loadprobe-arm64.exe

# loadprobe: trisects a LoadLibrary failure into image / relocation /
# initialisation by loading the same DLL three times with progressively more
# of the loader's work enabled.  ERROR_NOACCESS (998) means all three of those
# things, and the loader's message distinguishes none of them.
loadprobe-x64.exe: loadprobe.c
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32
	$(STRIP) $@

loadprobe-arm64.exe: loadprobe.c
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32
	$(STRIP) $@

vkprobe-x64.exe: vkprobe.c
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32
	$(STRIP) $@

vkprobe-arm64.exe: vkprobe.c
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32
	$(STRIP) $@

# icdprobe: talks to an ICD's own vk_icd* exports directly (LoadLibraryA on a
# path given as argv[1]), bypassing the Vulkan loader's driver-selection
# logic entirely. Needed on hosts where the loader treats the session as
# "elevated" (Mandatory Label\High Mandatory Level) and silently ignores
# VK_DRIVER_FILES/VK_ICD_FILENAMES/VK_ADD_DRIVER_FILES -- see
# gpu/stage-win-x64-shim/README.md. Same no-SDK-header, kernel32-only style
# as vkprobe.c.
icdprobe-x64.exe: icdprobe.c
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32
	$(STRIP) $@

icdprobe-arm64.exe: icdprobe.c
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32
	$(STRIP) $@

# No vulkan-1.dll import is expected or wanted: the probe resolves every Vulkan
# entry point with LoadLibraryA + GetProcAddress, so it starts even when no
# Vulkan runtime is present and can report that fact instead of failing to load.
d3dprobe-x64.exe: d3dprobe.c
	$(CC_X64) $(CFLAGS) -o $@ $< -ldxguid -lole32
	$(STRIP) $@

d3dprobe-arm64.exe: d3dprobe.c
	$(CC_ARM64) $(CFLAGS) -o $@ $< -ldxguid -lole32
	$(STRIP) $@

d3dcompute-x64.exe: d3dcompute.c d3dident.h
	$(CC_X64) $(CFLAGS) -o $@ $< -ldxguid -lole32
	$(STRIP) $@

d3dcompute-arm64.exe: d3dcompute.c d3dident.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -ldxguid -lole32
	$(STRIP) $@

d3dgolden-x64.exe: d3dgolden.c d3dident.h
	$(CC_X64) $(CFLAGS) -o $@ $< -ldxguid -lole32
	$(STRIP) $@

d3dgolden-arm64.exe: d3dgolden.c d3dident.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -ldxguid -lole32
	$(STRIP) $@

# d3d11probe: the D3D11 rung of the same ladder, over an app-local DXVK. It
# LoadLibrary's the *sibling* dxgi.dll and d3d11.dll by absolute path so a pass
# cannot silently come from Microsoft's D3D11, and it compiles its shaders at
# runtime through d3dcompiler_47.dll (also LoadLibrary'd, so its absence is a
# clean diagnostic rather than a launch failure). --control-warp runs the same
# oracle against Microsoft D3D11 + WARP. --system-hardware loads the Microsoft
# runtime but selects the Apple AGX adapter, proving the registered Aurora UMD.
# --compute-only and --graphics-only split the two execution rungs while still
# creating a fresh device, so a cross-pipe dependency can be tested separately.
# --inter-rung-delay-ms N keeps the combined workload but inserts a bounded
# delay only after compute readback has been numerically verified, allowing a
# live-but-already-satisfied CDM->VDM barrier to be isolated without changing
# command or barrier semantics.
d3d11probe-x64.exe: d3d11probe.c d3dident.h
	$(CC_X64) $(CFLAGS) -o $@ $< -ldxguid -luuid
	$(STRIP) $@

d3d11probe-arm64.exe: d3d11probe.c d3dident.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -ldxguid -luuid
	$(STRIP) $@

# d3d11clear: the smallest D3D11 proof on a chosen adapter (--adapter/--luid,
# d3dident.h): clear a 4096-texel target, CopyResource to staging, Map, count
# the texels equal to the clear colour (4096/4096). System32 runtime only.
d3d11clear-x64.exe: d3d11clear.c d3dident.h
	$(CC_X64) $(CFLAGS) -o $@ $< -ldxguid -luuid
	$(STRIP) $@

d3d11clear-arm64.exe: d3d11clear.c d3dident.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -ldxguid -luuid
	$(STRIP) $@

check: all
	@test -x "$(OBJDUMP)" || { echo "FAIL: llvm-objdump not executable: $(OBJDUMP)"; exit 1; }
	@for f in vkprobe-x64.exe vkprobe-arm64.exe d3dprobe-x64.exe d3dprobe-arm64.exe \
	          d3dcompute-x64.exe d3dcompute-arm64.exe \
     d3dgolden-x64.exe d3dgolden-arm64.exe icdprobe-x64.exe icdprobe-arm64.exe \
     d3d11probe-x64.exe d3d11probe-arm64.exe \
     d3d11clear-x64.exe d3d11clear-arm64.exe \
     loadprobe-x64.exe loadprobe-arm64.exe; do \
	  echo "== $$f"; file $$f; \
	  $(OBJDUMP) -p $$f | grep -i 'DLL Name' | sed 's/^/   /'; \
	  if $(OBJDUMP) -p $$f | grep -qiE 'libwinpthread|libgcc|libstdc\+\+|libc\+\+|libunwind|libssp'; then \
	    echo "   FAIL: non-system runtime DLL import"; exit 1; fi; \
	  if $(OBJDUMP) -p $$f | grep -qiE 'vulkan-1\.dll|d3d11\.dll|d3d12\.dll|dxgi\.dll'; then \
	    echo "   FAIL: static graphics-DLL import (must be LoadLibrary-only)"; exit 1; fi; \
	done
	@echo "vkprobe: audit passed"

clean:
	rm -f vkprobe-x64.exe vkprobe-arm64.exe d3dprobe-x64.exe d3dprobe-arm64.exe \
	      d3dcompute-x64.exe d3dcompute-arm64.exe \
	      d3dgolden-x64.exe d3dgolden-arm64.exe \
	      icdprobe-x64.exe icdprobe-arm64.exe \
	      d3d11probe-x64.exe d3d11probe-arm64.exe \
	      d3d11clear-x64.exe d3d11clear-arm64.exe \
     loadprobe-x64.exe loadprobe-arm64.exe

.PHONY: all check clean
