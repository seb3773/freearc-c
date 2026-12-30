# cls-ppa - Free Pascal 64-bit CLS v0.11 plugin "cls-ppa" (PPA wrapper)
#
# Targets:
#   all      build Linux x86_64, Windows x64 and Linux ARM64 plugins
#   linux    build/linux/cls-ppa.so
#   win64    build/win64/cls-ppa.dll
#   arm64    build/linux-arm64/cls-ppa.so
#   clean    remove build/

SHELL := /bin/sh

DELIV_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
PAS_DIR   ?= $(abspath $(DELIV_DIR)/../third_party/ppa/pas)
CLS_DIR   ?= $(abspath $(DELIV_DIR)/../../src/Compression/_CLS)
VENDOR    := $(abspath $(PAS_DIR)/../vendor)
PJA_PAS   := $(VENDOR)/pja/pas
BUILD     ?= $(abspath $(DELIV_DIR)/../build/obj_ppa)

SRC          := $(DELIV_DIR)/cls_ppa.lpr
OPTS_UNIT    := $(DELIV_DIR)/ppa_opts.pas
PROBE_UNIT   := $(DELIV_DIR)/ppa_probe.pas
IO_UNIT      := $(DELIV_DIR)/ppa_io.pas
PP1_UNIT     := $(DELIV_DIR)/ppa_pp1.pas
CRC_UNIT     := $(DELIV_DIR)/ppa_crc32.pas
CLS_UNIT     := $(CLS_DIR)/cls.pas
UPSTREAM_PAS := $(wildcard $(PAS_DIR)/*.pas) $(wildcard $(PAS_DIR)/*.inc) \
                $(wildcard $(PJA_PAS)/*.pas) $(wildcard $(PJA_PAS)/*.inc)
UPSTREAM_C   := $(shell find $(PAS_DIR) $(VENDOR) -type f \( -name '*.c' -o -name '*.h' -o -name '*.sh' \) 2>/dev/null)

FPC          ?= /usr/bin/fpc
PPCX64       ?= /usr/bin/ppcx64
PPCROSSA64   ?= $(HOME)/.local/fpc/bin/ppcrossa64
PPCROSSRV64  ?= $(HOME)/.local/fpc-3.3.1/lib/fpc/3.3.1/ppcrossrv64
GCC          ?= gcc
WIN_GCC      ?= x86_64-w64-mingw32-gcc
ARM_GCC      ?= aarch64-linux-gnu-gcc
RISCV64_GCC  ?= riscv64-linux-gnu-gcc
STRIP        ?= strip
WIN_STRIP    ?= x86_64-w64-mingw32-strip
ARM_STRIP    ?= aarch64-linux-gnu-strip
RISCV64_STRIP ?= riscv64-linux-gnu-strip

LINUX_RTL    ?= /usr/lib/x86_64-linux-gnu/fpc/3.2.2/units/x86_64-linux/rtl
WIN64_RTL    ?= $(HOME)/.local/fpc/units/x86_64-win64/rtl
ARM64_RTL    ?= $(HOME)/.local/fpc/units/aarch64-linux/rtl
RISCV64_RTL  ?= $(HOME)/.local/fpc-3.3.1/lib/fpc/3.3.1/units/riscv64-linux/rtl
FPC_SRC      ?= /usr/share/fpcsrc/3.2.2

COMMON_FPC_FLAGS := -O3 -CX -XX -dPPA_FAST -dPJA_FAST -n \
  -Fu$(DELIV_DIR) -Fi$(DELIV_DIR) \
  -Fu$(CLS_DIR) \
  -Fu$(PAS_DIR) -Fi$(PAS_DIR) \
  -Fu$(PJA_PAS) -Fi$(PJA_PAS)

LINUX_OBJ  := $(BUILD)/linux
WIN64_OBJ  := $(BUILD)/win64
ARM64_OBJ  := $(BUILD)/linux-arm64
RISCV64_OBJ := $(BUILD)/linux-riscv64
LINUX_UNIT := $(LINUX_OBJ)/units
WIN64_UNIT := $(WIN64_OBJ)/units
ARM64_UNIT := $(ARM64_OBJ)/units
RISCV64_UNIT := $(RISCV64_OBJ)/units
ARM64_EXTRA := $(ARM64_OBJ)/rtl-extra

LINUX_BIN  ?= $(abspath $(DELIV_DIR)/../build/linux/cls-ppa.so)
WIN64_BIN  ?= $(abspath $(DELIV_DIR)/../build/win64/cls-ppa.dll)
ARM64_BIN  ?= $(abspath $(DELIV_DIR)/../build/linux-arm64/cls-ppa.so)
RISCV64_BIN ?= $(abspath $(DELIV_DIR)/../build/linux-riscv64/cls-ppa.so)

.PHONY: all linux win64 arm64 riscv64 verify clean

all: linux win64 arm64

linux: $(LINUX_BIN)

win64: $(WIN64_BIN)

arm64: $(ARM64_BIN)

riscv64: $(RISCV64_BIN)

# ---------- C objects (upstream build_c.sh, incl. PJA and zlib-ng) ----------
$(LINUX_OBJ)/.cstamp: $(PAS_DIR)/build_c.sh $(UPSTREAM_C)
	@mkdir -p $(LINUX_OBJ)
	CC="$(GCC)" sh "$(PAS_DIR)/build_c.sh" "$(LINUX_OBJ)" -fPIC
	@touch $@

$(WIN64_OBJ)/.cstamp: $(PAS_DIR)/build_c.sh $(UPSTREAM_C)
	@mkdir -p $(WIN64_OBJ)
	CC="$(WIN_GCC)" sh "$(PAS_DIR)/build_c.sh" "$(WIN64_OBJ)"
	@touch $@

$(ARM64_OBJ)/.cstamp: $(PAS_DIR)/build_c.sh $(UPSTREAM_C)
	@mkdir -p $(ARM64_OBJ)
	CC="$(ARM_GCC)" sh "$(PAS_DIR)/build_c.sh" "$(ARM64_OBJ)" -fPIC
	@touch $@

$(RISCV64_OBJ)/.cstamp: $(PAS_DIR)/build_c.sh $(UPSTREAM_C)
	@mkdir -p $(RISCV64_OBJ)
	CC="$(RISCV64_GCC)" sh "$(PAS_DIR)/build_c.sh" "$(RISCV64_OBJ)" -fPIC
	@touch $@

# ---------- Linux x86_64 ----------
$(LINUX_BIN): $(SRC) $(OPTS_UNIT) $(PROBE_UNIT) $(IO_UNIT) $(PP1_UNIT) $(CRC_UNIT) $(CLS_UNIT) $(UPSTREAM_PAS) $(LINUX_OBJ)/.cstamp
	@mkdir -p $(dir $@) $(LINUX_UNIT)
	$(FPC) $(COMMON_FPC_FLAGS) -Cg -Fu$(LINUX_RTL) \
	  -FU$(LINUX_UNIT) -Fo$(LINUX_OBJ) -Fl$(LINUX_OBJ) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -o$@ $(SRC)
	$(STRIP) --strip-unneeded $@

# ---------- Windows x64 ----------
$(WIN64_BIN): $(SRC) $(OPTS_UNIT) $(PROBE_UNIT) $(IO_UNIT) $(PP1_UNIT) $(CRC_UNIT) $(CLS_UNIT) $(UPSTREAM_PAS) $(WIN64_OBJ)/.cstamp
	@mkdir -p $(dir $@) $(WIN64_UNIT)
	$(PPCX64) -Twin64 -XPx86_64-w64-mingw32- $(COMMON_FPC_FLAGS) \
	  -Fu$(WIN64_RTL) \
	  -FU$(WIN64_UNIT) -Fo$(WIN64_OBJ) -Fl$(WIN64_OBJ) \
	  -k--dynamicbase -k--nxcompat -k--high-entropy-va \
	  -o$@ $(SRC)
	$(WIN_STRIP) --strip-unneeded $@
	python3 ../common/pe_harden.py $@

# ---------- Linux ARM64 ----------
# The preinstalled aarch64 cross RTL has 23 units and lacks Classes (needed
# by ppathreads/ppajoin/pjacodec). Compile it from the installed FPC 3.2.2
# sources into a local extra unit directory if the base RTL lacks it.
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

$(ARM64_BIN): $(SRC) $(OPTS_UNIT) $(PROBE_UNIT) $(IO_UNIT) $(PP1_UNIT) $(CRC_UNIT) $(CLS_UNIT) $(UPSTREAM_PAS) $(ARM64_OBJ)/.cstamp $(ARM64_EXTRA)/.stamp
	@mkdir -p $(dir $@) $(ARM64_UNIT)
	$(PPCROSSA64) -Tlinux -Paarch64 -XPaarch64-linux-gnu- \
	  $(COMMON_FPC_FLAGS) -Cg -Fu$(ARM64_EXTRA) -Fu$(ARM64_RTL) \
	  -XR/usr/aarch64-linux-gnu \
	  -FU$(ARM64_UNIT) -Fo$(ARM64_OBJ) -Fl$(ARM64_OBJ) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -o$@ $(SRC)
	$(ARM_STRIP) --strip-unneeded $@

# ---------- Linux RISC-V 64 ----------
$(RISCV64_BIN): $(SRC) $(OPTS_UNIT) $(PROBE_UNIT) $(IO_UNIT) $(PP1_UNIT) $(CRC_UNIT) $(CLS_UNIT) $(UPSTREAM_PAS) $(RISCV64_OBJ)/.cstamp
	@mkdir -p $(dir $@) $(RISCV64_UNIT)
	$(PPCROSSRV64) -Tlinux -Priscv64 -XPriscv64-linux-gnu- \
	  $(COMMON_FPC_FLAGS) -Cg -Fu$(RISCV64_RTL) \
	  -XR/usr/riscv64-linux-gnu \
	  -FU$(RISCV64_UNIT) -Fo$(RISCV64_OBJ) -Fl$(RISCV64_OBJ) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -o$@ $(SRC)
	$(RISCV64_STRIP) --strip-unneeded $@

clean:
	rm -rf $(BUILD)
