# FreeArc-c CLS plugin: cls-precomp2 (darkskygit/precomp2 0.3.4)
CARGO ?= cargo
CARGO_TARGET_DIR ?= ../build/obj_precomp2_cargo
export CARGO_TARGET_DIR

OUT_LIN ?= ../build/linux/cls-precomp2.so
OUT_WIN ?= ../build/win64/cls-precomp2.dll
OUT_ARM ?= ../build/linux-arm64/cls-precomp2.so
OUT_RISCV64 ?= ../build/linux-riscv64/cls-precomp2.so

WIN_LINKER ?= x86_64-w64-mingw32-gcc
WIN_CC ?= x86_64-w64-mingw32-gcc
WIN_AR ?= x86_64-w64-mingw32-ar
ARM_LINKER ?= aarch64-linux-gnu-gcc
ARM_CC ?= aarch64-linux-gnu-gcc
ARM_AR ?= aarch64-linux-gnu-ar
RISCV64_LINKER ?= riscv64-linux-gnu-gcc
RISCV64_CC ?= riscv64-linux-gnu-gcc
RISCV64_AR ?= riscv64-linux-gnu-ar

.PHONY: all linux win64 arm64 riscv64 test verify clean

all: linux win64 arm64

ELF_HARDEN_FLAGS = -C link-arg=-Wl,--version-script=$(abspath ../cls-exports.map) -C link-arg=-Wl,-z,relro,-z,now -C link-arg=-Wl,--exclude-libs,ALL -C link-arg=-Wl,--gc-sections -C link-arg=-Wl,-z,nodelete
ELF_CROSS_FLAGS  = -C link-arg=-Wl,-z,relro,-z,now -C link-arg=-Wl,--exclude-libs,ALL -C link-arg=-Wl,--gc-sections -C link-arg=-Wl,-z,nodelete

linux:
	@mkdir -p "$(dir $(OUT_LIN))"
	$(CARGO) rustc --release --locked --lib -- $(ELF_HARDEN_FLAGS)
	cp "$(CARGO_TARGET_DIR)/release/libcls_precomp2.so" "$(OUT_LIN)"

win64:
	@mkdir -p "$(dir $(OUT_WIN))"
	CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=$(WIN_LINKER) \
	CC_x86_64_pc_windows_gnu=$(WIN_CC) \
	AR_x86_64_pc_windows_gnu=$(WIN_AR) \
	$(CARGO) build --release --locked --target x86_64-pc-windows-gnu
	cp "$(CARGO_TARGET_DIR)/x86_64-pc-windows-gnu/release/cls_precomp2.dll" "$(OUT_WIN)"

arm64:
	@mkdir -p "$(dir $(OUT_ARM))"
	CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=$(ARM_LINKER) \
	CC_aarch64_unknown_linux_gnu=$(ARM_CC) \
	AR_aarch64_unknown_linux_gnu=$(ARM_AR) \
	$(CARGO) rustc --release --locked --lib --target aarch64-unknown-linux-gnu -- $(ELF_CROSS_FLAGS)
	cp "$(CARGO_TARGET_DIR)/aarch64-unknown-linux-gnu/release/libcls_precomp2.so" "$(OUT_ARM)"

riscv64:
	@mkdir -p "$(dir $(OUT_RISCV64))"
	CARGO_TARGET_RISCV64GC_UNKNOWN_LINUX_GNU_LINKER=$(RISCV64_LINKER) \
	CC_riscv64gc_unknown_linux_gnu=$(RISCV64_CC) \
	AR_riscv64gc_unknown_linux_gnu=$(RISCV64_AR) \
	$(CARGO) rustc --release --locked --lib --target riscv64gc-unknown-linux-gnu -- $(ELF_CROSS_FLAGS)
	cp "$(CARGO_TARGET_DIR)/riscv64gc-unknown-linux-gnu/release/libcls_precomp2.so" "$(OUT_RISCV64)"

test:
	$(CARGO) test --locked

verify:
	./verify.sh

clean:
	rm -rf "$(CARGO_TARGET_DIR)" "$(OUT_LIN)" "$(OUT_WIN)" "$(OUT_ARM)"
