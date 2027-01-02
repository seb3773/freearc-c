# Build 53 native C/C++ 64-bit CLS v0.10/v0.11 plugins (+ 4 optional Rust & 4 Free Pascal = 61 total) for Linux, Windows x64, Linux ARM64, and Linux RISC-V 64
#
# Targets:
#   make               - Build Linux x86_64 (.so) plugins into cls/build/linux/
#   make win64         - Build Windows x64 (.dll) plugins into cls/build/win64/
#   make arm64         - Build Linux ARM64 (.so) plugins into cls/build/linux-arm64/
#   make all-platforms - Build all available C/C++ platforms (Linux, Win64, ARM64)
#   make rust          - Build all optional Rust CLS plugins ($(RUST_CLS_PLUGINS))
#   make pascal        - Build all optional Free Pascal CLS plugins ($(PASCAL_CLS_PLUGINS))
#   make optional      - Build all optional Rust + Free Pascal CLS plugins
#   make precomp2|pco|orz|paqi  - Build an individual optional Rust CLS plugin
#   make paia|ppa|tovyct|pja - Build an individual optional Free Pascal CLS plugin
#   make clean         - Remove build outputs

CC_LIN    ?= gcc
CXX_LIN   ?= g++
CC_WIN64  ?= x86_64-w64-mingw32-gcc
CXX_WIN64 ?= x86_64-w64-mingw32-g++
CC_ARM64  ?= aarch64-linux-gnu-gcc
CXX_ARM64 ?= aarch64-linux-gnu-g++

CLS_INC  = -I../src/Compression/_CLS
LZ4_INC  = -Ithird_party/lz4
ZSTD_INC   = -Ithird_party/zstd
ZPAQ_INC   = -Ithird_party/zpaq
BROTLI_INC = -Ithird_party/brotli/c/include -Icommon
BROTLI_LZ0_DEF = -DBROTLI_STATIC_INIT=BROTLI_STATIC_INIT_LAZY -DBROTLI_LZ0_DICTIONARY_DATA -DBROTLI_C_LAZY_INIT -DBROTLI_ENCODER_CLEANUP_ON_OOM
BZIP3_INC  = -Ithird_party/bzip3/include
LIZARD_INC = -Ithird_party/lizard/lib -Ithird_party/lizard/lib/entropy -Ithird_party/lizard/lib/xxhash
LZAV_INC   = -Ithird_party/lzav
BCM_INC    = -Ithird_party/bcm
BSHUF_INC  = -Ithird_party/bitshuffle
ZLIB_INC   = -Ithird_party/zlib
ZLIB_TURBO_OPT_OFF = -DNO_TURBO_OPT
ZLIB_SOLO_FLAGS    = $(ZLIB_TURBO_OPT_OFF) -include string.h -DHAVE_MEMCPY -DZ_U4=unsigned '-DZ_U8=unsigned long long'
LDEF_INC   = -Ithird_party/libdeflate -Ithird_party/libdeflate/lib
UHARC_INC  = -Ithird_party/uharc
BASE64_INC = -Ithird_party/base64/include -Ithird_party/base64/lib
WAVPACK_INC = -Ithird_party/wavpack/include -Ithird_party/wavpack/src
KANZI_INC   = -Ithird_party/kanzi/src
NANOZIP_INC = -Ithird_party/nanozip/include
PRECOMP_INC = -Ithird_party/precomp -Ithird_party/precomp/contrib/preflate -Ithird_party/precomp/contrib/zlib \
              -Ithird_party/precomp/contrib/brunsli/c/include -Ithird_party/precomp/contrib/brunsli/c/common \
              -Ithird_party/precomp/contrib/brunsli/c/dec -Ithird_party/precomp/contrib/brunsli/c/enc $(BROTLI_INC) -Icommon

LZ4_SRCS = cls-lz4/cls-lz4.c \
           third_party/lz4/lz4.c \
           third_party/lz4/lz4hc.c \
           third_party/lz4/lz4frame.c \
           third_party/lz4/xxhash.c

ZSTD_SRCS  = cls-zstd/cls-zstd.c third_party/zstd/zstd.c
ZPAQ_SRCS  = cls-zpaq/cls-zpaq.cpp third_party/zpaq/libzpaq.cpp
BZIP3_SRCS = cls-bzip3/cls-bzip3.c third_party/bzip3/src/libbz3.c
BSHUF_SRCS = cls-bitshuffle/cls-bitshuffle.c third_party/bitshuffle/bitshuffle_core.c third_party/bitshuffle/iochain.c
ZLIB_SRCS  = third_party/zlib/adler32.c third_party/zlib/crc32.c third_party/zlib/deflate.c \
             third_party/zlib/trees.c third_party/zlib/zutil.c
ZLIB_LIN_OBJS   = $(patsubst third_party/zlib/%.c,build/linux/obj_reflate/zlib/%.o,$(ZLIB_SRCS))
ZLIB_WIN64_OBJS = $(patsubst third_party/zlib/%.c,build/win64/obj_reflate/zlib/%.o,$(ZLIB_SRCS))
ZLIB_ARM64_OBJS = $(patsubst third_party/zlib/%.c,build/linux-arm64/obj_reflate/zlib/%.o,$(ZLIB_SRCS))
LIN_ARCH := $(shell $(CC_LIN) -dumpmachine)
ifeq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
ZPAQ_LIN_ARCH_FLAGS  = -DNOJIT
BASE64_LIN_SSSE3_FLAGS  =
BASE64_LIN_SSE41_FLAGS  =
BASE64_LIN_SSE42_FLAGS  =
BASE64_LIN_AVX_FLAGS    =
BASE64_LIN_AVX2_FLAGS   =
BASE64_LIN_AVX512_FLAGS =
WAVPACK_LIN_ASM_FLAGS   =
WAVPACK_LIN_ASM_OBJS    =
else
ZPAQ_LIN_ARCH_FLAGS  =
BASE64_LIN_SSSE3_FLAGS  = -mssse3
BASE64_LIN_SSE41_FLAGS  = -msse4.1
BASE64_LIN_SSE42_FLAGS  = -msse4.2
BASE64_LIN_AVX_FLAGS    = -mavx
BASE64_LIN_AVX2_FLAGS   = -mavx2
BASE64_LIN_AVX512_FLAGS = -mavx512vl -mavx512vbmi
WAVPACK_LIN_ASM_FLAGS   = -DOPT_ASM_X64
WAVPACK_LIN_ASM_OBJS    = build/linux/obj_wavpack/pack_x64.o build/linux/obj_wavpack/unpack_x64.o
endif

WAVPACK_C_SRCS = $(wildcard third_party/wavpack/src/*.c)
WAVPACK_LIN_OBJS   = $(patsubst third_party/wavpack/src/%.c,build/linux/obj_wavpack/%.o,$(WAVPACK_C_SRCS)) $(WAVPACK_LIN_ASM_OBJS)
WAVPACK_WIN64_OBJS = $(patsubst third_party/wavpack/src/%.c,build/win64/obj_wavpack/%.o,$(WAVPACK_C_SRCS)) \
                     build/win64/obj_wavpack/pack_x64.o build/win64/obj_wavpack/unpack_x64.o
WAVPACK_ARM64_OBJS = $(patsubst third_party/wavpack/src/%.c,build/linux-arm64/obj_wavpack/%.o,$(WAVPACK_C_SRCS))
WAVPACK_COMMON_DEF = -DHAVE___BUILTIN_CLZ -DHAVE___BUILTIN_CTZ

BASE64_COMMON_SRCS = third_party/base64/lib/lib.c \
                     third_party/base64/lib/codec_choose.c \
                     third_party/base64/lib/tables/tables.c \
                     third_party/base64/lib/arch/generic/codec.c \
                     third_party/base64/lib/arch/neon32/codec.c \
                     third_party/base64/lib/arch/neon64/codec.c \
                     third_party/base64/lib/arch/ssse3/codec.c \
                     third_party/base64/lib/arch/sse41/codec.c \
                     third_party/base64/lib/arch/sse42/codec.c \
                     third_party/base64/lib/arch/avx/codec.c \
                     third_party/base64/lib/arch/avx2/codec.c \
                     third_party/base64/lib/arch/avx512/codec.c
BASE64_LIN_OBJS   = $(patsubst third_party/base64/lib/%.c,build/linux/obj_base64/%.o,$(BASE64_COMMON_SRCS))
BASE64_WIN64_OBJS = $(patsubst third_party/base64/lib/%.c,build/win64/obj_base64/%.o,$(BASE64_COMMON_SRCS))
BASE64_ARM64_OBJS = $(patsubst third_party/base64/lib/%.c,build/linux-arm64/obj_base64/%.o,$(BASE64_COMMON_SRCS))

LDEF_COMMON_SRCS = $(wildcard third_party/libdeflate/lib/*.c)
LDEF_LIN_OBJS    = $(patsubst third_party/libdeflate/lib/%.c,build/linux/obj_reflate/ldef/%.o,$(LDEF_COMMON_SRCS) third_party/libdeflate/lib/x86/cpu_features.c third_party/libdeflate/lib/arm/cpu_features.c)
LDEF_WIN64_OBJS  = $(patsubst third_party/libdeflate/lib/%.c,build/win64/obj_reflate/ldef/%.o,$(LDEF_COMMON_SRCS) third_party/libdeflate/lib/x86/cpu_features.c)
LDEF_ARM64_OBJS  = $(patsubst third_party/libdeflate/lib/%.c,build/linux-arm64/obj_reflate/ldef/%.o,$(LDEF_COMMON_SRCS) third_party/libdeflate/lib/arm/cpu_features.c)
LIZARD_LIB_SRCS = third_party/lizard/lib/lizard_compress.c \
                  third_party/lizard/lib/lizard_decompress.c \
                  third_party/lizard/lib/lizard_frame.c \
                  third_party/lizard/lib/entropy/debug.c \
                  third_party/lizard/lib/entropy/entropy_common.c \
                  third_party/lizard/lib/entropy/fse_compress.c \
                  third_party/lizard/lib/entropy/fse_decompress.c \
                  third_party/lizard/lib/entropy/hist.c \
                  third_party/lizard/lib/entropy/huf_compress.c \
                  third_party/lizard/lib/entropy/huf_decompress.c \
                  third_party/lizard/lib/xxhash/xxhash.c
LIZARD_LIN_OBJS   = $(patsubst third_party/lizard/lib/%.c,build/linux/obj_lizard/%.o,$(LIZARD_LIB_SRCS))
LIZARD_WIN64_OBJS = $(patsubst third_party/lizard/lib/%.c,build/win64/obj_lizard/%.o,$(LIZARD_LIB_SRCS))
LIZARD_ARM64_OBJS = $(patsubst third_party/lizard/lib/%.c,build/linux-arm64/obj_lizard/%.o,$(LIZARD_LIB_SRCS))
BROTLI_LIB_SRCS = $(wildcard third_party/brotli/c/common/*.c third_party/brotli/c/dec/*.c third_party/brotli/c/enc/*.c)
BROTLI_LIN_OBJS   = $(patsubst third_party/brotli/c/%.c,build/linux/obj_brotli/%.o,$(BROTLI_LIB_SRCS))
BROTLI_WIN64_OBJS = $(patsubst third_party/brotli/c/%.c,build/win64/obj_brotli/%.o,$(BROTLI_LIB_SRCS))
BROTLI_ARM64_OBJS = $(patsubst third_party/brotli/c/%.c,build/linux-arm64/obj_brotli/%.o,$(BROTLI_LIB_SRCS))
UHARC_LIB_SRCS    = $(wildcard third_party/uharc/*.c)
UHARC_LIN_OBJS    = $(patsubst third_party/uharc/%.c,build/linux/obj_uharc/%.o,$(UHARC_LIB_SRCS))
UHARC_WIN64_OBJS  = $(patsubst third_party/uharc/%.c,build/win64/obj_uharc/%.o,$(UHARC_LIB_SRCS))
UHARC_ARM64_OBJS  = $(patsubst third_party/uharc/%.c,build/linux-arm64/obj_uharc/%.o,$(UHARC_LIB_SRCS))

KANZI_LIB_SRCS    = $(filter-out third_party/kanzi/src/api/%.cpp third_party/kanzi/src/bitstream/Debug%.cpp,$(wildcard third_party/kanzi/src/*.cpp third_party/kanzi/src/*/*.cpp))
KANZI_LIN_OBJS    = $(patsubst third_party/kanzi/src/%.cpp,build/linux/obj_kanzi/%.o,$(KANZI_LIB_SRCS))
KANZI_WIN64_OBJS  = $(patsubst third_party/kanzi/src/%.cpp,build/win64/obj_kanzi/%.o,$(KANZI_LIB_SRCS))
KANZI_ARM64_OBJS  = $(patsubst third_party/kanzi/src/%.cpp,build/linux-arm64/obj_kanzi/%.o,$(KANZI_LIB_SRCS))
KANZI_CXXFLAGS    = -DCONCURRENCY_DISABLED -DKANZI_LEAN_IO -DNDEBUG -fno-rtti

NANOZIP_SRCS      = $(wildcard third_party/nanozip/src/*.cpp)
NANOZIP_LIN_OBJS  = $(patsubst third_party/nanozip/src/%.cpp,build/linux/obj_nanozip/%.o,$(NANOZIP_SRCS))
NANOZIP_WIN64_OBJS = $(patsubst third_party/nanozip/src/%.cpp,build/win64/obj_nanozip/%.o,$(NANOZIP_SRCS))
NANOZIP_ARM64_OBJS = $(patsubst third_party/nanozip/src/%.cpp,build/linux-arm64/obj_nanozip/%.o,$(NANOZIP_SRCS))
NANOZIP_ARM_STDCXX := $(shell $(CXX_ARM64) -print-file-name=libstdc++.so.6)
NANOZIP_ARM_LIBCXX := $(if $(wildcard $(NANOZIP_ARM_STDCXX)),$(NANOZIP_ARM_STDCXX),-lstdc++)
NANOZIP_OBJ_CXXFLAGS = -O3 -std=c++17 -fno-rtti -ffunction-sections -fdata-sections -DNDEBUG -w

PRECOMP_DEFS      = -DPRECOMP_INPROC -DBUILD_LIB -DBIT64 -DNDEBUG -DPRECOMP_LZ0_TABLES
PRECOMP_LIB_C     = -O3 -w -fsigned-char -ffunction-sections -fdata-sections $(PRECOMP_DEFS)
PRECOMP_LIB_CXX   = -O3 -std=c++17 -fno-rtti -w -fsigned-char -ffunction-sections -fdata-sections $(PRECOMP_DEFS)
PRECOMP_OURS_CXX  = -O3 -std=c++17 -fno-rtti -Wall -Wextra -Wno-unused-parameter -fsigned-char -ffunction-sections -fdata-sections $(PRECOMP_DEFS)
PRECOMP_C_SRCS    = $(wildcard third_party/precomp/contrib/giflib/*.c third_party/precomp/contrib/bzip2/*.c) \
                    third_party/precomp/contrib/zlib/adler32.c third_party/precomp/contrib/zlib/crc32.c \
                    third_party/precomp/contrib/zlib/deflate.c third_party/precomp/contrib/zlib/trees.c \
                    third_party/precomp/contrib/zlib/zutil.c third_party/precomp/contrib/zlib/inftrees.c \
                    third_party/precomp/contrib/zlib/inffast.c third_party/precomp/contrib/zlib/inflate.c
PRECOMP_CXX_SRCS  = third_party/precomp/contrib/packjpg/aricoder.cpp \
                    third_party/precomp/contrib/packjpg/bitops.cpp \
                    third_party/precomp/contrib/packjpg/packjpg.cpp \
                    third_party/precomp/contrib/packmp3/huffmp3.cpp \
                    third_party/precomp/contrib/packmp3/packmp3.cpp \
                    $(filter-out %/preflate_checker.cpp %/preflate_statistical_debug.cpp,$(wildcard third_party/precomp/contrib/preflate/preflate_*.cpp)) \
                    $(filter-out %/support_tests.cpp,$(wildcard third_party/precomp/contrib/preflate/support/*.cpp)) \
                    $(filter-out %/encode.cc %/decode.cc,$(wildcard third_party/precomp/contrib/brunsli/c/*/*.cc)) \
                    third_party/precomp/precomp.cpp
PRECOMP_LIN_OBJS  = build/linux/obj_precomp/mem_file.o \
                    $(patsubst third_party/precomp/%.c,build/linux/obj_precomp/%.o,$(PRECOMP_C_SRCS)) \
                    $(patsubst third_party/precomp/%.cpp,build/linux/obj_precomp/%.o,$(filter %.cpp,$(PRECOMP_CXX_SRCS))) \
                    $(patsubst third_party/precomp/%.cc,build/linux/obj_precomp/%.o,$(filter %.cc,$(PRECOMP_CXX_SRCS)))
PRECOMP_WIN_OBJS  = build/win64/obj_precomp/mem_file.o \
                    $(patsubst third_party/precomp/%.c,build/win64/obj_precomp/%.o,$(PRECOMP_C_SRCS)) \
                    $(patsubst third_party/precomp/%.cpp,build/win64/obj_precomp/%.o,$(filter %.cpp,$(PRECOMP_CXX_SRCS))) \
                    $(patsubst third_party/precomp/%.cc,build/win64/obj_precomp/%.o,$(filter %.cc,$(PRECOMP_CXX_SRCS)))
PRECOMP_ARM_OBJS  = build/linux-arm64/obj_precomp/mem_file.o \
                    $(patsubst third_party/precomp/%.c,build/linux-arm64/obj_precomp/%.o,$(PRECOMP_C_SRCS)) \
                    $(patsubst third_party/precomp/%.cpp,build/linux-arm64/obj_precomp/%.o,$(filter %.cpp,$(PRECOMP_CXX_SRCS))) \
                    $(patsubst third_party/precomp/%.cc,build/linux-arm64/obj_precomp/%.o,$(filter %.cc,$(PRECOMP_CXX_SRCS)))

XTOOL_INC         = -Icls-xtool -Ithird_party/xtool/xxhash $(ZLIB_INC) $(LZ4_INC) $(ZSTD_INC) \
                    -Ithird_party/xtool/preflate -Ithird_party/xtool/lzo/include \
                    -Ithird_party/xtool/gdeflate -Ithird_party/xtool/gdeflate/lib
XTOOL_PCH         = -include third_party/xtool/preflate/pch.h
XTOOL_LIB_C       = -O3 -w -DNDEBUG -ffunction-sections -fdata-sections
XTOOL_LIB_CXX     = -O3 -std=c++17 -fno-rtti -w -DNDEBUG -ffunction-sections -fdata-sections $(XTOOL_PCH)
XTOOL_OURS_CXX    = -O3 -std=c++17 -fno-rtti -Wall -Wextra -Wno-unused-parameter -DNDEBUG -ffunction-sections -fdata-sections $(XTOOL_PCH)
ZSTD_STRIP_ELF    = -ffunction-sections -fdata-sections -DZSTD_NO_UNUSED_FUNCTIONS -DZSTD_DISABLE_DICTBUILDER '-DZSTDLIB_VISIBLE=__attribute__((visibility("hidden")))' '-DZDICTLIB_VISIBLE=__attribute__((visibility("hidden")))' '-DZSTDLIB_STATIC_API=__attribute__((visibility("hidden")))' '-DZDICTLIB_STATIC_API=__attribute__((visibility("hidden")))'
ZSTD_STRIP_WIN64  = -ffunction-sections -DZSTD_NO_UNUSED_FUNCTIONS -DZSTD_DISABLE_DICTBUILDER -DZSTDLIB_VISIBLE= -DZDICTLIB_VISIBLE= -DZSTDLIB_STATIC_API= -DZDICTLIB_STATIC_API=
LZ4_STRIP_ELF     = -DLZ4LIB_VISIBILITY='__attribute__((visibility("hidden")))'
LZ4_STRIP_WIN64   = -DLZ4LIB_VISIBILITY=
XTOOL_SRCS        = cls-xtool/xtool_base.cpp cls-xtool/xtool_codecs.cpp cls-xtool/xtool_deflate.cpp \
                    cls-xtool/xtool_oodle.cpp cls-xtool/xtool_ini.cpp cls-xtool/xtool_db.cpp \
                    cls-xtool/xtool_parsers.cpp cls-xtool/xtool_plugins.cpp \
                    cls-xtool/xtool_precomp.cpp cls-xtool/xtool_engine.cpp cls-xtool/cls-xtool.cpp
