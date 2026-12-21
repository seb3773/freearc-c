/* lz6hc2_kinds.h: the token layout of hc v2 (lz6_HC2_format.md section 4). Shared by the generator (lz6hc2_gentab.c), the
 * decoder table it writes (lz6hc2_tab.h) and the encoder. Changing this table changes the format: rerun
 * `make -C lib tab` to regenerate lz6hc2_tab.h (`make -C lib tabcheck` and CI fail while they disagree). */
#ifndef LZ6HC2_KINDS_H
#define LZ6HC2_KINDS_H
enum { LZ6HC2_K_REP0 = 0, LZ6HC2_K_REP1 = 1, LZ6HC2_K_O8 = 2, LZ6HC2_K_O16 = 3, LZ6HC2_K_O24 = 4, LZ6HC2_NK = 5 };
/* nll literal-length codes (the last one = extended), nml match-length codes (the last one = extended), literal
 * length base llb, minimum match mm, osz offset bytes in the side stream. Codes are assigned kind after kind:
 * token = base(kind) + llcode * nml + mlcode, and all 256 codes are used. */
typedef struct { unsigned char nll, nml, llb, mm, osz; } LZ6HC2_kinddesc;
static const LZ6HC2_kinddesc LZ6HC2_KD[LZ6HC2_NK] = {
    { 4, 16, 1, 3, 0 },   /* rep0: tokens   0..63  */
    { 4,  8, 0, 3, 0 },   /* rep1: tokens  64..95  */
    { 4,  8, 0, 3, 1 },   /* o8  : tokens  96..127 */
    { 4, 16, 0, 4, 2 },   /* o16 : tokens 128..191 */
    { 4, 16, 0, 5, 3 },   /* o24 : tokens 192..255 */
};
#endif
