CXX ?= g++
CXX_WIN64 ?= x86_64-w64-mingw32-g++
CXX_ARM64 ?= aarch64-linux-gnu-g++
CC ?= gcc
CC_WIN64 ?= x86_64-w64-mingw32-gcc
CC_ARM64 ?= aarch64-linux-gnu-gcc
# C flags for the vendored LZMA SDK 25.01 decoder (separate translation unit)
FASTDEC_SRC = Compression/LZMA2/sdk25/lzma_fastdec.c
# x86-64 / ARM64 assembly LZMA decoder loop (LzmaDecOpt from LZMA SDK, GNU as syntax).
# Enabled by default on x86-64 and ARM64 hosts (and ARM64 cross builds); LZMA_ASM=0 / LZMA_ASM_ARM64=0 forces C loop.
HOST_ARCH := $(shell uname -m)
LZMA_ASM ?= $(if $(filter x86_64 amd64 aarch64 arm64,$(HOST_ARCH)),1,0)
LZMA_ASM_HOST_SRC = $(if $(filter aarch64 arm64,$(HOST_ARCH)),Compression/LZMA2/sdk25/asm/LzmaDecOpt_arm64.S,Compression/LZMA2/sdk25/asm/LzmaDecOpt.S)
LZMA_ASM_HOST_DEPS = $(if $(filter aarch64 arm64,$(HOST_ARCH)),Compression/LZMA2/sdk25/asm/7zAsm_arm64.S,)
LZMA_ASM_ARM64 ?= 1
ifeq ($(LZMA_ASM),1)
  FASTDEC_DEFS = -DZ7_LZMA_DEC_OPT
  LZMA_ASM_DEC = $(DEC_OBJDIR)/LzmaDecOpt.o
  LZMA_ASM_ENC = $(ENC_OBJDIR)/LzmaDecOpt.o
endif
ifeq ($(LZMA_ASM_ARM64),1)
  FASTDEC_ARM64_DEFS = -DZ7_LZMA_DEC_OPT
  LZMA_ASM_DEC_ARM64 = $(DEC_ARM64_OBJDIR)/LzmaDecOpt_arm64.o
  LZMA_ASM_ENC_ARM64 = $(ENC_ARM64_OBJDIR)/LzmaDecOpt_arm64.o
  LIB_ARM64_ASM_OBJ  = $(DEC_LIB_ARM64_OBJDIR)/LzmaDecOpt_arm64.o
endif
# x86-64 assembly match finders for the ENCODER (bit-exact LZMA BT/HT match finder in
# LzFind.c, the LZMA SDK 25.01 BT match finder of the -nobitexact encoder - single-thread
# GetMatchesSpec1/SkipMatchesSpec and the batched MT GetMatchesSpecN_2 - and Tornado match
# length kernels): see Compression/LZMA2/asm/LzFind_x86_64.S, LzFind25_x86_64.S,
# Compression/Tornado/asm/tor_match_x86_64.S and Compression/asm/. Output is bit-identical
# to the C code. Enabled by default on x86-64 hosts (and always for the Win64 cross build);
# MF_ASM=0 / MF_ASM_WIN64=0 force the portable C code. ARM64 never uses it.
MF_ASM ?= $(if $(filter x86_64 amd64,$(shell uname -m)),1,0)
MF_ASM_WIN64 ?= 1
MF_ASM_INC = Compression/asm/fa_x86_64.h
MF_ASM_NAMES = fa_cpu_x86_64.o LzFind_x86_64.o LzFind25_x86_64.o tor_match_x86_64.o
ifeq ($(MF_ASM),1)
  MF_ASM_DEFS = -DFA_MF_ASM
  MF_ASM_ENC  = $(addprefix $(ENC_OBJDIR)/,$(MF_ASM_NAMES))
endif
ifeq ($(MF_ASM_WIN64),1)
  MF_ASM_WIN64_DEFS = -DFA_MF_ASM
  MF_ASM_ENC_WIN64  = $(addprefix $(ENC_WIN64_OBJDIR)/,$(MF_ASM_NAMES))
