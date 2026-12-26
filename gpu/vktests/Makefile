# vktests -- Vulkan execution tests for Windows-on-Apple-Silicon.
#
# Sibling of gpu/vkprobe. Same rules: pure C99, no Vulkan SDK headers (see
# vkmini.h), every Vulkan entry point resolved dynamically from vulkan-1.dll,
# -mconsole (NOT -municode: these define main(), and -municode selects the GUI
# CRT startup object, which then fails to link with `undefined symbol:
# wWinMain`).
#
#   vkcompute-{x64,arm64}.exe   headless: runs a SPIR-V compute shader and
#                               verifies the results numerically
#   vkcube-{x64,arm64}.exe      windowed: Win32 surface + swapchain + spinning
#                               cube; --frames N for a non-interactive smoke test
#   vkladder-{x64,arm64}.exe    compute readback ladder, one rung per run
#   wtrun-{x64,arm64}.exe       runs one program with stdout/stderr on
#                               write-through files (crash-proof capture)
#   vkg6-{x64,arm64}.exe        headless: step G6 of the M4 plan (session 191):
#                               layered targets, parameter-buffer growth,
#                               firmware timestamps, out-of-bounds reads, each
#                               picture against an exact CPU reference
#
#   vkcube-linux-aarch64, vkladder-linux-aarch64 (`make linux`, run on an
#   AArch64 glibc builder such as the j873-builder Lima VM): the same sources,
#   offscreen only, Vulkan via dlopen("libvulkan.so.1"); see vkplat_posix.h.
#
# `make check` asserts machine type and that the import table contains only
# system DLLs. That audit is not ceremony -- the equivalent one in gpu/vkprobe
# has caught three real packaging bugs here. vkcube legitimately imports
# user32/gdi32, so the audit allows those by name rather than being weakened to
# a pass-anything check: anything outside the allow-list still fails the build.

TOOLCHAINS ?= $(HOME)/toolchains
TOOLCHAIN  ?= $(TOOLCHAINS)/llvm-mingw/bin
CC_X64     := $(TOOLCHAIN)/x86_64-w64-mingw32-clang
CC_ARM64   := $(TOOLCHAIN)/aarch64-w64-mingw32-clang
STRIP      := $(TOOLCHAIN)/llvm-strip
OBJDUMP    := $(TOOLCHAIN)/llvm-objdump
GLSLANG    ?= /opt/homebrew/bin/glslangValidator

CFLAGS := -std=c99 -O2 -Wall -Wextra -mconsole

BINS := vkcompute-x64.exe vkcompute-arm64.exe vkcube-x64.exe vkcube-arm64.exe \
        vkladder-x64.exe vkladder-arm64.exe wtrun-x64.exe wtrun-arm64.exe \
        vkg6-x64.exe vkg6-arm64.exe
LINUX_BINS := vkcube-linux-aarch64 vkladder-linux-aarch64
CC_LINUX ?= cc

# System DLLs these binaries are allowed to import. Anything else is a
# packaging bug: a non-system runtime DLL (libwinpthread, libunwind, ...) means
# the binary will not start on a clean target, and a static vulkan-1.dll import
# means it cannot report "no Vulkan installed" -- it would just fail to load.
ALLOWED_DLLS := KERNEL32.dll|msvcrt.dll|api-ms-win-crt|ucrtbase.dll|USER32.dll|GDI32.dll

all: $(BINS)

# --- SPIR-V --------------------------------------------------------------
# Generated headers are committed so the build does not require glslang, but
# they are always regenerable from the .comp/.vert/.frag sources next to them.
# `--vn` emits `const uint32_t NAME[]`; the sed makes it `static const` so the
# array has internal linkage and the compiler can drop it if unused.
shaders: vkcompute_comp.h vkcube_vert.h vkcube_frag.h vktex_vert.h vktex_frag.h \
         vkg6_rect_vert.h vkg6_rect_layer_vert.h vkg6_rect_frag.h vkg6_spin_comp.h vkg6_oob_comp.h

vkcompute_comp.h: vkcompute.comp
	$(GLSLANG) -V --vn vkcompute_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

vkcube_vert.h: vkcube.vert
	$(GLSLANG) -V --vn vkcube_vert_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

vkcube_frag.h: vkcube.frag
	$(GLSLANG) -V --vn vkcube_frag_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

vktex_vert.h: vktex.vert
	$(GLSLANG) -V --vn vktex_vert_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

vktex_frag.h: vktex.frag
	$(GLSLANG) -V --vn vktex_frag_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

# vkg6: SPIR-V 1.5 (Vulkan 1.2) for ShaderLayer and PhysicalStorageBuffer64.
vkg6_%_vert.h: vkg6_%.vert
	$(GLSLANG) -V --target-env vulkan1.2 --vn $(basename $@)_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

vkg6_%_frag.h: vkg6_%.frag
	$(GLSLANG) -V --target-env vulkan1.2 --vn $(basename $@)_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

vkg6_%_comp.h: vkg6_%.comp
	$(GLSLANG) -V --target-env vulkan1.2 --vn $(basename $@)_spv -o $@ $<
	sed -i '' 's/^const uint32_t/static const uint32_t/' $@