XTOOL_HEADERS     = $(wildcard cls-xtool/*.hpp cls-xtool/*.h)
XTOOL_ZLIB_SRCS   = $(ZLIB_SRCS) third_party/zlib/inflate.c third_party/zlib/inftrees.c third_party/zlib/inffast.c
CLSZLIB_LIN_OBJS  = $(patsubst third_party/zlib/%.c,build/linux/obj_zlib/%.o,$(XTOOL_ZLIB_SRCS))
CLSZLIB_WIN64_OBJS = $(patsubst third_party/zlib/%.c,build/win64/obj_zlib/%.o,$(XTOOL_ZLIB_SRCS))
CLSZLIB_ARM64_OBJS = $(patsubst third_party/zlib/%.c,build/linux-arm64/obj_zlib/%.o,$(XTOOL_ZLIB_SRCS))

BSC_INC           = -Ithird_party/libbsc
BSC_C_SRCS        = third_party/libbsc/bwt/libsais/libsais.c
BSC_CXX_SRCS      = third_party/libbsc/adler32/adler32.cpp \
                    third_party/libbsc/bwt/bwt.cpp \
                    third_party/libbsc/coder/coder.cpp \
                    third_party/libbsc/coder/qlfc/qlfc.cpp \
                    third_party/libbsc/coder/qlfc/qlfc_model.cpp \
                    third_party/libbsc/filters/detectors.cpp \
                    third_party/libbsc/filters/preprocessing.cpp \
                    third_party/libbsc/libbsc/libbsc.cpp \
                    third_party/libbsc/lzp/lzp.cpp \
                    third_party/libbsc/platform/platform.cpp \
                    third_party/libbsc/st/st.cpp
BSC_LIN_OBJS      = $(patsubst third_party/libbsc/%.c,build/linux/obj_bsc/%.o,$(BSC_C_SRCS)) \
                    $(patsubst third_party/libbsc/%.cpp,build/linux/obj_bsc/%.o,$(BSC_CXX_SRCS))
BSC_WIN64_OBJS    = $(patsubst third_party/libbsc/%.c,build/win64/obj_bsc/%.o,$(BSC_C_SRCS)) \
                    $(patsubst third_party/libbsc/%.cpp,build/win64/obj_bsc/%.o,$(BSC_CXX_SRCS))
BSC_ARM64_OBJS    = $(patsubst third_party/libbsc/%.c,build/linux-arm64/obj_bsc/%.o,$(BSC_C_SRCS)) \
                    $(patsubst third_party/libbsc/%.cpp,build/linux-arm64/obj_bsc/%.o,$(BSC_CXX_SRCS))
XTOOL_LZ4_SRCS    = third_party/lz4/lz4.c third_party/lz4/lz4hc.c third_party/lz4/lz4frame.c third_party/lz4/xxhash.c
XTOOL_ZSTD_SRCS   = third_party/zstd/zstd.c
XTOOL_LZO_SRCS    = third_party/xtool/lzo/src/lzo1x_1.c \
                    third_party/xtool/lzo/src/lzo1x_9x.c \
                    third_party/xtool/lzo/src/lzo1x_d2.c \
                    third_party/xtool/lzo/src/lzo1c_9x.c \
                    third_party/xtool/lzo/src/lzo1c_cc.c \
                    third_party/xtool/lzo/src/lzo1c_rr.c \
                    third_party/xtool/lzo/src/lzo1c_d2.c \
                    third_party/xtool/lzo/src/lzo2a_9x.c \
                    third_party/xtool/lzo/src/lzo2a_d2.c \
                    third_party/xtool/lzo/src/lzo_init.c \
                    third_party/xtool/lzo/src/lzo_util.c \
                    third_party/xtool/lzo/src/lzo_ptr.c \
                    third_party/xtool/lzo/src/lzo_str.c \
                    third_party/xtool/lzo/src/lzo_crc.c
XTOOL_GE_C_SRCS   = $(wildcard third_party/xtool/gdeflate/lib/*.c)
XTOOL_PF_SRCS     = $(filter-out third_party/xtool/preflate/preflate_checker.cpp,$(wildcard third_party/xtool/preflate/*.cpp third_party/xtool/preflate/support/*.cpp))
ifeq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
XTOOL_LIN_GE_CPU  = third_party/xtool/gdeflate/lib/arm/cpu_features.c
else
XTOOL_LIN_GE_CPU  = third_party/xtool/gdeflate/lib/x86/cpu_features.c
endif

XTOOL_LIN_OBJS    = $(patsubst cls-xtool/%.cpp,build/linux/obj_xtool/src/%.o,$(XTOOL_SRCS)) \
                    $(patsubst third_party/zlib/%.c,build/linux/obj_xtool/zlib/%.o,$(XTOOL_ZLIB_SRCS)) \
                    $(patsubst third_party/lz4/%.c,build/linux/obj_xtool/lz4/%.o,$(XTOOL_LZ4_SRCS)) \
                    $(patsubst third_party/zstd/%.c,build/linux/obj_xtool/zstd/%.o,$(XTOOL_ZSTD_SRCS)) \
                    $(patsubst third_party/xtool/lzo/src/%.c,build/linux/obj_xtool/lzo/%.o,$(XTOOL_LZO_SRCS)) \
                    $(patsubst third_party/xtool/gdeflate/lib/%.c,build/linux/obj_xtool/gdeflate/%.o,$(XTOOL_GE_C_SRCS) $(XTOOL_LIN_GE_CPU)) \
                    $(patsubst third_party/xtool/preflate/%.cpp,build/linux/obj_xtool/preflate/%.o,$(XTOOL_PF_SRCS))
XTOOL_WIN64_OBJS  = $(patsubst cls-xtool/%.cpp,build/win64/obj_xtool/src/%.o,$(XTOOL_SRCS)) \
                    $(patsubst third_party/zlib/%.c,build/win64/obj_xtool/zlib/%.o,$(XTOOL_ZLIB_SRCS)) \
                    $(patsubst third_party/lz4/%.c,build/win64/obj_xtool/lz4/%.o,$(XTOOL_LZ4_SRCS)) \
                    $(patsubst third_party/zstd/%.c,build/win64/obj_xtool/zstd/%.o,$(XTOOL_ZSTD_SRCS)) \
                    $(patsubst third_party/xtool/lzo/src/%.c,build/win64/obj_xtool/lzo/%.o,$(XTOOL_LZO_SRCS)) \
                    $(patsubst third_party/xtool/gdeflate/lib/%.c,build/win64/obj_xtool/gdeflate/%.o,$(XTOOL_GE_C_SRCS) third_party/xtool/gdeflate/lib/x86/cpu_features.c) \
                    $(patsubst third_party/xtool/preflate/%.cpp,build/win64/obj_xtool/preflate/%.o,$(XTOOL_PF_SRCS))
XTOOL_ARM64_OBJS  = $(patsubst cls-xtool/%.cpp,build/linux-arm64/obj_xtool/src/%.o,$(XTOOL_SRCS)) \
                    $(patsubst third_party/zlib/%.c,build/linux-arm64/obj_xtool/zlib/%.o,$(XTOOL_ZLIB_SRCS)) \
                    $(patsubst third_party/lz4/%.c,build/linux-arm64/obj_xtool/lz4/%.o,$(XTOOL_LZ4_SRCS)) \
                    $(patsubst third_party/zstd/%.c,build/linux-arm64/obj_xtool/zstd/%.o,$(XTOOL_ZSTD_SRCS)) \
                    $(patsubst third_party/xtool/lzo/src/%.c,build/linux-arm64/obj_xtool/lzo/%.o,$(XTOOL_LZO_SRCS)) \
                    $(patsubst third_party/xtool/gdeflate/lib/%.c,build/linux-arm64/obj_xtool/gdeflate/%.o,$(XTOOL_GE_C_SRCS) third_party/xtool/gdeflate/lib/arm/cpu_features.c) \
                    $(patsubst third_party/xtool/preflate/%.cpp,build/linux-arm64/obj_xtool/preflate/%.o,$(XTOOL_PF_SRCS))

FL2_INC           = -Ithird_party/fast-lzma2
FL2_C_SRCS        = third_party/fast-lzma2/dict_buffer.c \
                    third_party/fast-lzma2/fl2_common.c \
                    third_party/fast-lzma2/fl2_compress.c \
                    third_party/fast-lzma2/fl2_decompress.c \
                    third_party/fast-lzma2/fl2_pool.c \
                    third_party/fast-lzma2/fl2_threading.c \
                    third_party/fast-lzma2/lzma2_dec.c \
                    third_party/fast-lzma2/lzma2_enc.c \
                    third_party/fast-lzma2/radix_bitpack.c \
                    third_party/fast-lzma2/radix_mf.c \
                    third_party/fast-lzma2/radix_struct.c \
                    third_party/fast-lzma2/range_enc.c \
                    third_party/fast-lzma2/util.c \
                    third_party/fast-lzma2/xxhash.c
ifeq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
ifneq ($(filter aarch64% arm64%,$(LIN_ARCH)),)
FL2_LIN_ASM_FLAGS = -DLZMA2_DEC_OPT
FL2_LIN_ASM_OBJS  = build/linux/obj_lzma2/lzma_dec_arm64.o
else
FL2_LIN_ASM_FLAGS =
FL2_LIN_ASM_OBJS  =
endif
else
FL2_LIN_ASM_FLAGS = -DLZMA2_DEC_OPT
FL2_LIN_ASM_OBJS  = build/linux/obj_lzma2/lzma_dec_x86_64.o
endif
FL2_LIN_OBJS      = $(patsubst third_party/fast-lzma2/%.c,build/linux/obj_lzma2/%.o,$(FL2_C_SRCS)) $(FL2_LIN_ASM_OBJS)
FL2_WIN64_OBJS    = $(patsubst third_party/fast-lzma2/%.c,build/win64/obj_lzma2/%.o,$(FL2_C_SRCS)) build/win64/obj_lzma2/lzma_dec_x86_64.o
FL2_ARM64_OBJS    = $(patsubst third_party/fast-lzma2/%.c,build/linux-arm64/obj_lzma2/%.o,$(FL2_C_SRCS)) build/linux-arm64/obj_lzma2/lzma_dec_arm64.o

WEBP_INC          = -Ithird_party/libwebp
WEBP_DEF          = -DNDEBUG -DWEBP_USE_THREAD -DWEBP_REDUCE_SIZE -DWEBP_DISABLE_STATS
ifeq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
WEBP_LIN_SIMD_DEF = -DWEBP_HAVE_NEON
else
WEBP_LIN_SIMD_DEF = -DWEBP_HAVE_SSE2 -DWEBP_HAVE_SSE41 -DWEBP_HAVE_AVX2
endif
WEBP_X86_SIMD_DEF = -DWEBP_HAVE_SSE2 -DWEBP_HAVE_SSE41 -DWEBP_HAVE_AVX2
WEBP_CORE_SRCS    = third_party/libwebp/src/enc/backward_references_cost_enc.c \
                    third_party/libwebp/src/enc/backward_references_enc.c \
                    third_party/libwebp/src/enc/config_enc.c \
                    third_party/libwebp/src/enc/histogram_enc.c \
                    third_party/libwebp/src/enc/near_lossless_enc.c \
                    third_party/libwebp/src/enc/picture_tools_enc.c \
                    third_party/libwebp/src/enc/predictor_enc.c \
                    third_party/libwebp/src/enc/vp8l_enc.c \
                    third_party/libwebp/src/dec/buffer_dec.c \
                    third_party/libwebp/src/dec/io_dec.c \
                    third_party/libwebp/src/dec/vp8l_dec.c \
                    third_party/libwebp/src/dec/webp_dec.c \
                    third_party/libwebp/src/dsp/alpha_processing.c \
                    third_party/libwebp/src/dsp/cpu.c \
                    third_party/libwebp/src/dsp/lossless.c \
                    third_party/libwebp/src/dsp/lossless_enc.c \
                    third_party/libwebp/src/utils/bit_reader_utils.c \
                    third_party/libwebp/src/utils/bit_writer_utils.c \
                    third_party/libwebp/src/utils/color_cache_utils.c \
                    third_party/libwebp/src/utils/huffman_encode_utils.c \
                    third_party/libwebp/src/utils/huffman_utils.c \
                    third_party/libwebp/src/utils/palette.c \
                    third_party/libwebp/src/utils/utils.c
WEBP_SSE2_SRCS    = third_party/libwebp/src/dsp/alpha_processing_sse2.c \
                    third_party/libwebp/src/dsp/lossless_sse2.c \
                    third_party/libwebp/src/dsp/lossless_enc_sse2.c
WEBP_SSE41_SRCS   = third_party/libwebp/src/dsp/alpha_processing_sse41.c \
                    third_party/libwebp/src/dsp/lossless_sse41.c \
                    third_party/libwebp/src/dsp/lossless_enc_sse41.c
WEBP_AVX2_SRCS    = third_party/libwebp/src/dsp/lossless_avx2.c \
                    third_party/libwebp/src/dsp/lossless_enc_avx2.c
WEBP_NEON_SRCS    = third_party/libwebp/src/dsp/alpha_processing_neon.c \
                    third_party/libwebp/src/dsp/lossless_neon.c \
                    third_party/libwebp/src/dsp/lossless_enc_neon.c
ifeq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
WEBP_LIN_SIMD_SRCS = $(WEBP_NEON_SRCS)
else
WEBP_LIN_SIMD_SRCS = $(WEBP_SSE2_SRCS) $(WEBP_SSE41_SRCS) $(WEBP_AVX2_SRCS)
endif
WEBP_LIN_OBJS     = $(patsubst third_party/libwebp/%.c,build/linux/obj_webp/%.o,$(WEBP_CORE_SRCS) $(WEBP_LIN_SIMD_SRCS))
WEBP_WIN64_OBJS   = $(patsubst third_party/libwebp/%.c,build/win64/obj_webp/%.o,$(WEBP_CORE_SRCS) $(WEBP_SSE2_SRCS) $(WEBP_SSE41_SRCS) $(WEBP_AVX2_SRCS))
WEBP_ARM64_OBJS   = $(patsubst third_party/libwebp/%.c,build/linux-arm64/obj_webp/%.o,$(WEBP_CORE_SRCS) $(WEBP_NEON_SRCS))

UNPACKMP2_INC        = -Ithird_party/unpackmp2
UNPACKMP2_SRCS       = third_party/unpackmp2/tables.c \
                       third_party/unpackmp2/mp2.c \
                       third_party/unpackmp2/bytebuf.c \
                       third_party/unpackmp2/block.c \
                       third_party/unpackmp2/error.c
UNPACKMP2_LIN_OBJS   = $(patsubst third_party/unpackmp2/%.c,build/linux/obj_unpackmp2/%.o,$(UNPACKMP2_SRCS))
UNPACKMP2_WIN64_OBJS = $(patsubst third_party/unpackmp2/%.c,build/win64/obj_unpackmp2/%.o,$(UNPACKMP2_SRCS))
UNPACKMP2_ARM64_OBJS = $(patsubst third_party/unpackmp2/%.c,build/linux-arm64/obj_unpackmp2/%.o,$(UNPACKMP2_SRCS))

LZHAM_INC        = -Ithird_party/lzham/include -Ithird_party/lzham/lzhamdecomp -Ithird_party/lzham/lzhamcomp
LZHAM_BASE_SRCS  = third_party/lzham/lzhamdecomp/lzham_assert.cpp \
                   third_party/lzham/lzhamdecomp/lzham_checksum.cpp \
                   third_party/lzham/lzhamdecomp/lzham_huffman_codes.cpp \
                   third_party/lzham/lzhamdecomp/lzham_lzdecompbase.cpp \
                   third_party/lzham/lzhamdecomp/lzham_lzdecomp.cpp \
                   third_party/lzham/lzhamdecomp/lzham_mem.cpp \
                   third_party/lzham/lzhamdecomp/lzham_platform.cpp \
                   third_party/lzham/lzhamdecomp/lzham_prefix_coding.cpp \
                   third_party/lzham/lzhamdecomp/lzham_symbol_codec.cpp \
                   third_party/lzham/lzhamdecomp/lzham_timer.cpp \
                   third_party/lzham/lzhamdecomp/lzham_vector.cpp \
                   third_party/lzham/lzhamcomp/lzham_lzbase.cpp \
                   third_party/lzham/lzhamcomp/lzham_lzcomp.cpp \
                   third_party/lzham/lzhamcomp/lzham_lzcomp_internal.cpp \
                   third_party/lzham/lzhamcomp/lzham_lzcomp_state.cpp \
                   third_party/lzham/lzhamcomp/lzham_match_accel.cpp
LZHAM_POSIX_SRCS = $(LZHAM_BASE_SRCS) third_party/lzham/lzhamcomp/lzham_pthreads_threading.cpp
LZHAM_WIN64_SRCS = $(LZHAM_BASE_SRCS) third_party/lzham/lzhamcomp/lzham_win32_threading.cpp
LZHAM_LIN_OBJS   = $(patsubst third_party/lzham/%.cpp,build/linux/obj_lzham/%.o,$(LZHAM_POSIX_SRCS))
LZHAM_WIN64_OBJS = $(patsubst third_party/lzham/%.cpp,build/win64/obj_lzham/%.o,$(LZHAM_WIN64_SRCS))
LZHAM_ARM64_OBJS = $(patsubst third_party/lzham/%.cpp,build/linux-arm64/obj_lzham/%.o,$(LZHAM_POSIX_SRCS))

BRUNSLI_INC        = -Ithird_party/precomp/contrib/brunsli/c/include \
                     -Ithird_party/precomp/contrib/brunsli/c/common \
                     -Ithird_party/precomp/contrib/brunsli/c/dec \
                     -Ithird_party/precomp/contrib/brunsli/c/enc $(BROTLI_INC)
BRUNSLI_CXX_SRCS   = $(filter-out %/encode.cc %/decode.cc,$(wildcard third_party/precomp/contrib/brunsli/c/*/*.cc))
BRUNSLI_LIN_OBJS   = $(patsubst third_party/precomp/contrib/brunsli/c/%.cc,build/linux/obj_brunsli/%.o,$(BRUNSLI_CXX_SRCS))
BRUNSLI_WIN64_OBJS = $(patsubst third_party/precomp/contrib/brunsli/c/%.cc,build/win64/obj_brunsli/%.o,$(BRUNSLI_CXX_SRCS))
BRUNSLI_ARM64_OBJS = $(patsubst third_party/precomp/contrib/brunsli/c/%.cc,build/linux-arm64/obj_brunsli/%.o,$(BRUNSLI_CXX_SRCS))
BRUNSLI_LIB_FLAGS  = -O3 -std=c++17 -fno-rtti -w -fsigned-char -DBRUNSLI_DISABLE_LOG -DNDEBUG -ffunction-sections -fdata-sections

