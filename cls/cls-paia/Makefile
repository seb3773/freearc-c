# cls-paia - Free Pascal 64-bit CLS v0.11 plugin "cls-paia" (PAIA wrapper)
#
# Targets:
#   all      build Linux x86_64, Windows x64 and Linux ARM64 plugins
#   linux    build/linux/cls-paia.so
#   win64    build/win64/cls-paia.dll
#   arm64    build/linux-arm64/cls-paia.so
#   clean    remove build/

SHELL := /bin/sh

DELIV_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))
PAIA_DIR  ?= $(abspath $(DELIV_DIR)/../third_party/paia/pas)
CLS_DIR   ?= $(abspath $(DELIV_DIR)/../../src/Compression/_CLS)
BUILD     ?= $(abspath $(DELIV_DIR)/../build/obj_paia)

SRC          := $(DELIV_DIR)/cls_paia.lpr
OPTS_UNIT    := $(DELIV_DIR)/paia_opts.pas
PROBE_UNIT   := $(DELIV_DIR)/paia_probe.pas
IO_UNIT      := $(DELIV_DIR)/paia_io.pas
PAI1_UNIT    := $(DELIV_DIR)/paia_pai1.pas
CRC_UNIT     := $(DELIV_DIR)/paia_crc32.pas
CLS_UNIT     := $(CLS_DIR)/cls.pas
UPSTREAM_SRC := $(wildcard $(PAIA_DIR)/*.pas) $(wildcard $(PAIA_DIR)/*.inc) \
                $(wildcard $(PAIA_DIR)/plugin/paiaheap.pas)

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

C_FLAGS := -O3 -fwrapv -ffp-contract=off -fno-stack-protector -fno-builtin -fno-tree-loop-distribute-patterns

COMMON_FPC_FLAGS := -O3 -CX -XX -dPAIA_FAST -n \
  -Fu$(DELIV_DIR) -Fi$(DELIV_DIR) \
  -Fu$(CLS_DIR) \
  -Fu$(PAIA_DIR) -Fi$(PAIA_DIR) \
  -Fu$(PAIA_DIR)/plugin

LINUX_OBJ  := $(BUILD)/linux
WIN64_OBJ  := $(BUILD)/win64
ARM64_OBJ  := $(BUILD)/linux-arm64
RISCV64_OBJ := $(BUILD)/linux-riscv64

LINUX_BIN  ?= $(abspath $(DELIV_DIR)/../build/linux/cls-paia.so)
WIN64_BIN  ?= $(abspath $(DELIV_DIR)/../build/win64/cls-paia.dll)
ARM64_BIN  ?= $(abspath $(DELIV_DIR)/../build/linux-arm64/cls-paia.so)
RISCV64_BIN ?= $(abspath $(DELIV_DIR)/../build/linux-riscv64/cls-paia.so)

.PHONY: all linux win64 arm64 riscv64 verify clean

all: linux win64 arm64

linux: $(LINUX_BIN)

win64: $(WIN64_BIN)

arm64: $(ARM64_BIN)

riscv64: $(RISCV64_BIN)

# ---------- Linux x86_64 ----------
$(LINUX_OBJ)/paiapix.o: $(PAIA_DIR)/paiapix.c
	@mkdir -p $(LINUX_OBJ)
	$(GCC) $(C_FLAGS) -fPIC -c $< -o $@

$(LINUX_OBJ)/paia8pix.o: $(PAIA_DIR)/paia8pix.c
	@mkdir -p $(LINUX_OBJ)
	$(GCC) $(C_FLAGS) -fPIC -c $< -o $@

$(LINUX_BIN): $(SRC) $(OPTS_UNIT) $(PROBE_UNIT) $(IO_UNIT) $(PAI1_UNIT) $(CRC_UNIT) $(CLS_UNIT) $(UPSTREAM_SRC) \
              $(LINUX_OBJ)/paiapix.o $(LINUX_OBJ)/paia8pix.o
	@mkdir -p $(dir $@) $(LINUX_OBJ)
	$(FPC) $(COMMON_FPC_FLAGS) -Cg -Fu$(LINUX_RTL) \
	  -FU$(LINUX_OBJ) -Fo$(LINUX_OBJ) -Fl$(LINUX_OBJ) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -o$@ $(SRC)
	$(STRIP) --strip-unneeded $@

# ---------- Windows x64 ----------
$(WIN64_OBJ)/paiapix.o: $(PAIA_DIR)/paiapix.c
	@mkdir -p $(WIN64_OBJ)
	$(WIN_GCC) $(C_FLAGS) -c $< -o $@

$(WIN64_OBJ)/paia8pix.o: $(PAIA_DIR)/paia8pix.c
	@mkdir -p $(WIN64_OBJ)
	$(WIN_GCC) $(C_FLAGS) -c $< -o $@

$(WIN64_BIN): $(SRC) $(OPTS_UNIT) $(PROBE_UNIT) $(IO_UNIT) $(PAI1_UNIT) $(CRC_UNIT) $(CLS_UNIT) $(UPSTREAM_SRC) \
              $(WIN64_OBJ)/paiapix.o $(WIN64_OBJ)/paia8pix.o
	@mkdir -p $(dir $@) $(WIN64_OBJ)
	$(PPCX64) -Twin64 -XPx86_64-w64-mingw32- $(COMMON_FPC_FLAGS) \
	  -Fu$(WIN64_RTL) \
	  -FU$(WIN64_OBJ) -Fo$(WIN64_OBJ) -Fl$(WIN64_OBJ) \
	  -k--dynamicbase -k--nxcompat -k--high-entropy-va \
	  -o$@ $(SRC)
	$(WIN_STRIP) --strip-unneeded $@
	python3 ../common/pe_harden.py $@

# ---------- Linux ARM64 ----------
$(ARM64_OBJ)/paiapix.o: $(PAIA_DIR)/paiapix.c
	@mkdir -p $(ARM64_OBJ)
	$(ARM_GCC) $(C_FLAGS) -fPIC -c $< -o $@

$(ARM64_OBJ)/paia8pix.o: $(PAIA_DIR)/paia8pix.c
	@mkdir -p $(ARM64_OBJ)
	$(ARM_GCC) $(C_FLAGS) -fPIC -c $< -o $@

$(ARM64_BIN): $(SRC) $(OPTS_UNIT) $(PROBE_UNIT) $(IO_UNIT) $(PAI1_UNIT) $(CRC_UNIT) $(CLS_UNIT) $(UPSTREAM_SRC) \
              $(ARM64_OBJ)/paiapix.o $(ARM64_OBJ)/paia8pix.o
	@mkdir -p $(dir $@) $(ARM64_OBJ)
	$(PPCROSSA64) -Tlinux -Paarch64 -XPaarch64-linux-gnu- \
	  $(COMMON_FPC_FLAGS) -Cg -Fu$(ARM64_RTL) \
	  -XR/usr/aarch64-linux-gnu \
	  -FU$(ARM64_OBJ) -Fo$(ARM64_OBJ) -Fl$(ARM64_OBJ) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -o$@ $(SRC)
	$(ARM_STRIP) --strip-unneeded $@

# ---------- Linux RISC-V 64 ----------
$(RISCV64_OBJ)/paiapix.o: $(PAIA_DIR)/paiapix.c
	@mkdir -p $(RISCV64_OBJ)
	$(RISCV64_GCC) $(C_FLAGS) -fPIC -c $< -o $@

$(RISCV64_OBJ)/paia8pix.o: $(PAIA_DIR)/paia8pix.c
	@mkdir -p $(RISCV64_OBJ)
	$(RISCV64_GCC) $(C_FLAGS) -fPIC -c $< -o $@

$(RISCV64_BIN): $(SRC) $(OPTS_UNIT) $(PROBE_UNIT) $(IO_UNIT) $(PAI1_UNIT) $(CRC_UNIT) $(CLS_UNIT) $(UPSTREAM_SRC) \
                $(RISCV64_OBJ)/paiapix.o $(RISCV64_OBJ)/paia8pix.o
	@mkdir -p $(dir $@) $(RISCV64_OBJ)
	$(PPCROSSRV64) -Tlinux -Priscv64 -XPriscv64-linux-gnu- \
	  $(COMMON_FPC_FLAGS) -Cg -Fu$(RISCV64_RTL) \
	  -XR/usr/riscv64-linux-gnu \
	  -FU$(RISCV64_OBJ) -Fo$(RISCV64_OBJ) -Fl$(RISCV64_OBJ) \
	  -k-z -knoexecstack -k-z -krelro -k-z -know -o$@ $(SRC)
	$(RISCV64_STRIP) --strip-unneeded $@

clean:
	rm -rf $(BUILD)
