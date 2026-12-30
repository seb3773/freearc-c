# cls-tovyct - Free Pascal 64-bit CLS v0.11 plugin "cls-tovyct" (tovyCT 1.2.0)
#
# Targets:
#   all      build Linux x86_64, Windows x64 and Linux ARM64 plugins
#   linux    build/linux/cls-tovyct.so
#   win64    build/win64/cls-tovyct.dll
#   arm64    build/linux-arm64/cls-tovyct.so
#   clean    remove build/

SHELL := /bin/sh

DELIV_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
UP        ?= $(abspath $(DELIV_DIR)/../third_party/tovyct)
CLS_DIR   ?= $(abspath $(DELIV_DIR)/../../src/Compression/_CLS)
SRC       := $(UP)/src
CSRC      := $(UP)/src/c
BSC       := $(UP)/third_party/libbsc/src
SAIS      := $(UP)/third_party/libsais
PJA       := $(UP)/third_party/pjablake3
BUILD     ?= $(abspath $(DELIV_DIR)/../build/obj_tovyct)

CLS_PAS   := $(CLS_DIR)/cls.pas
UNITS_SRC := $(DELIV_DIR)/tovyct_opts.pas \
             $(DELIV_DIR)/tovyct_probe.pas \
             $(DELIV_DIR)/tovyct_io.pas \
             $(DELIV_DIR)/tovyct_codec.pas \
             $(DELIV_DIR)/tovyct_tvc1.pas \
             $(DELIV_DIR)/tovyct_heap.pas \
             $(DELIV_DIR)/cls_tovyct.lpr