BALROGG_INC        = -Icls-balrogg -Ithird_party/balrogg/src -Icommon
BALROGG_LIB_SRCS   = third_party/balrogg/src/sys/common.c third_party/balrogg/src/sys/map.c \
                     third_party/balrogg/src/sys/file.c third_party/balrogg/src/sys/cpu.c \
                     third_party/balrogg/src/sys/crc.c \
                     third_party/balrogg/src/coder/rc.c third_party/balrogg/src/coder/model.c \
                     third_party/balrogg/src/coder/cm.c third_party/balrogg/src/coder/cmmix.c \
                     third_party/balrogg/src/coder/acm.c \
                     third_party/balrogg/src/fmt/arc.c third_party/balrogg/src/fmt/cmt.c \
                     third_party/balrogg/src/fmt/ogg.c \
                     third_party/balrogg/src/vorbis/vb.c third_party/balrogg/src/vorbis/pack.c \
                     third_party/balrogg/src/vorbis/acm.c third_party/balrogg/src/vorbis/zc.c \
                     third_party/balrogg/src/vorbis/dict.c \
                     third_party/balrogg/src/opus/opus.c third_party/balrogg/src/opus/acm.c \
                     $(wildcard third_party/balrogg/src/opus/parse/*.c) \
                     third_party/balrogg/src/mp3/mp3.c third_party/balrogg/src/mp3/tab.c \
                     third_party/balrogg/src/mp3/z.c \
                     third_party/balrogg/src/mod/mod.c third_party/balrogg/src/mod/lay.c \
                     third_party/balrogg/src/mod/code.c third_party/balrogg/src/mod/patfast.c \
                     third_party/balrogg/src/mod/patcm.c third_party/balrogg/src/mod/smpfast.c \
                     third_party/balrogg/src/mod/smpls.c third_party/balrogg/src/mod/lstm.c \
                     third_party/balrogg/src/mod/lstmw.c \
                     third_party/balrogg/src/it/it.c third_party/balrogg/src/it/lay.c \
                     third_party/balrogg/src/it/code.c third_party/balrogg/src/it/s16.c \
                     third_party/balrogg/src/it/itz.c
BALROGG_LIN_BASE   = $(patsubst third_party/balrogg/src/%.c,build/linux/obj_balrogg/%.o,$(BALROGG_LIB_SRCS))
BALROGG_WIN_BASE   = $(patsubst third_party/balrogg/src/%.c,build/win64/obj_balrogg/%.o,$(BALROGG_LIB_SRCS))
BALROGG_ARM_BASE   = $(patsubst third_party/balrogg/src/%.c,build/linux-arm64/obj_balrogg/%.o,$(BALROGG_LIB_SRCS))
BALROGG_X86_SIMDS  = simd/cmmix_sse2.o simd/cmmix_avx2.o simd/acmmix_avx2.o \
                     simd/smpfast_avx2.o simd/smpls_avx2.o simd/s16_avx2.o \
                     simd/crcx86.o simd/oggclmul.o
ifeq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
BALROGG_LIN_OBJS   = build/linux/obj_balrogg/blr_inproc.o $(BALROGG_LIN_BASE) build/linux/obj_balrogg/simd/crcarm.o
else
BALROGG_LIN_OBJS   = build/linux/obj_balrogg/blr_inproc.o $(BALROGG_LIN_BASE) $(addprefix build/linux/obj_balrogg/,$(BALROGG_X86_SIMDS))
endif
BALROGG_WIN64_OBJS = build/win64/obj_balrogg/blr_inproc.o $(BALROGG_WIN_BASE) $(addprefix build/win64/obj_balrogg/,$(BALROGG_X86_SIMDS))
BALROGG_ARM64_OBJS = build/linux-arm64/obj_balrogg/blr_inproc.o $(BALROGG_ARM_BASE) build/linux-arm64/obj_balrogg/simd/crcarm.o
BALROGG_VORBIS_SRCS = third_party/balrogg/src/sys/common.c third_party/balrogg/src/sys/map.c \
                      third_party/balrogg/src/sys/file.c third_party/balrogg/src/sys/cpu.c \
                      third_party/balrogg/src/sys/crc.c \
                      third_party/balrogg/src/coder/rc.c third_party/balrogg/src/coder/model.c \
                      third_party/balrogg/src/coder/cm.c third_party/balrogg/src/coder/cmmix.c \
                      third_party/balrogg/src/coder/acm.c \
                      third_party/balrogg/src/fmt/arc.c third_party/balrogg/src/fmt/cmt.c \
                      third_party/balrogg/src/fmt/ogg.c \
                      third_party/balrogg/src/vorbis/vb.c third_party/balrogg/src/vorbis/pack.c \
                      third_party/balrogg/src/vorbis/acm.c third_party/balrogg/src/vorbis/zc.c \
                      third_party/balrogg/src/vorbis/dict.c
BALROGG_VORBIS_X86_SIMDS = simd/cmmix_sse2.o simd/cmmix_avx2.o simd/acmmix_avx2.o \
                           simd/crcx86.o simd/oggclmul.o
BALROGG_VORBIS_LIN_BASE  = $(patsubst third_party/balrogg/src/%.c,build/linux/obj_balrogg/%.o,$(BALROGG_VORBIS_SRCS))
BALROGG_VORBIS_WIN_BASE  = $(patsubst third_party/balrogg/src/%.c,build/win64/obj_balrogg/%.o,$(BALROGG_VORBIS_SRCS))
BALROGG_VORBIS_ARM_BASE  = $(patsubst third_party/balrogg/src/%.c,build/linux-arm64/obj_balrogg/%.o,$(BALROGG_VORBIS_SRCS))
ifeq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
BALROGG_VORBIS_LIN_OBJS  = build/linux/obj_balrogg/blr_inproc_vorbis.o $(BALROGG_VORBIS_LIN_BASE) build/linux/obj_balrogg/simd/crcarm.o
else
BALROGG_VORBIS_LIN_OBJS  = build/linux/obj_balrogg/blr_inproc_vorbis.o $(BALROGG_VORBIS_LIN_BASE) $(addprefix build/linux/obj_balrogg/,$(BALROGG_VORBIS_X86_SIMDS))
endif
BALROGG_VORBIS_WIN64_OBJS = build/win64/obj_balrogg/blr_inproc_vorbis.o $(BALROGG_VORBIS_WIN_BASE) $(addprefix build/win64/obj_balrogg/,$(BALROGG_VORBIS_X86_SIMDS))
BALROGG_VORBIS_ARM64_OBJS = build/linux-arm64/obj_balrogg/blr_inproc_vorbis.o $(BALROGG_VORBIS_ARM_BASE) build/linux-arm64/obj_balrogg/simd/crcarm.o
BALROGG_OPUS_SRCS = third_party/balrogg/src/opus/opus.c third_party/balrogg/src/opus/acm.c \
                    $(wildcard third_party/balrogg/src/opus/parse/*.c)
BALROGG_WWISE_SRCS = $(BALROGG_VORBIS_SRCS) $(BALROGG_OPUS_SRCS)
BALROGG_WWISE_LIN_BASE = $(patsubst third_party/balrogg/src/%.c,build/linux/obj_balrogg/%.o,$(BALROGG_WWISE_SRCS))
BALROGG_WWISE_WIN_BASE = $(patsubst third_party/balrogg/src/%.c,build/win64/obj_balrogg/%.o,$(BALROGG_WWISE_SRCS))
BALROGG_WWISE_ARM_BASE = $(patsubst third_party/balrogg/src/%.c,build/linux-arm64/obj_balrogg/%.o,$(BALROGG_WWISE_SRCS))
ifeq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
BALROGG_WWISE_LIN_OBJS = build/linux/obj_balrogg/blr_inproc_wwise.o $(BALROGG_WWISE_LIN_BASE) build/linux/obj_balrogg/simd/crcarm.o
else
BALROGG_WWISE_LIN_OBJS = build/linux/obj_balrogg/blr_inproc_wwise.o $(BALROGG_WWISE_LIN_BASE) $(addprefix build/linux/obj_balrogg/,$(BALROGG_VORBIS_X86_SIMDS))
endif
BALROGG_WWISE_WIN64_OBJS = build/win64/obj_balrogg/blr_inproc_wwise.o $(BALROGG_WWISE_WIN_BASE) $(addprefix build/win64/obj_balrogg/,$(BALROGG_VORBIS_X86_SIMDS))
BALROGG_WWISE_ARM64_OBJS = build/linux-arm64/obj_balrogg/blr_inproc_wwise.o $(BALROGG_WWISE_ARM_BASE) build/linux-arm64/obj_balrogg/simd/crcarm.o
BALROGG_SHIM       = -include cls-balrogg/blr_inproc_shims.h -std=gnu99 -O3 -w -fno-delete-null-pointer-checks -DNDEBUG -ffunction-sections

LZO_INC        = -Ithird_party/lzo/include -Ithird_party/lzo/src
LZO_SRCS       = $(wildcard third_party/lzo/src/*.c)
LZO_LIN_OBJS   = $(patsubst third_party/lzo/src/%.c,build/linux/obj_lzo/%.o,$(LZO_SRCS))
LZO_WIN64_OBJS = $(patsubst third_party/lzo/src/%.c,build/win64/obj_lzo/%.o,$(LZO_SRCS))
LZO_ARM64_OBJS = $(patsubst third_party/lzo/src/%.c,build/linux-arm64/obj_lzo/%.o,$(LZO_SRCS))

LIN_CFLAGS    = -O3 -fPIC -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter -s -Wl,-z,relro,-z,now
WIN64_CFLAGS  = -O3 -Wall -Wextra -Wno-unused-parameter -s
ARM64_CFLAGS  = -O3 -fPIC -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter -s -Wl,-z,relro,-z,now
LIN_CXXFLAGS  = -O3 -std=c++11 -fno-rtti -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -Wall -Wextra -Wno-unused-parameter -s -Wl,-z,relro,-z,now
WIN64_CXXFLAGS = -O3 -std=c++11 -fno-rtti -Wall -Wextra -Wno-unused-parameter -s
ARM64_CXXFLAGS = -O3 -std=c++11 -fno-rtti -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -Wall -Wextra -Wno-unused-parameter -s -Wl,-z,relro,-z,now

LIB_FLAGS_O3_C   = -O3 -w
LIB_FLAGS_O3_CPP = -O3 -std=c++11 -fno-rtti -w

RUST_CLS_PLUGINS   ?= precomp2 pco orz paqi
PASCAL_CLS_PLUGINS ?= paia ppa tovyct pja

.PHONY: all linux win64 arm64 all-platforms rust rust-linux rust-win64 rust-arm64 pascal pascal-linux pascal-win64 pascal-arm64 optional precomp2 precomp2-linux precomp2-win64 precomp2-arm64 pco pco-linux pco-win64 pco-arm64 orz orz-linux orz-win64 orz-arm64 paqi paqi-linux paqi-win64 paqi-arm64 paia paia-linux paia-win64 paia-arm64 ppa ppa-linux ppa-win64 ppa-arm64 tovyct tovyct-linux tovyct-win64 tovyct-arm64 pja pja-linux pja-win64 pja-arm64 clean

all: linux

linux: build/linux/cls-lz4.so build/linux/cls-zstd.so build/linux/cls-zpaq.so build/linux/cls-brotli.so build/linux/cls-bzip3.so build/linux/cls-lizard.so build/linux/cls-lzav.so build/linux/cls-bcm.so build/linux/cls-bitshuffle.so build/linux/cls-reflate.so build/linux/cls-base64.so build/linux/cls-wavpack.so build/linux/cls-uharc.so build/linux/cls-kanzi.so build/linux/cls-nanozip.so build/linux/cls-precomp.so build/linux/cls-xtool.so build/linux/xtool-dbgen build/linux/cls-zlib.so build/linux/cls-bsc.so build/linux/cls-lzma2.so build/linux/cls-webp.so build/linux/cls-unpackmp2.so build/linux/cls-dds.so build/linux/cls-pcap.so build/linux/cls-lzham.so build/linux/cls-ecm.so build/linux/cls-brunsli.so build/linux/cls-balrogg.so build/linux/cls-lzo.so build/linux/cls-mp12.so build/linux/cls-packpnm.so build/linux/cls-glza.so build/linux/cls-raw16.so build/linux/cls-cso.so build/linux/cls-ktx2.so build/linux/cls-wwise.so build/linux/cls-mesh.so build/linux/cls-nest.so build/linux/cls-minecraftw.so build/linux/cls-balz.so build/linux/cls-hatanaka.so build/linux/cls-mcm.so build/linux/cls-lz6.so build/linux/cls-decalpha.so build/linux/cls-zxc.so build/linux/cls-flac.so build/linux/cls-zipnn.so build/linux/cls-dispack.so build/linux/cls-misa77.so build/linux/cls-wlz4.so build/linux/cls-rz.so build/linux/cls-nintendo.so build/linux/cls-sqx.so
	@echo "=== Linux x86_64 CLS plugins updated in cls/build/linux/ ==="
	@ls -lh build/linux/

win64: build/win64/cls-lz4.dll build/win64/cls-zstd.dll build/win64/cls-zpaq.dll build/win64/cls-brotli.dll build/win64/cls-bzip3.dll build/win64/cls-lizard.dll build/win64/cls-lzav.dll build/win64/cls-bcm.dll build/win64/cls-bitshuffle.dll build/win64/cls-reflate.dll build/win64/cls-base64.dll build/win64/cls-wavpack.dll build/win64/cls-uharc.dll build/win64/cls-kanzi.dll build/win64/cls-nanozip.dll build/win64/cls-precomp.dll build/win64/cls-xtool.dll build/win64/xtool-dbgen.exe build/win64/cls-zlib.dll build/win64/cls-bsc.dll build/win64/cls-lzma2.dll build/win64/cls-webp.dll build/win64/cls-unpackmp2.dll build/win64/cls-dds.dll build/win64/cls-pcap.dll build/win64/cls-lzham.dll build/win64/cls-ecm.dll build/win64/cls-brunsli.dll build/win64/cls-balrogg.dll build/win64/cls-lzo.dll build/win64/cls-mp12.dll build/win64/cls-packpnm.dll build/win64/cls-glza.dll build/win64/cls-raw16.dll build/win64/cls-cso.dll build/win64/cls-ktx2.dll build/win64/cls-wwise.dll build/win64/cls-mesh.dll build/win64/cls-nest.dll build/win64/cls-minecraftw.dll build/win64/cls-balz.dll build/win64/cls-hatanaka.dll build/win64/cls-mcm.dll build/win64/cls-lz6.dll build/win64/cls-decalpha.dll build/win64/cls-zxc.dll build/win64/cls-flac.dll build/win64/cls-zipnn.dll build/win64/cls-dispack.dll build/win64/cls-misa77.dll build/win64/cls-wlz4.dll build/win64/cls-rz.dll build/win64/cls-nintendo.dll build/win64/cls-sqx.dll
	@echo "=== Windows x64 CLS plugins updated in cls/build/win64/ ==="
	@ls -lh build/win64/

arm64: build/linux-arm64/cls-lz4.so build/linux-arm64/cls-zstd.so build/linux-arm64/cls-zpaq.so build/linux-arm64/cls-brotli.so build/linux-arm64/cls-bzip3.so build/linux-arm64/cls-lizard.so build/linux-arm64/cls-lzav.so build/linux-arm64/cls-bcm.so build/linux-arm64/cls-bitshuffle.so build/linux-arm64/cls-reflate.so build/linux-arm64/cls-base64.so build/linux-arm64/cls-wavpack.so build/linux-arm64/cls-uharc.so build/linux-arm64/cls-kanzi.so build/linux-arm64/cls-nanozip.so build/linux-arm64/cls-precomp.so build/linux-arm64/cls-xtool.so build/linux-arm64/xtool-dbgen build/linux-arm64/cls-zlib.so build/linux-arm64/cls-bsc.so build/linux-arm64/cls-lzma2.so build/linux-arm64/cls-webp.so build/linux-arm64/cls-unpackmp2.so build/linux-arm64/cls-dds.so build/linux-arm64/cls-pcap.so build/linux-arm64/cls-lzham.so build/linux-arm64/cls-ecm.so build/linux-arm64/cls-brunsli.so build/linux-arm64/cls-balrogg.so build/linux-arm64/cls-lzo.so build/linux-arm64/cls-mp12.so build/linux-arm64/cls-packpnm.so build/linux-arm64/cls-glza.so build/linux-arm64/cls-raw16.so build/linux-arm64/cls-cso.so build/linux-arm64/cls-ktx2.so build/linux-arm64/cls-wwise.so build/linux-arm64/cls-mesh.so build/linux-arm64/cls-nest.so build/linux-arm64/cls-minecraftw.so build/linux-arm64/cls-balz.so build/linux-arm64/cls-hatanaka.so build/linux-arm64/cls-mcm.so build/linux-arm64/cls-lz6.so build/linux-arm64/cls-decalpha.so build/linux-arm64/cls-zxc.so build/linux-arm64/cls-flac.so build/linux-arm64/cls-zipnn.so build/linux-arm64/cls-dispack.so build/linux-arm64/cls-misa77.so build/linux-arm64/cls-wlz4.so build/linux-arm64/cls-rz.so build/linux-arm64/cls-nintendo.so build/linux-arm64/cls-sqx.so
	@echo "=== Linux ARM64 CLS plugins updated in cls/build/linux-arm64/ ==="
	@ls -lh build/linux-arm64/

all-platforms: linux
	@if command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) win64; else echo "Note: $(CC_WIN64) not found; skipping Win64 CLS plugins"; fi
	@if command -v $(CC_ARM64) >/dev/null 2>&1; then $(MAKE) arm64; else echo "Note: $(CC_ARM64) not found; skipping ARM64 CLS plugins"; fi

build/linux/cls-lz4.so: $(LZ4_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux/obj_lz4
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LZ4_INC) third_party/lz4/lz4.c -o build/linux/obj_lz4/lz4.o
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LZ4_INC) third_party/lz4/lz4hc.c -o build/linux/obj_lz4/lz4hc.o
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LZ4_INC) third_party/lz4/lz4frame.c -o build/linux/obj_lz4/lz4frame.o
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LZ4_INC) third_party/lz4/xxhash.c -o build/linux/obj_lz4/xxhash.o
	$(CC_LIN) -shared $(LIN_CFLAGS) $(CLS_INC) $(LZ4_INC) cls-lz4/cls-lz4.c \
	  build/linux/obj_lz4/*.o -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/cls-zstd.so: $(ZSTD_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux/obj_zstd
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(ZSTD_STRIP_ELF) -DZSTD_MULTITHREAD $(ZSTD_INC) third_party/zstd/zstd.c -o build/linux/obj_zstd/zstd.o
	$(CC_LIN) -shared $(LIN_CFLAGS) -ffunction-sections -fdata-sections -DZSTD_MULTITHREAD $(CLS_INC) $(ZSTD_INC) cls-zstd/cls-zstd.c \
	  build/linux/obj_zstd/zstd.o -lpthread -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/cls-zpaq.so: $(ZPAQ_SRCS) third_party/zpaq/libzpaq.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux/obj_zpaq
	$(CXX_LIN) -c $(LIB_FLAGS_O3_CPP) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -Dunix $(ZPAQ_LIN_ARCH_FLAGS) $(ZPAQ_INC) third_party/zpaq/libzpaq.cpp -o build/linux/obj_zpaq/libzpaq.o
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -Dunix $(ZPAQ_LIN_ARCH_FLAGS) $(CLS_INC) $(ZPAQ_INC) cls-zpaq/cls-zpaq.cpp \
	  build/linux/obj_zpaq/libzpaq.o -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/obj_brotli/%.o: third_party/brotli/c/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BROTLI_LZ0_DEF) $(BROTLI_INC) $< -o $@

build/linux/cls-brotli.so: cls-brotli/cls-brotli.c $(BROTLI_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) $(CLS_INC) $(BROTLI_INC) cls-brotli/cls-brotli.c \
	  $(BROTLI_LIN_OBJS) -lpthread -lm -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/cls-bzip3.so: $(BZIP3_SRCS) third_party/bzip3/include/libbz3.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux/obj_bzip3
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DVERSION=\"1.5.5\" $(BZIP3_INC) third_party/bzip3/src/libbz3.c -o build/linux/obj_bzip3/libbz3.o
	$(CC_LIN) -shared $(LIN_CFLAGS) $(CLS_INC) $(BZIP3_INC) cls-bzip3/cls-bzip3.c \
	  build/linux/obj_bzip3/libbz3.o -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/obj_lizard/%.o: third_party/lizard/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LIZARD_INC) $< -o $@

build/linux/cls-lizard.so: cls-lizard/cls-lizard.c $(LIZARD_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) $(CLS_INC) $(LIZARD_INC) cls-lizard/cls-lizard.c \
	  $(LIZARD_LIN_OBJS) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/cls-lzav.so: cls-lzav/cls-lzav.c third_party/lzav/lzav.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux
	$(CC_LIN) -shared $(LIN_CFLAGS) $(CLS_INC) $(LZAV_INC) cls-lzav/cls-lzav.c \
	  -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/cls-bcm.so: cls-bcm/cls-bcm.cpp third_party/bcm/libsais.c third_party/bcm/libsais.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux/obj_bcm
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BCM_INC) third_party/bcm/libsais.c -o build/linux/obj_bcm/libsais.o
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) $(CLS_INC) $(BCM_INC) cls-bcm/cls-bcm.cpp \
	  build/linux/obj_bcm/libsais.o -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/cls-bitshuffle.so: $(BSHUF_SRCS) third_party/bitshuffle/bitshuffle_core.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux/obj_bshuf
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BSHUF_INC) third_party/bitshuffle/bitshuffle_core.c -o build/linux/obj_bshuf/bitshuffle_core.o
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BSHUF_INC) third_party/bitshuffle/iochain.c -o build/linux/obj_bshuf/iochain.o
	$(CC_LIN) -shared $(LIN_CFLAGS) $(CLS_INC) $(BSHUF_INC) cls-bitshuffle/cls-bitshuffle.c \
	  build/linux/obj_bshuf/*.o -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/obj_reflate/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/linux/obj_reflate/ldef/%.o: third_party/libdeflate/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections '-DLIBDEFLATE_EXPORT_SYM=' '-DLIBDEFLATEAPI=' $(LDEF_INC) $< -o $@

build/linux/cls-reflate.so: cls-reflate/cls-reflate.cpp $(ZLIB_LIN_OBJS) $(LDEF_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -DZ_SOLO $(CLS_INC) $(ZLIB_INC) $(LDEF_INC) cls-reflate/cls-reflate.cpp \
	  $(ZLIB_LIN_OBJS) $(LDEF_LIN_OBJS) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/obj_uharc/%.o: third_party/uharc/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(UHARC_INC) $< -o $@

build/linux/cls-uharc.so: cls-uharc/cls-uharc.c $(UHARC_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared -std=c99 $(LIN_CFLAGS) $(CLS_INC) $(UHARC_INC) cls-uharc/cls-uharc.c \
	  $(UHARC_LIN_OBJS) -lm -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/obj_base64/arch/ssse3/codec.o: third_party/base64/lib/arch/ssse3/codec.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBASE64_STATIC_DEFINE $(BASE64_LIN_SSSE3_FLAGS) $(BASE64_INC) $< -o $@

build/linux/obj_base64/arch/sse41/codec.o: third_party/base64/lib/arch/sse41/codec.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBASE64_STATIC_DEFINE $(BASE64_LIN_SSE41_FLAGS) $(BASE64_INC) $< -o $@

build/linux/obj_base64/arch/sse42/codec.o: third_party/base64/lib/arch/sse42/codec.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBASE64_STATIC_DEFINE $(BASE64_LIN_SSE42_FLAGS) $(BASE64_INC) $< -o $@

build/linux/obj_base64/arch/avx/codec.o: third_party/base64/lib/arch/avx/codec.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBASE64_STATIC_DEFINE $(BASE64_LIN_AVX_FLAGS) $(BASE64_INC) $< -o $@

build/linux/obj_base64/arch/avx2/codec.o: third_party/base64/lib/arch/avx2/codec.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBASE64_STATIC_DEFINE $(BASE64_LIN_AVX2_FLAGS) $(BASE64_INC) $< -o $@

build/linux/obj_base64/arch/avx512/codec.o: third_party/base64/lib/arch/avx512/codec.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBASE64_STATIC_DEFINE $(BASE64_LIN_AVX512_FLAGS) $(BASE64_INC) $< -o $@

build/linux/obj_base64/%.o: third_party/base64/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBASE64_STATIC_DEFINE $(BASE64_INC) $< -o $@

build/linux/cls-base64.so: cls-base64/cls-base64.cpp $(BASE64_LIN_OBJS) third_party/base64/include/libbase64.h ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -DBASE64_STATIC_DEFINE $(CLS_INC) $(BASE64_INC) cls-base64/cls-base64.cpp \
	  $(BASE64_LIN_OBJS) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/obj_wavpack/%.o: third_party/wavpack/src/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(WAVPACK_COMMON_DEF) $(WAVPACK_LIN_ASM_FLAGS) $(WAVPACK_INC) $< -o $@

build/linux/obj_wavpack/%.o: third_party/wavpack/src/%.S
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(WAVPACK_LIN_ASM_FLAGS) $(WAVPACK_INC) $< -o $@

build/linux/cls-wavpack.so: cls-wavpack/cls-wavpack.cpp $(WAVPACK_LIN_OBJS) third_party/wavpack/include/wavpack.h ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) $(CLS_INC) $(WAVPACK_INC) cls-wavpack/cls-wavpack.cpp \
	  $(WAVPACK_LIN_OBJS) -lm -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/obj_kanzi/%.o: third_party/kanzi/src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(LIB_FLAGS_O3_CPP) $(KANZI_CXXFLAGS) -ffunction-sections -fdata-sections -fPIC -fvisibility=hidden $(KANZI_INC) $< -o $@

build/linux/cls-kanzi.so: cls-kanzi/cls-kanzi.cpp $(KANZI_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) $(KANZI_CXXFLAGS) -ffunction-sections -fdata-sections $(CLS_INC) $(KANZI_INC) cls-kanzi/cls-kanzi.cpp \
	  $(KANZI_LIN_OBJS) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-exports.map -o $@

build/linux/obj_nanozip/%.o: third_party/nanozip/src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(NANOZIP_OBJ_CXXFLAGS) -fPIC -fvisibility=hidden $(NANOZIP_INC) $< -o $@

build/linux/cls-nanozip.so: cls-nanozip/cls-nanozip.cpp $(NANOZIP_LIN_OBJS) third_party/nanozip/include/nz_cls_codec.h ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -ffunction-sections -fdata-sections -DNDEBUG $(CLS_INC) $(NANOZIP_INC) cls-nanozip/cls-nanozip.cpp \
	  $(NANOZIP_LIN_OBJS) -pthread -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-exports.map -o $@

build/linux/obj_precomp/mem_file.o: third_party/precomp/mem_file.cpp third_party/precomp/mem_file.h
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(PRECOMP_OURS_CXX) -fPIC -fvisibility=hidden $(PRECOMP_INC) $< -o $@

build/linux/obj_precomp/%.o: third_party/precomp/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(PRECOMP_LIB_C) -fPIC -fvisibility=hidden $(PRECOMP_INC) $< -o $@

build/linux/obj_precomp/%.o: third_party/precomp/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(PRECOMP_LIB_CXX) -fPIC -fvisibility=hidden $(PRECOMP_INC) $< -o $@

build/linux/obj_precomp/%.o: third_party/precomp/%.cc
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(PRECOMP_LIB_CXX) -fPIC -fvisibility=hidden $(PRECOMP_INC) $< -o $@

build/linux/cls-precomp.so: cls-precomp/cls-precomp.cpp $(PRECOMP_LIN_OBJS) $(BROTLI_LIN_OBJS) third_party/precomp/precomp_api.h ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(PRECOMP_OURS_CXX) -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -s $(CLS_INC) $(PRECOMP_INC) cls-precomp/cls-precomp.cpp \
	  $(PRECOMP_LIN_OBJS) $(BROTLI_LIN_OBJS) -pthread -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

XTOOL_COLD_CXX    = $(patsubst -O3,-Os,$(XTOOL_OURS_CXX))

build/linux/obj_xtool/src/xtool_ini.o build/linux/obj_xtool/src/xtool_db.o build/linux/obj_xtool/src/xtool_parsers.o build/linux/obj_xtool/src/xtool_plugins.o: build/linux/obj_xtool/src/%.o: cls-xtool/%.cpp $(XTOOL_HEADERS) ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(XTOOL_COLD_CXX) -fPIC -fvisibility=hidden $(CLS_INC) $(XTOOL_INC) $< -o $@

build/linux/obj_xtool/src/%.o: cls-xtool/%.cpp $(XTOOL_HEADERS) ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(XTOOL_OURS_CXX) -fPIC -fvisibility=hidden $(CLS_INC) $(XTOOL_INC) $< -o $@

build/linux/obj_xtool/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/linux/obj_xtool/lz4/%.o: third_party/lz4/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden $(LZ4_STRIP_ELF) $(LZ4_INC) $< -o $@

build/linux/obj_xtool/zstd/%.o: third_party/zstd/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden $(ZSTD_STRIP_ELF) $(ZSTD_INC) $< -o $@

build/linux/obj_xtool/lzo/%.o: third_party/xtool/lzo/src/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden -Ithird_party/xtool/lzo/include -Ithird_party/xtool/lzo/src $< -o $@

build/linux/obj_xtool/gdeflate/%.o: third_party/xtool/gdeflate/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden -Ithird_party/xtool/gdeflate -Ithird_party/xtool/gdeflate/lib $< -o $@

build/linux/obj_xtool/preflate/%.o: third_party/xtool/preflate/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(XTOOL_LIB_CXX) -fPIC -fvisibility=hidden -Ithird_party/xtool/preflate $< -o $@

build/linux/cls-xtool.so: $(XTOOL_LIN_OBJS)
	@mkdir -p $(dir $@)
	$(CXX_LIN) -shared -s -fPIC -fvisibility=hidden $(XTOOL_LIN_OBJS) -ldl -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux/xtool-dbgen: cls-xtool/xtool_dbgen.cpp build/linux/obj_xtool/zlib/crc32.o
	@mkdir -p $(dir $@)
	$(CXX_LIN) -O3 -std=c++17 -Wall -Wextra -Wno-unused-parameter -DNDEBUG -s -ffunction-sections -fdata-sections $(ZLIB_INC) cls-xtool/xtool_dbgen.cpp build/linux/obj_xtool/zlib/crc32.o -lpthread -Wl,--gc-sections -o $@

build/linux/obj_zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/linux/cls-zlib.so: cls-zlib/cls-zlib.c $(CLSZLIB_LIN_OBJS) third_party/zlib/zlib.h ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) -ffunction-sections -fdata-sections -DZ_SOLO $(CLS_INC) $(ZLIB_INC) cls-zlib/cls-zlib.c \
	  $(CLSZLIB_LIN_OBJS) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux/obj_bsc/%.o: third_party/libbsc/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BSC_INC) $< -o $@

build/linux/obj_bsc/%.o: third_party/libbsc/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c -O3 -std=c++17 -w -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BSC_INC) $< -o $@

build/linux/cls-bsc.so: cls-bsc/cls-bsc.cpp $(BSC_LIN_OBJS) third_party/libbsc/libbsc.h third_party/libbsc/filters.h ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -ffunction-sections -fdata-sections -DNDEBUG $(CLS_INC) $(BSC_INC) cls-bsc/cls-bsc.cpp \
	  $(BSC_LIN_OBJS) -pthread -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-exports.map -o $@

build/linux/obj_lzma2/%.o: third_party/fast-lzma2/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -DNDEBUG $(FL2_LIN_ASM_FLAGS) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(FL2_INC) $< -o $@

build/linux/obj_lzma2/lzma_dec_x86_64.o: third_party/fast-lzma2/lzma_dec_x86_64.S
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -DMS_x64_CALL=0 -Wa,--noexecstack $< -o $@

build/linux/obj_lzma2/lzma_dec_arm64.o: third_party/fast-lzma2/lzma_dec_arm64.S
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -Wa,--noexecstack $< -o $@

build/linux/cls-lzma2.so: cls-lzma2/cls-lzma2.c $(FL2_LIN_OBJS) third_party/fast-lzma2/fast-lzma2.h ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) -DNDEBUG $(FL2_LIN_ASM_FLAGS) -ffunction-sections -fdata-sections $(CLS_INC) $(FL2_INC) cls-lzma2/cls-lzma2.c \
	  $(FL2_LIN_OBJS) -pthread -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-exports.map -o $@

build/linux/obj_webp/src/dsp/%_sse41.o: third_party/libwebp/src/dsp/%_sse41.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) $(WEBP_DEF) $(BASE64_LIN_SSE41_FLAGS) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(WEBP_INC) $< -o $@

build/linux/obj_webp/src/dsp/%_avx2.o: third_party/libwebp/src/dsp/%_avx2.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) $(WEBP_DEF) $(BASE64_LIN_AVX2_FLAGS) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(WEBP_INC) $< -o $@

build/linux/obj_webp/%.o: third_party/libwebp/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) $(WEBP_DEF) $(WEBP_LIN_SIMD_DEF) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(WEBP_INC) $< -o $@

build/linux/cls-webp.so: cls-webp/cls-webp.c $(WEBP_LIN_OBJS) third_party/libwebp/src/webp/encode.h third_party/libwebp/src/webp/decode.h ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) $(WEBP_DEF) -ffunction-sections -fdata-sections $(CLS_INC) $(WEBP_INC) cls-webp/cls-webp.c \
	  $(WEBP_LIN_OBJS) -pthread -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-exports.map -o $@

build/linux/obj_unpackmp2/%.o: third_party/unpackmp2/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(UNPACKMP2_INC) $< -o $@

build/linux/cls-unpackmp2.so: cls-unpackmp2/cls-unpackmp2.c $(UNPACKMP2_LIN_OBJS) third_party/unpackmp2/um2_internal.h ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(UNPACKMP2_INC) cls-unpackmp2/cls-unpackmp2.c \
	  $(UNPACKMP2_LIN_OBJS) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-exports.map -o $@

build/linux/cls-dds.so: cls-dds/cls-dds.c ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-dds/cls-dds.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux/cls-pcap.so: cls-pcap/cls-pcap.c ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-pcap/cls-pcap.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux/obj_lzham/%.o: third_party/lzham/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(LIB_FLAGS_O3_CPP) -fno-strict-aliasing -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LZHAM_INC) $< -o $@

build/linux/cls-lzham.so: cls-lzham/cls-lzham.cpp $(LZHAM_LIN_OBJS) third_party/lzham/include/lzham.h ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(LZHAM_INC) cls-lzham/cls-lzham.cpp \
	  $(LZHAM_LIN_OBJS) -lpthread -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux/cls-ecm.so: cls-ecm/cls-ecm.c ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-ecm/cls-ecm.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux/obj_brunsli/%.o: third_party/precomp/contrib/brunsli/c/%.cc
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(BRUNSLI_LIB_FLAGS) -fPIC -fvisibility=hidden $(BRUNSLI_INC) $< -o $@

build/linux/cls-brunsli.so: cls-brunsli/cls-brunsli.cpp $(BRUNSLI_LIN_OBJS) $(BROTLI_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -Wno-sign-compare -fsigned-char -DBRUNSLI_DISABLE_LOG -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(BRUNSLI_INC) cls-brunsli/cls-brunsli.cpp \
	  $(BRUNSLI_LIN_OBJS) $(BROTLI_LIN_OBJS) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux/obj_balrogg/blr_inproc.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/blr_inproc_vorbis.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBLR_VORBIS_ONLY $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/blr_inproc_wwise.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBLR_VORBIS_ONLY -DBLR_WITH_OPUS $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/cmmix_sse2.o: third_party/balrogg/src/coder/cmmix.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -DBLR_CM_SSE2 -msse2 $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/cmmix_avx2.o: third_party/balrogg/src/coder/cmmix.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/acmmix_avx2.o: third_party/balrogg/src/coder/acmmix.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/smpfast_avx2.o: third_party/balrogg/src/mod/smpfast.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/smpls_avx2.o: third_party/balrogg/src/mod/smpls.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/s16_avx2.o: third_party/balrogg/src/it/s16.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/crcx86.o: third_party/balrogg/src/sys/crcx86.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -msse4.2 $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/oggclmul.o: third_party/balrogg/src/fmt/oggclmul.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -msse4.1 -mpclmul $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/simd/crcarm.o: third_party/balrogg/src/sys/crcarm.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -march=armv8-a+crc $(BALROGG_INC) $< -o $@

build/linux/obj_balrogg/%.o: third_party/balrogg/src/%.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden $(BALROGG_INC) $< -o $@

build/linux/cls-balrogg.so: cls-balrogg/cls-balrogg.cpp $(BALROGG_LIN_OBJS) cls-balrogg/blr_inproc.h ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(BALROGG_INC) cls-balrogg/cls-balrogg.cpp \
	  $(BALROGG_LIN_OBJS) -pthread -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

WWISE_INC = $(CLS_INC) $(WAVPACK_INC) $(BALROGG_INC) -Icls-wwise/ww2ogg
WWISE_HOT_SRC = cls-wwise/cls-wwise.cpp cls-wwise/ww2ogg/crc.c cls-wwise/ww2ogg/codebook_blob.c
WWISE_COLD_NAMES = wwriff codebook wem_export
WWISE_COLD_DEPS = $(patsubst %,cls-wwise/ww2ogg/%.cpp,$(WWISE_COLD_NAMES))
WWISE_SRC = $(WWISE_HOT_SRC) $(WWISE_COLD_DEPS)
WWISE_COLD_LIN_OBJS = $(patsubst %,build/linux/obj_wwise/%.o,$(WWISE_COLD_NAMES))
WWISE_COLD_WIN64_OBJS = $(patsubst %,build/win64/obj_wwise/%.o,$(WWISE_COLD_NAMES))
WWISE_COLD_ARM64_OBJS = $(patsubst %,build/linux-arm64/obj_wwise/%.o,$(WWISE_COLD_NAMES))

build/linux/obj_wwise/%.o: cls-wwise/ww2ogg/%.cpp $(wildcard cls-wwise/ww2ogg/*.h)
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c $(filter-out -s -Wl%,$(patsubst -O3,-Os,$(LIN_CXXFLAGS))) -std=c++17 -frtti -fexceptions -DNDEBUG -ffunction-sections -fdata-sections -Wno-unused-function $(WWISE_INC) $< -o $@

build/linux/cls-wwise.so: $(WWISE_SRC) cls-wwise/wwise.map $(WWISE_COLD_LIN_OBJS) $(WAVPACK_LIN_OBJS) $(BALROGG_WWISE_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -frtti -fexceptions -pthread -DNDEBUG -ffunction-sections -fdata-sections -Wno-unused-function $(WWISE_INC) $(WWISE_HOT_SRC) \
	  $(WWISE_COLD_LIN_OBJS) $(WAVPACK_LIN_OBJS) $(BALROGG_WWISE_LIN_OBJS) -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-wwise/wwise.map -o $@


build/linux/obj_lzo/%.o: third_party/lzo/src/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fno-strict-aliasing -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LZO_INC) $< -o $@

build/linux/cls-lzo.so: cls-lzo/cls-lzo.c $(LZO_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(LZO_INC) cls-lzo/cls-lzo.c \
	  $(LZO_LIN_OBJS) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

MP12_DEPS = cls-mp12/cls-mp12.c cls-mp12/mp12_codec.c cls-mp12/mp12_codec.h cls-mp12/mp12_mpeg.c cls-mp12/mp12_mpeg.h cls-mp12/mp12_tab.h ../src/Compression/_CLS/cls.h

build/linux/cls-mp12.so: $(MP12_DEPS)
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -fwrapv -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-mp12/cls-mp12.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

PACKPNM_INC  = -Ithird_party/packpnm
PACKPNM_SRCS = third_party/packpnm/packpnm.cpp third_party/packpnm/aricoder.cpp third_party/packpnm/bitops.cpp
PACKPNM_DEPS = cls-packpnm/cls-packpnm.cpp $(PACKPNM_SRCS) third_party/packpnm/packpnmlib.h third_party/packpnm/aricoder.h third_party/packpnm/bitops.h third_party/packpnm/ppnmbitlen.h third_party/packpnm/ppnmtbl.h ../src/Compression/_CLS/cls.h

build/linux/cls-packpnm.so: $(PACKPNM_DEPS)
	@mkdir -p build/linux/obj_packpnm
	$(CXX_LIN) -c $(LIB_FLAGS_O3_CPP) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBUILD_LIB -DUNIX -DNDEBUG $(PACKPNM_INC) third_party/packpnm/packpnm.cpp -o build/linux/obj_packpnm/packpnm.o
	$(CXX_LIN) -c $(LIB_FLAGS_O3_CPP) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBUILD_LIB -DUNIX -DNDEBUG $(PACKPNM_INC) third_party/packpnm/aricoder.cpp -o build/linux/obj_packpnm/aricoder.o
	$(CXX_LIN) -c $(LIB_FLAGS_O3_CPP) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBUILD_LIB -DUNIX -DNDEBUG $(PACKPNM_INC) third_party/packpnm/bitops.cpp -o build/linux/obj_packpnm/bitops.o
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(PACKPNM_INC) cls-packpnm/cls-packpnm.cpp \
	  build/linux/obj_packpnm/*.o -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

GLZA_INC  = -Ithird_party/glza
GLZA_SRCS = third_party/glza/GLZAcomp.c third_party/glza/GLZAformat.c third_party/glza/GLZAcompress.c third_party/glza/GLZAencode.c third_party/glza/GLZAdecode.c third_party/glza/GLZAmodel.c
GLZA_DEPS = cls-glza/cls-glza.c $(GLZA_SRCS) third_party/glza/GLZA.h third_party/glza/GLZAcomp.h third_party/glza/GLZAformat.h third_party/glza/GLZAcompress.h third_party/glza/GLZAencode.h third_party/glza/GLZAdecode.h third_party/glza/GLZAmodel.h ../src/Compression/_CLS/cls.h

build/linux/cls-glza.so: $(GLZA_DEPS)
	@mkdir -p build/linux/obj_glza
	@for f in GLZAcomp GLZAformat GLZAcompress GLZAencode GLZAdecode GLZAmodel; do \
	  $(CC_LIN) -c -O3 -std=c11 -w -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DNDEBUG $(GLZA_INC) third_party/glza/$$f.c -o build/linux/obj_glza/$$f.o || exit 1; \
	done
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c11 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(GLZA_INC) cls-glza/cls-glza.c \
	  build/linux/obj_glza/*.o -lpthread -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

CHARLS_INC   = -Ithird_party/charls/include -Ithird_party/charls/src
CHARLS_NAMES = charls_jpegls_decoder charls_jpegls_encoder golomb_lut jpegls_error jpeg_stream_reader jpeg_stream_writer make_scan_codec quantization_lut validate_spiff_header version
CHARLS_DEPS  = cls-raw16/cls-raw16.cpp $(wildcard third_party/charls/src/*.cpp) $(wildcard third_party/charls/src/*.hpp) $(wildcard third_party/charls/include/charls/*.h) ../src/Compression/_CLS/cls.h

build/linux/cls-raw16.so: $(CHARLS_DEPS)
	@mkdir -p build/linux/obj_raw16
	@for f in $(CHARLS_NAMES); do \
	  $(CXX_LIN) -c -O3 -std=c++17 -fno-rtti -DCHARLS_STATIC -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -w $(CHARLS_INC) third_party/charls/src/$$f.cpp -o build/linux/obj_raw16/$$f.o || exit 1; \
	done
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -fno-rtti -DCHARLS_STATIC -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(CHARLS_INC) cls-raw16/cls-raw16.cpp \
	  build/linux/obj_raw16/*.o -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

CSO_INC          = -Ithird_party/xtool/preflate -Ithird_party/lz4
CSO_PF_LIN_OBJS  = $(patsubst third_party/xtool/preflate/%.cpp,build/linux/obj_xtool/preflate/%.o,$(XTOOL_PF_SRCS))
CSO_PF_WIN_OBJS  = $(patsubst third_party/xtool/preflate/%.cpp,build/win64/obj_xtool/preflate/%.o,$(XTOOL_PF_SRCS))
CSO_PF_ARM_OBJS  = $(patsubst third_party/xtool/preflate/%.cpp,build/linux-arm64/obj_xtool/preflate/%.o,$(XTOOL_PF_SRCS))

build/linux/cls-cso.so: cls-cso/cls-cso.cpp $(CSO_PF_LIN_OBJS) build/linux/cls-lz4.so ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections $(XTOOL_PCH) $(CLS_INC) $(CSO_INC) cls-cso/cls-cso.cpp \
	  $(CSO_PF_LIN_OBJS) build/linux/obj_lz4/lz4.o build/linux/obj_lz4/lz4hc.o -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

KTX2_ZLIB_SRCS = third_party/zlib/adler32.c third_party/zlib/crc32.c third_party/zlib/deflate.c \
                 third_party/zlib/trees.c third_party/zlib/zutil.c third_party/zlib/inflate.c \
                 third_party/zlib/inftrees.c third_party/zlib/inffast.c third_party/zlib/compress.c \
                 third_party/zlib/uncompr.c
KTX2_MINIZ_SRCS = cls-ktx2/miniz/miniz.c cls-ktx2/miniz/miniz_tdef.c cls-ktx2/miniz/miniz_tinfl.c
KTX2_LIN_OBJS = build/linux/obj_xtool/zstd/zstd.o \
                $(patsubst third_party/zlib/%.c,build/linux/obj_ktx2/zlib/%.o,$(KTX2_ZLIB_SRCS)) \
                $(patsubst cls-ktx2/miniz/%.c,build/linux/obj_ktx2/miniz/%.o,$(KTX2_MINIZ_SRCS))
KTX2_WIN_OBJS = build/win64/obj_xtool/zstd/zstd.o \
                $(patsubst third_party/zlib/%.c,build/win64/obj_ktx2/zlib/%.o,$(KTX2_ZLIB_SRCS)) \
                $(patsubst cls-ktx2/miniz/%.c,build/win64/obj_ktx2/miniz/%.o,$(KTX2_MINIZ_SRCS))
KTX2_ARM_OBJS = build/linux-arm64/obj_xtool/zstd/zstd.o \
                $(patsubst third_party/zlib/%.c,build/linux-arm64/obj_ktx2/zlib/%.o,$(KTX2_ZLIB_SRCS)) \
                $(patsubst cls-ktx2/miniz/%.c,build/linux-arm64/obj_ktx2/miniz/%.o,$(KTX2_MINIZ_SRCS))
KTX2_INC = $(CLS_INC) $(ZSTD_INC) -Ithird_party/zlib -Icls-ktx2 -Icls-ktx2/miniz
KTX2_MINIZ_FLAGS = -DMINIZ_NO_ARCHIVE_APIS -DMINIZ_NO_STDIO -DMINIZ_USE_UNALIGNED_LOADS_AND_STORES=0

build/linux/obj_ktx2/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(ZLIB_TURBO_OPT_OFF) -Icls-ktx2 $(ZLIB_INC) $< -o $@

build/linux/obj_ktx2/miniz/%.o: cls-ktx2/miniz/%.c
	@mkdir -p $(dir $@)
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(KTX2_MINIZ_FLAGS) -Icls-ktx2/miniz $< -o $@

build/linux/cls-ktx2.so: cls-ktx2/cls-ktx2.cpp cls-ktx2/ktx2.map $(KTX2_LIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections $(KTX2_INC) cls-ktx2/cls-ktx2.cpp \
	  $(KTX2_LIN_OBJS) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-ktx2/ktx2.map -o $@

MESH_SRCS = cls-mesh/cls-mesh.cpp cls-mesh/mesh_options.cpp cls-mesh/mesh_json.cpp \
	cls-mesh/mesh_codec.cpp cls-mesh/mesh_container.cpp cls-mesh/mesh_guard.cpp \
	cls-mesh/mesh_transform.cpp cls-mesh/mesh_gltf_parse.cpp \
	cls-mesh/meshoptimizer/vertexcodec.cpp cls-mesh/meshoptimizer/indexcodec.cpp \
	cls-mesh/meshoptimizer/vertexfilter.cpp
MESH_HEADERS = cls-mesh/mesh_common.h cls-mesh/mesh_options.h cls-mesh/mesh_json.h \
	cls-mesh/mesh_codec.h cls-mesh/mesh_container.h cls-mesh/mesh_guard.h \
	cls-mesh/mesh_transform.h cls-mesh/mesh_gltf_parse.h \
	cls-mesh/meshoptimizer/meshoptimizer.h
MESH_FASTENC_SRC = ../src/Compression/LZMA2/sdk25/lzma_fastenc.c
MESH_FASTENC_HDRS = $(wildcard ../src/Compression/LZMA2/sdk25/*.h)
MESH_LIN_OBJS = $(patsubst cls-mesh/%.cpp,build/linux/obj_mesh/%.o,$(MESH_SRCS))
MESH_WIN_OBJS = $(patsubst cls-mesh/%.cpp,build/win64/obj_mesh/%.o,$(MESH_SRCS))
MESH_ARM_OBJS = $(patsubst cls-mesh/%.cpp,build/linux-arm64/obj_mesh/%.o,$(MESH_SRCS))
MESH_LIN_FASTENC = build/linux/obj_mesh/lzma_fastenc.o
MESH_WIN_FASTENC = build/win64/obj_mesh/lzma_fastenc.o
MESH_ARM_FASTENC = build/linux-arm64/obj_mesh/lzma_fastenc.o
MESH_INC = $(CLS_INC) -Icls-mesh -Icls-mesh/meshoptimizer -I../src/Compression/LZMA2/sdk25

build/linux/obj_mesh/%.o: cls-mesh/%.cpp $(MESH_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX_LIN) -c -O3 -std=c++17 -fno-rtti -DNDEBUG -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections $(MESH_INC) $< -o $@

build/linux/obj_mesh/lzma_fastenc.o: $(MESH_FASTENC_SRC) $(MESH_FASTENC_HDRS)
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -O3 -std=gnu11 -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -I../src/Compression/LZMA2/sdk25 $< -o $@

build/linux/cls-mesh.so: cls-mesh/mesh.map $(MESH_LIN_OBJS) $(MESH_LIN_FASTENC) ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections \
	  $(MESH_LIN_OBJS) $(MESH_LIN_FASTENC) -pthread -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-mesh/mesh.map -o $@

build/linux/cls-minecraftw.so: cls-minecraftw/cls-minecraftw.cpp cls-minecraftw/minecraftw.map $(CSO_PF_LIN_OBJS) build/linux/cls-lz4.so ../src/Compression/_CLS/cls.h
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections $(XTOOL_PCH) $(CLS_INC) $(CSO_INC) cls-minecraftw/cls-minecraftw.cpp \
	  $(CSO_PF_LIN_OBJS) build/linux/obj_lz4/lz4.o -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-minecraftw/minecraftw.map -o $@

build/linux/cls-balz.so: cls-balz/cls-balz.cpp cls-balz/balz.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-balz/cls-balz.cpp \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-balz/balz.map -o $@

HATANAKA_SRCS = cls-hatanaka/cls-hatanaka.c cls-hatanaka/rnx2crx_lib.c cls-hatanaka/crx2rnx_lib.c
HATANAKA_FLAGS = -std=c99 -O3 -DNDEBUG -fvisibility=hidden -Wall -Wextra -Werror -Wundef -Wshadow -Wconversion -Wno-sign-conversion -fno-strict-aliasing -fno-asynchronous-unwind-tables -fno-unwind-tables -fno-ident

build/linux/cls-hatanaka.so: $(HATANAKA_SRCS) cls-hatanaka/rnx_ctx.h cls-hatanaka/hatanaka.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux
	$(CC_LIN) -shared -fPIC $(HATANAKA_FLAGS) $(CLS_INC) -Icls-hatanaka $(HATANAKA_SRCS) \
	  -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--build-id=none -Wl,--version-script=cls-hatanaka/hatanaka.map -s -o $@

MCM_SRCS  = cls-mcm/cls-mcm.cpp cls-mcm/mcm/Memory.cpp
MCM_HDRS  = $(wildcard cls-mcm/*.hpp) $(wildcard cls-mcm/mcm/*.hpp) cls-mcm/mcm1_rules.h
MCM_FLAGS = -std=c++17 -O3 -DNDEBUG -fno-rtti -fvisibility=hidden -ffunction-sections -fdata-sections -fwrapv -fno-strict-aliasing -fsigned-char -Wall -Wextra

build/linux/cls-mcm.so: $(MCM_SRCS) $(MCM_HDRS) cls-mcm/mcm.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux
	$(CXX_LIN) -shared -fPIC $(MCM_FLAGS) $(CLS_INC) -Icls-mcm $(MCM_SRCS) \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-mcm/mcm.map -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--as-needed -Wl,-soname,cls-mcm.so -s -o $@

# cls-lz6: YadeWira/lz6 v2.5.0 library only (MIT + BSD-2-Clause; zero GPL programs/ files).
# CRITICAL: entropy/*.c MUST stay at -O2 (seq codec miscompiles under -O3).
LZ6_DIR      = third_party/lz6
LZ6_CORE_SRC = $(LZ6_DIR)/lz6.c $(LZ6_DIR)/lz6hc.c $(LZ6_DIR)/lz6frame.c $(LZ6_DIR)/xxhash.c
LZ6_HC2_SRC  = $(LZ6_DIR)/hc2/lz6hc2_dec.c $(LZ6_DIR)/hc2/lz6hc2_enc.c $(LZ6_DIR)/hc2/lz6hc2_fast.c \
               $(LZ6_DIR)/hc2/lz6hc2_dfast.c $(LZ6_DIR)/hc2/lz6hc2_mid.c $(LZ6_DIR)/hc2/lz6hc2_opt.c
LZ6_SEQ_SRC  = $(LZ6_DIR)/entropy/lz6fse.c $(LZ6_DIR)/entropy/lz6seq.c $(LZ6_DIR)/entropy/lz6huf.c
LZ6_DEPS     = cls-lz6/cls_lz6.c $(LZ6_CORE_SRC) $(LZ6_HC2_SRC) $(LZ6_SEQ_SRC) \
               $(wildcard $(LZ6_DIR)/*.h $(LZ6_DIR)/hc2/*.h $(LZ6_DIR)/entropy/*.h) ../src/Compression/_CLS/cls.h
LZ6_DEFS     = -DXXH_NAMESPACE=LZ6_ $(CLS_INC) -I$(LZ6_DIR)
LZ6_VFLAGS   = -fno-strict-aliasing -fno-omit-frame-pointer
LZ6_PFLAGS   = -O2 -Wall -Wextra -Wshadow -pedantic

build/linux/cls-lz6.so: $(LZ6_DEPS) cls-lz6/lz6.map
	@mkdir -p build/linux build/linux/obj_lz6
	@for f in $(LZ6_CORE_SRC) $(LZ6_HC2_SRC); do \
	  $(CC_LIN) -std=c99 -fPIC -fvisibility=hidden $(LZ6_DEFS) $(LZ6_VFLAGS) -O3 -c $$f -o build/linux/obj_lz6/`basename $$f .c`.o || exit 1; \
	done
	@for f in $(LZ6_SEQ_SRC); do \
	  $(CC_LIN) -std=c99 -fPIC -fvisibility=hidden $(LZ6_DEFS) $(LZ6_VFLAGS) -O2 -c $$f -o build/linux/obj_lz6/`basename $$f .c`.o || exit 1; \
	done
	$(CC_LIN) -std=c99 -fPIC -fvisibility=hidden $(LZ6_DEFS) $(LZ6_PFLAGS) -c cls-lz6/cls_lz6.c -o build/linux/obj_lz6/cls_lz6.o
	$(CC_LIN) -shared build/linux/obj_lz6/*.o -Wl,--version-script=cls-lz6/lz6.map -Wl,-z,noexecstack -Wl,-z,relro,-z,now -s -lm -o $@

# cls-zxc: hellobertrand/zxc v1.1.0 ("Helium", library only, BSD-3-Clause + rapidhash MIT).
# Runtime SIMD dispatch: baseline SSE2 + AVX2 + AVX-512 on x86_64/Win64; baseline NEON on ARM64.
ZXC_DIR       = third_party/zxc
ZXC_INC       = -I$(ZXC_DIR)/include -I$(ZXC_DIR)/src/lib -I$(ZXC_DIR)/src/lib/vendors -Icls-zxc
ZXC_CORE_SRCS = zxc_common zxc_pivco_tables zxc_dict zxc_driver zxc_dispatch zxc_pstream zxc_seekable
ZXC_VAR_SRCS  = compress decompress huffman
ZXC_WRAP_DEPS = cls-zxc/cls_zxc.c cls-zxc/zxc1_format.h cls-zxc/zxc1_opts.c cls-zxc/zxc1_container.c cls_crc32.h
ZXC_DEPS      = $(ZXC_WRAP_DEPS) cls-zxc/zxc.map ../src/Compression/_CLS/cls.h \
                $(wildcard $(ZXC_DIR)/include/*.h $(ZXC_DIR)/src/lib/*.c $(ZXC_DIR)/src/lib/*.h $(ZXC_DIR)/src/lib/vendors/*.h)
ZXC_COMMON    = -std=c17 -O3 -DNDEBUG -DZXC_STATIC_DEFINE -fvisibility=hidden -ffunction-sections -fdata-sections -Wall -Wextra -Wshadow $(CLS_INC) $(ZXC_INC)
ZXC_LIN_DEFS  = -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -D_FILE_OFFSET_BITS=64 -D_LARGEFILE_SOURCE
ZXC_WIN_DEFS  = -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 -D_GNU_SOURCE
ZXC_AVX2      = -mavx2 -mbmi -mbmi2 -mlzcnt
ZXC_AVX512    = -mavx512f -mavx512bw -mavx512vl -mavx512vbmi -mavx512vbmi2 -mbmi -mbmi2 -mlzcnt

build/linux/cls-zxc.so: $(ZXC_DEPS)
	@mkdir -p build/linux build/linux/obj_zxc
	@rm -f build/linux/obj_zxc/*.o
	@for f in $(ZXC_CORE_SRCS); do \
	  $(CC_LIN) $(ZXC_COMMON) $(ZXC_LIN_DEFS) -fPIC -c $(ZXC_DIR)/src/lib/$$f.c -o build/linux/obj_zxc/core_$$f.o || exit 1; \
	done
	@for f in $(ZXC_VAR_SRCS); do \
	  $(CC_LIN) $(ZXC_COMMON) $(ZXC_LIN_DEFS) -fPIC -DZXC_FUNCTION_SUFFIX=_default -c $(ZXC_DIR)/src/lib/zxc_$$f.c -o build/linux/obj_zxc/def_$$f.o || exit 1; \
	  $(CC_LIN) $(ZXC_COMMON) $(ZXC_LIN_DEFS) -fPIC -DZXC_FUNCTION_SUFFIX=_avx2 $(ZXC_AVX2) -c $(ZXC_DIR)/src/lib/zxc_$$f.c -o build/linux/obj_zxc/avx2_$$f.o || exit 1; \
	  $(CC_LIN) $(ZXC_COMMON) $(ZXC_LIN_DEFS) -fPIC -DZXC_FUNCTION_SUFFIX=_avx512 $(ZXC_AVX512) -c $(ZXC_DIR)/src/lib/zxc_$$f.c -o build/linux/obj_zxc/avx512_$$f.o || exit 1; \
	done
	$(CC_LIN) $(ZXC_COMMON) $(ZXC_LIN_DEFS) -fPIC -c cls-zxc/cls_zxc.c -o build/linux/obj_zxc/cls_zxc.o
	$(CC_LIN) -shared build/linux/obj_zxc/*.o -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-zxc/zxc.map -s -o $@

NEST_INC  = -Ithird_party/xtool/preflate \
            -Ithird_party/precomp/contrib/brunsli/c/include \
            -Ithird_party/precomp/contrib/brunsli/c/common \
            -Ithird_party/precomp/contrib/brunsli/c/dec \
            -Ithird_party/precomp/contrib/brunsli/c/enc \
            $(BROTLI_INC) $(ZSTD_INC)
NEST_DEPS = cls-nest/cls-nest.cpp cls-nest/nest_common.hpp cls-nest/nest_deflate.hpp \
            cls-nest/nest_brunsli.hpp cls-nest/nest_filters.hpp \
            cls-nest/nest_encode.hpp cls-nest/nest_decode.hpp \
            cls-nest/nest.map ../src/Compression/_CLS/cls.h

build/linux/cls-decalpha.so: cls-decalpha/cls-decalpha.c cls-decalpha/decalpha.map ../src/Compression/_CLS/cls.h
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-decalpha/cls-decalpha.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-decalpha/decalpha.map -o $@

build/linux/cls-dispack.so: cls-dispack/cls-dispack.c cls_crc32.h cls-exports.map ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-dispack/cls-dispack.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

# cls-misa77: welcome-to-the-sunny-side/misa77 v0.9.1 (commit 5769bd9b, MIT).
# Strict link order on x86-64: target_sse2.o MUST precede target_avx2.o (no LTO)
# so shared inline helpers stay baseline x86-64 (no SIGILL on non-AVX2 CPUs).
MISA77_DIR      = third_party/misa77
MISA77_INC      = -I$(MISA77_DIR)/include -I$(MISA77_DIR)/src
MISA77_CXXFLAGS = -O3 -std=c++20 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter -fvisibility=hidden -fvisibility-inlines-hidden
MISA77_X64_ASM  = $(MISA77_DIR)/src/decompressor_zoo/light_safe_kernels/x86_64_sse2.S \
                  $(MISA77_DIR)/src/decompressor_zoo/light_safe_kernels/x86_64_avx2.S \
                  $(MISA77_DIR)/src/decompressor_zoo/heavy_safe_kernels/x86_64_sse2.S \
                  $(MISA77_DIR)/src/decompressor_zoo/heavy_safe_kernels/x86_64_avx2.S \
                  $(MISA77_DIR)/src/decompressor_zoo/entropy_safe_kernels/x86_64_sse2.S \
                  $(MISA77_DIR)/src/decompressor_zoo/entropy_safe_kernels/x86_64_avx2.S
MISA77_ARM_ASM  = $(MISA77_DIR)/src/decompressor_zoo/light_safe_kernels/aarch64_neon.S \
                  $(MISA77_DIR)/src/decompressor_zoo/heavy_safe_kernels/aarch64_neon.S \
                  $(MISA77_DIR)/src/decompressor_zoo/entropy_safe_kernels/aarch64_neon.S
MISA77_DEPS     = cls-misa77/cls-misa77.c cls_crc32.h cls-exports.map ../src/Compression/_CLS/cls.h \
                  $(wildcard $(MISA77_DIR)/include/misa77/*.h) \
                  $(wildcard $(MISA77_DIR)/src/*.h) $(wildcard $(MISA77_DIR)/src/*.cpp) \
                  $(wildcard $(MISA77_DIR)/src/*/*.h) $(wildcard $(MISA77_DIR)/src/*/*.cpp) \
                  $(wildcard $(MISA77_DIR)/src/decompressor_zoo/*/*.h) \
                  $(wildcard $(MISA77_DIR)/src/decompressor_zoo/*/*.inc) \
                  $(wildcard $(MISA77_DIR)/src/decompressor_zoo/*/*.S)

