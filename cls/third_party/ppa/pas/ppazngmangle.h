/* ppazngmangle.h: zlib-ng's global names under PPA's prefix (ppa_zng_),
   included first in every file of vendor/zlib-ng that ppazngc.c's build
   compiles (pas/build_c.sh: -include). PPA's copy of zlib-ng's deflate
   never meets another zlib-ng, or a zlib, in the program that links it
   (libppa's users may link their own). Also its default allocator: PPA
   always gives zlib-ng its memory (ppazngc.c), so malloc and free are
   never called, and the C library's are never linked. */
#ifndef PPAZNGMANGLE_H
#define PPAZNGMANGLE_H
/* every name declared from here on hidden, where the object format has it:
   zlib-ng takes its own functions' addresses, which position-independent
   code would otherwise reach through a GOT (an undefined
   _GLOBAL_OFFSET_TABLE_, which .github/test.sh's nm refuses); hidden, they
   are reached directly. PPA links these objects itself (the program, or
   libppa, which exports only its own API). */
#if !defined(_WIN32) && !defined(__CYGWIN__)
#pragma GCC visibility push(hidden)
#endif
#define malloc ppa_zng_nomalloc
#define free ppa_zng_nofree
#define adler32_c ppa_zng_adler32_c
#define adler32_fold_copy_c ppa_zng_adler32_fold_copy_c
#define alloc_deflate ppa_zng_alloc_deflate
#define base_dist ppa_zng_base_dist
#define base_length ppa_zng_base_length
#define compare256_c ppa_zng_compare256_c
#define crc32_fold_copy_c ppa_zng_crc32_fold_copy_c
#define crc32_fold_final_c ppa_zng_crc32_fold_final_c
#define crc32_fold_reset_c ppa_zng_crc32_fold_reset_c
#define deflate_fast ppa_zng_deflate_fast
#define deflate_huff ppa_zng_deflate_huff
#define deflate_medium ppa_zng_deflate_medium
#define deflate_quick ppa_zng_deflate_quick
#define deflate_rle ppa_zng_deflate_rle
#define deflate_slow ppa_zng_deflate_slow
#define deflate_stored ppa_zng_deflate_stored
#define gen_codes ppa_zng_gen_codes
#define insert_string ppa_zng_insert_string
#define insert_string_roll ppa_zng_insert_string_roll
#define longest_match_c ppa_zng_longest_match_c
#define longest_match_slow_c ppa_zng_longest_match_slow_c
#define quick_insert_string ppa_zng_quick_insert_string
#define quick_insert_string_roll ppa_zng_quick_insert_string_roll
#define slide_hash_c ppa_zng_slide_hash_c
#define static_dtree ppa_zng_static_dtree
#define static_ltree ppa_zng_static_ltree
#define update_hash ppa_zng_update_hash
#define update_hash_roll ppa_zng_update_hash_roll
#define zlibng_version ppa_zng_zlibng_version
#define zng_adler32 ppa_zng_adler32
#define zng_adler32_combine ppa_zng_adler32_combine
#define zng_adler32_z ppa_zng_adler32_z
#define zng_alloc_aligned ppa_zng_alloc_aligned
#define zng_crc32 ppa_zng_crc32
#define zng_deflate ppa_zng_deflate
#define zng_deflateBound ppa_zng_deflateBound
#define zng_deflateCopy ppa_zng_deflateCopy
#define zng_deflate_copyright ppa_zng_deflate_copyright
#define zng_deflateEnd ppa_zng_deflateEnd
#define zng_deflateGetDictionary ppa_zng_deflateGetDictionary
#define zng_deflateGetParams ppa_zng_deflateGetParams
#define zng_deflateInit ppa_zng_deflateInit
#define zng_deflateInit_ ppa_zng_deflateInit_
#define zng_deflateInit2 ppa_zng_deflateInit2
#define zng_deflateInit2_ ppa_zng_deflateInit2_
#define zng_deflateParams ppa_zng_deflateParams
#define zng_deflatePending ppa_zng_deflatePending
#define zng_deflatePrime ppa_zng_deflatePrime
#define zng_deflateReset ppa_zng_deflateReset
#define zng_deflateResetKeep ppa_zng_deflateResetKeep
#define zng_deflateSetDictionary ppa_zng_deflateSetDictionary
#define zng_deflateSetHeader ppa_zng_deflateSetHeader
#define zng_deflateSetParams ppa_zng_deflateSetParams
#define zng_deflateTune ppa_zng_deflateTune
#define zng_dist_code ppa_zng_dist_code
#define zng_fill_window ppa_zng_fill_window
#define zng_flush_pending ppa_zng_flush_pending
#define zng_free_aligned ppa_zng_free_aligned
#define zng_length_code ppa_zng_length_code
#define zng_tr_align ppa_zng_tr_align
#define zng_tr_flush_bits ppa_zng_tr_flush_bits
#define zng_tr_flush_block ppa_zng_tr_flush_block
#define zng_tr_init ppa_zng_tr_init
#define zng_tr_stored_block ppa_zng_tr_stored_block
#define zng_vstring ppa_zng_vstring
#define zng_zcalloc ppa_zng_zcalloc
#define zng_zcfree ppa_zng_zcfree
#define zng_z_errmsg ppa_zng_z_errmsg
#define zng_zError ppa_zng_zError
#define zng_zlibCompileFlags ppa_zng_zlibCompileFlags
#endif