UPSTREAM_PAS := $(wildcard $(SRC)/*.pas) $(wildcard $(SRC)/*.inc) \
                $(wildcard $(PJA)/*.pas) $(wildcard $(PJA)/*.inc) \
                $(CLS_PAS) $(UNITS_SRC)

FPC          ?= /usr/bin/fpc
PPCX64       ?= /usr/bin/ppcx64
PPCROSSA64   ?= $(HOME)/.local/fpc/bin/ppcrossa64
PPCROSSRV64  ?= $(HOME)/.local/fpc-3.3.1/lib/fpc/3.3.1/ppcrossrv64
GCC          ?= gcc
GXX          ?= g++
WIN_GCC      ?= x86_64-w64-mingw32-gcc
WIN_GXX      ?= x86_64-w64-mingw32-g++
ARM_GCC      ?= aarch64-linux-gnu-gcc
ARM_GXX      ?= aarch64-linux-gnu-g++
RISCV64_GCC  ?= riscv64-linux-gnu-gcc
RISCV64_GXX  ?= riscv64-linux-gnu-g++
STRIP        ?= strip
WIN_STRIP    ?= x86_64-w64-mingw32-strip
ARM_STRIP    ?= aarch64-linux-gnu-strip
RISCV64_STRIP ?= riscv64-linux-gnu-strip
AR           ?= ar
WIN_AR       ?= x86_64-w64-mingw32-ar
ARM_AR       ?= aarch64-linux-gnu-ar
RISCV64_AR   ?= riscv64-linux-gnu-ar

LINUX_RTL    ?= /usr/lib/x86_64-linux-gnu/fpc/3.2.2/units/x86_64-linux/rtl
WIN64_RTL    ?= $(HOME)/.local/fpc/units/x86_64-win64/rtl
ARM64_RTL    ?= $(HOME)/.local/fpc/units/aarch64-linux/rtl
RISCV64_RTL  ?= $(HOME)/.local/fpc-3.3.1/lib/fpc/3.3.1/units/riscv64-linux/rtl
FPC_SRC      ?= /usr/share/fpcsrc/3.2.2

# Portable C/C++ flags: no -march=native, no host tuning, so the streams are
# byte-identical across Linux x86_64, Windows x64 and Linux ARM64.
CFLAGS_COMMON   := -O3 -ffunction-sections -fdata-sections -fno-stack-protector
CXXFLAGS_COMMON := $(CFLAGS_COMMON) -DLIBBSC_NO_UNALIGNED_ACCESS
CFLAGS_LINUX    := $(CFLAGS_COMMON) -fPIC -DTVCT_PORTABLE
CXXFLAGS_LINUX  := $(CXXFLAGS_COMMON) -fPIC -DTVCT_PORTABLE
CFLAGS_WIN      := $(CFLAGS_COMMON) -DTVCT_PORTABLE
CXXFLAGS_WIN    := $(CXXFLAGS_COMMON) -DTVCT_PORTABLE
CFLAGS_ARM      := $(CFLAGS_COMMON) -fPIC -DTVCT_PORTABLE
CXXFLAGS_ARM    := $(CXXFLAGS_COMMON) -fPIC -DTVCT_PORTABLE
CFLAGS_RISCV64  := $(CFLAGS_ARM) -ftls-model=global-dynamic
CXXFLAGS_RISCV64 := $(CXXFLAGS_ARM) -ftls-model=global-dynamic

COMMON_FPC_FLAGS := -O3 -CX -XX -n -Mobjfpc -dTVCT_LIBSAIS \
  -Fu$(DELIV_DIR) -Fi$(DELIV_DIR) -Fu$(CLS_DIR) -Fi$(CLS_DIR) \
  -Fu$(SRC) -Fi$(SRC) -Fu$(PJA) -Fi$(PJA)

LINUX_OBJ  := $(BUILD)/linux
WIN64_OBJ  := $(BUILD)/win64
ARM64_OBJ  := $(BUILD)/linux-arm64
RISCV64_OBJ := $(BUILD)/linux-riscv64
LINUX_UNIT := $(LINUX_OBJ)/units
WIN64_UNIT := $(WIN64_OBJ)/units
ARM64_UNIT := $(ARM64_OBJ)/units
RISCV64_UNIT := $(RISCV64_OBJ)/units
ARM64_EXTRA := $(ARM64_OBJ)/rtl-extra

LINUX_BIN  := $(abspath $(DELIV_DIR)/../build/linux/cls-tovyct.so)
WIN64_BIN  := $(abspath $(DELIV_DIR)/../build/win64/cls-tovyct.dll)
ARM64_BIN  := $(abspath $(DELIV_DIR)/../build/linux-arm64/cls-tovyct.so)
RISCV64_BIN := $(abspath $(DELIV_DIR)/../build/linux-riscv64/cls-tovyct.so)

WINLIB_DIRS := $(wildcard /usr/x86_64-w64-mingw32/lib) $(wildcard /usr/lib/gcc/x86_64-w64-mingw32/*)
WIN_FL      := $(foreach d,$(WINLIB_DIRS),-Fl$(d))

KERN_HDR := $(wildcard $(CSRC)/*.h) $(SAIS)/libsais.h
BSC_HDR  := $(wildcard $(BSC)/coder/*.h) $(wildcard $(BSC)/coder/qlfc/*.h) \
            $(wildcard $(BSC)/coder/common/*.h) $(wildcard $(BSC)/platform/*.h) \
            $(wildcard $(BSC)/adler32/*.h) $(BSC)/libbsc.h

.PHONY: all linux win64 arm64 riscv64 verify clean

all: linux win64 arm64

linux: $(LINUX_BIN)

win64: $(WIN64_BIN)

arm64: $(ARM64_BIN)

riscv64: $(RISCV64_BIN)

# ===========================================================================
# Upstream C kernels, libsais and libbsc objects + static archives.
# One template is instantiated per target so the rules stay in one place.
# $(1) object dir   $(2) C compiler   $(3) C++ compiler
# $(4) C flags      $(5) C++ flags    $(6) ar
# $(7) AVX object (x86-64 only)       $(8) extra coder.cpp flag
# ===========================================================================
define TARGET_RULES
$(1)/tvct_%.o: $(CSRC)/tvct_%.c $(KERN_HDR)
	@mkdir -p $(1)
	$(2) $(4) -c $$< -o $$@

$(1)/libsais.o: $(SAIS)/libsais.c $(SAIS)/libsais.h
	@mkdir -p $(1)
	$(2) $(4) -I$(SAIS) -c $$< -o $$@

$(1)/bsc_qlfc.o: $(BSC)/coder/qlfc/qlfc.cpp $(BSC_HDR)
	@mkdir -p $(1)
	$(3) $(5) -I$(BSC) -c $$< -o $$@

$(1)/bsc_qlfc_model.o: $(BSC)/coder/qlfc/qlfc_model.cpp $(BSC_HDR)
	@mkdir -p $(1)
	$(3) $$(filter-out -fdata-sections,$(5)) -I$(BSC) -c $$< -o $$@

$(1)/bsc_platform.o: $(BSC)/platform/platform.cpp $(BSC_HDR)
	@mkdir -p $(1)
	$(3) $(5) -I$(BSC) -c $$< -o $$@

$(1)/bsc_adler32.o: $(BSC)/adler32/adler32.cpp $(BSC_HDR)
	@mkdir -p $(1)
	$(3) $(5) -I$(BSC) -c $$< -o $$@

$(1)/bsc_coder.o: $(BSC)/coder/coder.cpp $(BSC_HDR)
	@mkdir -p $(1)
	$(3) $(5) $(8) -I$(BSC) -c $$< -o $$@

$(1)/libbsc.a: $(1)/bsc_coder.o $(1)/bsc_qlfc.o $(7) $(1)/bsc_qlfc_model.o \
               $(1)/bsc_platform.o $(1)/bsc_adler32.o
	rm -f $$@
	$(6) rcs $$@ $$^

$(1)/libtvctkern.a: $(1)/tvct_kernels.o $(1)/tvct_text.o $(1)/tvct_guard.o \
                    $(1)/tvct_crc.o
	rm -f $$@
	$(6) rcs $$@ $$^

$(1)/libsais.a: $(1)/libsais.o
	rm -f $$@
	$(6) rcs $$@ $$^
endef

# On x86-64 the portable qlfc.cpp is always built and an AVX copy of the same
# source is built with its symbols renamed tvct_avx_*; coder.cpp picks it at
# run time when the CPU has AVX. Only the instruction mix changes: decoded
# bytes and stream are identical. ARM64 builds the portable coder only.
define RENAME_AVX_SYMS
	$(1) -g --defined-only $(2).raw | awk '{ n = $$3; lead = ""; base = n; if (substr(n, 1, 1) == "_") { lead = "_"; base = substr(n, 2) } printf "%s %stvct_avx_%s\n", n, lead, base }' > $(2).syms
	$(3) --redefine-syms=$(2).syms $(2).raw $(2)
	@rm -f $(2).raw $(2).syms
endef

$(LINUX_OBJ)/bsc_qlfc_avx.o: $(BSC)/coder/qlfc/qlfc.cpp $(BSC_HDR)
	@mkdir -p $(LINUX_OBJ)
	$(GXX) $(CXXFLAGS_LINUX) -I$(BSC) -mavx -c $< -o $@.raw
	$(call RENAME_AVX_SYMS,nm,$@,objcopy)

$(WIN64_OBJ)/bsc_qlfc_avx.o: $(BSC)/coder/qlfc/qlfc.cpp $(BSC_HDR)
	@mkdir -p $(WIN64_OBJ)
	$(WIN_GXX) $(CXXFLAGS_WIN) -I$(BSC) -mavx -c $< -o $@.raw
	$(call RENAME_AVX_SYMS,x86_64-w64-mingw32-nm,$@,x86_64-w64-mingw32-objcopy)

$(eval $(call TARGET_RULES,$(LINUX_OBJ),$(GCC),$(GXX),$(CFLAGS_LINUX),$(CXXFLAGS_LINUX),$(AR),$(LINUX_OBJ)/bsc_qlfc_avx.o,-DTVCT_QLFC_AVX))
$(eval $(call TARGET_RULES,$(WIN64_OBJ),$(WIN_GCC),$(WIN_GXX),$(CFLAGS_WIN),$(CXXFLAGS_WIN),$(WIN_AR),$(WIN64_OBJ)/bsc_qlfc_avx.o,-DTVCT_QLFC_AVX))
$(eval $(call TARGET_RULES,$(ARM64_OBJ),$(ARM_GCC),$(ARM_GXX),$(CFLAGS_ARM),$(CXXFLAGS_ARM),$(ARM_AR),,))
$(eval $(call TARGET_RULES,$(RISCV64_OBJ),$(RISCV64_GCC),$(RISCV64_GXX),$(CFLAGS_RISCV64),$(CXXFLAGS_RISCV64),$(RISCV64_AR),,))

# Upstream tvct.bsc.pas emits {$LINKLIB stdc++}; the C++ subset needs no
# libstdc++ at all (only malloc/memcpy), so an empty archive satisfies the
# linker without adding a NEEDED entry.
$(LINUX_OBJ)/libstdc++.a $(ARM64_OBJ)/libstdc++.a $(RISCV64_OBJ)/libstdc++.a:
	@mkdir -p $(dir $@)
	rm -f $@
	$(AR) rcs $@

# ===========================================================================
# Linux x86_64 plugin
# ===========================================================================
$(LINUX_BIN): $(LINUX_OBJ)/libtvctkern.a $(LINUX_OBJ)/libbsc.a \
              $(LINUX_OBJ)/libsais.a $(LINUX_OBJ)/libstdc++.a $(UPSTREAM_PAS)
	@mkdir -p $(dir $@) $(LINUX_UNIT)
	$(FPC) $(COMMON_FPC_FLAGS) -Cg -Fu$(LINUX_RTL) \
	  -FU$(LINUX_UNIT) -Fo$(LINUX_OBJ) -Fl$(LINUX_OBJ) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -o$@ $(DELIV_DIR)/cls_tovyct.lpr
	$(STRIP) --strip-unneeded $@

# ===========================================================================
# Windows x64 plugin
# ===========================================================================
$(WIN64_BIN): $(WIN64_OBJ)/libtvctkern.a $(WIN64_OBJ)/libbsc.a \
              $(WIN64_OBJ)/libsais.a $(UPSTREAM_PAS)
	@mkdir -p $(dir $@) $(WIN64_UNIT)
	$(PPCX64) -Twin64 -XPx86_64-w64-mingw32- $(COMMON_FPC_FLAGS) \
	  $(WIN_FL) -Fu$(WIN64_RTL) \
	  -FU$(WIN64_UNIT) -Fo$(WIN64_OBJ) -Fl$(WIN64_OBJ) \
	  -k--dynamicbase -k--nxcompat -k--high-entropy-va \
	  -o$@ $(DELIV_DIR)/cls_tovyct.lpr
	$(WIN_STRIP) --strip-unneeded $@
	python3 ../common/pe_harden.py $@

# ===========================================================================
# Linux ARM64 plugin
# ===========================================================================
# The preinstalled aarch64 cross RTL provides 23 units and lacks Classes
# (needed by tvct.codec's TStream). Compile it from the installed FPC 3.2.2
# sources into a local extra unit directory if the base RTL lacks it;
# upstream tovyCT sources are not modified.
$(ARM64_EXTRA)/.stamp:
	@mkdir -p $(ARM64_EXTRA)
	@if [ ! -f "$(ARM64_RTL)/classes.ppu" ]; then \
	  $(PPCROSSA64) -Tlinux -Paarch64 -XPaarch64-linux-gnu- -n -O3 -Cg \
	    -Fu$(ARM64_RTL) \
	    -Fu$(FPC_SRC)/rtl/objpas -Fu$(FPC_SRC)/rtl/objpas/classes \
	    -Fu$(FPC_SRC)/rtl/objpas/sysutils -Fu$(FPC_SRC)/rtl/inc \
	    -Fu$(FPC_SRC)/rtl/unix -Fu$(FPC_SRC)/rtl/linux \
	    -Fi$(FPC_SRC)/rtl/inc -Fi$(FPC_SRC)/rtl/linux \
	    -Fi$(FPC_SRC)/rtl/linux/aarch64 -Fi$(FPC_SRC)/rtl/aarch64 \
	    -Fi$(FPC_SRC)/rtl/objpas -Fi$(FPC_SRC)/rtl/objpas/classes \
	    -Fi$(FPC_SRC)/rtl/objpas/sysutils -Fi$(FPC_SRC)/rtl/unix \
	    -FU$(ARM64_EXTRA) -Fo$(ARM64_EXTRA) \
	    -XR/usr/aarch64-linux-gnu \
	    $(FPC_SRC)/rtl/unix/classes.pp > $(ARM64_EXTRA)/classes.log 2>&1 \
	    || { cat $(ARM64_EXTRA)/classes.log; exit 1; }; \
	  $(PPCROSSA64) -Tlinux -Paarch64 -XPaarch64-linux-gnu- -n -O3 -Cg \
	    -Fu$(ARM64_EXTRA) -Fu$(ARM64_RTL) \
	    -Fi$(FPC_SRC)/rtl/inc -Fi$(FPC_SRC)/rtl/linux \
	    -Fi$(FPC_SRC)/rtl/linux/aarch64 -Fi$(FPC_SRC)/rtl/aarch64 \
	    -Fi$(FPC_SRC)/rtl/unix -Fi$(FPC_SRC)/rtl/objpas \
	    -FU$(ARM64_EXTRA) -Fo$(ARM64_EXTRA) \
	    -XR/usr/aarch64-linux-gnu \
	    $(FPC_SRC)/rtl/unix/cthreads.pp >> $(ARM64_EXTRA)/classes.log 2>&1 \
	    || { cat $(ARM64_EXTRA)/classes.log; exit 1; }; \
	fi
	@touch $@

$(ARM64_BIN): $(ARM64_OBJ)/libtvctkern.a $(ARM64_OBJ)/libbsc.a \
              $(ARM64_OBJ)/libsais.a $(ARM64_OBJ)/libstdc++.a \
              $(ARM64_EXTRA)/.stamp $(UPSTREAM_PAS)
	@mkdir -p $(dir $@) $(ARM64_UNIT)
	$(PPCROSSA64) -Tlinux -Paarch64 -XPaarch64-linux-gnu- \
	  $(COMMON_FPC_FLAGS) -Cg -Fu$(ARM64_EXTRA) -Fu$(ARM64_RTL) \
	  -XR/usr/aarch64-linux-gnu \
	  -FU$(ARM64_UNIT) -Fo$(ARM64_OBJ) -Fl$(ARM64_OBJ) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -o$@ $(DELIV_DIR)/cls_tovyct.lpr
	$(ARM_STRIP) --strip-unneeded $@

# ===========================================================================
# Linux RISC-V 64 plugin
# ===========================================================================
$(RISCV64_BIN): $(RISCV64_OBJ)/libtvctkern.a $(RISCV64_OBJ)/libbsc.a \
                $(RISCV64_OBJ)/libsais.a $(RISCV64_OBJ)/libstdc++.a \
                $(UPSTREAM_PAS)
	@mkdir -p $(dir $@) $(RISCV64_UNIT)
	$(PPCROSSRV64) -Tlinux -Priscv64 -XPriscv64-linux-gnu- \
	  $(COMMON_FPC_FLAGS) -Cg -Fu$(RISCV64_RTL) \
	  -XR/usr/riscv64-linux-gnu \
	  -FU$(RISCV64_UNIT) -Fo$(RISCV64_OBJ) -Fl$(RISCV64_OBJ) \
	  -Fl$(dir $(shell $(RISCV64_GCC) -print-libgcc-file-name)) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -k-u -k__clzdi2 -k-lgcc -o$@ $(DELIV_DIR)/cls_tovyct.lpr
	$(RISCV64_STRIP) --strip-unneeded $@

clean:
	rm -rf $(BUILD)