build/linux/cls-misa77.so: $(MISA77_DEPS)
	@mkdir -p build/linux build/linux/obj_misa77
	@rm -f build/linux/obj_misa77/*.o
ifneq ($(filter x86_64% i%86%,$(LIN_ARCH)),)
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=x86-64 -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_sse2.cpp -o build/linux/obj_misa77/target_sse2.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=x86-64 -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_portable.cpp -o build/linux/obj_misa77/target_portable.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=x86-64 -mavx2 -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_avx2.cpp -o build/linux/obj_misa77/target_avx2.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=x86-64 -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/compress.cpp -o build/linux/obj_misa77/compress.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=x86-64 -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/decompress.cpp -o build/linux/obj_misa77/decompress.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=x86-64 -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/misa77_c.cpp -o build/linux/obj_misa77/misa77_c.o
	@i=0; for s in $(MISA77_X64_ASM); do \
	  $(CC_LIN) -fPIC -c $$s -o build/linux/obj_misa77/asm_$$i.o || exit 1; \
	  i=$$((i+1)); \
	done
	$(CC_LIN) $(LIN_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I$(MISA77_DIR)/include -c cls-misa77/cls-misa77.c -o build/linux/obj_misa77/cls_misa77.o
	$(CXX_LIN) -shared build/linux/obj_misa77/target_sse2.o build/linux/obj_misa77/target_portable.o build/linux/obj_misa77/target_avx2.o \
	  build/linux/obj_misa77/compress.o build/linux/obj_misa77/decompress.o build/linux/obj_misa77/misa77_c.o \
	  build/linux/obj_misa77/asm_*.o build/linux/obj_misa77/cls_misa77.o \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -s -o $@
else
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_neon.cpp -o build/linux/obj_misa77/target_neon.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_portable.cpp -o build/linux/obj_misa77/target_portable.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/compress.cpp -o build/linux/obj_misa77/compress.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/decompress.cpp -o build/linux/obj_misa77/decompress.o
	$(CXX_LIN) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/misa77_c.cpp -o build/linux/obj_misa77/misa77_c.o
	@i=0; for s in $(MISA77_ARM_ASM); do \
	  $(CC_LIN) -fPIC -c $$s -o build/linux/obj_misa77/asm_$$i.o || exit 1; \
	  i=$$((i+1)); \
	done
	$(CC_LIN) $(LIN_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I$(MISA77_DIR)/include -c cls-misa77/cls-misa77.c -o build/linux/obj_misa77/cls_misa77.o
	$(CXX_LIN) -shared build/linux/obj_misa77/target_neon.o build/linux/obj_misa77/target_portable.o \
	  build/linux/obj_misa77/compress.o build/linux/obj_misa77/decompress.o build/linux/obj_misa77/misa77_c.o \
	  build/linux/obj_misa77/asm_*.o build/linux/obj_misa77/cls_misa77.o \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -s -o $@
endif

# cls-wlz4: WLZ4 from icodywu/WZIP v1.3.0 (commit 51865d5, BSD-2-Clause). Pure C, zero deps.
# cls-rz: Razor RZ 1.03.7 pure C11 reimplementation from seb3773/RZ-c.
RZ_DIR          = third_party/rz
RZ_INC          = -I$(RZ_DIR)
RZ_LIB_SRCS     = $(wildcard $(RZ_DIR)/*.c)
RZ_LIN_OBJS     = $(patsubst $(RZ_DIR)/%.c,build/linux/obj_rz/%.o,$(RZ_LIB_SRCS))
RZ_WIN64_OBJS   = $(patsubst $(RZ_DIR)/%.c,build/win64/obj_rz/%.o,$(RZ_LIB_SRCS))
RZ_ARM64_OBJS   = $(patsubst $(RZ_DIR)/%.c,build/linux-arm64/obj_rz/%.o,$(RZ_LIB_SRCS))
RZ_HEADERS      = $(wildcard $(RZ_DIR)/*.h)

build/linux/obj_rz/%.o: $(RZ_DIR)/%.c $(RZ_HEADERS)
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c11 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DNDEBUG $(RZ_INC) $< -o $@

build/linux/cls-rz.so: cls-rz/cls-rz.c $(RZ_LIN_OBJS) cls-exports.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux
	$(CC_LIN) -shared -std=c11 $(LIN_CFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(RZ_INC) cls-rz/cls-rz.c $(RZ_LIN_OBJS) \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

# cls-nintendo: pure C11 bit-exact Yaz0/Yay0/MIO0 (+ explicit fmt=lz10|lz11) precompressor.
NINTENDO_SRCS = cls-nintendo/cls-nintendo.c cls-nintendo/nintendo_codec.c
NINTENDO_DEPS = $(NINTENDO_SRCS) cls-nintendo/nintendo_codec.h cls_crc32.h cls-exports.map ../src/Compression/_CLS/cls.h

build/linux/cls-nintendo.so: $(NINTENDO_DEPS)
	@mkdir -p build/linux
	$(CC_LIN) -shared -std=c11 $(LIN_CFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I. -Icls-nintendo $(NINTENDO_SRCS) \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

# cls-sqx: SQX (Squeez) v1.1/v2.0 pure ANSI C99 reimplementation from seb3773/Squeez-c.
SQX_DIR        = third_party/sqx
SQX_INC        = -I$(SQX_DIR)
SQX_LIB_SRCS   = $(wildcard $(SQX_DIR)/*.c)
SQX_LIN_OBJS   = $(patsubst $(SQX_DIR)/%.c,build/linux/obj_sqx/%.o,$(SQX_LIB_SRCS))
SQX_WIN64_OBJS = $(patsubst $(SQX_DIR)/%.c,build/win64/obj_sqx/%.o,$(SQX_LIB_SRCS))
SQX_ARM64_OBJS = $(patsubst $(SQX_DIR)/%.c,build/linux-arm64/obj_sqx/%.o,$(SQX_LIB_SRCS))
SQX_HEADERS    = $(wildcard $(SQX_DIR)/*.h)

build/linux/obj_sqx/%.o: $(SQX_DIR)/%.c $(SQX_HEADERS)
	@mkdir -p $(dir $@)
	$(CC_LIN) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DNDEBUG $(SQX_INC) $< -o $@

build/linux/cls-sqx.so: cls-sqx/cls-sqx.c $(SQX_LIN_OBJS) cls_crc32.h cls-exports.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux
	$(CC_LIN) -shared -std=c99 $(LIN_CFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I. $(SQX_INC) cls-sqx/cls-sqx.c $(SQX_LIN_OBJS) \
	  -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

WLZ4_DIR        = third_party/wlz4
WLZ4_DEPS       = cls-wlz4/cls-wlz4.c $(WLZ4_DIR)/WLZ4.c $(WLZ4_DIR)/WLZ4.h $(WLZ4_DIR)/Memry.h cls_crc32.h cls-exports.map ../src/Compression/_CLS/cls.h

build/linux/cls-wlz4.so: $(WLZ4_DEPS)
	@mkdir -p build/linux build/linux/obj_wlz4
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DNDEBUG -I$(WLZ4_DIR) $(WLZ4_DIR)/WLZ4.c -o build/linux/obj_wlz4/WLZ4.o
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I$(WLZ4_DIR) cls-wlz4/cls-wlz4.c build/linux/obj_wlz4/WLZ4.o \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux/cls-flac.so: cls-flac/cls-flac.c cls-flac/flac.map cls_crc32.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I. cls-flac/cls-flac.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-flac/flac.map -o $@

build/linux/cls-zipnn.so: cls-zipnn/cls-zipnn.c cls-zipnn/zipnn.map cls_crc32.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux
	$(CC_LIN) -shared $(LIN_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I. cls-zipnn/cls-zipnn.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-zipnn/zipnn.map -o $@

build/linux/cls-nest.so: $(NEST_DEPS) $(CSO_PF_LIN_OBJS) $(BRUNSLI_LIN_OBJS) $(BROTLI_LIN_OBJS) build/linux/obj_xtool/zstd/zstd.o
	$(CXX_LIN) -shared $(LIN_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -fsigned-char -DBRUNSLI_DISABLE_LOG -ffunction-sections -fdata-sections $(XTOOL_PCH) $(CLS_INC) $(NEST_INC) cls-nest/cls-nest.cpp \
	  $(CSO_PF_LIN_OBJS) $(BRUNSLI_LIN_OBJS) $(BROTLI_LIN_OBJS) build/linux/obj_xtool/zstd/zstd.o -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-nest/nest.map -o $@

build/win64/cls-lz4.dll: $(LZ4_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64/obj_lz4
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LZ4_INC) third_party/lz4/lz4.c -o build/win64/obj_lz4/lz4.o
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LZ4_INC) third_party/lz4/lz4hc.c -o build/win64/obj_lz4/lz4hc.o
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LZ4_INC) third_party/lz4/lz4frame.c -o build/win64/obj_lz4/lz4frame.o
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LZ4_INC) third_party/lz4/xxhash.c -o build/win64/obj_lz4/xxhash.o
	$(CC_WIN64) -shared $(WIN64_CFLAGS) $(CLS_INC) $(LZ4_INC) cls-lz4/cls-lz4.c \
	  build/win64/obj_lz4/*.o -static-libgcc -Wl,--gc-sections -o $@

build/win64/cls-zstd.dll: $(ZSTD_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64/obj_zstd
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(ZSTD_STRIP_WIN64) -DZSTD_MULTITHREAD $(ZSTD_INC) third_party/zstd/zstd.c -o build/win64/obj_zstd/zstd.o
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -ffunction-sections -DZSTD_MULTITHREAD $(CLS_INC) $(ZSTD_INC) cls-zstd/cls-zstd.c \
	  build/win64/obj_zstd/zstd.o -static-libgcc -Wl,--gc-sections -o $@

build/win64/cls-zpaq.dll: $(ZPAQ_SRCS) third_party/zpaq/libzpaq.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64/obj_zpaq
	$(CXX_WIN64) -c $(LIB_FLAGS_O3_CPP) $(ZPAQ_INC) third_party/zpaq/libzpaq.cpp -o build/win64/obj_zpaq/libzpaq.o
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) $(CLS_INC) $(ZPAQ_INC) cls-zpaq/cls-zpaq.cpp \
	  build/win64/obj_zpaq/libzpaq.o -ladvapi32 -static-libgcc -static-libstdc++ -Wl,--gc-sections -o $@

build/win64/obj_brotli/%.o: third_party/brotli/c/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -ffunction-sections $(BROTLI_LZ0_DEF) $(BROTLI_INC) $< -o $@

build/win64/cls-brotli.dll: cls-brotli/cls-brotli.c $(BROTLI_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) $(CLS_INC) $(BROTLI_INC) cls-brotli/cls-brotli.c \
	  $(BROTLI_WIN64_OBJS) -static-libgcc -Wl,--gc-sections -o $@

build/win64/cls-bzip3.dll: $(BZIP3_SRCS) third_party/bzip3/include/libbz3.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64/obj_bzip3
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -DVERSION=\"1.5.5\" $(BZIP3_INC) third_party/bzip3/src/libbz3.c -o build/win64/obj_bzip3/libbz3.o
	$(CC_WIN64) -shared $(WIN64_CFLAGS) $(CLS_INC) $(BZIP3_INC) cls-bzip3/cls-bzip3.c \
	  build/win64/obj_bzip3/libbz3.o -static-libgcc -Wl,--gc-sections -o $@

build/win64/obj_lizard/%.o: third_party/lizard/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LIZARD_INC) $< -o $@

build/win64/cls-lizard.dll: cls-lizard/cls-lizard.c $(LIZARD_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) $(CLS_INC) $(LIZARD_INC) cls-lizard/cls-lizard.c \
	  $(LIZARD_WIN64_OBJS) -static-libgcc -Wl,--gc-sections -o $@

build/win64/cls-lzav.dll: cls-lzav/cls-lzav.c third_party/lzav/lzav.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64
	$(CC_WIN64) -shared $(WIN64_CFLAGS) $(CLS_INC) $(LZAV_INC) cls-lzav/cls-lzav.c \
	  -static-libgcc -Wl,--gc-sections -o $@

build/win64/cls-bcm.dll: cls-bcm/cls-bcm.cpp third_party/bcm/libsais.c third_party/bcm/libsais.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64/obj_bcm
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(BCM_INC) third_party/bcm/libsais.c -o build/win64/obj_bcm/libsais.o
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) $(CLS_INC) $(BCM_INC) cls-bcm/cls-bcm.cpp \
	  build/win64/obj_bcm/libsais.o -static-libgcc -static-libstdc++ -Wl,--gc-sections -o $@

build/win64/cls-bitshuffle.dll: $(BSHUF_SRCS) third_party/bitshuffle/bitshuffle_core.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64/obj_bshuf
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(BSHUF_INC) third_party/bitshuffle/bitshuffle_core.c -o build/win64/obj_bshuf/bitshuffle_core.o
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(BSHUF_INC) third_party/bitshuffle/iochain.c -o build/win64/obj_bshuf/iochain.o
	$(CC_WIN64) -shared $(WIN64_CFLAGS) $(CLS_INC) $(BSHUF_INC) cls-bitshuffle/cls-bitshuffle.c \
	  build/win64/obj_bshuf/*.o -static-libgcc -Wl,--gc-sections -o $@

build/win64/obj_reflate/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/win64/obj_reflate/ldef/%.o: third_party/libdeflate/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) '-DLIBDEFLATE_EXPORT_SYM=' '-DLIBDEFLATEAPI=' $(LDEF_INC) $< -o $@

build/win64/cls-reflate.dll: cls-reflate/cls-reflate.cpp $(ZLIB_WIN64_OBJS) $(LDEF_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -DZ_SOLO $(CLS_INC) $(ZLIB_INC) $(LDEF_INC) cls-reflate/cls-reflate.cpp \
	  $(ZLIB_WIN64_OBJS) $(LDEF_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -o $@

build/win64/obj_uharc/%.o: third_party/uharc/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -ffunction-sections $(UHARC_INC) $< -o $@

build/win64/cls-uharc.dll: cls-uharc/cls-uharc.c $(UHARC_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared -std=c99 $(WIN64_CFLAGS) $(CLS_INC) $(UHARC_INC) cls-uharc/cls-uharc.c \
	  $(UHARC_WIN64_OBJS) -static-libgcc -lm -Wl,--gc-sections -o $@

build/win64/obj_base64/arch/ssse3/codec.o: third_party/base64/lib/arch/ssse3/codec.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DBASE64_STATIC_DEFINE -mssse3 $(BASE64_INC) $< -o $@

build/win64/obj_base64/arch/sse41/codec.o: third_party/base64/lib/arch/sse41/codec.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DBASE64_STATIC_DEFINE -msse4.1 $(BASE64_INC) $< -o $@

build/win64/obj_base64/arch/sse42/codec.o: third_party/base64/lib/arch/sse42/codec.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DBASE64_STATIC_DEFINE -msse4.2 $(BASE64_INC) $< -o $@

build/win64/obj_base64/arch/avx/codec.o: third_party/base64/lib/arch/avx/codec.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DBASE64_STATIC_DEFINE -mavx $(BASE64_INC) $< -o $@

build/win64/obj_base64/arch/avx2/codec.o: third_party/base64/lib/arch/avx2/codec.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DBASE64_STATIC_DEFINE -mavx2 $(BASE64_INC) $< -o $@

build/win64/obj_base64/arch/avx512/codec.o: third_party/base64/lib/arch/avx512/codec.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DBASE64_STATIC_DEFINE -mavx512vl -mavx512vbmi $(BASE64_INC) $< -o $@

build/win64/obj_base64/%.o: third_party/base64/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DBASE64_STATIC_DEFINE $(BASE64_INC) $< -o $@

build/win64/cls-base64.dll: cls-base64/cls-base64.cpp $(BASE64_WIN64_OBJS) third_party/base64/include/libbase64.h ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -DBASE64_STATIC_DEFINE $(CLS_INC) $(BASE64_INC) cls-base64/cls-base64.cpp \
	  $(BASE64_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -o $@

build/win64/obj_wavpack/%.o: third_party/wavpack/src/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(WAVPACK_COMMON_DEF) -DOPT_ASM_X64 $(WAVPACK_INC) $< -o $@

build/win64/obj_wavpack/%.o: third_party/wavpack/src/%.S
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -DOPT_ASM_X64 $(WAVPACK_INC) $< -o $@

build/win64/cls-wavpack.dll: cls-wavpack/cls-wavpack.cpp $(WAVPACK_WIN64_OBJS) third_party/wavpack/include/wavpack.h ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) $(CLS_INC) $(WAVPACK_INC) cls-wavpack/cls-wavpack.cpp \
	  $(WAVPACK_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -o $@

build/win64/obj_kanzi/%.o: third_party/kanzi/src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(LIB_FLAGS_O3_CPP) $(KANZI_CXXFLAGS) -ffunction-sections $(KANZI_INC) $< -o $@

build/win64/cls-kanzi.dll: cls-kanzi/cls-kanzi.cpp $(KANZI_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) $(KANZI_CXXFLAGS) -ffunction-sections $(CLS_INC) $(KANZI_INC) cls-kanzi/cls-kanzi.cpp \
	  $(KANZI_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_nanozip/%.o: third_party/nanozip/src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -fdata-sections,$(NANOZIP_OBJ_CXXFLAGS)) $(NANOZIP_INC) $< -o $@

build/win64/cls-nanozip.dll: cls-nanozip/cls-nanozip.cpp $(NANOZIP_WIN64_OBJS) third_party/nanozip/include/nz_cls_codec.h ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -ffunction-sections -DNDEBUG $(CLS_INC) $(NANOZIP_INC) cls-nanozip/cls-nanozip.cpp \
	  $(NANOZIP_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_precomp/mem_file.o: third_party/precomp/mem_file.cpp third_party/precomp/mem_file.h
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -fdata-sections,$(PRECOMP_OURS_CXX)) $(PRECOMP_INC) $< -o $@

build/win64/obj_precomp/%.o: third_party/precomp/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(filter-out -fdata-sections,$(PRECOMP_LIB_C)) $(PRECOMP_INC) $< -o $@

build/win64/obj_precomp/%.o: third_party/precomp/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -fdata-sections,$(PRECOMP_LIB_CXX)) $(PRECOMP_INC) $< -o $@

build/win64/obj_precomp/%.o: third_party/precomp/%.cc
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -fdata-sections,$(PRECOMP_LIB_CXX)) $(PRECOMP_INC) $< -o $@

build/win64/cls-precomp.dll: cls-precomp/cls-precomp.cpp $(PRECOMP_WIN_OBJS) $(BROTLI_WIN64_OBJS) third_party/precomp/precomp_api.h ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(filter-out -fdata-sections,$(PRECOMP_OURS_CXX)) -s $(CLS_INC) $(PRECOMP_INC) cls-precomp/cls-precomp.cpp \
	  $(PRECOMP_WIN_OBJS) $(BROTLI_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_xtool/src/xtool_ini.o build/win64/obj_xtool/src/xtool_db.o build/win64/obj_xtool/src/xtool_parsers.o build/win64/obj_xtool/src/xtool_plugins.o: build/win64/obj_xtool/src/%.o: cls-xtool/%.cpp $(XTOOL_HEADERS) ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -fdata-sections,$(XTOOL_COLD_CXX)) -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 $(CLS_INC) $(XTOOL_INC) $< -o $@

build/win64/obj_xtool/src/%.o: cls-xtool/%.cpp $(XTOOL_HEADERS) ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -fdata-sections,$(XTOOL_OURS_CXX)) -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 $(CLS_INC) $(XTOOL_INC) $< -o $@

build/win64/obj_xtool/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(filter-out -fdata-sections,$(XTOOL_LIB_C)) -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/win64/obj_xtool/lz4/%.o: third_party/lz4/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(filter-out -fdata-sections,$(XTOOL_LIB_C)) $(LZ4_STRIP_WIN64) $(LZ4_INC) $< -o $@

build/win64/obj_xtool/zstd/%.o: third_party/zstd/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(filter-out -fdata-sections,$(XTOOL_LIB_C)) $(ZSTD_STRIP_WIN64) $(ZSTD_INC) $< -o $@

build/win64/obj_xtool/lzo/%.o: third_party/xtool/lzo/src/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(filter-out -fdata-sections,$(XTOOL_LIB_C)) -Ithird_party/xtool/lzo/include -Ithird_party/xtool/lzo/src $< -o $@

build/win64/obj_xtool/gdeflate/%.o: third_party/xtool/gdeflate/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(filter-out -fdata-sections,$(XTOOL_LIB_C)) -Ithird_party/xtool/gdeflate -Ithird_party/xtool/gdeflate/lib $< -o $@

build/win64/obj_xtool/preflate/%.o: third_party/xtool/preflate/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -fdata-sections,$(XTOOL_LIB_CXX)) -Ithird_party/xtool/preflate $< -o $@

build/win64/cls-xtool.dll: $(XTOOL_WIN64_OBJS)
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -shared -s $(XTOOL_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/xtool-dbgen.exe: cls-xtool/xtool_dbgen.cpp build/win64/obj_xtool/zlib/crc32.o
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -O3 -std=c++17 -Wall -Wextra -Wno-unused-parameter -DNDEBUG -s -DWINVER=0x0600 -D_WIN32_WINNT=0x0600 -ffunction-sections $(ZLIB_INC) cls-xtool/xtool_dbgen.cpp build/win64/obj_xtool/zlib/crc32.o -static-libgcc -static-libstdc++ -lshell32 -Wl,--gc-sections -o $@

build/win64/obj_zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -ffunction-sections -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/win64/cls-zlib.dll: cls-zlib/cls-zlib.c $(CLSZLIB_WIN64_OBJS) third_party/zlib/zlib.h ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -ffunction-sections -DZ_SOLO $(CLS_INC) $(ZLIB_INC) cls-zlib/cls-zlib.c \
	  $(CLSZLIB_WIN64_OBJS) -static-libgcc -Wl,--gc-sections -o $@

build/win64/obj_bsc/%.o: third_party/libbsc/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -ffunction-sections $(BSC_INC) $< -o $@

build/win64/obj_bsc/%.o: third_party/libbsc/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c -O3 -std=c++17 -w -DNDEBUG -ffunction-sections $(BSC_INC) $< -o $@

build/win64/cls-bsc.dll: cls-bsc/cls-bsc.cpp $(BSC_WIN64_OBJS) third_party/libbsc/libbsc.h third_party/libbsc/filters.h ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -ffunction-sections -DNDEBUG $(CLS_INC) $(BSC_INC) cls-bsc/cls-bsc.cpp \
	  $(BSC_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_lzma2/%.o: third_party/fast-lzma2/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -DNDEBUG -DLZMA2_DEC_OPT -ffunction-sections $(FL2_INC) $< -o $@

build/win64/obj_lzma2/lzma_dec_x86_64.o: third_party/fast-lzma2/lzma_dec_x86_64.S
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -DMS_x64_CALL=1 $< -o $@

build/win64/cls-lzma2.dll: cls-lzma2/cls-lzma2.c $(FL2_WIN64_OBJS) third_party/fast-lzma2/fast-lzma2.h ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -DNDEBUG -DLZMA2_DEC_OPT -ffunction-sections $(CLS_INC) $(FL2_INC) cls-lzma2/cls-lzma2.c \
	  $(FL2_WIN64_OBJS) -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_webp/src/dsp/%_sse41.o: third_party/libwebp/src/dsp/%_sse41.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -D_WIN32_WINNT=0x0601 $(WEBP_DEF) -msse4.1 -ffunction-sections $(WEBP_INC) $< -o $@

build/win64/obj_webp/src/dsp/%_avx2.o: third_party/libwebp/src/dsp/%_avx2.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -D_WIN32_WINNT=0x0601 $(WEBP_DEF) -mavx2 -ffunction-sections $(WEBP_INC) $< -o $@

build/win64/obj_webp/%.o: third_party/libwebp/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -D_WIN32_WINNT=0x0601 $(WEBP_DEF) $(WEBP_X86_SIMD_DEF) -ffunction-sections $(WEBP_INC) $< -o $@

build/win64/cls-webp.dll: cls-webp/cls-webp.c $(WEBP_WIN64_OBJS) third_party/libwebp/src/webp/encode.h third_party/libwebp/src/webp/decode.h ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -D_WIN32_WINNT=0x0601 $(WEBP_DEF) -ffunction-sections $(CLS_INC) $(WEBP_INC) cls-webp/cls-webp.c \
	  $(WEBP_WIN64_OBJS) -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_unpackmp2/%.o: third_party/unpackmp2/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -ffunction-sections $(UNPACKMP2_INC) $< -o $@

build/win64/cls-unpackmp2.dll: cls-unpackmp2/cls-unpackmp2.c $(UNPACKMP2_WIN64_OBJS) third_party/unpackmp2/um2_internal.h ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections $(CLS_INC) $(UNPACKMP2_INC) cls-unpackmp2/cls-unpackmp2.c \
	  $(UNPACKMP2_WIN64_OBJS) -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-dds.dll: cls-dds/cls-dds.c ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections $(CLS_INC) cls-dds/cls-dds.c \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-pcap.dll: cls-pcap/cls-pcap.c ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections $(CLS_INC) cls-pcap/cls-pcap.c \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_lzham/%.o: third_party/lzham/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(LIB_FLAGS_O3_CPP) -fno-strict-aliasing -DNDEBUG -ffunction-sections $(LZHAM_INC) $< -o $@

build/win64/cls-lzham.dll: cls-lzham/cls-lzham.cpp $(LZHAM_WIN64_OBJS) third_party/lzham/include/lzham.h ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -fno-strict-aliasing -DNDEBUG -ffunction-sections $(CLS_INC) $(LZHAM_INC) cls-lzham/cls-lzham.cpp \
	  $(LZHAM_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-ecm.dll: cls-ecm/cls-ecm.c ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections $(CLS_INC) cls-ecm/cls-ecm.c \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_brunsli/%.o: third_party/precomp/contrib/brunsli/c/%.cc
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -fdata-sections,$(BRUNSLI_LIB_FLAGS)) $(BRUNSLI_INC) $< -o $@

build/win64/cls-brunsli.dll: cls-brunsli/cls-brunsli.cpp $(BRUNSLI_WIN64_OBJS) $(BROTLI_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -Wno-sign-compare -fsigned-char -DBRUNSLI_DISABLE_LOG -DNDEBUG -ffunction-sections $(CLS_INC) $(BRUNSLI_INC) cls-brunsli/cls-brunsli.cpp \
	  $(BRUNSLI_WIN64_OBJS) $(BROTLI_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_balrogg/blr_inproc.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -ffunction-sections $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/blr_inproc_vorbis.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -ffunction-sections -DBLR_VORBIS_ONLY $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/blr_inproc_wwise.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -ffunction-sections -DBLR_VORBIS_ONLY -DBLR_WITH_OPUS $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/simd/cmmix_sse2.o: third_party/balrogg/src/coder/cmmix.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) -DBLR_CM_SSE2 -msse2 $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/simd/cmmix_avx2.o: third_party/balrogg/src/coder/cmmix.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/simd/acmmix_avx2.o: third_party/balrogg/src/coder/acmmix.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/simd/smpfast_avx2.o: third_party/balrogg/src/mod/smpfast.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/simd/smpls_avx2.o: third_party/balrogg/src/mod/smpls.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/simd/s16_avx2.o: third_party/balrogg/src/it/s16.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) -DBLR_CM_AVX2 -mavx2 $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/simd/crcx86.o: third_party/balrogg/src/sys/crcx86.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) -msse4.2 $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/simd/oggclmul.o: third_party/balrogg/src/fmt/oggclmul.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) -msse4.1 -mpclmul $(BALROGG_INC) $< -o $@

build/win64/obj_balrogg/%.o: third_party/balrogg/src/%.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(BALROGG_SHIM) $(BALROGG_INC) $< -o $@

build/win64/cls-balrogg.dll: cls-balrogg/cls-balrogg.cpp $(BALROGG_WIN64_OBJS) cls-balrogg/blr_inproc.h ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -DNDEBUG -ffunction-sections $(CLS_INC) $(BALROGG_INC) cls-balrogg/cls-balrogg.cpp \
	  $(BALROGG_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_wwise/%.o: cls-wwise/ww2ogg/%.cpp $(wildcard cls-wwise/ww2ogg/*.h)
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c $(filter-out -s -Wl%,$(patsubst -O3,-Os,$(WIN64_CXXFLAGS))) -std=c++17 -frtti -fexceptions -DNDEBUG -ffunction-sections -Wno-unused-function $(WWISE_INC) $< -o $@

build/win64/cls-wwise.dll: $(WWISE_SRC) $(WWISE_COLD_WIN64_OBJS) $(WAVPACK_WIN64_OBJS) $(BALROGG_WWISE_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -frtti -fexceptions -DNDEBUG -ffunction-sections -Wno-unused-function $(WWISE_INC) $(WWISE_HOT_SRC) \
	  $(WWISE_COLD_WIN64_OBJS) $(WAVPACK_WIN64_OBJS) $(BALROGG_WWISE_WIN64_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@


build/win64/obj_lzo/%.o: third_party/lzo/src/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -fno-strict-aliasing -DNDEBUG -ffunction-sections $(LZO_INC) $< -o $@

build/win64/cls-lzo.dll: cls-lzo/cls-lzo.c $(LZO_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections $(CLS_INC) $(LZO_INC) cls-lzo/cls-lzo.c \
	  $(LZO_WIN64_OBJS) -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-mp12.dll: $(MP12_DEPS)
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -fwrapv -fno-strict-aliasing -DNDEBUG -ffunction-sections $(CLS_INC) cls-mp12/cls-mp12.c \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-packpnm.dll: $(PACKPNM_DEPS)
	@mkdir -p build/win64/obj_packpnm
	$(CXX_WIN64) -c $(LIB_FLAGS_O3_CPP) -ffunction-sections -DBUILD_LIB -DNDEBUG $(PACKPNM_INC) third_party/packpnm/packpnm.cpp -o build/win64/obj_packpnm/packpnm.o
	$(CXX_WIN64) -c $(LIB_FLAGS_O3_CPP) -ffunction-sections -DBUILD_LIB -DNDEBUG $(PACKPNM_INC) third_party/packpnm/aricoder.cpp -o build/win64/obj_packpnm/aricoder.o
	$(CXX_WIN64) -c $(LIB_FLAGS_O3_CPP) -ffunction-sections -DBUILD_LIB -DNDEBUG $(PACKPNM_INC) third_party/packpnm/bitops.cpp -o build/win64/obj_packpnm/bitops.o
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -DNDEBUG -ffunction-sections $(CLS_INC) $(PACKPNM_INC) cls-packpnm/cls-packpnm.cpp \
	  build/win64/obj_packpnm/*.o -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-glza.dll: $(GLZA_DEPS)
	@mkdir -p build/win64/obj_glza
	@for f in GLZAcomp GLZAformat GLZAcompress GLZAencode GLZAdecode GLZAmodel; do \
	  $(CC_WIN64) -c -O3 -std=c11 -w -ffunction-sections -DNDEBUG $(GLZA_INC) third_party/glza/$$f.c -o build/win64/obj_glza/$$f.o || exit 1; \
	done
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c11 -DNDEBUG -ffunction-sections $(CLS_INC) $(GLZA_INC) cls-glza/cls-glza.c \
	  build/win64/obj_glza/*.o -Wl,-Bstatic -lpthread -Wl,-Bdynamic -static-libgcc -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-raw16.dll: $(CHARLS_DEPS)
	@mkdir -p build/win64/obj_raw16
	@for f in $(CHARLS_NAMES); do \
	  $(CXX_WIN64) -c -O3 -std=c++17 -fno-rtti -DCHARLS_STATIC -DNDEBUG -ffunction-sections -w $(CHARLS_INC) third_party/charls/src/$$f.cpp -o build/win64/obj_raw16/$$f.o || exit 1; \
	done
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -fno-rtti -DCHARLS_STATIC -DNDEBUG -ffunction-sections $(CLS_INC) $(CHARLS_INC) cls-raw16/cls-raw16.cpp \
	  build/win64/obj_raw16/*.o -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-cso.dll: cls-cso/cls-cso.cpp $(CSO_PF_WIN_OBJS) build/win64/cls-lz4.dll ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections $(XTOOL_PCH) $(CLS_INC) $(CSO_INC) cls-cso/cls-cso.cpp \
	  $(CSO_PF_WIN_OBJS) build/win64/obj_lz4/lz4.o build/win64/obj_lz4/lz4hc.o -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_ktx2/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -O3 -DNDEBUG -fvisibility=hidden $(ZLIB_TURBO_OPT_OFF) -Icls-ktx2 $(ZLIB_INC) $< -o $@

build/win64/obj_ktx2/miniz/%.o: cls-ktx2/miniz/%.c
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -O3 -DNDEBUG -fvisibility=hidden $(KTX2_MINIZ_FLAGS) -Icls-ktx2/miniz $< -o $@

build/win64/cls-ktx2.dll: cls-ktx2/cls-ktx2.cpp $(KTX2_WIN_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections $(KTX2_INC) cls-ktx2/cls-ktx2.cpp \
	  $(KTX2_WIN_OBJS) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_mesh/%.o: cls-mesh/%.cpp $(MESH_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX_WIN64) -c -O3 -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections $(MESH_INC) $< -o $@

build/win64/obj_mesh/lzma_fastenc.o: $(MESH_FASTENC_SRC) $(MESH_FASTENC_HDRS)
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -O3 -std=gnu11 -DNDEBUG -fvisibility=hidden -ffunction-sections -I../src/Compression/LZMA2/sdk25 $< -o $@

build/win64/cls-mesh.dll: cls-mesh/mesh.map $(MESH_WIN_OBJS) $(MESH_WIN_FASTENC) ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections \
	  $(MESH_WIN_OBJS) $(MESH_WIN_FASTENC) -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-minecraftw.dll: cls-minecraftw/cls-minecraftw.cpp $(CSO_PF_WIN_OBJS) build/win64/cls-lz4.dll ../src/Compression/_CLS/cls.h
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections $(XTOOL_PCH) $(CLS_INC) $(CSO_INC) cls-minecraftw/cls-minecraftw.cpp \
	  $(CSO_PF_WIN_OBJS) build/win64/obj_lz4/lz4.o -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-balz.dll: cls-balz/cls-balz.cpp ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections $(CLS_INC) cls-balz/cls-balz.cpp \
	  -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-hatanaka.dll: $(HATANAKA_SRCS) cls-hatanaka/rnx_ctx.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64
	$(CC_WIN64) -shared $(HATANAKA_FLAGS) $(CLS_INC) -Icls-hatanaka $(HATANAKA_SRCS) \
	  -static-libgcc -lssp -s -o $@

build/win64/cls-mcm.dll: $(MCM_SRCS) $(MCM_HDRS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64
	$(CXX_WIN64) -shared $(MCM_FLAGS) $(CLS_INC) -Icls-mcm $(MCM_SRCS) \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -static-libgcc -static-libstdc++ -s -o $@

build/win64/cls-lz6.dll: $(LZ6_DEPS)
	@mkdir -p build/win64 build/win64/obj_lz6
	@for f in $(LZ6_CORE_SRC) $(LZ6_HC2_SRC); do \
	  $(CC_WIN64) -std=gnu99 -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 $(LZ6_DEFS) $(LZ6_VFLAGS) -O3 -c $$f -o build/win64/obj_lz6/`basename $$f .c`.o || exit 1; \
	done
	@for f in $(LZ6_SEQ_SRC); do \
	  $(CC_WIN64) -std=gnu99 -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 $(LZ6_DEFS) $(LZ6_VFLAGS) -O2 -c $$f -o build/win64/obj_lz6/`basename $$f .c`.o || exit 1; \
	done
	$(CC_WIN64) -std=gnu99 -D_WIN32_WINNT=0x0601 -DWINVER=0x0601 $(LZ6_DEFS) $(LZ6_PFLAGS) -c cls-lz6/cls_lz6.c -o build/win64/obj_lz6/cls_lz6.o
	$(CC_WIN64) -shared build/win64/obj_lz6/*.o -static-libgcc -s -lm -Wl,--exclude-all-symbols -o $@

build/win64/cls-zxc.dll: $(ZXC_DEPS)
	@mkdir -p build/win64 build/win64/obj_zxc
	@rm -f build/win64/obj_zxc/*.o
	@for f in $(ZXC_CORE_SRCS); do \
	  $(CC_WIN64) $(ZXC_COMMON) $(ZXC_WIN_DEFS) -Wa,-muse-unaligned-vector-move -c $(ZXC_DIR)/src/lib/$$f.c -o build/win64/obj_zxc/core_$$f.o || exit 1; \
	done
	@for f in $(ZXC_VAR_SRCS); do \
	  $(CC_WIN64) $(ZXC_COMMON) $(ZXC_WIN_DEFS) -Wa,-muse-unaligned-vector-move -DZXC_FUNCTION_SUFFIX=_default -c $(ZXC_DIR)/src/lib/zxc_$$f.c -o build/win64/obj_zxc/def_$$f.o || exit 1; \
	  $(CC_WIN64) $(ZXC_COMMON) $(ZXC_WIN_DEFS) -Wa,-muse-unaligned-vector-move -DZXC_FUNCTION_SUFFIX=_avx2 $(ZXC_AVX2) -c $(ZXC_DIR)/src/lib/zxc_$$f.c -o build/win64/obj_zxc/avx2_$$f.o || exit 1; \
	  $(CC_WIN64) $(ZXC_COMMON) $(ZXC_WIN_DEFS) -Wa,-muse-unaligned-vector-move -DZXC_FUNCTION_SUFFIX=_avx512 $(ZXC_AVX512) -c $(ZXC_DIR)/src/lib/zxc_$$f.c -o build/win64/obj_zxc/avx512_$$f.o || exit 1; \
	done
	$(CC_WIN64) $(ZXC_COMMON) $(ZXC_WIN_DEFS) -Wa,-muse-unaligned-vector-move -c cls-zxc/cls_zxc.c -o build/win64/obj_zxc/cls_zxc.o
	$(CC_WIN64) -shared build/win64/obj_zxc/*.o -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--exclude-all-symbols -s -o $@

build/win64/cls-nest.dll: $(NEST_DEPS) $(CSO_PF_WIN_OBJS) $(BRUNSLI_WIN64_OBJS) $(BROTLI_WIN64_OBJS) build/win64/obj_xtool/zstd/zstd.o
	$(CXX_WIN64) -shared $(WIN64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -fsigned-char -DBRUNSLI_DISABLE_LOG -ffunction-sections $(XTOOL_PCH) $(CLS_INC) $(NEST_INC) cls-nest/cls-nest.cpp \
	  $(CSO_PF_WIN_OBJS) $(BRUNSLI_WIN64_OBJS) $(BROTLI_WIN64_OBJS) build/win64/obj_xtool/zstd/zstd.o -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-decalpha.dll: cls-decalpha/cls-decalpha.c ../src/Compression/_CLS/cls.h
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections $(CLS_INC) cls-decalpha/cls-decalpha.c \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-dispack.dll: cls-dispack/cls-dispack.c cls_crc32.h ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections $(CLS_INC) cls-dispack/cls-dispack.c \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/obj_rz/%.o: $(RZ_DIR)/%.c $(RZ_HEADERS)
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c11 $(LIB_FLAGS_O3_C) -fvisibility=hidden -ffunction-sections -DNDEBUG $(RZ_INC) $< -o $@

build/win64/cls-rz.dll: cls-rz/cls-rz.c $(RZ_WIN64_OBJS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64
	$(CC_WIN64) -shared -std=c11 $(WIN64_CFLAGS) -DNDEBUG -ffunction-sections $(CLS_INC) $(RZ_INC) cls-rz/cls-rz.c $(RZ_WIN64_OBJS) \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-nintendo.dll: $(NINTENDO_DEPS)
	@mkdir -p build/win64
	$(CC_WIN64) -shared -std=c11 $(WIN64_CFLAGS) -DNDEBUG -ffunction-sections $(CLS_INC) -I. -Icls-nintendo $(NINTENDO_SRCS) \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--exclude-all-symbols -o $@

build/win64/obj_sqx/%.o: $(SQX_DIR)/%.c $(SQX_HEADERS)
	@mkdir -p $(dir $@)
	$(CC_WIN64) -c -std=c99 $(LIB_FLAGS_O3_C) -fvisibility=hidden -ffunction-sections -DNDEBUG $(SQX_INC) $< -o $@

build/win64/cls-sqx.dll: cls-sqx/cls-sqx.c $(SQX_WIN64_OBJS) cls_crc32.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64
	$(CC_WIN64) -shared -std=c99 $(WIN64_CFLAGS) -DNDEBUG -ffunction-sections $(CLS_INC) -I. $(SQX_INC) cls-sqx/cls-sqx.c $(SQX_WIN64_OBJS) \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--exclude-all-symbols -o $@

build/win64/cls-wlz4.dll: $(WLZ4_DEPS)
	@mkdir -p build/win64 build/win64/obj_wlz4
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -fvisibility=hidden -ffunction-sections -DNDEBUG -I$(WLZ4_DIR) $(WLZ4_DIR)/WLZ4.c -o build/win64/obj_wlz4/WLZ4.o
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections $(CLS_INC) -I$(WLZ4_DIR) cls-wlz4/cls-wlz4.c build/win64/obj_wlz4/WLZ4.o \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

# Win64 MinGW (PE/COFF): use safe C++ decode paths (no ELF .S kernels), strict sse2-before-avx2 link order.
build/win64/cls-misa77.dll: $(MISA77_DEPS)
	@mkdir -p build/win64 build/win64/obj_misa77
	@rm -f build/win64/obj_misa77/*.o
	$(CXX_WIN64) $(filter-out -fdata-sections,$(MISA77_CXXFLAGS)) -march=x86-64 -Wa,-muse-unaligned-vector-move $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_sse2.cpp -o build/win64/obj_misa77/target_sse2.o
	$(CXX_WIN64) $(filter-out -fdata-sections,$(MISA77_CXXFLAGS)) -march=x86-64 -Wa,-muse-unaligned-vector-move $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_portable.cpp -o build/win64/obj_misa77/target_portable.o
	$(CXX_WIN64) $(filter-out -fdata-sections,$(MISA77_CXXFLAGS)) -march=x86-64 -mavx2 -Wa,-muse-unaligned-vector-move $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_avx2.cpp -o build/win64/obj_misa77/target_avx2.o
	$(CXX_WIN64) $(filter-out -fdata-sections,$(MISA77_CXXFLAGS)) -march=x86-64 -Wa,-muse-unaligned-vector-move $(MISA77_INC) -c $(MISA77_DIR)/src/compress.cpp -o build/win64/obj_misa77/compress.o
	$(CXX_WIN64) $(filter-out -fdata-sections,$(MISA77_CXXFLAGS)) -march=x86-64 -Wa,-muse-unaligned-vector-move $(MISA77_INC) -c $(MISA77_DIR)/src/decompress.cpp -o build/win64/obj_misa77/decompress.o
	$(CXX_WIN64) $(filter-out -fdata-sections,$(MISA77_CXXFLAGS)) -march=x86-64 -Wa,-muse-unaligned-vector-move $(MISA77_INC) -c $(MISA77_DIR)/src/misa77_c.cpp -o build/win64/obj_misa77/misa77_c.o
	$(CC_WIN64) $(WIN64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections $(CLS_INC) -I$(MISA77_DIR)/include -c cls-misa77/cls-misa77.c -o build/win64/obj_misa77/cls_misa77.o
	$(CXX_WIN64) -shared build/win64/obj_misa77/target_sse2.o build/win64/obj_misa77/target_portable.o build/win64/obj_misa77/target_avx2.o \
	  build/win64/obj_misa77/compress.o build/win64/obj_misa77/decompress.o build/win64/obj_misa77/misa77_c.o \
	  build/win64/obj_misa77/cls_misa77.o \
	  -static-libgcc -static-libstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--exclude-all-symbols -s -o $@

build/win64/cls-flac.dll: cls-flac/cls-flac.c cls_crc32.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections $(CLS_INC) -I. cls-flac/cls-flac.c \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/win64/cls-zipnn.dll: cls-zipnn/cls-zipnn.c cls_crc32.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections $(CLS_INC) -I. cls-zipnn/cls-zipnn.c \
	  -static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-lz4.so: $(LZ4_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64/obj_lz4
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(LZ4_INC) third_party/lz4/lz4.c -o build/linux-arm64/obj_lz4/lz4.o
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(LZ4_INC) third_party/lz4/lz4hc.c -o build/linux-arm64/obj_lz4/lz4hc.o
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(LZ4_INC) third_party/lz4/lz4frame.c -o build/linux-arm64/obj_lz4/lz4frame.o
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(LZ4_INC) third_party/lz4/xxhash.c -o build/linux-arm64/obj_lz4/xxhash.o
	$(CC_ARM64) -shared $(ARM64_CFLAGS) $(CLS_INC) $(LZ4_INC) cls-lz4/cls-lz4.c \
	  build/linux-arm64/obj_lz4/*.o -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-zstd.so: $(ZSTD_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64/obj_zstd
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(ZSTD_STRIP_ELF) -DZSTD_MULTITHREAD $(ZSTD_INC) third_party/zstd/zstd.c -o build/linux-arm64/obj_zstd/zstd.o
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -ffunction-sections -fdata-sections -DZSTD_MULTITHREAD $(CLS_INC) $(ZSTD_INC) cls-zstd/cls-zstd.c \
	  build/linux-arm64/obj_zstd/zstd.o -lpthread -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-zpaq.so: $(ZPAQ_SRCS) third_party/zpaq/libzpaq.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64/obj_zpaq
	$(CXX_ARM64) -c $(LIB_FLAGS_O3_CPP) -fPIC -fvisibility=hidden -Dunix -DNOJIT $(ZPAQ_INC) third_party/zpaq/libzpaq.cpp -o build/linux-arm64/obj_zpaq/libzpaq.o
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -Dunix -DNOJIT $(CLS_INC) $(ZPAQ_INC) cls-zpaq/cls-zpaq.cpp \
	  build/linux-arm64/obj_zpaq/libzpaq.o -lstdc++ -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_brotli/%.o: third_party/brotli/c/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BROTLI_LZ0_DEF) $(BROTLI_INC) $< -o $@

build/linux-arm64/cls-brotli.so: cls-brotli/cls-brotli.c $(BROTLI_ARM64_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) $(CLS_INC) $(BROTLI_INC) cls-brotli/cls-brotli.c \
	  $(BROTLI_ARM64_OBJS) -lpthread -lm -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-bzip3.so: $(BZIP3_SRCS) third_party/bzip3/include/libbz3.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64/obj_bzip3
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -DVERSION=\"1.5.5\" $(BZIP3_INC) third_party/bzip3/src/libbz3.c -o build/linux-arm64/obj_bzip3/libbz3.o
	$(CC_ARM64) -shared $(ARM64_CFLAGS) $(CLS_INC) $(BZIP3_INC) cls-bzip3/cls-bzip3.c \
	  build/linux-arm64/obj_bzip3/libbz3.o -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_lizard/%.o: third_party/lizard/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(LIZARD_INC) $< -o $@

build/linux-arm64/cls-lizard.so: cls-lizard/cls-lizard.c $(LIZARD_ARM64_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) $(CLS_INC) $(LIZARD_INC) cls-lizard/cls-lizard.c \
	  $(LIZARD_ARM64_OBJS) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-lzav.so: cls-lzav/cls-lzav.c third_party/lzav/lzav.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64
	$(CC_ARM64) -shared $(ARM64_CFLAGS) $(CLS_INC) $(LZAV_INC) cls-lzav/cls-lzav.c \
	  -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-bcm.so: cls-bcm/cls-bcm.cpp third_party/bcm/libsais.c third_party/bcm/libsais.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64/obj_bcm
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(BCM_INC) third_party/bcm/libsais.c -o build/linux-arm64/obj_bcm/libsais.o
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) $(CLS_INC) $(BCM_INC) cls-bcm/cls-bcm.cpp \
	  build/linux-arm64/obj_bcm/libsais.o -lstdc++ -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-bitshuffle.so: $(BSHUF_SRCS) third_party/bitshuffle/bitshuffle_core.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64/obj_bshuf
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(BSHUF_INC) third_party/bitshuffle/bitshuffle_core.c -o build/linux-arm64/obj_bshuf/bitshuffle_core.o
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(BSHUF_INC) third_party/bitshuffle/iochain.c -o build/linux-arm64/obj_bshuf/iochain.o
	$(CC_ARM64) -shared $(ARM64_CFLAGS) $(CLS_INC) $(BSHUF_INC) cls-bitshuffle/cls-bitshuffle.c \
	  build/linux-arm64/obj_bshuf/*.o -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_reflate/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/linux-arm64/obj_reflate/ldef/%.o: third_party/libdeflate/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden '-DLIBDEFLATE_EXPORT_SYM=' '-DLIBDEFLATEAPI=' $(LDEF_INC) $< -o $@

build/linux-arm64/cls-reflate.so: cls-reflate/cls-reflate.cpp $(ZLIB_ARM64_OBJS) $(LDEF_ARM64_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -DZ_SOLO $(CLS_INC) $(ZLIB_INC) $(LDEF_INC) cls-reflate/cls-reflate.cpp \
	  $(ZLIB_ARM64_OBJS) $(LDEF_ARM64_OBJS) -lstdc++ -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_uharc/%.o: third_party/uharc/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(UHARC_INC) $< -o $@

build/linux-arm64/cls-uharc.so: cls-uharc/cls-uharc.c $(UHARC_ARM64_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared -std=c99 $(ARM64_CFLAGS) $(CLS_INC) $(UHARC_INC) cls-uharc/cls-uharc.c \
	  $(UHARC_ARM64_OBJS) -lm -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_base64/%.o: third_party/base64/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -DBASE64_STATIC_DEFINE $(BASE64_INC) $< -o $@

build/linux-arm64/cls-base64.so: cls-base64/cls-base64.cpp $(BASE64_ARM64_OBJS) third_party/base64/include/libbase64.h ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -DBASE64_STATIC_DEFINE $(CLS_INC) $(BASE64_INC) cls-base64/cls-base64.cpp \
	  $(BASE64_ARM64_OBJS) -lstdc++ -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_wavpack/%.o: third_party/wavpack/src/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden $(WAVPACK_COMMON_DEF) $(WAVPACK_INC) $< -o $@

build/linux-arm64/cls-wavpack.so: cls-wavpack/cls-wavpack.cpp $(WAVPACK_ARM64_OBJS) third_party/wavpack/include/wavpack.h ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) $(CLS_INC) $(WAVPACK_INC) cls-wavpack/cls-wavpack.cpp \
	  $(WAVPACK_ARM64_OBJS) -lm -lstdc++ -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_kanzi/%.o: third_party/kanzi/src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(LIB_FLAGS_O3_CPP) $(KANZI_CXXFLAGS) -ffunction-sections -fdata-sections -fPIC -fvisibility=hidden $(KANZI_INC) $< -o $@

build/linux-arm64/cls-kanzi.so: cls-kanzi/cls-kanzi.cpp $(KANZI_ARM64_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) $(KANZI_CXXFLAGS) -ffunction-sections -fdata-sections $(CLS_INC) $(KANZI_INC) cls-kanzi/cls-kanzi.cpp \
	  $(KANZI_ARM64_OBJS) -lstdc++ -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/obj_nanozip/%.o: third_party/nanozip/src/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(NANOZIP_OBJ_CXXFLAGS) -fPIC -fvisibility=hidden $(NANOZIP_INC) $< -o $@

build/linux-arm64/cls-nanozip.so: cls-nanozip/cls-nanozip.cpp $(NANOZIP_ARM64_OBJS) third_party/nanozip/include/nz_cls_codec.h ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -ffunction-sections -fdata-sections -DNDEBUG $(CLS_INC) $(NANOZIP_INC) cls-nanozip/cls-nanozip.cpp \
	  $(NANOZIP_ARM64_OBJS) -pthread $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_precomp/mem_file.o: third_party/precomp/mem_file.cpp third_party/precomp/mem_file.h
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(PRECOMP_OURS_CXX) -fPIC -fvisibility=hidden $(PRECOMP_INC) $< -o $@

build/linux-arm64/obj_precomp/%.o: third_party/precomp/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(PRECOMP_LIB_C) -fPIC -fvisibility=hidden $(PRECOMP_INC) $< -o $@

build/linux-arm64/obj_precomp/%.o: third_party/precomp/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(PRECOMP_LIB_CXX) -fPIC -fvisibility=hidden $(PRECOMP_INC) $< -o $@

build/linux-arm64/obj_precomp/%.o: third_party/precomp/%.cc
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(PRECOMP_LIB_CXX) -fPIC -fvisibility=hidden $(PRECOMP_INC) $< -o $@

build/linux-arm64/cls-precomp.so: cls-precomp/cls-precomp.cpp $(PRECOMP_ARM_OBJS) $(BROTLI_ARM64_OBJS) third_party/precomp/precomp_api.h ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(PRECOMP_OURS_CXX) -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -s $(CLS_INC) $(PRECOMP_INC) cls-precomp/cls-precomp.cpp \
	  $(PRECOMP_ARM_OBJS) $(BROTLI_ARM64_OBJS) -pthread -lm $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_xtool/src/xtool_ini.o build/linux-arm64/obj_xtool/src/xtool_db.o build/linux-arm64/obj_xtool/src/xtool_parsers.o build/linux-arm64/obj_xtool/src/xtool_plugins.o: build/linux-arm64/obj_xtool/src/%.o: cls-xtool/%.cpp $(XTOOL_HEADERS) ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(XTOOL_COLD_CXX) -fPIC -fvisibility=hidden $(CLS_INC) $(XTOOL_INC) $< -o $@

build/linux-arm64/obj_xtool/src/%.o: cls-xtool/%.cpp $(XTOOL_HEADERS) ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(XTOOL_OURS_CXX) -fPIC -fvisibility=hidden $(CLS_INC) $(XTOOL_INC) $< -o $@

build/linux-arm64/obj_xtool/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/linux-arm64/obj_xtool/lz4/%.o: third_party/lz4/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden $(LZ4_STRIP_ELF) $(LZ4_INC) $< -o $@

build/linux-arm64/obj_xtool/zstd/%.o: third_party/zstd/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden $(ZSTD_STRIP_ELF) $(ZSTD_INC) $< -o $@

build/linux-arm64/obj_xtool/lzo/%.o: third_party/xtool/lzo/src/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden -Ithird_party/xtool/lzo/include -Ithird_party/xtool/lzo/src $< -o $@

build/linux-arm64/obj_xtool/gdeflate/%.o: third_party/xtool/gdeflate/lib/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(XTOOL_LIB_C) -fPIC -fvisibility=hidden -Ithird_party/xtool/gdeflate -Ithird_party/xtool/gdeflate/lib $< -o $@

build/linux-arm64/obj_xtool/preflate/%.o: third_party/xtool/preflate/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(XTOOL_LIB_CXX) -fPIC -fvisibility=hidden -Ithird_party/xtool/preflate $< -o $@

build/linux-arm64/cls-xtool.so: $(XTOOL_ARM64_OBJS)
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -shared -s -fPIC -fvisibility=hidden $(XTOOL_ARM64_OBJS) -ldl -lm -lpthread $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/xtool-dbgen: cls-xtool/xtool_dbgen.cpp build/linux-arm64/obj_xtool/zlib/crc32.o
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -O3 -std=c++17 -Wall -Wextra -Wno-unused-parameter -DNDEBUG -s -ffunction-sections -fdata-sections $(ZLIB_INC) cls-xtool/xtool_dbgen.cpp build/linux-arm64/obj_xtool/zlib/crc32.o -lpthread $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -o $@

build/linux-arm64/obj_zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DZ_SOLO $(ZLIB_SOLO_FLAGS) $(ZLIB_INC) $< -o $@

build/linux-arm64/cls-zlib.so: cls-zlib/cls-zlib.c $(CLSZLIB_ARM64_OBJS) third_party/zlib/zlib.h ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -ffunction-sections -fdata-sections -DZ_SOLO $(CLS_INC) $(ZLIB_INC) cls-zlib/cls-zlib.c \
	  $(CLSZLIB_ARM64_OBJS) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_bsc/%.o: third_party/libbsc/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BSC_INC) $< -o $@

build/linux-arm64/obj_bsc/%.o: third_party/libbsc/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c -O3 -std=c++17 -w -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BSC_INC) $< -o $@

build/linux-arm64/cls-bsc.so: cls-bsc/cls-bsc.cpp $(BSC_ARM64_OBJS) third_party/libbsc/libbsc.h third_party/libbsc/filters.h ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -ffunction-sections -fdata-sections -DNDEBUG $(CLS_INC) $(BSC_INC) cls-bsc/cls-bsc.cpp \
	  $(BSC_ARM64_OBJS) -pthread $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_lzma2/%.o: third_party/fast-lzma2/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -DNDEBUG -DLZMA2_DEC_OPT -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(FL2_INC) $< -o $@

build/linux-arm64/obj_lzma2/lzma_dec_arm64.o: third_party/fast-lzma2/lzma_dec_arm64.S
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -Wa,--noexecstack $< -o $@

build/linux-arm64/cls-lzma2.so: cls-lzma2/cls-lzma2.c $(FL2_ARM64_OBJS) third_party/fast-lzma2/fast-lzma2.h ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -DNDEBUG -DLZMA2_DEC_OPT -ffunction-sections -fdata-sections $(CLS_INC) $(FL2_INC) cls-lzma2/cls-lzma2.c \
	  $(FL2_ARM64_OBJS) -pthread -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_webp/%.o: third_party/libwebp/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) $(WEBP_DEF) -DWEBP_HAVE_NEON -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(WEBP_INC) $< -o $@

build/linux-arm64/cls-webp.so: cls-webp/cls-webp.c $(WEBP_ARM64_OBJS) third_party/libwebp/src/webp/encode.h third_party/libwebp/src/webp/decode.h ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) $(WEBP_DEF) -ffunction-sections -fdata-sections $(CLS_INC) $(WEBP_INC) cls-webp/cls-webp.c \
	  $(WEBP_ARM64_OBJS) -pthread -lm -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_unpackmp2/%.o: third_party/unpackmp2/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c99 $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(UNPACKMP2_INC) $< -o $@

build/linux-arm64/cls-unpackmp2.so: cls-unpackmp2/cls-unpackmp2.c $(UNPACKMP2_ARM64_OBJS) third_party/unpackmp2/um2_internal.h ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(UNPACKMP2_INC) cls-unpackmp2/cls-unpackmp2.c \
	  $(UNPACKMP2_ARM64_OBJS) -Wl,--gc-sections -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-dds.so: cls-dds/cls-dds.c ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-dds/cls-dds.c \
	  -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-pcap.so: cls-pcap/cls-pcap.c ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-pcap/cls-pcap.c \
	  -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_lzham/%.o: third_party/lzham/%.cpp
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(LIB_FLAGS_O3_CPP) -fno-strict-aliasing -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LZHAM_INC) $< -o $@

build/linux-arm64/cls-lzham.so: cls-lzham/cls-lzham.cpp $(LZHAM_ARM64_OBJS) third_party/lzham/include/lzham.h ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(LZHAM_INC) cls-lzham/cls-lzham.cpp \
	  $(LZHAM_ARM64_OBJS) -pthread $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/cls-ecm.so: cls-ecm/cls-ecm.c ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-ecm/cls-ecm.c \
	  -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -Wl,--exclude-libs,ALL -o $@

build/linux-arm64/obj_brunsli/%.o: third_party/precomp/contrib/brunsli/c/%.cc
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(BRUNSLI_LIB_FLAGS) -fPIC -fvisibility=hidden $(BRUNSLI_INC) $< -o $@

build/linux-arm64/cls-brunsli.so: cls-brunsli/cls-brunsli.cpp $(BRUNSLI_ARM64_OBJS) $(BROTLI_ARM64_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -Wno-sign-compare -fsigned-char -DBRUNSLI_DISABLE_LOG -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(BRUNSLI_INC) cls-brunsli/cls-brunsli.cpp \
	  $(BRUNSLI_ARM64_OBJS) $(BROTLI_ARM64_OBJS) $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/obj_balrogg/blr_inproc.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(BALROGG_INC) $< -o $@

build/linux-arm64/obj_balrogg/blr_inproc_vorbis.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBLR_VORBIS_ONLY $(BALROGG_INC) $< -o $@

build/linux-arm64/obj_balrogg/blr_inproc_wwise.o: cls-balrogg/blr_inproc.c cls-balrogg/blr_inproc.h
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c99 -O3 -Wall -Wextra -Wno-unused-parameter -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBLR_VORBIS_ONLY -DBLR_WITH_OPUS $(BALROGG_INC) $< -o $@

build/linux-arm64/obj_balrogg/simd/crcarm.o: third_party/balrogg/src/sys/crcarm.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden -march=armv8-a+crc $(BALROGG_INC) $< -o $@

build/linux-arm64/obj_balrogg/%.o: third_party/balrogg/src/%.c cls-balrogg/blr_inproc_shims.h
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(BALROGG_SHIM) -fdata-sections -fPIC -fvisibility=hidden $(BALROGG_INC) $< -o $@

build/linux-arm64/cls-balrogg.so: cls-balrogg/cls-balrogg.cpp $(BALROGG_ARM64_OBJS) cls-balrogg/blr_inproc.h ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(BALROGG_INC) cls-balrogg/cls-balrogg.cpp \
	  $(BALROGG_ARM64_OBJS) -pthread -lm $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/obj_wwise/%.o: cls-wwise/ww2ogg/%.cpp $(wildcard cls-wwise/ww2ogg/*.h)
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c $(filter-out -s -Wl%,$(patsubst -O3,-Os,$(ARM64_CXXFLAGS))) -std=c++17 -frtti -fexceptions -DNDEBUG -ffunction-sections -fdata-sections -Wno-unused-function $(WWISE_INC) $< -o $@

build/linux-arm64/cls-wwise.so: $(WWISE_SRC) cls-wwise/wwise.map $(WWISE_COLD_ARM64_OBJS) $(WAVPACK_ARM64_OBJS) $(BALROGG_WWISE_ARM64_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -frtti -fexceptions -pthread -DNDEBUG -ffunction-sections -fdata-sections -Wno-unused-function $(WWISE_INC) $(WWISE_HOT_SRC) \
	  $(WWISE_COLD_ARM64_OBJS) $(WAVPACK_ARM64_OBJS) $(BALROGG_WWISE_ARM64_OBJS) -lm $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-wwise/wwise.map -o $@


build/linux-arm64/obj_lzo/%.o: third_party/lzo/src/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fno-strict-aliasing -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections $(LZO_INC) $< -o $@

build/linux-arm64/cls-lzo.so: cls-lzo/cls-lzo.c $(LZO_ARM64_OBJS) ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(LZO_INC) cls-lzo/cls-lzo.c \
	  $(LZO_ARM64_OBJS) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/cls-mp12.so: $(MP12_DEPS)
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -fwrapv -fno-strict-aliasing -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-mp12/cls-mp12.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/cls-packpnm.so: $(PACKPNM_DEPS)
	@mkdir -p build/linux-arm64/obj_packpnm
	$(CXX_ARM64) -c $(LIB_FLAGS_O3_CPP) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBUILD_LIB -DUNIX -DNDEBUG $(PACKPNM_INC) third_party/packpnm/packpnm.cpp -o build/linux-arm64/obj_packpnm/packpnm.o
	$(CXX_ARM64) -c $(LIB_FLAGS_O3_CPP) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBUILD_LIB -DUNIX -DNDEBUG $(PACKPNM_INC) third_party/packpnm/aricoder.cpp -o build/linux-arm64/obj_packpnm/aricoder.o
	$(CXX_ARM64) -c $(LIB_FLAGS_O3_CPP) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DBUILD_LIB -DUNIX -DNDEBUG $(PACKPNM_INC) third_party/packpnm/bitops.cpp -o build/linux-arm64/obj_packpnm/bitops.o
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(PACKPNM_INC) cls-packpnm/cls-packpnm.cpp \
	  build/linux-arm64/obj_packpnm/*.o $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/cls-glza.so: $(GLZA_DEPS)
	@mkdir -p build/linux-arm64/obj_glza
	@for f in GLZAcomp GLZAformat GLZAcompress GLZAencode GLZAdecode GLZAmodel; do \
	  $(CC_ARM64) -c -O3 -std=c11 -w -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DNDEBUG $(GLZA_INC) third_party/glza/$$f.c -o build/linux-arm64/obj_glza/$$f.o || exit 1; \
	done
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c11 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(GLZA_INC) cls-glza/cls-glza.c \
	  build/linux-arm64/obj_glza/*.o -lpthread -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/cls-raw16.so: $(CHARLS_DEPS)
	@mkdir -p build/linux-arm64/obj_raw16
	@for f in $(CHARLS_NAMES); do \
	  $(CXX_ARM64) -c -O3 -std=c++17 -fno-rtti -DCHARLS_STATIC -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -w $(CHARLS_INC) third_party/charls/src/$$f.cpp -o build/linux-arm64/obj_raw16/$$f.o || exit 1; \
	done
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -fno-rtti -DCHARLS_STATIC -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(CHARLS_INC) cls-raw16/cls-raw16.cpp \
	  build/linux-arm64/obj_raw16/*.o $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/cls-cso.so: cls-cso/cls-cso.cpp $(CSO_PF_ARM_OBJS) build/linux-arm64/cls-lz4.so ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections $(XTOOL_PCH) $(CLS_INC) $(CSO_INC) cls-cso/cls-cso.cpp \
	  $(CSO_PF_ARM_OBJS) build/linux-arm64/obj_lz4/lz4.o build/linux-arm64/obj_lz4/lz4hc.o $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/obj_ktx2/zlib/%.o: third_party/zlib/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden $(ZLIB_TURBO_OPT_OFF) -Icls-ktx2 $(ZLIB_INC) $< -o $@

build/linux-arm64/obj_ktx2/miniz/%.o: cls-ktx2/miniz/%.c
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -DNDEBUG -fPIC -fvisibility=hidden $(KTX2_MINIZ_FLAGS) -Icls-ktx2/miniz $< -o $@

build/linux-arm64/cls-ktx2.so: cls-ktx2/cls-ktx2.cpp cls-ktx2/ktx2.map $(KTX2_ARM_OBJS) ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections $(KTX2_INC) cls-ktx2/cls-ktx2.cpp \
	  $(KTX2_ARM_OBJS) $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-ktx2/ktx2.map -o $@

build/linux-arm64/obj_mesh/%.o: cls-mesh/%.cpp $(MESH_HEADERS)
	@mkdir -p $(dir $@)
	$(CXX_ARM64) -c -O3 -std=c++17 -fno-rtti -DNDEBUG -fPIC -fvisibility=hidden -fvisibility-inlines-hidden -ffunction-sections -fdata-sections $(MESH_INC) $< -o $@

build/linux-arm64/obj_mesh/lzma_fastenc.o: $(MESH_FASTENC_SRC) $(MESH_FASTENC_HDRS)
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -O3 -std=gnu11 -DNDEBUG -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -I../src/Compression/LZMA2/sdk25 $< -o $@

build/linux-arm64/cls-mesh.so: cls-mesh/mesh.map $(MESH_ARM_OBJS) $(MESH_ARM_FASTENC) ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections \
	  $(MESH_ARM_OBJS) $(MESH_ARM_FASTENC) $(NANOZIP_ARM_LIBCXX) -pthread -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-mesh/mesh.map -o $@

build/linux-arm64/cls-minecraftw.so: cls-minecraftw/cls-minecraftw.cpp cls-minecraftw/minecraftw.map $(CSO_PF_ARM_OBJS) build/linux-arm64/cls-lz4.so ../src/Compression/_CLS/cls.h
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections $(XTOOL_PCH) $(CLS_INC) $(CSO_INC) cls-minecraftw/cls-minecraftw.cpp \
	  $(CSO_PF_ARM_OBJS) build/linux-arm64/obj_lz4/lz4.o $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-minecraftw/minecraftw.map -o $@

build/linux-arm64/cls-balz.so: cls-balz/cls-balz.cpp cls-balz/balz.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-balz/cls-balz.cpp \
	  $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-balz/balz.map -o $@

build/linux-arm64/cls-hatanaka.so: $(HATANAKA_SRCS) cls-hatanaka/rnx_ctx.h cls-hatanaka/hatanaka.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64
	$(CC_ARM64) -shared -fPIC $(HATANAKA_FLAGS) $(CLS_INC) -Icls-hatanaka $(HATANAKA_SRCS) \
	  -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--build-id=none -Wl,--version-script=cls-hatanaka/hatanaka.map -s -o $@

build/linux-arm64/cls-mcm.so: $(MCM_SRCS) $(MCM_HDRS) cls-mcm/mcm.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64
	$(CXX_ARM64) -shared -fPIC $(MCM_FLAGS) $(CLS_INC) -Icls-mcm $(MCM_SRCS) \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--version-script=cls-mcm/mcm.map -Wl,-z,noexecstack -Wl,-z,relro,-z,now $(NANOZIP_ARM_LIBCXX) -Wl,--as-needed -Wl,-soname,cls-mcm.so -s -o $@

build/linux-arm64/cls-lz6.so: $(LZ6_DEPS) cls-lz6/lz6.map
	@mkdir -p build/linux-arm64 build/linux-arm64/obj_lz6
	@for f in $(LZ6_CORE_SRC) $(LZ6_HC2_SRC); do \
	  $(CC_ARM64) -std=c99 -fPIC -fvisibility=hidden $(LZ6_DEFS) $(LZ6_VFLAGS) -O3 -c $$f -o build/linux-arm64/obj_lz6/`basename $$f .c`.o || exit 1; \
	done
	@for f in $(LZ6_SEQ_SRC); do \
	  $(CC_ARM64) -std=c99 -fPIC -fvisibility=hidden $(LZ6_DEFS) $(LZ6_VFLAGS) -O2 -c $$f -o build/linux-arm64/obj_lz6/`basename $$f .c`.o || exit 1; \
	done
	$(CC_ARM64) -std=c99 -fPIC -fvisibility=hidden $(LZ6_DEFS) $(LZ6_PFLAGS) -c cls-lz6/cls_lz6.c -o build/linux-arm64/obj_lz6/cls_lz6.o
	$(CC_ARM64) -shared build/linux-arm64/obj_lz6/*.o -Wl,--version-script=cls-lz6/lz6.map -Wl,-z,noexecstack -Wl,-z,relro,-z,now -s -lm -o $@

build/linux-arm64/cls-zxc.so: $(ZXC_DEPS)
	@mkdir -p build/linux-arm64 build/linux-arm64/obj_zxc
	@rm -f build/linux-arm64/obj_zxc/*.o
	@for f in $(ZXC_CORE_SRCS); do \
	  $(CC_ARM64) $(ZXC_COMMON) $(ZXC_LIN_DEFS) -fPIC -c $(ZXC_DIR)/src/lib/$$f.c -o build/linux-arm64/obj_zxc/core_$$f.o || exit 1; \
	done
	@for f in $(ZXC_VAR_SRCS); do \
	  $(CC_ARM64) $(ZXC_COMMON) $(ZXC_LIN_DEFS) -fPIC -DZXC_FUNCTION_SUFFIX=_default -c $(ZXC_DIR)/src/lib/zxc_$$f.c -o build/linux-arm64/obj_zxc/def_$$f.o || exit 1; \
	done
	$(CC_ARM64) $(ZXC_COMMON) $(ZXC_LIN_DEFS) -fPIC -c cls-zxc/cls_zxc.c -o build/linux-arm64/obj_zxc/cls_zxc.o
	$(CC_ARM64) -shared build/linux-arm64/obj_zxc/*.o -Wl,--gc-sections -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-zxc/zxc.map -s -o $@

build/linux-arm64/cls-nest.so: $(NEST_DEPS) $(CSO_PF_ARM_OBJS) $(BRUNSLI_ARM64_OBJS) $(BROTLI_ARM64_OBJS) build/linux-arm64/obj_xtool/zstd/zstd.o
	$(CXX_ARM64) -shared $(ARM64_CXXFLAGS) -std=c++17 -fno-rtti -DNDEBUG -fsigned-char -DBRUNSLI_DISABLE_LOG -ffunction-sections -fdata-sections $(XTOOL_PCH) $(CLS_INC) $(NEST_INC) cls-nest/cls-nest.cpp \
	  $(CSO_PF_ARM_OBJS) $(BRUNSLI_ARM64_OBJS) $(BROTLI_ARM64_OBJS) build/linux-arm64/obj_xtool/zstd/zstd.o $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-nest/nest.map -o $@

build/linux-arm64/cls-decalpha.so: cls-decalpha/cls-decalpha.c cls-decalpha/decalpha.map ../src/Compression/_CLS/cls.h
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-decalpha/cls-decalpha.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-decalpha/decalpha.map -o $@

build/linux-arm64/cls-dispack.so: cls-dispack/cls-dispack.c cls_crc32.h cls-exports.map ../src/Compression/_CLS/cls.h
	@mkdir -p $(dir $@)
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) cls-dispack/cls-dispack.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/obj_rz/%.o: $(RZ_DIR)/%.c $(RZ_HEADERS)
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c11 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DNDEBUG $(RZ_INC) $< -o $@

build/linux-arm64/cls-rz.so: cls-rz/cls-rz.c $(RZ_ARM64_OBJS) cls-exports.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64
	$(CC_ARM64) -shared -std=c11 $(ARM64_CFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) $(RZ_INC) cls-rz/cls-rz.c $(RZ_ARM64_OBJS) \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/cls-nintendo.so: $(NINTENDO_DEPS)
	@mkdir -p build/linux-arm64
	$(CC_ARM64) -shared -std=c11 $(ARM64_CFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I. -Icls-nintendo $(NINTENDO_SRCS) \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/obj_sqx/%.o: $(SQX_DIR)/%.c $(SQX_HEADERS)
	@mkdir -p $(dir $@)
	$(CC_ARM64) -c -std=c99 $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DNDEBUG $(SQX_INC) $< -o $@

build/linux-arm64/cls-sqx.so: cls-sqx/cls-sqx.c $(SQX_ARM64_OBJS) cls_crc32.h cls-exports.map ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64
	$(CC_ARM64) -shared -std=c99 $(ARM64_CFLAGS) -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I. $(SQX_INC) cls-sqx/cls-sqx.c $(SQX_ARM64_OBJS) \
	  -lm -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/cls-wlz4.so: $(WLZ4_DEPS)
	@mkdir -p build/linux-arm64 build/linux-arm64/obj_wlz4
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -fvisibility=hidden -ffunction-sections -fdata-sections -DNDEBUG -I$(WLZ4_DIR) $(WLZ4_DIR)/WLZ4.c -o build/linux-arm64/obj_wlz4/WLZ4.o
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I$(WLZ4_DIR) cls-wlz4/cls-wlz4.c build/linux-arm64/obj_wlz4/WLZ4.o \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -o $@

build/linux-arm64/cls-misa77.so: $(MISA77_DEPS)
	@mkdir -p build/linux-arm64 build/linux-arm64/obj_misa77
	@rm -f build/linux-arm64/obj_misa77/*.o
	$(CXX_ARM64) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_neon.cpp -o build/linux-arm64/obj_misa77/target_neon.o
	$(CXX_ARM64) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/isa/target_portable.cpp -o build/linux-arm64/obj_misa77/target_portable.o
	$(CXX_ARM64) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/compress.cpp -o build/linux-arm64/obj_misa77/compress.o
	$(CXX_ARM64) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/decompress.cpp -o build/linux-arm64/obj_misa77/decompress.o
	$(CXX_ARM64) $(MISA77_CXXFLAGS) -fPIC -march=armv8-a -DMISA77_ASM_KERNELS=1 $(MISA77_INC) -c $(MISA77_DIR)/src/misa77_c.cpp -o build/linux-arm64/obj_misa77/misa77_c.o
	@i=0; for s in $(MISA77_ARM_ASM); do \
	  $(CC_ARM64) -fPIC -c $$s -o build/linux-arm64/obj_misa77/asm_$$i.o || exit 1; \
	  i=$$((i+1)); \
	done
	$(CC_ARM64) $(ARM64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I$(MISA77_DIR)/include -c cls-misa77/cls-misa77.c -o build/linux-arm64/obj_misa77/cls_misa77.o
	$(CXX_ARM64) -shared build/linux-arm64/obj_misa77/target_neon.o build/linux-arm64/obj_misa77/target_portable.o \
	  build/linux-arm64/obj_misa77/compress.o build/linux-arm64/obj_misa77/decompress.o build/linux-arm64/obj_misa77/misa77_c.o \
	  build/linux-arm64/obj_misa77/asm_*.o build/linux-arm64/obj_misa77/cls_misa77.o \
	  $(NANOZIP_ARM_LIBCXX) -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-exports.map -s -o $@

build/linux-arm64/cls-flac.so: cls-flac/cls-flac.c cls-flac/flac.map cls_crc32.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I. cls-flac/cls-flac.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-flac/flac.map -o $@

build/linux-arm64/cls-zipnn.so: cls-zipnn/cls-zipnn.c cls-zipnn/zipnn.map cls_crc32.h ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -std=c99 -DNDEBUG -ffunction-sections -fdata-sections $(CLS_INC) -I. cls-zipnn/cls-zipnn.c \
	  -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--version-script=cls-zipnn/zipnn.map -o $@

# Optional Rust CLS plugin (requires cargo + pinned darkskygit/precomp2 git fetch; kept outside all-platforms for offline C/C++ builds)
precomp2-linux:
	$(MAKE) -C cls-precomp2 linux

precomp2-win64:
	$(MAKE) -C cls-precomp2 win64

precomp2-arm64:
	$(MAKE) -C cls-precomp2 arm64

precomp2: precomp2-linux
	@if command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) precomp2-win64; else echo "Note: $(CC_WIN64) not found; skipping Win64 cls-precomp2"; fi
	@if command -v $(CC_ARM64) >/dev/null 2>&1; then $(MAKE) precomp2-arm64; else echo "Note: $(CC_ARM64) not found; skipping ARM64 cls-precomp2"; fi

# Optional Rust CLS plugin (requires cargo + pco 1.1.0 from crates.io; kept outside all-platforms)
pco-linux:
	$(MAKE) -C cls-pco linux

pco-win64:
	$(MAKE) -C cls-pco win64

pco-arm64:
	$(MAKE) -C cls-pco arm64

pco: pco-linux
	@if command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) pco-win64; else echo "Note: $(CC_WIN64) not found; skipping Win64 cls-pco"; fi
	@if command -v $(CC_ARM64) >/dev/null 2>&1; then $(MAKE) pco-arm64; else echo "Note: $(CC_ARM64) not found; skipping ARM64 cls-pco"; fi

# Optional Rust CLS plugin (vendored richox/orz v1.6.1 stable Rust port; kept outside all-platforms)
orz-linux:
	$(MAKE) -C cls-orz linux

orz-win64:
	$(MAKE) -C cls-orz win64

orz-arm64:
	$(MAKE) -C cls-orz arm64

orz: orz-linux
	@if command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) orz-win64; else echo "Note: $(CC_WIN64) not found; skipping Win64 cls-orz"; fi
	@if command -v $(CC_ARM64) >/dev/null 2>&1; then $(MAKE) orz-arm64; else echo "Note: $(CC_ARM64) not found; skipping ARM64 cls-orz"; fi

# Optional Rust CLS plugin (pinned baiango/paqi MIT-0 core, bit-exact JPEG/BMP/PPM/TGA only)
paqi-linux:
	$(MAKE) -C cls-paqi linux

paqi-win64:
	$(MAKE) -C cls-paqi win64

paqi-arm64:
	$(MAKE) -C cls-paqi arm64

paqi: paqi-linux
	@if command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) paqi-win64; else echo "Note: $(CC_WIN64) not found; skipping Win64 cls-paqi"; fi
	@if command -v $(CC_ARM64) >/dev/null 2>&1; then $(MAKE) paqi-arm64; else echo "Note: $(CC_ARM64) not found; skipping ARM64 cls-paqi"; fi

# Optional Free Pascal CLS plugin (requires fpc 3.2.2; cross-RTL expected under ~/.local/fpc; kept outside all-platforms)
paia-linux:
	$(MAKE) -C cls-paia linux

paia-win64:
	$(MAKE) -C cls-paia win64

paia-arm64:
	$(MAKE) -C cls-paia arm64

paia: paia-linux
	@if [ -d "$(HOME)/.local/fpc/units/x86_64-win64/rtl" ] && command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) paia-win64; else echo "Note: FPC Win64 cross-RTL not found; skipping Win64 cls-paia"; fi
	@if [ -x "$(HOME)/.local/fpc/bin/ppcrossa64" ] && [ -d "$(HOME)/.local/fpc/units/aarch64-linux/rtl" ]; then $(MAKE) paia-arm64; else echo "Note: FPC ARM64 cross-compiler/RTL not found; skipping ARM64 cls-paia"; fi

ppa-linux:
	$(MAKE) -C cls-ppa linux

ppa-win64:
	$(MAKE) -C cls-ppa win64

ppa-arm64:
	$(MAKE) -C cls-ppa arm64

ppa: ppa-linux
	@if [ -d "$(HOME)/.local/fpc/units/x86_64-win64/rtl" ] && command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) ppa-win64; else echo "Note: FPC Win64 cross-RTL not found; skipping Win64 cls-ppa"; fi
	@if [ -x "$(HOME)/.local/fpc/bin/ppcrossa64" ] && [ -d "$(HOME)/.local/fpc/units/aarch64-linux/rtl" ]; then $(MAKE) ppa-arm64; else echo "Note: FPC ARM64 cross-compiler/RTL not found; skipping ARM64 cls-ppa"; fi

tovyct-linux:
	$(MAKE) -C cls-tovyct linux

tovyct-win64:
	$(MAKE) -C cls-tovyct win64

tovyct-arm64:
	$(MAKE) -C cls-tovyct arm64

tovyct: tovyct-linux
	@if [ -d "$(HOME)/.local/fpc/units/x86_64-win64/rtl" ] && command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) tovyct-win64; else echo "Note: FPC Win64 cross-RTL not found; skipping Win64 cls-tovyct"; fi
	@if [ -x "$(HOME)/.local/fpc/bin/ppcrossa64" ] && [ -d "$(HOME)/.local/fpc/units/aarch64-linux/rtl" ]; then $(MAKE) tovyct-arm64; else echo "Note: FPC ARM64 cross-compiler/RTL not found; skipping ARM64 cls-tovyct"; fi

pja-linux:
	$(MAKE) -C cls-pja linux

pja-win64:
	$(MAKE) -C cls-pja win64

pja-arm64:
	$(MAKE) -C cls-pja arm64

pja: pja-linux
	@if [ -d "$(HOME)/.local/fpc/units/x86_64-win64/rtl" ] && command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) pja-win64; else echo "Note: FPC Win64 cross-RTL not found; skipping Win64 cls-pja"; fi
	@if [ -x "$(HOME)/.local/fpc/bin/ppcrossa64" ] && [ -d "$(HOME)/.local/fpc/units/aarch64-linux/rtl" ]; then $(MAKE) pja-arm64; else echo "Note: FPC ARM64 cross-compiler/RTL not found; skipping ARM64 cls-pja"; fi

# Grouped optional targets (add future Rust / Free Pascal plugins to RUST_CLS_PLUGINS / PASCAL_CLS_PLUGINS)
precomp2-riscv64:
	$(MAKE) -C cls-precomp2 riscv64

pco-riscv64:
	$(MAKE) -C cls-pco riscv64

orz-riscv64:
	$(MAKE) -C cls-orz riscv64

paqi-riscv64:
	$(MAKE) -C cls-paqi riscv64

paia-riscv64:
	$(MAKE) -C cls-paia riscv64

ppa-riscv64:
	$(MAKE) -C cls-ppa riscv64

tovyct-riscv64:
	$(MAKE) -C cls-tovyct riscv64

pja-riscv64:
	$(MAKE) -C cls-pja riscv64

rust-riscv64:
	@for p in $(RUST_CLS_PLUGINS); do $(MAKE) $$p-riscv64 || exit 1; done

pascal-riscv64:
	@for p in $(PASCAL_CLS_PLUGINS); do $(MAKE) $$p-riscv64 || exit 1; done

rust-linux:
	@for p in $(RUST_CLS_PLUGINS); do $(MAKE) $$p-linux || exit 1; done

rust-win64:
	@for p in $(RUST_CLS_PLUGINS); do $(MAKE) $$p-win64 || exit 1; done

rust-arm64:
	@for p in $(RUST_CLS_PLUGINS); do $(MAKE) $$p-arm64 || exit 1; done

rust:
	@for p in $(RUST_CLS_PLUGINS); do $(MAKE) $$p || exit 1; done

pascal-linux:
	@for p in $(PASCAL_CLS_PLUGINS); do $(MAKE) $$p-linux || exit 1; done

pascal-win64:
	@for p in $(PASCAL_CLS_PLUGINS); do $(MAKE) $$p-win64 || exit 1; done

pascal-arm64:
	@for p in $(PASCAL_CLS_PLUGINS); do $(MAKE) $$p-arm64 || exit 1; done

pascal:
	@for p in $(PASCAL_CLS_PLUGINS); do $(MAKE) $$p || exit 1; done

optional: rust pascal

clean:
	rm -rf build

-include Makefile.riscv64