# --- binaries ------------------------------------------------------------
vkcompute-x64.exe: vkcompute.c vkmini.h vkfault.h vkcompute_comp.h
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkcompute-arm64.exe: vkcompute.c vkmini.h vkfault.h vkcompute_comp.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkcube-x64.exe: vkcube.c vkmini.h vkfault.h vksha256.h vkcube_vert.h vkcube_frag.h vktex_vert.h vktex_frag.h
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32 -luser32 -lgdi32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkcube-arm64.exe: vkcube.c vkmini.h vkfault.h vksha256.h vkcube_vert.h vkcube_frag.h vktex_vert.h vktex_frag.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32 -luser32 -lgdi32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkladder-x64.exe: vkladder.c vkmini.h vkfault.h vksha256.h vkcompute_const_comp.h
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkladder-arm64.exe: vkladder.c vkmini.h vkfault.h vksha256.h vkcompute_const_comp.h
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

wtrun-x64.exe: wtrun.c
	$(CC_X64) $(CFLAGS) -o $@ $< -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

wtrun-arm64.exe: wtrun.c
	$(CC_ARM64) $(CFLAGS) -o $@ $< -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

VKG6_DEPS := vkg6.c vkmini.h vkmini_g6.h vksha256.h vkg6_scene.h vkg6_rect_vert.h vkg6_rect_layer_vert.h \
             vkg6_rect_frag.h vkg6_spin_comp.h vkg6_oob_comp.h

vkg6-x64.exe: $(VKG6_DEPS)
	$(CC_X64) $(CFLAGS) -o $@ vkg6.c -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

vkg6-arm64.exe: $(VKG6_DEPS)
	$(CC_ARM64) $(CFLAGS) -o $@ vkg6.c -lkernel32
	cp $@ $(@:.exe=.unstripped.exe)
	$(STRIP) $@

# vkg6's host checks (no GPU): vkmini_g6.h against a real vulkan_core.h (VULKAN_INCLUDE, e.g. a Mesa tree's
# include/), and vkg6's scenes and expected pictures against a rasteriser (vkg6_scene_check.c).
VULKAN_INCLUDE ?= $(error set VULKAN_INCLUDE to a folder with vulkan/vulkan_core.h)
HOST_CC ?= cc
g6-check:
	python3 vkmini_g6_check.py $(VULKAN_INCLUDE) $(HOST_CC)
	$(HOST_CC) -std=c99 -O2 -Wall -Wextra -o vkg6_scene_check vkg6_scene_check.c
	./vkg6_scene_check

# --- Linux AArch64 (offscreen only) ---------------------------------------
LINUX_CFLAGS := -std=c99 -O2 -Wall -Wextra

linux: $(LINUX_BINS)

vkcube-linux-aarch64: vkcube.c vkmini.h vkplat_posix.h vksha256.h vkcube_vert.h vkcube_frag.h vktex_vert.h vktex_frag.h
	$(CC_LINUX) $(LINUX_CFLAGS) -o $@ $< -ldl -lpthread -lm

vkladder-linux-aarch64: vkladder.c vkmini.h vkplat_posix.h vksha256.h vkcompute_const_comp.h
	$(CC_LINUX) $(LINUX_CFLAGS) -o $@ $< -ldl -lpthread -lm

# --- audit ---------------------------------------------------------------
check: all
	@test -x "$(OBJDUMP)" || { echo "FAIL: llvm-objdump not executable: $(OBJDUMP)"; exit 1; }
	@for f in $(BINS); do \
	  echo "== $$f"; file $$f; \
	  $(OBJDUMP) -p $$f | grep -i 'DLL Name' | sed 's/^/   /'; \
	  bad=`$(OBJDUMP) -p $$f | grep -i 'DLL Name' | sed 's/.*DLL Name: //' | \
	       grep -viE '^($(ALLOWED_DLLS))' || true`; \
	  if [ -n "$$bad" ]; then echo "   FAIL: unexpected import(s): $$bad"; exit 1; fi; \
	  if $(OBJDUMP) -p $$f | grep -qiE 'vulkan-1\.dll'; then \
	    echo "   FAIL: static vulkan-1.dll import (must be LoadLibrary-only)"; exit 1; fi; \
	done
	@echo "== machine types"
	@file vkcompute-arm64.exe vkcube-arm64.exe vkladder-arm64.exe wtrun-arm64.exe vkg6-arm64.exe | grep -q 'Aarch64' || \
	  { echo "FAIL: arm64 binaries are not Aarch64"; exit 1; }
	@file vkcompute-x64.exe vkcube-x64.exe vkladder-x64.exe wtrun-x64.exe vkg6-x64.exe | grep -q 'x86-64' || \
	  { echo "FAIL: x64 binaries are not x86-64"; exit 1; }
	@echo "vktests: audit passed"

sha:
	@shasum -a 256 $(BINS)

clean:
	rm -f $(BINS) $(BINS:.exe=.unstripped.exe) $(LINUX_BINS) vkg6_scene_check

.PHONY: all shaders check sha clean linux g6-check