endif
LZMA_ENC_DEPS = Compression/LZMA2/C/LzFind.c Compression/LZMA2/C/LzFind.h Compression/LZMA2/C/LzmaEnc.c
FASTDEC_DEPS = $(FASTDEC_SRC) Compression/LZMA2/sdk25/LzmaDec.c Compression/LZMA2/sdk25/LzmaDec.h Compression/LZMA2/sdk25/lzma_fastdec.h
# LZMA SDK 25.01 encoder (unity build, symbols renamed), used by the archiver in -nobitexact mode
FASTENC_SRC = Compression/LZMA2/sdk25/lzma_fastenc.c
FASTENC_DEPS = $(FASTENC_SRC) $(wildcard Compression/LZMA2/sdk25/*.h) Compression/LZMA2/sdk25/LzmaEnc.c \
               Compression/LZMA2/sdk25/LzFind.c Compression/LZMA2/sdk25/LzFindMt.c Compression/LZMA2/sdk25/LzFindOpt.c \
               Compression/LZMA2/sdk25/Threads.c Compression/LZMA2/sdk25/CpuArch.c

GRZIP_DEPS = Compression/GRZip/libGRZip.h Compression/GRZip/WFC_MTF.h \
             Compression/GRZip/BWT.c Compression/GRZip/LZP.c Compression/GRZip/ST4.c \
             Compression/GRZip/MTF_Ari.c Compression/GRZip/WFC_Ari.c Compression/GRZip/Rec_Flt.c
LIBSAIS_SRC  = ../cls/third_party/bcm/libsais.c
LIBSAIS_DEPS = $(LIBSAIS_SRC) ../cls/third_party/bcm/libsais.h

TORNADO_DEPS = Compression/Tornado/C_Tornado.cpp Compression/Tornado/C_Tornado.h \
               Compression/Tornado/Tornado.cpp Compression/Tornado/MatchFinder.cpp \
               Compression/Tornado/EntropyCoder.cpp Compression/Tornado/LZ77_Coder.cpp \
               Compression/Tornado/DataTables.cpp

SREP_DEPS    = Compression/SREP/C_SREP.cpp Compression/SREP/C_SREP.h \
               Compression/SREP/srep_dec.cpp Compression/SREP/srep_dec.h \
               Compression/SREP/srep_enc.cpp Compression/SREP/srep_enc.h

# Build mode configuration:
#   make (or make DEBUG=0) -> Production build: aggressive optimization (-O3, LTO, gc-sections, sstrip)
#   make DEBUG=1           -> Debug build: full debug symbols (-g), assertions, no LTO, no stripping
#   make ASAN=1            -> Sanitizer build: AddressSanitizer + UBSan (-O1 -g, unstripped)
#   make debug             -> Convenience alias for make DEBUG=1
DEBUG ?= 0
ASAN  ?= 0
ENABLE_FPM ?= 1
ifeq ($(ENABLE_FPM), 1)
    FPM_DEFS = -DFREEARC_ENABLE_FPM
else
    FPM_DEFS =
endif

DEFINES = -DFREEARC_UNIX -DFREEARC_INTEL_BYTE_ORDER -DFREEARC_64BIT
Extractor_DEFINES = -DFREEARC_DECOMPRESS_ONLY -D_NO_EXCEPTIONS -DUNARC

CODE_FLAGS_BASE  = -fno-exceptions -fno-rtti
OWNED_WARN_FLAGS = -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare -Wno-write-strings
CODE_FLAGS       = $(CODE_FLAGS_BASE) -w
AS_OWNED         = $(patsubst -w,$(OWNED_WARN_FLAGS),$(1))
# -fno-declone-ctor-dtor works around GCC 16 PR 125359 (default -std=c++20 + -Os; see msys2/MINGW-packages#31015).
AS_COLD          = $(patsubst -O3,-Os -fno-declone-ctor-dtor,$(1))

ifeq ($(ASAN), 1)
    MODE_DESC         = [ASAN+UBSAN BUILD - Address & Undefined Behavior Sanitizers]
    MODE_CFLAGS       = -g -D_DEBUG -O1 -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer \
                        -fstack-protector-strong -fno-common
    MODE_LDFLAGS      = -g -fsanitize=address -fsanitize=undefined -Wl,-z,relro,-z,now
    LIB_MODE_CFLAGS   = -O1 -g -D_DEBUG -fPIC -fsanitize=address -fsanitize=undefined -fno-omit-frame-pointer \
                        -fstack-protector-strong -fno-common
    LIB_MODE_SO_FLAGS = -fsanitize=address -fsanitize=undefined -Wl,-z,relro,-z,now
    STRIP_CMD         = true
    LIB_STRIP_CMD     = true
else ifeq ($(DEBUG), 1)
    MODE_DESC         = [DEBUG BUILD - Symbols enabled, no LTO, no strip]
    MODE_CFLAGS       = -g -D_DEBUG -O1 -fstack-protector-strong
    MODE_LDFLAGS      = -g -Wl,-z,relro,-z,now
    LIB_MODE_CFLAGS   = -O1 -g -D_DEBUG -fPIC -fstack-protector-strong
    LIB_MODE_SO_FLAGS = -Wl,-z,relro,-z,now
    STRIP_CMD         = true
    LIB_STRIP_CMD     = true
else
    MODE_DESC         = [PRODUCTION BUILD - Aggressive optimization (-O3) + LTO + gc-sections + sstrip]
    MODE_CFLAGS       = -O3 -flto=auto -fstrict-aliasing -fPIE -D_FORTIFY_SOURCE=3 \
                        -ffunction-sections -fdata-sections \
                        -fno-ident -fno-plt -fomit-frame-pointer \
                        -fstack-protector-strong -fno-math-errno \
                        -fvisibility=hidden -fmerge-all-constants \
                        -fno-asynchronous-unwind-tables -DNDEBUG \
                        -fno-threadsafe-statics
    MODE_LDFLAGS      = -pie -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed \
                        -Wl,--build-id=none -Wl,-z,relro,-z,now -flto=auto -s
    LIB_MODE_CFLAGS   = -O3 -flto=auto -ffat-lto-objects -fPIC -D_FORTIFY_SOURCE=3 -ffunction-sections -fdata-sections -fvisibility=hidden \
                        -fstack-protector-strong -fno-math-errno -DNDEBUG
    LIB_MODE_SO_FLAGS = -flto=auto -Wl,-z,relro,-z,now
    STRIP_CMD         = (command -v sstrip >/dev/null 2>&1 && sstrip $@) || strip --strip-all $@
    LIB_STRIP_CMD     = strip --strip-unneeded $@
    # Keep arc.o and enc/C_LZMA.o out of LTO so unrelated arc.cpp edits cannot
    # perturb codec inlining decisions. On GCC 12, C_LZMA.o peaks at
    # inline-unit-growth=10 while C_Tornado.o stays in LTO and gains ~6-7% on
    # -m2 at max-inline-insns-auto=90 (0 codec symbols shift on arc.cpp edits).
    ENC_ARC_FLAGS     = -fno-lto
    ENC_LZMA_FLAGS    = -fno-lto --param=inline-unit-growth=10
    ENC_TOR_FLAGS     = --param=max-inline-insns-auto=90
endif

# Optional extra flags (used by the PGO build: PGO_FLAGS=-fprofile-generate / -fprofile-use ...)
MODE_CFLAGS  += $(PGO_FLAGS)
MODE_LDFLAGS += $(PGO_FLAGS)

UNIX_LINK_FLAGS = -lstdc++ -lrt -lpthread -ldl $(MODE_LDFLAGS)

CFLAGS           = $(CODE_FLAGS) $(MODE_CFLAGS) $(DEFINES) $(Extractor_DEFINES)
CFLAGS_NO_SA     = $(CODE_FLAGS) $(MODE_CFLAGS) $(DEFINES) $(Extractor_DEFINES) -fno-strict-aliasing
ENC_CFLAGS       = $(CODE_FLAGS) $(MODE_CFLAGS) $(DEFINES) -ICompression
ENC_CFLAGS_NO_SA = $(CODE_FLAGS) $(MODE_CFLAGS) $(DEFINES) -ICompression -fno-strict-aliasing

# --- Win64 configuration ---
WIN64_DEFINES    = -DFREEARC_WIN -DFREEARC_INTEL_BYTE_ORDER -DFREEARC_64BIT -D_FILE_OFFSET_BITS=64
# NOTE: do NOT add -fdata-sections on Win64 — MinGW-w64 GCC PE/COFF emits
# zero-initialized .bss arrays into .data$<sym>, inflating binaries by >1 MiB.
WIN64_OPT_FLAGS  = -O3 -fstrict-aliasing -ffunction-sections \
                   -fomit-frame-pointer -fno-math-errno -fmerge-all-constants \
                   -DNDEBUG -fno-threadsafe-statics
WIN64_CFLAGS           = $(CODE_FLAGS) $(WIN64_OPT_FLAGS) $(WIN64_DEFINES) $(Extractor_DEFINES) -I. -ICompression
WIN64_CFLAGS_NO_SA     = $(WIN64_CFLAGS) -fno-strict-aliasing
WIN64_ENC_CFLAGS       = $(CODE_FLAGS) $(WIN64_OPT_FLAGS) $(WIN64_DEFINES) -I. -ICompression
WIN64_ENC_CFLAGS_NO_SA = $(WIN64_ENC_CFLAGS) -fno-strict-aliasing
WIN64_LINK_FLAGS       = -static -static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -lkernel32 -luser32 -lshell32 -ladvapi32 -lole32 -s
WIN64_GUI_LINK_FLAGS   = $(WIN64_LINK_FLAGS) -mwindows -lcomctl32 -lgdi32

# --- ARM64 configuration ---
ARM64_DEFINES = -DFREEARC_UNIX -DFREEARC_INTEL_BYTE_ORDER -DFREEARC_64BIT
ARM64_OPT_FLAGS = -O3 -fstack-protector-strong -ffunction-sections -fdata-sections -fno-math-errno -fmerge-all-constants -DNDEBUG
ARM64_CFLAGS           = $(CODE_FLAGS) $(ARM64_OPT_FLAGS) $(ARM64_DEFINES) $(Extractor_DEFINES) -I. -ICompression
ARM64_CFLAGS_NO_SA     = $(ARM64_CFLAGS) -fno-strict-aliasing
ARM64_ENC_CFLAGS       = $(CODE_FLAGS) $(ARM64_OPT_FLAGS) $(ARM64_DEFINES) -I. -ICompression
ARM64_ENC_CFLAGS_NO_SA = $(ARM64_ENC_CFLAGS) -fno-strict-aliasing
ARM64_LINK_FLAGS       = -lstdc++ -lrt -lpthread -ldl -lm -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s

DEC_OBJDIR       = dec
ENC_OBJDIR       = enc
DEC_WIN64_OBJDIR = dec_win64
ENC_WIN64_OBJDIR = enc_win64
DEC_ARM64_OBJDIR = dec_arm64
ENC_ARM64_OBJDIR = enc_arm64

HEADERS       = Version.h Compression/Compression.h Compression/Common.h Compression/External/C_External.h Compression/CLS/C_CLS.h Compression/_CLS/cls.h
ENC_CRYPTO_DEPS = Compression/_Encryption/C_Encryption.cpp Compression/_Encryption/C_Encryption.h \
                  Compression/_Encryption/modern_crypto.h Compression/_Encryption/aes_ni_accel.h \
                  $(wildcard Compression/_Encryption/*/*.c Compression/_Encryption/*/*/*.c Compression/_Encryption/*/*.h Compression/_Encryption/*/*/*.h)
UNARC_HEADERS = ArcStructure.h ArcCommand.h ArcProcess.h CUI.h WinCompat.h ArcIni.h Checksum.h SfxInstaller.h SfxGui.h SfxEmbedCls.h $(HEADERS)

DEC_LINKOBJ = $(DEC_OBJDIR)/unarc.o $(DEC_OBJDIR)/Environment.o $(DEC_OBJDIR)/Common.o $(DEC_OBJDIR)/Checksum.o $(DEC_OBJDIR)/FpmHost.o \
              $(DEC_OBJDIR)/CompressionLibrary.o $(DEC_OBJDIR)/C_LZMA.o $(DEC_OBJDIR)/lzma_fastdec.o $(LZMA_ASM_DEC) $(DEC_OBJDIR)/C_BCJ.o \
              $(DEC_OBJDIR)/C_Dict.o $(DEC_OBJDIR)/C_Delta.o $(DEC_OBJDIR)/C_REP.o $(DEC_OBJDIR)/C_SREP.o $(DEC_OBJDIR)/srep_dec.o \
              $(DEC_OBJDIR)/C_LZP.o $(DEC_OBJDIR)/C_PPMD.o $(DEC_OBJDIR)/C_External.o $(DEC_OBJDIR)/C_CLS.o \
              $(DEC_OBJDIR)/C_MM.o $(DEC_OBJDIR)/C_TTA.o $(DEC_OBJDIR)/C_Tornado.o \
              $(DEC_OBJDIR)/C_GRZip.o $(DEC_OBJDIR)/C_4x4.o $(DEC_OBJDIR)/C_Encryption.o

SFX_LINKOBJ = $(DEC_OBJDIR)/unarc_sfx.o $(DEC_OBJDIR)/Environment.o $(DEC_OBJDIR)/Common.o $(DEC_OBJDIR)/Checksum.o \
              $(DEC_OBJDIR)/CompressionLibrary.o $(DEC_OBJDIR)/C_LZMA.o $(DEC_OBJDIR)/lzma_fastdec.o $(LZMA_ASM_DEC) $(DEC_OBJDIR)/C_BCJ.o \
              $(DEC_OBJDIR)/C_Dict.o $(DEC_OBJDIR)/C_Delta.o $(DEC_OBJDIR)/C_REP.o $(DEC_OBJDIR)/C_SREP.o $(DEC_OBJDIR)/srep_dec.o \
              $(DEC_OBJDIR)/C_LZP.o $(DEC_OBJDIR)/C_PPMD.o $(DEC_OBJDIR)/C_External.o $(DEC_OBJDIR)/C_CLS.o \
              $(DEC_OBJDIR)/C_MM.o $(DEC_OBJDIR)/C_TTA.o $(DEC_OBJDIR)/C_Tornado.o \
              $(DEC_OBJDIR)/C_GRZip.o $(DEC_OBJDIR)/C_4x4.o $(DEC_OBJDIR)/C_Encryption.o

SFX_MINI_LINKOBJ = $(DEC_OBJDIR)/unarc_sfx_mini.o $(DEC_OBJDIR)/Environment.o $(DEC_OBJDIR)/Common.o \
                   $(DEC_OBJDIR)/CompressionLibrary.o $(DEC_OBJDIR)/C_LZMA.o $(DEC_OBJDIR)/lzma_fastdec.o $(LZMA_ASM_DEC) $(DEC_OBJDIR)/C_BCJ.o \
                   $(DEC_OBJDIR)/C_Delta.o $(DEC_OBJDIR)/C_REP.o $(DEC_OBJDIR)/C_SREP.o $(DEC_OBJDIR)/srep_dec.o \
                   $(DEC_OBJDIR)/C_CLS.o $(DEC_OBJDIR)/C_4x4.o

SFX_GUI_LINKOBJ  = $(subst unarc_sfx.o,unarc_sfx_gui.o,$(SFX_LINKOBJ))
SFX_INST_LINKOBJ = $(subst unarc_sfx.o,unarc_sfx_inst.o,$(SFX_LINKOBJ))

ENC_LINKOBJ = $(ENC_OBJDIR)/arc.o $(ENC_OBJDIR)/nbx_feat.o $(ENC_OBJDIR)/Recovery.o $(ENC_OBJDIR)/Environment.o $(ENC_OBJDIR)/Common.o $(ENC_OBJDIR)/Checksum.o $(ENC_OBJDIR)/FpmHost.o \
              $(ENC_OBJDIR)/CompressionLibrary.o $(ENC_OBJDIR)/C_LZMA.o $(ENC_OBJDIR)/lzma_fastdec.o $(ENC_OBJDIR)/lzma_fastenc.o $(LZMA_ASM_ENC) $(MF_ASM_ENC) $(ENC_OBJDIR)/C_BCJ.o \
              $(ENC_OBJDIR)/C_Dict.o $(ENC_OBJDIR)/C_Delta.o $(ENC_OBJDIR)/C_REP.o $(ENC_OBJDIR)/C_SREP.o $(ENC_OBJDIR)/srep_dec.o $(ENC_OBJDIR)/srep_enc.o \
              $(ENC_OBJDIR)/C_LZP.o $(ENC_OBJDIR)/C_PPMD.o $(ENC_OBJDIR)/C_External.o $(ENC_OBJDIR)/C_CLS.o \
              $(ENC_OBJDIR)/C_MM.o $(ENC_OBJDIR)/C_TTA.o $(ENC_OBJDIR)/C_Tornado.o \
              $(ENC_OBJDIR)/C_GRZip.o $(ENC_OBJDIR)/libsais.o $(ENC_OBJDIR)/C_4x4.o $(ENC_OBJDIR)/C_Encryption.o

DEC_WIN64_LINKOBJ = $(DEC_WIN64_OBJDIR)/unarc.o $(DEC_WIN64_OBJDIR)/Environment.o $(DEC_WIN64_OBJDIR)/Common.o $(DEC_WIN64_OBJDIR)/Checksum.o $(DEC_WIN64_OBJDIR)/FpmHost.o \
                    $(DEC_WIN64_OBJDIR)/CompressionLibrary.o $(DEC_WIN64_OBJDIR)/C_LZMA.o $(DEC_WIN64_OBJDIR)/lzma_fastdec.o $(DEC_WIN64_OBJDIR)/LzmaDecOpt.o $(DEC_WIN64_OBJDIR)/C_BCJ.o \
                    $(DEC_WIN64_OBJDIR)/C_Dict.o $(DEC_WIN64_OBJDIR)/C_Delta.o $(DEC_WIN64_OBJDIR)/C_REP.o $(DEC_WIN64_OBJDIR)/C_SREP.o $(DEC_WIN64_OBJDIR)/srep_dec.o \
                    $(DEC_WIN64_OBJDIR)/C_LZP.o $(DEC_WIN64_OBJDIR)/C_PPMD.o $(DEC_WIN64_OBJDIR)/C_External.o $(DEC_WIN64_OBJDIR)/C_CLS.o \
                    $(DEC_WIN64_OBJDIR)/C_MM.o $(DEC_WIN64_OBJDIR)/C_TTA.o $(DEC_WIN64_OBJDIR)/C_Tornado.o \
                    $(DEC_WIN64_OBJDIR)/C_GRZip.o $(DEC_WIN64_OBJDIR)/C_4x4.o $(DEC_WIN64_OBJDIR)/C_Encryption.o

SFX_WIN64_LINKOBJ = $(DEC_WIN64_OBJDIR)/unarc_sfx.o $(DEC_WIN64_OBJDIR)/Environment.o $(DEC_WIN64_OBJDIR)/Common.o $(DEC_WIN64_OBJDIR)/Checksum.o \
                    $(DEC_WIN64_OBJDIR)/CompressionLibrary.o $(DEC_WIN64_OBJDIR)/C_LZMA.o $(DEC_WIN64_OBJDIR)/lzma_fastdec.o $(DEC_WIN64_OBJDIR)/LzmaDecOpt.o $(DEC_WIN64_OBJDIR)/C_BCJ.o \
                    $(DEC_WIN64_OBJDIR)/C_Dict.o $(DEC_WIN64_OBJDIR)/C_Delta.o $(DEC_WIN64_OBJDIR)/C_REP.o $(DEC_WIN64_OBJDIR)/C_SREP.o $(DEC_WIN64_OBJDIR)/srep_dec.o \
                    $(DEC_WIN64_OBJDIR)/C_LZP.o $(DEC_WIN64_OBJDIR)/C_PPMD.o $(DEC_WIN64_OBJDIR)/C_External.o $(DEC_WIN64_OBJDIR)/C_CLS.o \
                    $(DEC_WIN64_OBJDIR)/C_MM.o $(DEC_WIN64_OBJDIR)/C_TTA.o $(DEC_WIN64_OBJDIR)/C_Tornado.o \
                    $(DEC_WIN64_OBJDIR)/C_GRZip.o $(DEC_WIN64_OBJDIR)/C_4x4.o $(DEC_WIN64_OBJDIR)/C_Encryption.o

SFX_MINI_WIN64_LINKOBJ = $(DEC_WIN64_OBJDIR)/unarc_sfx_mini.o $(DEC_WIN64_OBJDIR)/Environment.o $(DEC_WIN64_OBJDIR)/Common.o \
                         $(DEC_WIN64_OBJDIR)/CompressionLibrary.o $(DEC_WIN64_OBJDIR)/C_LZMA.o $(DEC_WIN64_OBJDIR)/lzma_fastdec.o $(DEC_WIN64_OBJDIR)/LzmaDecOpt.o $(DEC_WIN64_OBJDIR)/C_BCJ.o \
                         $(DEC_WIN64_OBJDIR)/C_Delta.o $(DEC_WIN64_OBJDIR)/C_REP.o $(DEC_WIN64_OBJDIR)/C_SREP.o $(DEC_WIN64_OBJDIR)/srep_dec.o \
                         $(DEC_WIN64_OBJDIR)/C_CLS.o $(DEC_WIN64_OBJDIR)/C_4x4.o

SFX_GUI_WIN64_LINKOBJ  = $(subst unarc_sfx.o,unarc_sfx_gui.o,$(SFX_WIN64_LINKOBJ))
SFX_INST_WIN64_LINKOBJ = $(subst unarc_sfx.o,unarc_sfx_inst.o,$(SFX_WIN64_LINKOBJ))

ENC_WIN64_LINKOBJ = $(ENC_WIN64_OBJDIR)/arc.o $(ENC_WIN64_OBJDIR)/nbx_feat.o $(ENC_WIN64_OBJDIR)/Recovery.o $(ENC_WIN64_OBJDIR)/Environment.o $(ENC_WIN64_OBJDIR)/Common.o $(ENC_WIN64_OBJDIR)/Checksum.o $(ENC_WIN64_OBJDIR)/FpmHost.o \
                    $(ENC_WIN64_OBJDIR)/CompressionLibrary.o $(ENC_WIN64_OBJDIR)/C_LZMA.o $(ENC_WIN64_OBJDIR)/lzma_fastdec.o $(ENC_WIN64_OBJDIR)/lzma_fastenc.o $(ENC_WIN64_OBJDIR)/LzmaDecOpt.o $(MF_ASM_ENC_WIN64) $(ENC_WIN64_OBJDIR)/C_BCJ.o \
                    $(ENC_WIN64_OBJDIR)/C_Dict.o $(ENC_WIN64_OBJDIR)/C_Delta.o $(ENC_WIN64_OBJDIR)/C_REP.o $(ENC_WIN64_OBJDIR)/C_SREP.o $(ENC_WIN64_OBJDIR)/srep_dec.o $(ENC_WIN64_OBJDIR)/srep_enc.o \
                    $(ENC_WIN64_OBJDIR)/C_LZP.o $(ENC_WIN64_OBJDIR)/C_PPMD.o $(ENC_WIN64_OBJDIR)/C_External.o $(ENC_WIN64_OBJDIR)/C_CLS.o \
                    $(ENC_WIN64_OBJDIR)/C_MM.o $(ENC_WIN64_OBJDIR)/C_TTA.o $(ENC_WIN64_OBJDIR)/C_Tornado.o \
                    $(ENC_WIN64_OBJDIR)/C_GRZip.o $(ENC_WIN64_OBJDIR)/libsais.o $(ENC_WIN64_OBJDIR)/C_4x4.o $(ENC_WIN64_OBJDIR)/C_Encryption.o

DEC_ARM64_LINKOBJ = $(DEC_ARM64_OBJDIR)/unarc.o $(DEC_ARM64_OBJDIR)/Environment.o $(DEC_ARM64_OBJDIR)/Common.o $(DEC_ARM64_OBJDIR)/Checksum.o $(DEC_ARM64_OBJDIR)/FpmHost.o \
                    $(DEC_ARM64_OBJDIR)/CompressionLibrary.o $(DEC_ARM64_OBJDIR)/C_LZMA.o $(DEC_ARM64_OBJDIR)/lzma_fastdec.o $(LZMA_ASM_DEC_ARM64) $(DEC_ARM64_OBJDIR)/C_BCJ.o \
                    $(DEC_ARM64_OBJDIR)/C_Dict.o $(DEC_ARM64_OBJDIR)/C_Delta.o $(DEC_ARM64_OBJDIR)/C_REP.o $(DEC_ARM64_OBJDIR)/C_SREP.o $(DEC_ARM64_OBJDIR)/srep_dec.o \
                    $(DEC_ARM64_OBJDIR)/C_LZP.o $(DEC_ARM64_OBJDIR)/C_PPMD.o $(DEC_ARM64_OBJDIR)/C_External.o $(DEC_ARM64_OBJDIR)/C_CLS.o \
                    $(DEC_ARM64_OBJDIR)/C_MM.o $(DEC_ARM64_OBJDIR)/C_TTA.o $(DEC_ARM64_OBJDIR)/C_Tornado.o \
                    $(DEC_ARM64_OBJDIR)/C_GRZip.o $(DEC_ARM64_OBJDIR)/C_4x4.o $(DEC_ARM64_OBJDIR)/C_Encryption.o

SFX_ARM64_LINKOBJ = $(DEC_ARM64_OBJDIR)/unarc_sfx.o $(DEC_ARM64_OBJDIR)/Environment.o $(DEC_ARM64_OBJDIR)/Common.o $(DEC_ARM64_OBJDIR)/Checksum.o \
                    $(DEC_ARM64_OBJDIR)/CompressionLibrary.o $(DEC_ARM64_OBJDIR)/C_LZMA.o $(DEC_ARM64_OBJDIR)/lzma_fastdec.o $(LZMA_ASM_DEC_ARM64) $(DEC_ARM64_OBJDIR)/C_BCJ.o \
                    $(DEC_ARM64_OBJDIR)/C_Dict.o $(DEC_ARM64_OBJDIR)/C_Delta.o $(DEC_ARM64_OBJDIR)/C_REP.o $(DEC_ARM64_OBJDIR)/C_SREP.o $(DEC_ARM64_OBJDIR)/srep_dec.o \
                    $(DEC_ARM64_OBJDIR)/C_LZP.o $(DEC_ARM64_OBJDIR)/C_PPMD.o $(DEC_ARM64_OBJDIR)/C_External.o $(DEC_ARM64_OBJDIR)/C_CLS.o \
                    $(DEC_ARM64_OBJDIR)/C_MM.o $(DEC_ARM64_OBJDIR)/C_TTA.o $(DEC_ARM64_OBJDIR)/C_Tornado.o \
                    $(DEC_ARM64_OBJDIR)/C_GRZip.o $(DEC_ARM64_OBJDIR)/C_4x4.o $(DEC_ARM64_OBJDIR)/C_Encryption.o

SFX_MINI_ARM64_LINKOBJ = $(DEC_ARM64_OBJDIR)/unarc_sfx_mini.o $(DEC_ARM64_OBJDIR)/Environment.o $(DEC_ARM64_OBJDIR)/Common.o \
                         $(DEC_ARM64_OBJDIR)/CompressionLibrary.o $(DEC_ARM64_OBJDIR)/C_LZMA.o $(DEC_ARM64_OBJDIR)/lzma_fastdec.o $(LZMA_ASM_DEC_ARM64) $(DEC_ARM64_OBJDIR)/C_BCJ.o \
                         $(DEC_ARM64_OBJDIR)/C_Delta.o $(DEC_ARM64_OBJDIR)/C_REP.o $(DEC_ARM64_OBJDIR)/C_SREP.o $(DEC_ARM64_OBJDIR)/srep_dec.o \
                         $(DEC_ARM64_OBJDIR)/C_CLS.o $(DEC_ARM64_OBJDIR)/C_4x4.o

SFX_GUI_ARM64_LINKOBJ  = $(subst unarc_sfx.o,unarc_sfx_gui.o,$(SFX_ARM64_LINKOBJ))
SFX_INST_ARM64_LINKOBJ = $(subst unarc_sfx.o,unarc_sfx_inst.o,$(SFX_ARM64_LINKOBJ))

ENC_ARM64_LINKOBJ = $(ENC_ARM64_OBJDIR)/arc.o $(ENC_ARM64_OBJDIR)/nbx_feat.o $(ENC_ARM64_OBJDIR)/Recovery.o $(ENC_ARM64_OBJDIR)/Environment.o $(ENC_ARM64_OBJDIR)/Common.o $(ENC_ARM64_OBJDIR)/Checksum.o $(ENC_ARM64_OBJDIR)/FpmHost.o \
                    $(ENC_ARM64_OBJDIR)/CompressionLibrary.o $(ENC_ARM64_OBJDIR)/C_LZMA.o $(ENC_ARM64_OBJDIR)/lzma_fastdec.o $(ENC_ARM64_OBJDIR)/lzma_fastenc.o $(LZMA_ASM_ENC_ARM64) $(ENC_ARM64_OBJDIR)/C_BCJ.o \
                    $(ENC_ARM64_OBJDIR)/C_Dict.o $(ENC_ARM64_OBJDIR)/C_Delta.o $(ENC_ARM64_OBJDIR)/C_REP.o $(ENC_ARM64_OBJDIR)/C_SREP.o $(ENC_ARM64_OBJDIR)/srep_dec.o $(ENC_ARM64_OBJDIR)/srep_enc.o \
                    $(ENC_ARM64_OBJDIR)/C_LZP.o $(ENC_ARM64_OBJDIR)/C_PPMD.o $(ENC_ARM64_OBJDIR)/C_External.o $(ENC_ARM64_OBJDIR)/C_CLS.o \
                    $(ENC_ARM64_OBJDIR)/C_MM.o $(ENC_ARM64_OBJDIR)/C_TTA.o $(ENC_ARM64_OBJDIR)/C_Tornado.o \
                    $(ENC_ARM64_OBJDIR)/C_GRZip.o $(ENC_ARM64_OBJDIR)/libsais.o $(ENC_ARM64_OBJDIR)/C_4x4.o $(ENC_ARM64_OBJDIR)/C_Encryption.o

.PHONY: all win64 arm64 riscv64 both all-platforms debug clean info info_win64 info_arm64 info_riscv64 install uninstall lib dll lib-win64 lib-arm64 lib-riscv64 lib-all

all: info arc unarc arc.sfx arc-mini.sfx arc-gui.sfx arc-inst.sfx
	@mkdir -p ../build/linux
	cp -f arc ../build/linux/arc
	cp -f unarc ../build/linux/unarc
	cp -f arc.sfx ../build/linux/arc.sfx
	cp -f arc-mini.sfx ../build/linux/arc-mini.sfx
	cp -f arc-gui.sfx ../build/linux/arc-gui.sfx
	cp -f arc-inst.sfx ../build/linux/arc-inst.sfx
	@if [ -f ../arc.ini.example ]; then cp -f ../arc.ini.example ../build/linux/arc.ini.example; fi
	@echo "=== Linux binaries updated in ../build/linux/ ==="
	@ls -lh ../build/linux/arc ../build/linux/unarc ../build/linux/arc*.sfx

win64: info_win64 arc.exe unarc.exe arc.sfx.exe arc-mini.sfx.exe arc-gui.sfx.exe arc-inst.sfx.exe
	@mkdir -p ../build/win64
	cp -f arc.exe ../build/win64/arc.exe
	cp -f unarc.exe ../build/win64/unarc.exe
	cp -f arc.sfx.exe ../build/win64/arc.sfx.exe
	cp -f arc-mini.sfx.exe ../build/win64/arc-mini.sfx.exe
	cp -f arc-gui.sfx.exe ../build/win64/arc-gui.sfx.exe
	cp -f arc-inst.sfx.exe ../build/win64/arc-inst.sfx.exe
	@if [ -f ../arc.ini.example ]; then cp -f ../arc.ini.example ../build/win64/arc.ini.example; fi
	@echo "=== Windows 64-bit binaries updated in ../build/win64/ ==="
	@ls -lh ../build/win64/arc.exe ../build/win64/unarc.exe ../build/win64/arc*.sfx.exe

arm64: info_arm64 arc-arm64 unarc-arm64 arc.sfx-arm64 arc-mini.sfx-arm64 arc-gui.sfx-arm64 arc-inst.sfx-arm64
	@mkdir -p ../build/linux-arm64
	cp -f arc-arm64 ../build/linux-arm64/arc
	cp -f unarc-arm64 ../build/linux-arm64/unarc
	cp -f arc.sfx-arm64 ../build/linux-arm64/arc.sfx
	cp -f arc-mini.sfx-arm64 ../build/linux-arm64/arc-mini.sfx
	cp -f arc-gui.sfx-arm64 ../build/linux-arm64/arc-gui.sfx
	cp -f arc-inst.sfx-arm64 ../build/linux-arm64/arc-inst.sfx
	@if [ -f ../arc.ini.example ]; then cp -f ../arc.ini.example ../build/linux-arm64/arc.ini.example; fi
	@echo "=== Linux ARM64 binaries updated in ../build/linux-arm64/ ==="
	@ls -lh ../build/linux-arm64/arc ../build/linux-arm64/unarc ../build/linux-arm64/arc*.sfx

both: all win64

all-platforms: all win64 arm64

info:
	@echo "Building Linux targets with $(MODE_DESC)"

info_win64:
	@echo "Building Windows 64-bit targets (MinGW-w64 static)"

info_arm64:
	@echo "Building Linux ARM64 targets (aarch64 cross-compilation)"

debug:
	$(MAKE) DEBUG=1

clean:
	rm -rf arc unarc arc.sfx arc-mini.sfx arc-gui.sfx arc-inst.sfx \
	       arc.exe unarc.exe arc.sfx.exe arc-mini.sfx.exe arc-gui.sfx.exe arc-inst.sfx.exe \
	       arc-arm64 unarc-arm64 arc.sfx-arm64 arc-mini.sfx-arm64 arc-gui.sfx-arm64 arc-inst.sfx-arm64 \
	       arc-riscv64 unarc-riscv64 arc.sfx-riscv64 arc-mini.sfx-riscv64 arc-gui.sfx-riscv64 arc-inst.sfx-riscv64 \
	       unarc.dll libunarc.dll.a libunarc.so libunarc.a \
	       libunarc-arm64.so libunarc-arm64.a libunarc-riscv64.so libunarc-riscv64.a \
	       $(DEC_OBJDIR) $(ENC_OBJDIR) $(DEC_WIN64_OBJDIR) $(ENC_WIN64_OBJDIR) $(DEC_ARM64_OBJDIR) $(ENC_ARM64_OBJDIR) \
	       $(DEC_LIB_OBJDIR) $(DEC_LIB_WIN64_OBJDIR) $(DEC_LIB_ARM64_OBJDIR) $(DEC_RISCV64_OBJDIR) $(ENC_RISCV64_OBJDIR) $(DEC_LIB_RISCV64_OBJDIR) *.o

PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
LIBDIR ?= $(PREFIX)/lib/freearc

install: all
	install -d $(DESTDIR)$(BINDIR)
	install -d $(DESTDIR)$(LIBDIR)
	install -m 755 arc $(DESTDIR)$(BINDIR)/arc
	install -m 755 unarc $(DESTDIR)$(BINDIR)/unarc
	install -m 755 arc.sfx $(DESTDIR)$(LIBDIR)/arc.sfx
	install -m 755 arc-mini.sfx $(DESTDIR)$(LIBDIR)/arc-mini.sfx
	install -m 755 arc-gui.sfx $(DESTDIR)$(LIBDIR)/arc-gui.sfx
	install -m 755 arc-inst.sfx $(DESTDIR)$(LIBDIR)/arc-inst.sfx
	install -d $(DESTDIR)$(PREFIX)/lib/arc
	ln -sfn ../freearc/arc.sfx $(DESTDIR)$(PREFIX)/lib/arc/arc.sfx
	ln -sfn ../freearc/arc-mini.sfx $(DESTDIR)$(PREFIX)/lib/arc/arc-mini.sfx
	ln -sfn ../freearc/arc-gui.sfx $(DESTDIR)$(PREFIX)/lib/arc/arc-gui.sfx
	ln -sfn ../freearc/arc-inst.sfx $(DESTDIR)$(PREFIX)/lib/arc/arc-inst.sfx

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/arc $(DESTDIR)$(BINDIR)/unarc
	rm -rf $(DESTDIR)$(LIBDIR) $(DESTDIR)$(PREFIX)/lib/arc

# ===================================================================
# Linux Binaries
# ===================================================================

arc: $(ENC_LINKOBJ)
	$(CXX) $(ENC_LINKOBJ) $(UNIX_LINK_FLAGS) -o $@
	@$(STRIP_CMD)

unarc: $(DEC_LINKOBJ)
	$(CXX) $(DEC_LINKOBJ) $(UNIX_LINK_FLAGS) -o $@
	@$(STRIP_CMD)

arc.sfx: $(SFX_LINKOBJ)
	$(CXX) $(SFX_LINKOBJ) $(UNIX_LINK_FLAGS) -o $@
	@$(STRIP_CMD)

arc-mini.sfx: $(SFX_MINI_LINKOBJ)
	$(CXX) $(SFX_MINI_LINKOBJ) $(UNIX_LINK_FLAGS) -o $@
	@$(STRIP_CMD)

arc-gui.sfx: $(SFX_GUI_LINKOBJ)
	$(CXX) $(SFX_GUI_LINKOBJ) $(UNIX_LINK_FLAGS) -o $@
	@$(STRIP_CMD)

arc-inst.sfx: $(SFX_INST_LINKOBJ)
	$(CXX) $(SFX_INST_LINKOBJ) $(UNIX_LINK_FLAGS) -o $@
	@$(STRIP_CMD)

# --- Linux unarc (decoder) objects ---

$(DEC_OBJDIR):
	mkdir -p $(DEC_OBJDIR)

$(DEC_OBJDIR)/unarc.o: unarc.cpp $(UNARC_HEADERS) FpmHost.h ../fpm/fpm.h | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(CFLAGS))) $(FPM_DEFS) -o $@ $<

$(DEC_OBJDIR)/FpmHost.o: FpmHost.cpp FpmHost.h ../fpm/fpm.h Version.h | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(CFLAGS))) $(FPM_DEFS) -o $@ $<

$(DEC_OBJDIR)/unarc_sfx.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(CFLAGS))) -DFREEARC_SFX -o $@ $<

$(DEC_OBJDIR)/unarc_sfx_mini.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(CFLAGS))) -DFREEARC_SFX -DFREEARC_SFX_MINI -o $@ $<

$(DEC_OBJDIR)/unarc_sfx_gui.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(CFLAGS))) -DFREEARC_SFX -DFREEARC_GUI -o $@ $<

$(DEC_OBJDIR)/unarc_sfx_inst.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(CFLAGS))) -DFREEARC_SFX -DFREEARC_INSTALLER -o $@ $<

$(DEC_OBJDIR)/Environment.o: Environment.cpp Environment.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(CFLAGS))) -o $@ $<

$(DEC_OBJDIR)/CompressionLibrary.o: Compression/CompressionLibrary.cpp $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/Common.o: Compression/Common.cpp $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/Checksum.o: Checksum.cpp Checksum.h WinCompat.h | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_COLD,$(CFLAGS)) -o $@ $<

$(DEC_OBJDIR)/C_External.o: Compression/External/C_External.cpp Compression/External/C_External.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_COLD,$(CFLAGS)) -o $@ $<

$(DEC_OBJDIR)/C_CLS.o: Compression/CLS/C_CLS.cpp Compression/CLS/C_CLS.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(CFLAGS)) -o $@ $<

$(DEC_OBJDIR)/C_BCJ.o: Compression/LZMA2/C_BCJ.cpp Compression/LZMA2/C_BCJ.h Compression/LZMA2/C/Bra86.c Compression/LZMA2/C/Bra.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_LZMA.o: Compression/LZMA2/C_LZMA.cpp Compression/LZMA2/C_LZMA.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_Dict.o: Compression/Dict/C_Dict.cpp Compression/Dict/C_Dict.h Compression/Dict/dict.cpp $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_Delta.o: Compression/Delta/C_Delta.cpp Compression/Delta/C_Delta.h Compression/Delta/Delta.cpp $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_REP.o: Compression/REP/C_REP.cpp Compression/REP/C_REP.h Compression/REP/rep.cpp $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_SREP.o: Compression/SREP/C_SREP.cpp Compression/SREP/C_SREP.h Compression/SREP/srep_dec.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(CFLAGS)) -o $@ $<

$(DEC_OBJDIR)/srep_dec.o: Compression/SREP/srep_dec.cpp Compression/SREP/srep_dec.h | $(DEC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(CFLAGS)) -o $@ $<

$(DEC_OBJDIR)/C_LZP.o: Compression/LZP/C_LZP.cpp Compression/LZP/C_LZP.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_PPMD.o: Compression/PPMD/C_PPMD.cpp Compression/PPMD/C_PPMD.h Compression/PPMD/Model.cpp Compression/PPMD/SubAlloc.hpp Compression/PPMD/Coder.hpp Compression/PPMD/PPMd.h Compression/PPMD/PPMdType.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS_NO_SA) -o $@ $<

$(DEC_OBJDIR)/C_MM.o: Compression/MM/C_MM.cpp Compression/MM/C_MM.h Compression/MM/mm.cpp Compression/MM/mmdet.cpp Compression/MM/mmdet.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_TTA.o: Compression/MM/C_TTA.cpp Compression/MM/C_TTA.h Compression/MM/tta.cpp Compression/MM/filters.cpp Compression/MM/filters.h Compression/MM/entropy.cpp Compression/MM/entropy.h Compression/MM/mmdet.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS_NO_SA) -fwrapv -fno-lto -o $@ $<

$(DEC_OBJDIR)/C_Tornado.o: $(TORNADO_DEPS) $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_GRZip.o: Compression/GRZip/C_GRZip.cpp Compression/GRZip/C_GRZip.h $(GRZIP_DEPS) $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_4x4.o: Compression/4x4/C_4x4.cpp Compression/4x4/C_4x4.h $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -o $@ $<

$(DEC_OBJDIR)/C_Encryption.o: $(ENC_CRYPTO_DEPS) $(HEADERS) | $(DEC_OBJDIR)
	$(CXX) -c $(CFLAGS) -ICompression -ICompression/_Encryption -ICompression/_Encryption/headers -o $@ $<

# --- Linux arc (encoder) objects ---

$(ENC_OBJDIR):
	mkdir -p $(ENC_OBJDIR)

$(ENC_OBJDIR)/arc.o: arc.cpp Environment.h ArcIni.h ArcStructure.h Recovery.h WinCompat.h nbx_feat.h Checksum.h SfxEmbedCls.h FpmHost.h ../fpm/fpm.h Compression/MM/mmdet.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(ENC_CFLAGS)) $(ENC_ARC_FLAGS) $(FPM_DEFS) -o $@ $<

$(ENC_OBJDIR)/nbx_feat.o: nbx_feat.cpp nbx_feat.h | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(ENC_CFLAGS)) -o $@ $<

$(ENC_OBJDIR)/Recovery.o: Recovery.cpp Recovery.h WinCompat.h Compression/Common.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(ENC_CFLAGS)) -o $@ $<

$(ENC_OBJDIR)/Environment.o: Environment.cpp Environment.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(ENC_CFLAGS)) -o $@ $<

$(ENC_OBJDIR)/CompressionLibrary.o: Compression/CompressionLibrary.cpp $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/Common.o: Compression/Common.cpp $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/Checksum.o: Checksum.cpp Checksum.h WinCompat.h | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_COLD,$(ENC_CFLAGS)) -o $@ $<

$(ENC_OBJDIR)/FpmHost.o: FpmHost.cpp FpmHost.h ../fpm/fpm.h Version.h | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(ENC_CFLAGS))) $(FPM_DEFS) -o $@ $<

$(ENC_OBJDIR)/C_External.o: Compression/External/C_External.cpp Compression/External/C_External.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/C_CLS.o: Compression/CLS/C_CLS.cpp Compression/CLS/C_CLS.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(ENC_CFLAGS)) -o $@ $<

$(ENC_OBJDIR)/C_BCJ.o: Compression/LZMA2/C_BCJ.cpp Compression/LZMA2/C_BCJ.h Compression/LZMA2/C/Bra86.c Compression/LZMA2/C/Bra.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/C_LZMA.o: Compression/LZMA2/C_LZMA.cpp Compression/LZMA2/C_LZMA.h $(LZMA_ENC_DEPS) $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) $(ENC_LZMA_FLAGS) $(MF_ASM_DEFS) -o $@ $<

$(ENC_OBJDIR)/C_Dict.o: Compression/Dict/C_Dict.cpp Compression/Dict/C_Dict.h Compression/Dict/dict.cpp $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/C_Delta.o: Compression/Delta/C_Delta.cpp Compression/Delta/C_Delta.h Compression/Delta/Delta.cpp $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/C_REP.o: Compression/REP/C_REP.cpp Compression/REP/C_REP.h Compression/REP/rep.cpp $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/C_SREP.o: Compression/SREP/C_SREP.cpp Compression/SREP/C_SREP.h Compression/SREP/srep_dec.h Compression/SREP/srep_enc.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(ENC_CFLAGS)) -o $@ $<

$(ENC_OBJDIR)/srep_dec.o: Compression/SREP/srep_dec.cpp Compression/SREP/srep_dec.h | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(ENC_CFLAGS)) -o $@ $<

$(ENC_OBJDIR)/srep_enc.o: Compression/SREP/srep_enc.cpp Compression/SREP/srep_enc.h | $(ENC_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(ENC_CFLAGS)) -o $@ $<

$(ENC_OBJDIR)/C_LZP.o: Compression/LZP/C_LZP.cpp Compression/LZP/C_LZP.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/C_PPMD.o: Compression/PPMD/C_PPMD.cpp Compression/PPMD/C_PPMD.h Compression/PPMD/Model.cpp Compression/PPMD/SubAlloc.hpp Compression/PPMD/Coder.hpp Compression/PPMD/PPMd.h Compression/PPMD/PPMdType.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS_NO_SA) -o $@ $<

$(ENC_OBJDIR)/C_MM.o: Compression/MM/C_MM.cpp Compression/MM/C_MM.h Compression/MM/mm.cpp Compression/MM/mmdet.cpp Compression/MM/mmdet.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/C_TTA.o: Compression/MM/C_TTA.cpp Compression/MM/C_TTA.h Compression/MM/tta.cpp Compression/MM/filters.cpp Compression/MM/filters.h Compression/MM/entropy.cpp Compression/MM/entropy.h Compression/MM/mmdet.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS_NO_SA) -fwrapv -fno-lto -o $@ $<

$(ENC_OBJDIR)/C_Tornado.o: $(TORNADO_DEPS) $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) $(ENC_TOR_FLAGS) $(MF_ASM_DEFS) -o $@ $<

$(ENC_OBJDIR)/C_GRZip.o: Compression/GRZip/C_GRZip.cpp Compression/GRZip/C_GRZip.h $(GRZIP_DEPS) $(LIBSAIS_DEPS) $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -DGRZ_USE_LIBSAIS -o $@ $<
$(ENC_OBJDIR)/libsais.o: $(LIBSAIS_DEPS) | $(ENC_OBJDIR)
	$(CC) -c -w $(MODE_CFLAGS) -I../cls/third_party/bcm -o $@ $(LIBSAIS_SRC)

$(ENC_OBJDIR)/C_4x4.o: Compression/4x4/C_4x4.cpp Compression/4x4/C_4x4.h $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -o $@ $<

$(ENC_OBJDIR)/C_Encryption.o: $(ENC_CRYPTO_DEPS) $(HEADERS) | $(ENC_OBJDIR)
	$(CXX) -c $(ENC_CFLAGS) -ICompression/_Encryption -ICompression/_Encryption/headers -o $@ $<

# ===================================================================
# Windows 64-bit Binaries (MinGW-w64)
# ===================================================================

arc.exe: $(ENC_WIN64_LINKOBJ)
	$(CXX_WIN64) $(ENC_WIN64_LINKOBJ) $(WIN64_LINK_FLAGS) -o $@

unarc.exe: $(DEC_WIN64_LINKOBJ)
	$(CXX_WIN64) $(DEC_WIN64_LINKOBJ) $(WIN64_LINK_FLAGS) -o $@

arc.sfx.exe: $(SFX_WIN64_LINKOBJ)
	$(CXX_WIN64) $(SFX_WIN64_LINKOBJ) $(WIN64_LINK_FLAGS) -o $@

arc-mini.sfx.exe: $(SFX_MINI_WIN64_LINKOBJ)
	$(CXX_WIN64) $(SFX_MINI_WIN64_LINKOBJ) $(WIN64_LINK_FLAGS) -o $@

arc-gui.sfx.exe: $(SFX_GUI_WIN64_LINKOBJ)
	$(CXX_WIN64) $(SFX_GUI_WIN64_LINKOBJ) $(WIN64_GUI_LINK_FLAGS) -o $@

arc-inst.sfx.exe: $(SFX_INST_WIN64_LINKOBJ)
	$(CXX_WIN64) $(SFX_INST_WIN64_LINKOBJ) $(WIN64_LINK_FLAGS) -o $@

# --- Win64 unarc (decoder) objects ---

$(DEC_WIN64_OBJDIR):
	mkdir -p $(DEC_WIN64_OBJDIR)

$(DEC_WIN64_OBJDIR)/unarc.o: unarc.cpp $(UNARC_HEADERS) FpmHost.h ../fpm/fpm.h | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(WIN64_CFLAGS))) $(FPM_DEFS) -o $@ $<

$(DEC_WIN64_OBJDIR)/FpmHost.o: FpmHost.cpp FpmHost.h ../fpm/fpm.h Version.h | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(WIN64_CFLAGS))) $(FPM_DEFS) -o $@ $<

$(DEC_WIN64_OBJDIR)/unarc_sfx.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(WIN64_CFLAGS))) -DFREEARC_SFX -o $@ $<

$(DEC_WIN64_OBJDIR)/unarc_sfx_mini.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(WIN64_CFLAGS))) -DFREEARC_SFX -DFREEARC_SFX_MINI -o $@ $<

$(DEC_WIN64_OBJDIR)/unarc_sfx_gui.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(WIN64_CFLAGS))) -DFREEARC_SFX -DFREEARC_GUI -o $@ $<

$(DEC_WIN64_OBJDIR)/unarc_sfx_inst.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(WIN64_CFLAGS))) -DFREEARC_SFX -DFREEARC_INSTALLER -o $@ $<

$(DEC_WIN64_OBJDIR)/Environment.o: Environment.cpp Environment.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(WIN64_CFLAGS))) -o $@ $<

$(DEC_WIN64_OBJDIR)/CompressionLibrary.o: Compression/CompressionLibrary.cpp $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/Common.o: Compression/Common.cpp $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/Checksum.o: Checksum.cpp Checksum.h WinCompat.h | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_COLD,$(WIN64_CFLAGS)) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_External.o: Compression/External/C_External.cpp Compression/External/C_External.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_COLD,$(WIN64_CFLAGS)) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_CLS.o: Compression/CLS/C_CLS.cpp Compression/CLS/C_CLS.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_CFLAGS)) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_BCJ.o: Compression/LZMA2/C_BCJ.cpp Compression/LZMA2/C_BCJ.h Compression/LZMA2/C/Bra86.c Compression/LZMA2/C/Bra.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_LZMA.o: Compression/LZMA2/C_LZMA.cpp Compression/LZMA2/C_LZMA.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_Dict.o: Compression/Dict/C_Dict.cpp Compression/Dict/C_Dict.h Compression/Dict/dict.cpp $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_Delta.o: Compression/Delta/C_Delta.cpp Compression/Delta/C_Delta.h Compression/Delta/Delta.cpp $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_REP.o: Compression/REP/C_REP.cpp Compression/REP/C_REP.h Compression/REP/rep.cpp $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_SREP.o: Compression/SREP/C_SREP.cpp Compression/SREP/C_SREP.h Compression/SREP/srep_dec.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_CFLAGS)) -o $@ $<

$(DEC_WIN64_OBJDIR)/srep_dec.o: Compression/SREP/srep_dec.cpp Compression/SREP/srep_dec.h | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_CFLAGS)) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_LZP.o: Compression/LZP/C_LZP.cpp Compression/LZP/C_LZP.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_PPMD.o: Compression/PPMD/C_PPMD.cpp Compression/PPMD/C_PPMD.h Compression/PPMD/Model.cpp Compression/PPMD/SubAlloc.hpp Compression/PPMD/Coder.hpp Compression/PPMD/PPMd.h Compression/PPMD/PPMdType.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS_NO_SA) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_MM.o: Compression/MM/C_MM.cpp Compression/MM/C_MM.h Compression/MM/mm.cpp Compression/MM/mmdet.cpp Compression/MM/mmdet.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_TTA.o: Compression/MM/C_TTA.cpp Compression/MM/C_TTA.h Compression/MM/tta.cpp Compression/MM/filters.cpp Compression/MM/filters.h Compression/MM/entropy.cpp Compression/MM/entropy.h Compression/MM/mmdet.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS_NO_SA) -fwrapv -fno-lto -o $@ $<

$(DEC_WIN64_OBJDIR)/C_Tornado.o: $(TORNADO_DEPS) $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_GRZip.o: Compression/GRZip/C_GRZip.cpp Compression/GRZip/C_GRZip.h $(GRZIP_DEPS) $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_4x4.o: Compression/4x4/C_4x4.cpp Compression/4x4/C_4x4.h $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -o $@ $<

$(DEC_WIN64_OBJDIR)/C_Encryption.o: $(ENC_CRYPTO_DEPS) $(HEADERS) | $(DEC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_CFLAGS) -ICompression -ICompression/_Encryption -ICompression/_Encryption/headers -o $@ $<

# --- Win64 arc (encoder) objects ---

$(ENC_WIN64_OBJDIR):
	mkdir -p $(ENC_WIN64_OBJDIR)

$(ENC_WIN64_OBJDIR)/arc.o: arc.cpp Environment.h ArcIni.h ArcStructure.h Recovery.h WinCompat.h nbx_feat.h Checksum.h SfxEmbedCls.h FpmHost.h ../fpm/fpm.h Compression/MM/mmdet.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_ENC_CFLAGS)) $(FPM_DEFS) -o $@ $<

$(ENC_WIN64_OBJDIR)/FpmHost.o: FpmHost.cpp FpmHost.h ../fpm/fpm.h Version.h | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(WIN64_ENC_CFLAGS))) $(FPM_DEFS) -o $@ $<

$(ENC_WIN64_OBJDIR)/nbx_feat.o: nbx_feat.cpp nbx_feat.h | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_ENC_CFLAGS)) -o $@ $<

$(ENC_WIN64_OBJDIR)/Recovery.o: Recovery.cpp Recovery.h WinCompat.h Compression/Common.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_ENC_CFLAGS)) -o $@ $<

$(ENC_WIN64_OBJDIR)/Environment.o: Environment.cpp Environment.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_ENC_CFLAGS)) -o $@ $<

$(ENC_WIN64_OBJDIR)/CompressionLibrary.o: Compression/CompressionLibrary.cpp $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/Common.o: Compression/Common.cpp $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/Checksum.o: Checksum.cpp Checksum.h WinCompat.h | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_COLD,$(WIN64_ENC_CFLAGS)) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_External.o: Compression/External/C_External.cpp Compression/External/C_External.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_CLS.o: Compression/CLS/C_CLS.cpp Compression/CLS/C_CLS.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_ENC_CFLAGS)) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_BCJ.o: Compression/LZMA2/C_BCJ.cpp Compression/LZMA2/C_BCJ.h Compression/LZMA2/C/Bra86.c Compression/LZMA2/C/Bra.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_LZMA.o: Compression/LZMA2/C_LZMA.cpp Compression/LZMA2/C_LZMA.h $(LZMA_ENC_DEPS) $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) $(MF_ASM_WIN64_DEFS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_Dict.o: Compression/Dict/C_Dict.cpp Compression/Dict/C_Dict.h Compression/Dict/dict.cpp $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_Delta.o: Compression/Delta/C_Delta.cpp Compression/Delta/C_Delta.h Compression/Delta/Delta.cpp $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_REP.o: Compression/REP/C_REP.cpp Compression/REP/C_REP.h Compression/REP/rep.cpp $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_SREP.o: Compression/SREP/C_SREP.cpp Compression/SREP/C_SREP.h Compression/SREP/srep_dec.h Compression/SREP/srep_enc.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_ENC_CFLAGS)) -o $@ $<

$(ENC_WIN64_OBJDIR)/srep_dec.o: Compression/SREP/srep_dec.cpp Compression/SREP/srep_dec.h | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_ENC_CFLAGS)) -o $@ $<

$(ENC_WIN64_OBJDIR)/srep_enc.o: Compression/SREP/srep_enc.cpp Compression/SREP/srep_enc.h | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(WIN64_ENC_CFLAGS)) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_LZP.o: Compression/LZP/C_LZP.cpp Compression/LZP/C_LZP.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_PPMD.o: Compression/PPMD/C_PPMD.cpp Compression/PPMD/C_PPMD.h Compression/PPMD/Model.cpp Compression/PPMD/SubAlloc.hpp Compression/PPMD/Coder.hpp Compression/PPMD/PPMd.h Compression/PPMD/PPMdType.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS_NO_SA) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_MM.o: Compression/MM/C_MM.cpp Compression/MM/C_MM.h Compression/MM/mm.cpp Compression/MM/mmdet.cpp Compression/MM/mmdet.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_TTA.o: Compression/MM/C_TTA.cpp Compression/MM/C_TTA.h Compression/MM/tta.cpp Compression/MM/filters.cpp Compression/MM/filters.h Compression/MM/entropy.cpp Compression/MM/entropy.h Compression/MM/mmdet.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS_NO_SA) -fwrapv -fno-lto -o $@ $<

$(ENC_WIN64_OBJDIR)/C_Tornado.o: $(TORNADO_DEPS) $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) $(MF_ASM_WIN64_DEFS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_GRZip.o: Compression/GRZip/C_GRZip.cpp Compression/GRZip/C_GRZip.h $(GRZIP_DEPS) $(LIBSAIS_DEPS) $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -DGRZ_USE_LIBSAIS -o $@ $<
$(ENC_WIN64_OBJDIR)/libsais.o: $(LIBSAIS_DEPS) | $(ENC_WIN64_OBJDIR)
	$(CC_WIN64) -c -w -O3 -ffunction-sections -I../cls/third_party/bcm -o $@ $(LIBSAIS_SRC)

$(ENC_WIN64_OBJDIR)/C_4x4.o: Compression/4x4/C_4x4.cpp Compression/4x4/C_4x4.h $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -o $@ $<

$(ENC_WIN64_OBJDIR)/C_Encryption.o: $(ENC_CRYPTO_DEPS) $(HEADERS) | $(ENC_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(WIN64_ENC_CFLAGS) -ICompression/_Encryption -ICompression/_Encryption/headers -o $@ $<

# --- Vendored LZMA SDK 25.01 decoder (compiled as C; LzmaDec.c is #included by the unity wrapper) ---
$(DEC_OBJDIR)/lzma_fastdec.o: $(FASTDEC_DEPS) | $(DEC_OBJDIR)
	$(CC) -c -w $(MODE_CFLAGS) $(FASTDEC_DEFS) -o $@ $(FASTDEC_SRC)
$(ENC_OBJDIR)/lzma_fastdec.o: $(FASTDEC_DEPS) | $(ENC_OBJDIR)
	$(CC) -c -w $(MODE_CFLAGS) $(FASTDEC_DEFS) -o $@ $(FASTDEC_SRC)
$(ENC_OBJDIR)/lzma_fastenc.o: $(FASTENC_DEPS) | $(ENC_OBJDIR)
	$(CC) -c -w $(MODE_CFLAGS) $(MF_ASM_DEFS) -o $@ $(FASTENC_SRC)
$(DEC_OBJDIR)/LzmaDecOpt.o: $(LZMA_ASM_HOST_SRC) $(LZMA_ASM_HOST_DEPS) | $(DEC_OBJDIR)
	$(CC) -c -o $@ $<
$(ENC_OBJDIR)/LzmaDecOpt.o: $(LZMA_ASM_HOST_SRC) $(LZMA_ASM_HOST_DEPS) | $(ENC_OBJDIR)
	$(CC) -c -o $@ $<
$(DEC_WIN64_OBJDIR)/lzma_fastdec.o: $(FASTDEC_DEPS) | $(DEC_WIN64_OBJDIR)
	$(CC_WIN64) -c -w -O3 -DZ7_LZMA_DEC_OPT -o $@ $(FASTDEC_SRC)
$(ENC_WIN64_OBJDIR)/lzma_fastdec.o: $(FASTDEC_DEPS) | $(ENC_WIN64_OBJDIR)
	$(CC_WIN64) -c -w -O3 -DZ7_LZMA_DEC_OPT -o $@ $(FASTDEC_SRC)
$(ENC_WIN64_OBJDIR)/lzma_fastenc.o: $(FASTENC_DEPS) | $(ENC_WIN64_OBJDIR)
	$(CC_WIN64) -c -w -O3 $(MF_ASM_WIN64_DEFS) -o $@ $(FASTENC_SRC)
# --- x86-64 assembly match finders (encoder only) ---
$(ENC_OBJDIR)/fa_cpu_x86_64.o: Compression/asm/fa_cpu_x86_64.S $(MF_ASM_INC) | $(ENC_OBJDIR)
	$(CC) -c -o $@ $<
$(ENC_OBJDIR)/LzFind_x86_64.o: Compression/LZMA2/asm/LzFind_x86_64.S $(MF_ASM_INC) | $(ENC_OBJDIR)
	$(CC) -c -o $@ $<
$(ENC_OBJDIR)/LzFind25_x86_64.o: Compression/LZMA2/asm/LzFind25_x86_64.S $(MF_ASM_INC) | $(ENC_OBJDIR)
	$(CC) -c -o $@ $<
$(ENC_OBJDIR)/tor_match_x86_64.o: Compression/Tornado/asm/tor_match_x86_64.S $(MF_ASM_INC) | $(ENC_OBJDIR)
	$(CC) -c -o $@ $<
$(ENC_WIN64_OBJDIR)/fa_cpu_x86_64.o: Compression/asm/fa_cpu_x86_64.S $(MF_ASM_INC) | $(ENC_WIN64_OBJDIR)
	$(CC_WIN64) -c -o $@ $<
$(ENC_WIN64_OBJDIR)/LzFind_x86_64.o: Compression/LZMA2/asm/LzFind_x86_64.S $(MF_ASM_INC) | $(ENC_WIN64_OBJDIR)
	$(CC_WIN64) -c -o $@ $<
$(ENC_WIN64_OBJDIR)/LzFind25_x86_64.o: Compression/LZMA2/asm/LzFind25_x86_64.S $(MF_ASM_INC) | $(ENC_WIN64_OBJDIR)
	$(CC_WIN64) -c -o $@ $<
$(ENC_WIN64_OBJDIR)/tor_match_x86_64.o: Compression/Tornado/asm/tor_match_x86_64.S $(MF_ASM_INC) | $(ENC_WIN64_OBJDIR)
	$(CC_WIN64) -c -o $@ $<
$(DEC_WIN64_OBJDIR)/LzmaDecOpt.o: Compression/LZMA2/sdk25/asm/LzmaDecOpt.S | $(DEC_WIN64_OBJDIR)
	$(CC_WIN64) -c -o $@ $<
$(ENC_WIN64_OBJDIR)/LzmaDecOpt.o: Compression/LZMA2/sdk25/asm/LzmaDecOpt.S | $(ENC_WIN64_OBJDIR)
	$(CC_WIN64) -c -o $@ $<

# ===================================================================
# Linux ARM64 Binaries (aarch64 cross-compilation)
# ===================================================================

arc-arm64: $(ENC_ARM64_LINKOBJ)
	$(CXX_ARM64) $(ENC_ARM64_LINKOBJ) $(ARM64_LINK_FLAGS) -o $@

unarc-arm64: $(DEC_ARM64_LINKOBJ)
	$(CXX_ARM64) $(DEC_ARM64_LINKOBJ) $(ARM64_LINK_FLAGS) -o $@

arc.sfx-arm64: $(SFX_ARM64_LINKOBJ)
	$(CXX_ARM64) $(SFX_ARM64_LINKOBJ) $(ARM64_LINK_FLAGS) -o $@

arc-mini.sfx-arm64: $(SFX_MINI_ARM64_LINKOBJ)
	$(CXX_ARM64) $(SFX_MINI_ARM64_LINKOBJ) $(ARM64_LINK_FLAGS) -o $@

arc-gui.sfx-arm64: $(SFX_GUI_ARM64_LINKOBJ)
	$(CXX_ARM64) $(SFX_GUI_ARM64_LINKOBJ) $(ARM64_LINK_FLAGS) -o $@

arc-inst.sfx-arm64: $(SFX_INST_ARM64_LINKOBJ)
	$(CXX_ARM64) $(SFX_INST_ARM64_LINKOBJ) $(ARM64_LINK_FLAGS) -o $@

# --- ARM64 unarc (decoder) objects ---

$(DEC_ARM64_OBJDIR):
	mkdir -p $(DEC_ARM64_OBJDIR)

$(DEC_ARM64_OBJDIR)/unarc.o: unarc.cpp $(UNARC_HEADERS) FpmHost.h ../fpm/fpm.h | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_CFLAGS))) $(FPM_DEFS) -o $@ $<

$(DEC_ARM64_OBJDIR)/FpmHost.o: FpmHost.cpp FpmHost.h ../fpm/fpm.h Version.h | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_CFLAGS))) $(FPM_DEFS) -o $@ $<

$(DEC_ARM64_OBJDIR)/unarc_sfx.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_CFLAGS))) -DFREEARC_SFX -o $@ $<

$(DEC_ARM64_OBJDIR)/unarc_sfx_mini.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_CFLAGS))) -DFREEARC_SFX -DFREEARC_SFX_MINI -o $@ $<

$(DEC_ARM64_OBJDIR)/unarc_sfx_gui.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_CFLAGS))) -DFREEARC_SFX -DFREEARC_GUI -o $@ $<

$(DEC_ARM64_OBJDIR)/unarc_sfx_inst.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_CFLAGS))) -DFREEARC_SFX -DFREEARC_INSTALLER -o $@ $<

$(DEC_ARM64_OBJDIR)/Environment.o: Environment.cpp Environment.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_CFLAGS))) -o $@ $<

$(DEC_ARM64_OBJDIR)/CompressionLibrary.o: Compression/CompressionLibrary.cpp $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/Common.o: Compression/Common.cpp $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/Checksum.o: Checksum.cpp Checksum.h WinCompat.h | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_COLD,$(ARM64_CFLAGS)) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_External.o: Compression/External/C_External.cpp Compression/External/C_External.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_COLD,$(ARM64_CFLAGS)) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_CLS.o: Compression/CLS/C_CLS.cpp Compression/CLS/C_CLS.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_CFLAGS)) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_BCJ.o: Compression/LZMA2/C_BCJ.cpp Compression/LZMA2/C_BCJ.h Compression/LZMA2/C/Bra86.c Compression/LZMA2/C/Bra.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_LZMA.o: Compression/LZMA2/C_LZMA.cpp Compression/LZMA2/C_LZMA.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_Dict.o: Compression/Dict/C_Dict.cpp Compression/Dict/C_Dict.h Compression/Dict/dict.cpp $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_Delta.o: Compression/Delta/C_Delta.cpp Compression/Delta/C_Delta.h Compression/Delta/Delta.cpp $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_REP.o: Compression/REP/C_REP.cpp Compression/REP/C_REP.h Compression/REP/rep.cpp $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_SREP.o: Compression/SREP/C_SREP.cpp Compression/SREP/C_SREP.h Compression/SREP/srep_dec.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_CFLAGS)) -o $@ $<

$(DEC_ARM64_OBJDIR)/srep_dec.o: Compression/SREP/srep_dec.cpp Compression/SREP/srep_dec.h | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_CFLAGS)) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_LZP.o: Compression/LZP/C_LZP.cpp Compression/LZP/C_LZP.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_PPMD.o: Compression/PPMD/C_PPMD.cpp Compression/PPMD/C_PPMD.h Compression/PPMD/Model.cpp Compression/PPMD/SubAlloc.hpp Compression/PPMD/Coder.hpp Compression/PPMD/PPMd.h Compression/PPMD/PPMdType.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS_NO_SA) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_MM.o: Compression/MM/C_MM.cpp Compression/MM/C_MM.h Compression/MM/mm.cpp Compression/MM/mmdet.cpp Compression/MM/mmdet.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_TTA.o: Compression/MM/C_TTA.cpp Compression/MM/C_TTA.h Compression/MM/tta.cpp Compression/MM/filters.cpp Compression/MM/filters.h Compression/MM/entropy.cpp Compression/MM/entropy.h Compression/MM/mmdet.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS_NO_SA) -fwrapv -fno-lto -o $@ $<

$(DEC_ARM64_OBJDIR)/C_Tornado.o: $(TORNADO_DEPS) $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_GRZip.o: Compression/GRZip/C_GRZip.cpp Compression/GRZip/C_GRZip.h $(GRZIP_DEPS) $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_4x4.o: Compression/4x4/C_4x4.cpp Compression/4x4/C_4x4.h $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -o $@ $<

$(DEC_ARM64_OBJDIR)/C_Encryption.o: $(ENC_CRYPTO_DEPS) $(HEADERS) | $(DEC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_CFLAGS) -ICompression -ICompression/_Encryption -ICompression/_Encryption/headers -o $@ $<

# --- ARM64 arc (encoder) objects ---

$(ENC_ARM64_OBJDIR):
	mkdir -p $(ENC_ARM64_OBJDIR)

$(ENC_ARM64_OBJDIR)/arc.o: arc.cpp Environment.h ArcIni.h ArcStructure.h Recovery.h WinCompat.h nbx_feat.h Checksum.h SfxEmbedCls.h FpmHost.h ../fpm/fpm.h Compression/MM/mmdet.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_ENC_CFLAGS)) $(FPM_DEFS) -o $@ $<

$(ENC_ARM64_OBJDIR)/FpmHost.o: FpmHost.cpp FpmHost.h ../fpm/fpm.h Version.h | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_ENC_CFLAGS))) $(FPM_DEFS) -o $@ $<

$(ENC_ARM64_OBJDIR)/nbx_feat.o: nbx_feat.cpp nbx_feat.h | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_ENC_CFLAGS)) -o $@ $<

$(ENC_ARM64_OBJDIR)/Recovery.o: Recovery.cpp Recovery.h WinCompat.h Compression/Common.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_ENC_CFLAGS)) -o $@ $<

$(ENC_ARM64_OBJDIR)/Environment.o: Environment.cpp Environment.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_ENC_CFLAGS))) -o $@ $<

$(ENC_ARM64_OBJDIR)/CompressionLibrary.o: Compression/CompressionLibrary.cpp $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/Common.o: Compression/Common.cpp $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/Checksum.o: Checksum.cpp Checksum.h WinCompat.h | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_COLD,$(ARM64_ENC_CFLAGS)) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_External.o: Compression/External/C_External.cpp Compression/External/C_External.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_CLS.o: Compression/CLS/C_CLS.cpp Compression/CLS/C_CLS.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(ARM64_ENC_CFLAGS))) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_BCJ.o: Compression/LZMA2/C_BCJ.cpp Compression/LZMA2/C_BCJ.h Compression/LZMA2/C/Bra86.c Compression/LZMA2/C/Bra.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_LZMA.o: Compression/LZMA2/C_LZMA.cpp Compression/LZMA2/C_LZMA.h $(LZMA_ENC_DEPS) $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_Dict.o: Compression/Dict/C_Dict.cpp Compression/Dict/C_Dict.h Compression/Dict/dict.cpp $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_Delta.o: Compression/Delta/C_Delta.cpp Compression/Delta/C_Delta.h Compression/Delta/Delta.cpp $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_REP.o: Compression/REP/C_REP.cpp Compression/REP/C_REP.h Compression/REP/rep.cpp $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_SREP.o: Compression/SREP/C_SREP.cpp Compression/SREP/C_SREP.h Compression/SREP/srep_dec.h Compression/SREP/srep_enc.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_ENC_CFLAGS)) -o $@ $<

$(ENC_ARM64_OBJDIR)/srep_dec.o: Compression/SREP/srep_dec.cpp Compression/SREP/srep_dec.h | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_ENC_CFLAGS)) -o $@ $<

$(ENC_ARM64_OBJDIR)/srep_enc.o: Compression/SREP/srep_enc.cpp Compression/SREP/srep_enc.h | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(ARM64_ENC_CFLAGS)) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_LZP.o: Compression/LZP/C_LZP.cpp Compression/LZP/C_LZP.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_PPMD.o: Compression/PPMD/C_PPMD.cpp Compression/PPMD/C_PPMD.h Compression/PPMD/Model.cpp Compression/PPMD/SubAlloc.hpp Compression/PPMD/Coder.hpp Compression/PPMD/PPMd.h Compression/PPMD/PPMdType.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS_NO_SA) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_MM.o: Compression/MM/C_MM.cpp Compression/MM/C_MM.h Compression/MM/mm.cpp Compression/MM/mmdet.cpp Compression/MM/mmdet.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_TTA.o: Compression/MM/C_TTA.cpp Compression/MM/C_TTA.h Compression/MM/tta.cpp Compression/MM/filters.cpp Compression/MM/filters.h Compression/MM/entropy.cpp Compression/MM/entropy.h Compression/MM/mmdet.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS_NO_SA) -fwrapv -fno-lto -o $@ $<

$(ENC_ARM64_OBJDIR)/C_Tornado.o: $(TORNADO_DEPS) $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_GRZip.o: Compression/GRZip/C_GRZip.cpp Compression/GRZip/C_GRZip.h $(GRZIP_DEPS) $(LIBSAIS_DEPS) $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -DGRZ_USE_LIBSAIS -o $@ $<
$(ENC_ARM64_OBJDIR)/libsais.o: $(LIBSAIS_DEPS) | $(ENC_ARM64_OBJDIR)
	$(CC_ARM64) -c -w -O3 -ffunction-sections -fdata-sections -I../cls/third_party/bcm -o $@ $(LIBSAIS_SRC)

$(ENC_ARM64_OBJDIR)/C_4x4.o: Compression/4x4/C_4x4.cpp Compression/4x4/C_4x4.h $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -o $@ $<

$(ENC_ARM64_OBJDIR)/C_Encryption.o: $(ENC_CRYPTO_DEPS) $(HEADERS) | $(ENC_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(ARM64_ENC_CFLAGS) -ICompression -ICompression/_Encryption -ICompression/_Encryption/headers -o $@ $<

$(DEC_ARM64_OBJDIR)/lzma_fastdec.o: $(FASTDEC_DEPS) | $(DEC_ARM64_OBJDIR)
	$(CC_ARM64) -c -w -O3 $(FASTDEC_ARM64_DEFS) -o $@ $(FASTDEC_SRC)
$(ENC_ARM64_OBJDIR)/lzma_fastdec.o: $(FASTDEC_DEPS) | $(ENC_ARM64_OBJDIR)
	$(CC_ARM64) -c -w -O3 $(FASTDEC_ARM64_DEFS) -o $@ $(FASTDEC_SRC)
$(DEC_ARM64_OBJDIR)/LzmaDecOpt_arm64.o: Compression/LZMA2/sdk25/asm/LzmaDecOpt_arm64.S Compression/LZMA2/sdk25/asm/7zAsm_arm64.S | $(DEC_ARM64_OBJDIR)
	$(CC_ARM64) -c -o $@ $<
$(ENC_ARM64_OBJDIR)/LzmaDecOpt_arm64.o: Compression/LZMA2/sdk25/asm/LzmaDecOpt_arm64.S Compression/LZMA2/sdk25/asm/7zAsm_arm64.S | $(ENC_ARM64_OBJDIR)
	$(CC_ARM64) -c -o $@ $<
$(ENC_ARM64_OBJDIR)/lzma_fastenc.o: $(FASTENC_DEPS) | $(ENC_ARM64_OBJDIR)
	$(CC_ARM64) -c -w -O3 -o $@ $(FASTENC_SRC)

# ===================================================================
# Decoder Libraries (libunarc.so / libunarc.a / unarc.dll) & RISC-V 64
# Strictly isolated in separate object directories with -DFREEARC_DLL
# ===================================================================

AR ?= ar
AR_ARM64 ?= aarch64-linux-gnu-ar
STRIP_ARM64 ?= aarch64-linux-gnu-strip
CXX_RISCV64 ?= riscv64-linux-gnu-g++
CC_RISCV64 ?= riscv64-linux-gnu-gcc
AR_RISCV64 ?= riscv64-linux-gnu-ar
STRIP_RISCV64 ?= riscv64-linux-gnu-strip

DEC_LIB_OBJDIR       = dec_lib
DEC_LIB_WIN64_OBJDIR = dec_lib_win64
DEC_LIB_ARM64_OBJDIR = dec_lib_arm64
DEC_RISCV64_OBJDIR   = dec_riscv64
ENC_RISCV64_OBJDIR   = enc_riscv64
DEC_LIB_RISCV64_OBJDIR = dec_lib_riscv64

LIB_DEFS = -DFREEARC_DECOMPRESS_ONLY -D_NO_EXCEPTIONS -DUNARC -DFREEARC_LIBRARY -DFREEARC_DLL -DFREEARC_DLL_EXPORTS

LIB_UNIX_CFLAGS       = $(CODE_FLAGS) $(LIB_MODE_CFLAGS) $(DEFINES) $(LIB_DEFS) -I. -ICompression
LIB_UNIX_CFLAGS_NO_SA = $(LIB_UNIX_CFLAGS) -fno-strict-aliasing
LIB_WIN64_CFLAGS      = $(CODE_FLAGS) $(WIN64_OPT_FLAGS) $(WIN64_DEFINES) $(LIB_DEFS) -I. -ICompression
LIB_WIN64_CFLAGS_NO_SA = $(LIB_WIN64_CFLAGS) -fno-strict-aliasing
LIB_ARM64_CFLAGS      = $(CODE_FLAGS) $(ARM64_OPT_FLAGS) -fPIC -fvisibility=hidden $(ARM64_DEFINES) $(LIB_DEFS) -I. -ICompression
LIB_ARM64_CFLAGS_NO_SA = $(LIB_ARM64_CFLAGS) -fno-strict-aliasing

RISCV64_DEFINES      = -DFREEARC_UNIX -DFREEARC_INTEL_BYTE_ORDER -DFREEARC_64BIT
RISCV64_OPT_FLAGS    = -O3 -fstack-protector-strong -ffunction-sections -fdata-sections -fno-math-errno -fmerge-all-constants -DNDEBUG
RISCV64_CFLAGS       = $(CODE_FLAGS) $(RISCV64_OPT_FLAGS) $(RISCV64_DEFINES) $(Extractor_DEFINES) -I. -ICompression
RISCV64_CFLAGS_NO_SA = $(RISCV64_CFLAGS) -fno-strict-aliasing
RISCV64_ENC_CFLAGS   = $(CODE_FLAGS) $(RISCV64_OPT_FLAGS) $(RISCV64_DEFINES) -I. -ICompression
RISCV64_ENC_CFLAGS_NO_SA = $(RISCV64_ENC_CFLAGS) -fno-strict-aliasing
LIB_RISCV64_CFLAGS   = $(CODE_FLAGS) $(RISCV64_OPT_FLAGS) -fPIC -fvisibility=hidden $(RISCV64_DEFINES) $(LIB_DEFS) -I. -ICompression
LIB_RISCV64_CFLAGS_NO_SA = $(LIB_RISCV64_CFLAGS) -fno-strict-aliasing
RISCV64_LINK_FLAGS   = -lstdc++ -lrt -lpthread -ldl -lm -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s

LIB_UNIX_SO_FLAGS    = -shared -lstdc++ -lrt -lpthread -ldl -lm -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-soname,libunarc.so -Wl,--exclude-libs,ALL -Wl,--version-script=libunarc.map $(LIB_MODE_SO_FLAGS)
LIB_WIN64_DLL_FLAGS  = -shared -static -static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--out-implib,libunarc.dll.a -Wl,--exclude-libs,ALL -lkernel32 -luser32 -lshell32 -ladvapi32 -lole32 -s

define FREEARC_CODEC_RULES
$(1):
	mkdir -p $(1)
$(1)/Environment.o: Environment.cpp Environment.h $(HEADERS) | $(1)
	$(2) -c $$(call AS_OWNED,$$(call AS_COLD,$(4))) -o $$@ $$<
$(1)/CompressionLibrary.o: Compression/CompressionLibrary.cpp $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/Common.o: Compression/Common.cpp $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/Checksum.o: Checksum.cpp Checksum.h WinCompat.h | $(1)
	$(2) -c $$(call AS_COLD,$(4)) -o $$@ $$<
$(1)/C_External.o: Compression/External/C_External.cpp Compression/External/C_External.h $(HEADERS) | $(1)
	$(2) -c $$(call AS_COLD,$(4)) -o $$@ $$<
$(1)/C_CLS.o: Compression/CLS/C_CLS.cpp Compression/CLS/C_CLS.h $(HEADERS) | $(1)
	$(2) -c $$(call AS_OWNED,$(4)) -o $$@ $$<
$(1)/C_BCJ.o: Compression/LZMA2/C_BCJ.cpp Compression/LZMA2/C_BCJ.h Compression/LZMA2/C/Bra86.c Compression/LZMA2/C/Bra.h $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_LZMA.o: Compression/LZMA2/C_LZMA.cpp Compression/LZMA2/C_LZMA.h $(LZMA_ENC_DEPS) $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_Dict.o: Compression/Dict/C_Dict.cpp Compression/Dict/C_Dict.h Compression/Dict/dict.cpp $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_Delta.o: Compression/Delta/C_Delta.cpp Compression/Delta/C_Delta.h Compression/Delta/Delta.cpp $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_REP.o: Compression/REP/C_REP.cpp Compression/REP/C_REP.h Compression/REP/rep.cpp $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_SREP.o: Compression/SREP/C_SREP.cpp Compression/SREP/C_SREP.h Compression/SREP/srep_dec.h Compression/SREP/srep_enc.h $(HEADERS) | $(1)
	$(2) -c $$(call AS_OWNED,$(4)) -o $$@ $$<
$(1)/srep_dec.o: Compression/SREP/srep_dec.cpp Compression/SREP/srep_dec.h | $(1)
	$(2) -c $$(call AS_OWNED,$(4)) -o $$@ $$<
$(1)/srep_enc.o: Compression/SREP/srep_enc.cpp Compression/SREP/srep_enc.h | $(1)
	$(2) -c $$(call AS_OWNED,$(4)) -o $$@ $$<
$(1)/C_LZP.o: Compression/LZP/C_LZP.cpp Compression/LZP/C_LZP.h $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_PPMD.o: Compression/PPMD/C_PPMD.cpp Compression/PPMD/C_PPMD.h Compression/PPMD/Model.cpp Compression/PPMD/SubAlloc.hpp Compression/PPMD/Coder.hpp Compression/PPMD/PPMd.h Compression/PPMD/PPMdType.h $(HEADERS) | $(1)
	$(2) -c $(5) -o $$@ $$<
$(1)/C_MM.o: Compression/MM/C_MM.cpp Compression/MM/C_MM.h Compression/MM/mm.cpp Compression/MM/mmdet.cpp Compression/MM/mmdet.h $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_TTA.o: Compression/MM/C_TTA.cpp Compression/MM/C_TTA.h Compression/MM/tta.cpp Compression/MM/filters.cpp Compression/MM/filters.h Compression/MM/entropy.cpp Compression/MM/entropy.h Compression/MM/mmdet.h $(HEADERS) | $(1)
	$(2) -c $(5) -fwrapv -fno-lto -o $$@ $$<
$(1)/C_Tornado.o: $(TORNADO_DEPS) $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_GRZip.o: Compression/GRZip/C_GRZip.cpp Compression/GRZip/C_GRZip.h $(GRZIP_DEPS) $(HEADERS) | $(1)
	$(2) -c $(4) $(7) -o $$@ $$<
$(1)/C_4x4.o: Compression/4x4/C_4x4.cpp Compression/4x4/C_4x4.h $(HEADERS) | $(1)
	$(2) -c $(4) -o $$@ $$<
$(1)/C_Encryption.o: $(ENC_CRYPTO_DEPS) $(HEADERS) | $(1)
	$(2) -c $(4) -ICompression/_Encryption -ICompression/_Encryption/headers -o $$@ $$<
$(1)/lzma_fastdec.o: $(FASTDEC_DEPS) | $(1)
	$(3) -c -w $(6) -o $$@ $(FASTDEC_SRC)
endef

define LIB_DEC_OBJECTS
$(1)/unarc_dll.o $(1)/Environment.o $(1)/Common.o $(1)/Checksum.o $(1)/CompressionLibrary.o \
$(1)/C_LZMA.o $(1)/lzma_fastdec.o $(2) $(1)/C_BCJ.o $(1)/C_Dict.o \
$(1)/C_Delta.o $(1)/C_REP.o $(1)/C_SREP.o $(1)/srep_dec.o $(1)/C_LZP.o $(1)/C_PPMD.o $(1)/C_External.o $(1)/C_CLS.o \
$(1)/C_MM.o $(1)/C_TTA.o $(1)/C_Tornado.o $(1)/C_GRZip.o $(1)/C_4x4.o \
$(1)/C_Encryption.o
endef

# --- Linux x86_64 Library ---
ifeq ($(LZMA_ASM),1)
LIB_X64_ASM_OBJ = $(DEC_LIB_OBJDIR)/LzmaDecOpt.o
endif
DEC_LIB_LINKOBJ = $(call LIB_DEC_OBJECTS,$(DEC_LIB_OBJDIR),$(LIB_X64_ASM_OBJ))

LIB_FASTDEC_CFLAGS = $(if $(filter 1,$(ASAN) $(DEBUG)),$(LIB_MODE_CFLAGS),-O3 -fPIC -fvisibility=hidden -fstack-protector-strong -fno-math-errno -DNDEBUG)
$(eval $(call FREEARC_CODEC_RULES,$(DEC_LIB_OBJDIR),$(CXX),$(CC),$(LIB_UNIX_CFLAGS),$(LIB_UNIX_CFLAGS_NO_SA),$(LIB_FASTDEC_CFLAGS) $(FASTDEC_DEFS)))
$(DEC_LIB_OBJDIR)/unarc_dll.o: unarc_dll.cpp unarc.h $(UNARC_HEADERS) | $(DEC_LIB_OBJDIR)
	$(CXX) -c $(call AS_OWNED,$(call AS_COLD,$(LIB_UNIX_CFLAGS))) -o $@ $<
$(DEC_LIB_OBJDIR)/LzmaDecOpt.o: $(LZMA_ASM_HOST_SRC) $(LZMA_ASM_HOST_DEPS) | $(DEC_LIB_OBJDIR)
	$(CC) -c -fPIC -o $@ $<

libunarc.so: $(DEC_LIB_LINKOBJ)
	$(CXX) $(DEC_LIB_LINKOBJ) $(LIB_UNIX_SO_FLAGS) -o $@
	@$(LIB_STRIP_CMD)

libunarc.a: $(DEC_LIB_LINKOBJ)
	rm -f $@
	$(AR) rcs $@ $(DEC_LIB_LINKOBJ)

lib: libunarc.so libunarc.a
	@mkdir -p ../build/linux
	cp -f libunarc.so ../build/linux/libunarc.so
	cp -f libunarc.a ../build/linux/libunarc.a
	cp -f unarc.h ../build/linux/unarc.h
	@echo "=== Linux x86_64 decoder libraries updated in ../build/linux/ ==="
	@ls -lh ../build/linux/libunarc.so ../build/linux/libunarc.a ../build/linux/unarc.h

# --- Windows 64-bit DLL (MinGW-w64) ---
DEC_LIB_WIN64_LINKOBJ = $(call LIB_DEC_OBJECTS,$(DEC_LIB_WIN64_OBJDIR),$(DEC_LIB_WIN64_OBJDIR)/LzmaDecOpt.o)

$(eval $(call FREEARC_CODEC_RULES,$(DEC_LIB_WIN64_OBJDIR),$(CXX_WIN64),$(CC_WIN64),$(LIB_WIN64_CFLAGS),$(LIB_WIN64_CFLAGS_NO_SA),-O3 -DZ7_LZMA_DEC_OPT))
$(DEC_LIB_WIN64_OBJDIR)/unarc_dll.o: unarc_dll.cpp unarc.h $(UNARC_HEADERS) | $(DEC_LIB_WIN64_OBJDIR)
	$(CXX_WIN64) -c $(call AS_OWNED,$(call AS_COLD,$(LIB_WIN64_CFLAGS))) -o $@ $<
$(DEC_LIB_WIN64_OBJDIR)/LzmaDecOpt.o: Compression/LZMA2/sdk25/asm/LzmaDecOpt.S | $(DEC_LIB_WIN64_OBJDIR)
	$(CC_WIN64) -c -o $@ $<

unarc.dll libunarc.dll.a: $(DEC_LIB_WIN64_LINKOBJ)
	$(CXX_WIN64) $(DEC_LIB_WIN64_LINKOBJ) $(LIB_WIN64_DLL_FLAGS) -o unarc.dll

dll lib-win64: unarc.dll libunarc.dll.a
	@mkdir -p ../build/win64
	cp -f unarc.dll ../build/win64/unarc.dll
	cp -f libunarc.dll.a ../build/win64/libunarc.dll.a
	cp -f unarc.h ../build/win64/unarc.h
	@echo "=== Windows 64-bit decoder DLL updated in ../build/win64/ ==="
	@ls -lh ../build/win64/unarc.dll ../build/win64/libunarc.dll.a ../build/win64/unarc.h

# --- Linux ARM64 Library ---
DEC_LIB_ARM64_LINKOBJ = $(call LIB_DEC_OBJECTS,$(DEC_LIB_ARM64_OBJDIR),$(LIB_ARM64_ASM_OBJ))

$(eval $(call FREEARC_CODEC_RULES,$(DEC_LIB_ARM64_OBJDIR),$(CXX_ARM64),$(CC_ARM64),$(LIB_ARM64_CFLAGS),$(LIB_ARM64_CFLAGS_NO_SA),$(LIB_ARM64_CFLAGS) $(FASTDEC_ARM64_DEFS)))
$(DEC_LIB_ARM64_OBJDIR)/unarc_dll.o: unarc_dll.cpp unarc.h $(UNARC_HEADERS) | $(DEC_LIB_ARM64_OBJDIR)
	$(CXX_ARM64) -c $(call AS_OWNED,$(call AS_COLD,$(LIB_ARM64_CFLAGS))) -o $@ $<
$(DEC_LIB_ARM64_OBJDIR)/LzmaDecOpt_arm64.o: Compression/LZMA2/sdk25/asm/LzmaDecOpt_arm64.S Compression/LZMA2/sdk25/asm/7zAsm_arm64.S | $(DEC_LIB_ARM64_OBJDIR)
	$(CC_ARM64) -c -fPIC -o $@ $<

libunarc-arm64.so: $(DEC_LIB_ARM64_LINKOBJ)
	$(CXX_ARM64) $(DEC_LIB_ARM64_LINKOBJ) $(LIB_UNIX_SO_FLAGS) -o $@
	$(STRIP_ARM64) --strip-unneeded $@

libunarc-arm64.a: $(DEC_LIB_ARM64_LINKOBJ)
	rm -f $@
	$(AR_ARM64) rcs $@ $(DEC_LIB_ARM64_LINKOBJ)

lib-arm64: libunarc-arm64.so libunarc-arm64.a
	@mkdir -p ../build/linux-arm64
	cp -f libunarc-arm64.so ../build/linux-arm64/libunarc.so
	cp -f libunarc-arm64.a ../build/linux-arm64/libunarc.a
	cp -f unarc.h ../build/linux-arm64/unarc.h
	@echo "=== Linux ARM64 decoder libraries updated in ../build/linux-arm64/ ==="
	@ls -lh ../build/linux-arm64/libunarc.so ../build/linux-arm64/libunarc.a ../build/linux-arm64/unarc.h

# --- Linux RISC-V 64 (riscv64) CLI & Libraries ---
DEC_RISCV64_LINKOBJ = $(subst $(DEC_LIB_RISCV64_OBJDIR),$(DEC_RISCV64_OBJDIR),$(subst unarc_dll.o,unarc.o,$(call LIB_DEC_OBJECTS,$(DEC_LIB_RISCV64_OBJDIR),))) $(DEC_RISCV64_OBJDIR)/FpmHost.o
SFX_RISCV64_LINKOBJ = $(filter-out $(DEC_RISCV64_OBJDIR)/FpmHost.o,$(subst unarc.o,unarc_sfx.o,$(DEC_RISCV64_LINKOBJ)))
SFX_MINI_RISCV64_LINKOBJ = $(DEC_RISCV64_OBJDIR)/unarc_sfx_mini.o $(DEC_RISCV64_OBJDIR)/Environment.o $(DEC_RISCV64_OBJDIR)/Common.o \
                           $(DEC_RISCV64_OBJDIR)/CompressionLibrary.o $(DEC_RISCV64_OBJDIR)/C_LZMA.o $(DEC_RISCV64_OBJDIR)/lzma_fastdec.o $(DEC_RISCV64_OBJDIR)/C_BCJ.o \
                           $(DEC_RISCV64_OBJDIR)/C_Delta.o $(DEC_RISCV64_OBJDIR)/C_REP.o $(DEC_RISCV64_OBJDIR)/C_SREP.o $(DEC_RISCV64_OBJDIR)/srep_dec.o \
                           $(DEC_RISCV64_OBJDIR)/C_CLS.o $(DEC_RISCV64_OBJDIR)/C_4x4.o
SFX_GUI_RISCV64_LINKOBJ  = $(subst unarc_sfx.o,unarc_sfx_gui.o,$(SFX_RISCV64_LINKOBJ))
SFX_INST_RISCV64_LINKOBJ = $(subst unarc_sfx.o,unarc_sfx_inst.o,$(SFX_RISCV64_LINKOBJ))
ENC_RISCV64_LINKOBJ = $(ENC_RISCV64_OBJDIR)/arc.o $(ENC_RISCV64_OBJDIR)/nbx_feat.o $(ENC_RISCV64_OBJDIR)/Recovery.o $(subst $(DEC_RISCV64_OBJDIR),$(ENC_RISCV64_OBJDIR),$(filter-out $(DEC_RISCV64_OBJDIR)/unarc.o,$(DEC_RISCV64_LINKOBJ))) $(ENC_RISCV64_OBJDIR)/lzma_fastenc.o $(ENC_RISCV64_OBJDIR)/srep_enc.o $(ENC_RISCV64_OBJDIR)/libsais.o
DEC_LIB_RISCV64_LINKOBJ = $(call LIB_DEC_OBJECTS,$(DEC_LIB_RISCV64_OBJDIR),)

$(eval $(call FREEARC_CODEC_RULES,$(DEC_RISCV64_OBJDIR),$(CXX_RISCV64),$(CC_RISCV64),$(RISCV64_CFLAGS),$(RISCV64_CFLAGS_NO_SA),-O3))
$(DEC_RISCV64_OBJDIR)/unarc.o: unarc.cpp $(UNARC_HEADERS) FpmHost.h ../fpm/fpm.h | $(DEC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(call AS_COLD,$(RISCV64_CFLAGS))) $(FPM_DEFS) -o $@ $<
$(DEC_RISCV64_OBJDIR)/FpmHost.o: FpmHost.cpp FpmHost.h ../fpm/fpm.h Version.h | $(DEC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(call AS_COLD,$(RISCV64_CFLAGS))) $(FPM_DEFS) -o $@ $<
$(DEC_RISCV64_OBJDIR)/unarc_sfx.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(call AS_COLD,$(RISCV64_CFLAGS))) -DFREEARC_SFX -o $@ $<
$(DEC_RISCV64_OBJDIR)/unarc_sfx_mini.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(call AS_COLD,$(RISCV64_CFLAGS))) -DFREEARC_SFX -DFREEARC_SFX_MINI -o $@ $<
$(DEC_RISCV64_OBJDIR)/unarc_sfx_gui.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(call AS_COLD,$(RISCV64_CFLAGS))) -DFREEARC_SFX -DFREEARC_GUI -o $@ $<
$(DEC_RISCV64_OBJDIR)/unarc_sfx_inst.o: unarc.cpp $(UNARC_HEADERS) | $(DEC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(call AS_COLD,$(RISCV64_CFLAGS))) -DFREEARC_SFX -DFREEARC_INSTALLER -o $@ $<

$(eval $(call FREEARC_CODEC_RULES,$(ENC_RISCV64_OBJDIR),$(CXX_RISCV64),$(CC_RISCV64),$(RISCV64_ENC_CFLAGS),$(RISCV64_ENC_CFLAGS_NO_SA),-O3,-DGRZ_USE_LIBSAIS))
$(ENC_RISCV64_OBJDIR)/libsais.o: $(LIBSAIS_DEPS) | $(ENC_RISCV64_OBJDIR)
	$(CC_RISCV64) -c -w -O3 -ffunction-sections -fdata-sections -I../cls/third_party/bcm -o $@ $(LIBSAIS_SRC)
$(ENC_RISCV64_OBJDIR)/arc.o: arc.cpp Environment.h ArcIni.h ArcStructure.h Recovery.h WinCompat.h nbx_feat.h Checksum.h SfxEmbedCls.h FpmHost.h ../fpm/fpm.h Compression/MM/mmdet.h $(HEADERS) | $(ENC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(RISCV64_ENC_CFLAGS)) $(FPM_DEFS) -o $@ $<
$(ENC_RISCV64_OBJDIR)/FpmHost.o: FpmHost.cpp FpmHost.h ../fpm/fpm.h Version.h | $(ENC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(call AS_COLD,$(RISCV64_ENC_CFLAGS))) $(FPM_DEFS) -o $@ $<
$(ENC_RISCV64_OBJDIR)/nbx_feat.o: nbx_feat.cpp nbx_feat.h | $(ENC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(RISCV64_ENC_CFLAGS)) -o $@ $<

$(ENC_RISCV64_OBJDIR)/Recovery.o: Recovery.cpp Recovery.h WinCompat.h Compression/Common.h $(HEADERS) | $(ENC_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(RISCV64_ENC_CFLAGS)) -o $@ $<
$(ENC_RISCV64_OBJDIR)/lzma_fastenc.o: $(FASTENC_DEPS) | $(ENC_RISCV64_OBJDIR)
	$(CC_RISCV64) -c -w -O3 -o $@ $(FASTENC_SRC)

$(eval $(call FREEARC_CODEC_RULES,$(DEC_LIB_RISCV64_OBJDIR),$(CXX_RISCV64),$(CC_RISCV64),$(LIB_RISCV64_CFLAGS),$(LIB_RISCV64_CFLAGS_NO_SA),$(LIB_RISCV64_CFLAGS)))
$(DEC_LIB_RISCV64_OBJDIR)/unarc_dll.o: unarc_dll.cpp unarc.h $(UNARC_HEADERS) | $(DEC_LIB_RISCV64_OBJDIR)
	$(CXX_RISCV64) -c $(call AS_OWNED,$(call AS_COLD,$(LIB_RISCV64_CFLAGS))) -o $@ $<

info_riscv64:
	@echo "Building Linux RISC-V 64 targets (riscv64 cross-compilation)"

arc-riscv64: $(ENC_RISCV64_LINKOBJ)
	$(CXX_RISCV64) $(ENC_RISCV64_LINKOBJ) $(RISCV64_LINK_FLAGS) -o $@

unarc-riscv64: $(DEC_RISCV64_LINKOBJ)
	$(CXX_RISCV64) $(DEC_RISCV64_LINKOBJ) $(RISCV64_LINK_FLAGS) -o $@

arc.sfx-riscv64: $(SFX_RISCV64_LINKOBJ)
	$(CXX_RISCV64) $(SFX_RISCV64_LINKOBJ) $(RISCV64_LINK_FLAGS) -o $@

arc-mini.sfx-riscv64: $(SFX_MINI_RISCV64_LINKOBJ)
	$(CXX_RISCV64) $(SFX_MINI_RISCV64_LINKOBJ) $(RISCV64_LINK_FLAGS) -o $@

arc-gui.sfx-riscv64: $(SFX_GUI_RISCV64_LINKOBJ)
	$(CXX_RISCV64) $(SFX_GUI_RISCV64_LINKOBJ) $(RISCV64_LINK_FLAGS) -o $@

arc-inst.sfx-riscv64: $(SFX_INST_RISCV64_LINKOBJ)
	$(CXX_RISCV64) $(SFX_INST_RISCV64_LINKOBJ) $(RISCV64_LINK_FLAGS) -o $@

riscv64: info_riscv64 arc-riscv64 unarc-riscv64 arc.sfx-riscv64 arc-mini.sfx-riscv64 arc-gui.sfx-riscv64 arc-inst.sfx-riscv64
	@mkdir -p ../build/linux-riscv64
	cp -f arc-riscv64 ../build/linux-riscv64/arc
	cp -f unarc-riscv64 ../build/linux-riscv64/unarc
	cp -f arc.sfx-riscv64 ../build/linux-riscv64/arc.sfx
	cp -f arc-mini.sfx-riscv64 ../build/linux-riscv64/arc-mini.sfx
	cp -f arc-gui.sfx-riscv64 ../build/linux-riscv64/arc-gui.sfx
	cp -f arc-inst.sfx-riscv64 ../build/linux-riscv64/arc-inst.sfx
	@if [ -f ../arc.ini.example ]; then cp -f ../arc.ini.example ../build/linux-riscv64/arc.ini.example; fi
	@echo "=== Linux RISC-V 64 binaries updated in ../build/linux-riscv64/ ==="

libunarc-riscv64.so: $(DEC_LIB_RISCV64_LINKOBJ)
	$(CXX_RISCV64) $(DEC_LIB_RISCV64_LINKOBJ) $(LIB_UNIX_SO_FLAGS) -o $@
	$(STRIP_RISCV64) --strip-unneeded $@

libunarc-riscv64.a: $(DEC_LIB_RISCV64_LINKOBJ)
	rm -f $@
	$(AR_RISCV64) rcs $@ $(DEC_LIB_RISCV64_LINKOBJ)

lib-riscv64: libunarc-riscv64.so libunarc-riscv64.a
	@mkdir -p ../build/linux-riscv64
	cp -f libunarc-riscv64.so ../build/linux-riscv64/libunarc.so
	cp -f libunarc-riscv64.a ../build/linux-riscv64/libunarc.a
	cp -f unarc.h ../build/linux-riscv64/unarc.h
	@echo "=== Linux RISC-V 64 decoder libraries updated in ../build/linux-riscv64/ ==="

lib-all: lib dll lib-arm64
	@if command -v $(CXX_RISCV64) >/dev/null 2>&1; then $(MAKE) lib-riscv64; else echo "Note: $(CXX_RISCV64) not installed; skipping lib-riscv64"; fi
