SRC = $(wildcard *.c)
OBJ = $(SRC:.c=.o)
DEP = $(OBJ:.o=.d)

CFLAGS:=-Wall -O2 -pthread -fPIC -fvisibility=hidden
CC:=gcc
AR:=ar -rcs
RM:=rm -rf

# runs the test program through a wrapper, for example RUN=qemu-aarch64 after a cross build
RUN:=

ASFLAGS :=

SONAME:=libfast-lzma2.so.1
REAL_NAME:=libfast-lzma2.so.1.0
LINKER_NAME=libfast-lzma2.so
STATIC_LIBNAME=libfast-lzma2.a

# Shared-library link flags. GNU ld (Linux, and mingw on Windows) take -soname;
# macOS ld takes -install_name and names the library .dylib. Overridden for
# Darwin in the Unix branch below.
SHARED_FLAGS=-shared -pthread -Wl,-soname,$(SONAME)

x86_64:=0
arm64:=0

ifeq ($(OS),Windows_NT)
	override CFLAGS+=-DFL2_DLL_EXPORT=1
	LINKER_NAME=libfast-lzma2.dll
	SONAME:=$(LINKER_NAME)
	REAL_NAME:=$(LINKER_NAME)
ifeq ($(PROCESSOR_ARCHITECTURE),AMD64)
	ASFLAGS+=-DMS_x64_CALL=1
	x86_64:=1
endif
else
	PROC_ARCH:=$(shell uname -p)
ifneq ($(PROC_ARCH),x86_64)
	PROC_ARCH:=$(shell uname -m)
endif
ifneq ($(arm64),1)
ifeq ($(PROC_ARCH),x86_64)
	ASFLAGS+=-DMS_x64_CALL=0
	x86_64:=1
endif
endif
ifeq ($(PROC_ARCH),aarch64)
	arm64:=1
endif
ifeq ($(PROC_ARCH),arm64)
	arm64:=1
endif
endif

# macOS: a shared library is a .dylib linked with -install_name, not -soname.
# On Apple Silicon the arch detection above already selects the ARM64 assembler
# decoder, whose source has the Mach-O symbol name under __APPLE__.
ifeq ($(shell uname -s),Darwin)
	REAL_NAME:=libfast-lzma2.1.0.dylib
	SONAME:=libfast-lzma2.1.dylib
	LINKER_NAME:=libfast-lzma2.dylib
	SHARED_FLAGS:=-dynamiclib -pthread -install_name $(SONAME)
endif

# macOS Intel is not supported: the x86_64 assembler decoder is GNU as syntax, which
# clang (the only assembler macOS has) rejects, and it has no Mach-O symbol name.
ifeq ($(shell uname -s),Darwin)
ifeq ($(PROC_ARCH),x86_64)
$(error macOS Intel (x86_64) is not supported)
endif
endif

ifeq ($(x86_64),1)
	override CFLAGS+=-DLZMA2_DEC_OPT
	OBJ+=lzma_dec_x86_64.o
endif

ifeq ($(arm64),1)
	override CFLAGS+=-DLZMA2_DEC_OPT
	OBJ+=lzma_dec_arm64.o
endif

libfast-lzma2 : $(OBJ)
	@echo "Build static & dynamic library."
	$(CC) $(SHARED_FLAGS) -o $(REAL_NAME) $(OBJ)
	$(AR) $(STATIC_LIBNAME) $(OBJ)
	@echo "Library build SUCCESS."
	
-include $(DEP)

%.d: %.c
	@$(CC) $(CFLAGS) $< -MM -MT $(@:.d=.o) >$@

DESTDIR:=
PREFIX:=/usr/local
LIBDIR:=$(DESTDIR)$(PREFIX)/lib

.PHONY: install
install:
ifeq ($(OS),Windows_NT)
	strip -g $(REAL_NAME)
else
	mkdir -p $(LIBDIR)
	cp $(REAL_NAME) $(LIBDIR)/$(REAL_NAME)
	strip -g $(LIBDIR)/$(REAL_NAME)
	chmod 0755 $(LIBDIR)/$(REAL_NAME)
	cd $(LIBDIR) && ln -sf $(REAL_NAME) $(LINKER_NAME)
	command -v ldconfig >/dev/null 2>&1 && ldconfig $(LIBDIR) || true
	mkdir -p $(DESTDIR)$(PREFIX)/include
	cp fast-lzma2.h $(DESTDIR)$(PREFIX)/include/
	cp fl2_errors.h $(DESTDIR)$(PREFIX)/include/
endif

.PHONY: uninstall
uninstall:
ifeq ($(OS),Windows_NT)
	rm -f libfast-lzma2.dll
else
	rm -f $(LIBDIR)/$(LINKER_NAME)
	rm -f $(LIBDIR)/$(REAL_NAME)
	command -v ldconfig >/dev/null 2>&1 && ldconfig $(LIBDIR) || true
	rm -f $(DESTDIR)$(PREFIX)/include/fast-lzma2.h
	rm -f $(DESTDIR)$(PREFIX)/include/fl2_errors.h
endif

.PHONY: test
test:libfast-lzma2
	$(MAKE) -C ./test file_test
	$(RUN) test/file_test radix_engine.h
	@echo "File compression/decompression test completed."
	$(MAKE) -C ./test stream_init_test
	$(RUN) test/stream_init_test
	@echo "Streaming decoder property byte test completed."

.PHONY: clean
clean:
	$(RM) $(REAL_NAME) $(STATIC_LIBNAME) $(OBJ) $(DEP)
	$(MAKE) -C ./test clean
