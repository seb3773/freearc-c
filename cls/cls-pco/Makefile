# FreeArc-c CLS plugin: cls-pco (pcodec/pcodec pco 1.1.0, Apache-2.0)
CARGO ?= cargo
CARGO_TARGET_DIR ?= ../build/obj_pco_cargo
export CARGO_TARGET_DIR

OUT_LIN ?= ../build/linux/cls-pco.so
OUT_WIN ?= ../build/win64/cls-pco.dll
OUT_ARM ?= ../build/linux-arm64/cls-pco.so

WIN_LINKER ?= x86_64-w64-mingw32-gcc
WIN_CC ?= x86_64-w64-mingw32-gcc
WIN_AR ?= x86_64-w64-mingw32-ar
ARM_LINKER ?= aarch64-linux-gnu-gcc
ARM_CC ?= aarch64-linux-gnu-gcc
ARM_AR ?= aarch64-linux-gnu-ar

.PHONY: all linux win64 arm64 test clean

all: linux win64 arm64

linux:
	@mkdir -p "$(dir $(OUT_LIN))"
	$(CARGO) build --release --locked
	cp "$(CARGO_TARGET_DIR)/release/libcls_pco.so" "$(OUT_LIN)"

win64:
	@mkdir -p "$(dir $(OUT_WIN))"
	CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=$(WIN_LINKER) \
	CC_x86_64_pc_windows_gnu=$(WIN_CC) \
	AR_x86_64_pc_windows_gnu=$(WIN_AR) \
	$(CARGO) build --release --locked --target x86_64-pc-windows-gnu
	cp "$(CARGO_TARGET_DIR)/x86_64-pc-windows-gnu/release/cls_pco.dll" "$(OUT_WIN)"

arm64:
	@mkdir -p "$(dir $(OUT_ARM))"
	CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=$(ARM_LINKER) \
	CC_aarch64_unknown_linux_gnu=$(ARM_CC) \
	AR_aarch64_unknown_linux_gnu=$(ARM_AR) \
	$(CARGO) build --release --locked --target aarch64-unknown-linux-gnu
	cp "$(CARGO_TARGET_DIR)/aarch64-unknown-linux-gnu/release/libcls_pco.so" "$(OUT_ARM)"

test:
	$(CARGO) test --locked

clean:
	rm -rf "$(CARGO_TARGET_DIR)" "$(OUT_LIN)" "$(OUT_WIN)" "$(OUT_ARM)"

