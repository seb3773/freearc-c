#include "C_Encryption.h"
#include <ctype.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

extern "C" {
#define LTC_NO_CIPHERS
#define   LTC_BLOWFISH
#define   LTC_RIJNDAEL
#define     ENCRYPT_ONLY
#define   LTC_TWOFISH
#define   LTC_SERPENT
#define LTC_NO_HASHES
#define   LTC_SHA1
#define   LTC_SHA512
#define LTC_NO_MATH
#define LTC_NO_TEST
#include "ciphers/aes/aes.c"
#include "ciphers/blowfish.c"
#include "ciphers/twofish/twofish.c"
#include "ciphers/serpent.c"
#include "crypt/crypt_argchk.c"
#include "crypt/crypt_cipher_descriptor.c"
#include "crypt/crypt_cipher_is_valid.c"
#include "crypt/crypt_find_cipher.c"
#include "crypt/crypt_find_hash.c"
#include "crypt/crypt_find_prng.c"
#include "crypt/crypt_hash_descriptor.c"
#include "crypt/crypt_hash_is_valid.c"
#include "crypt/crypt_prng_descriptor.c"
#include "crypt/crypt_prng_is_valid.c"
#include "crypt/crypt_register_cipher.c"
#include "crypt/crypt_register_hash.c"
#include "crypt/crypt_register_prng.c"
#include "hashes/helper/hash_memory.c"
#include "hashes/sha1.c"
#include "hashes/sha2/sha512.c"
#include "mac/hmac/hmac_done.c"
#include "mac/hmac/hmac_init.c"
#include "mac/hmac/hmac_memory.c"
#include "mac/hmac/hmac_process.c"
#include "misc/error_to_string.c"
#include "misc/pkcs5/pkcs_5_2.c"
#include "misc/zeromem.c"
#include "modes/ctr/ctr_decrypt.c"
#include "modes/ctr/ctr_done.c"
#include "modes/ctr/ctr_encrypt.c"
#include "modes/ctr/ctr_start.c"
#include "modes/cfb/cfb_decrypt.c"
#include "modes/cfb/cfb_done.c"
#include "modes/cfb/cfb_encrypt.c"
#include "modes/cfb/cfb_start.c"
#include "prngs/fortuna.c"
#include "modern_crypto.h"
}
#include "aes_ni_accel.h"

extern "C" int systemRandomData (char *rand_buf, int rand_size);

/*-------------------------------------------------*/
/* Runtime decompression memory limit (-ld)        */
/*-------------------------------------------------*/

static uint64 g_enc_decomp_mem_limit = 0;

void SetEncryptionRuntimeDecompLimit (uint64 limit)
{
    g_enc_decomp_mem_limit = limit;
}

uint64 GetEncryptionRuntimeDecompLimit (void)
{
    return g_enc_decomp_mem_limit;
}

/*-------------------------------------------------*/
/* LibTomCrypt registration                        */
/*-------------------------------------------------*/

static int s_aes_cipher_idx = -1;

int register_all()
{
    register_cipher (&aes_enc_desc);
    s_aes_cipher_idx = find_cipher ("aes");
    register_cipher (&blowfish_desc);
    register_cipher (&serpent_desc);
    register_cipher (&twofish_desc);
    register_hash (&sha1_desc);
    register_hash (&sha512_desc);
    return 0;
}
int call_register_all = register_all();

int fortuna_size (void)
{
    return sizeof(prng_state);
}


/*-------------------------------------------------*/
/* Legacy encryption modes (CTR, CFB) + GCM (AEAD) */
/*-------------------------------------------------*/

enum {
    ENC_MODE_CTR = 0,
    ENC_MODE_CFB = 1,
    ENC_MODE_GCM = 2
};

enum {
    ENC_KDF_PBKDF2   = 0,
    ENC_KDF_ARGON2ID = 1
};

#define ENC_ARGON2_DEFAULT_MEM_KIB  65536
#define ENC_ARGON2_DEFAULT_TIME     3
#define ENC_ARGON2_DEFAULT_LANES    1
#define ENC_ARGON2_MIN_MEM_KIB      8
#define ENC_ARGON2_MAX_MEM_KIB      2097152 /* 2 GiB cap */
#define ENC_ARGON2_MAX_TIME         64
#define ENC_ARGON2_MAX_LANES        16
#define ENC_ARGON2_DEFAULT_DECODE_CAP_KIB 262144 /* 256 MiB default cap without -ld */
#define ENC_ARGON2_DEFAULT_MAX_TIME 16
#define ENC_PBKDF2_DEFAULT_MAX_ITER 2000000
#define ENC_ARGON2_SALT_SIZE        16

struct EncryptionMode
{
    int mode;
    symmetric_CTR ctr;
    symmetric_CFB cfb;

    EncryptionMode (int _mode) {mode = _mode;}

    char *name()
    {
        switch (mode) {
        case ENC_MODE_CTR: return (char*)"ctr";
        case ENC_MODE_CFB: return (char*)"cfb";
        case ENC_MODE_GCM: return (char*)"gcm";
        default: return (char*)"unknown";
        }
    }

    int start (int cipher, BYTE *iv, BYTE *key, int keysize, int rounds)
    {
        switch (mode) {
        case ENC_MODE_CTR: return ctr_start (cipher, iv, key, keysize, rounds, CTR_COUNTER_LITTLE_ENDIAN, &ctr);
        case ENC_MODE_CFB: return cfb_start (cipher, iv, key, keysize, rounds, &cfb);
        default: return CRYPT_ERROR;
        }
    }

    int encrypt (BYTE *pt, BYTE *ct, int len)
    {
        switch (mode) {
        case ENC_MODE_CTR: return ctr_encrypt(pt, ct, len, &ctr);
        case ENC_MODE_CFB: return cfb_encrypt(pt, ct, len, &cfb);
        default: return CRYPT_ERROR;
        }
    }

    int decrypt (BYTE *pt, BYTE *ct, int len)
    {
        switch (mode) {
        case ENC_MODE_CTR: return ctr_decrypt(pt, ct, len, &ctr);
        case ENC_MODE_CFB: return cfb_decrypt(pt, ct, len, &cfb);
        default: return CRYPT_ERROR;
        }
    }

    int done()
    {
        switch (mode) {
        case ENC_MODE_CTR: return ctr_done (&ctr);
        case ENC_MODE_CFB: return cfb_done (&cfb);
        default: return CRYPT_ERROR;
        }
    }
};

int find_mode (char *name)
{
    if (strequ(name,"ctr"))  return ENC_MODE_CTR;
    if (strequ(name,"cfb"))  return ENC_MODE_CFB;
    if (strequ(name,"gcm"))  return ENC_MODE_GCM;
    else                     return -1;
}


/*-------------------------------------------------*/
/* Argon2id KDF session cache (thread-safe, wiped) */
/*-------------------------------------------------*/

struct KdfCacheEntry {
    int      valid;
    int      from_encrypt;
    int      kdf;
    int      numIterations;
    int      m_kib;
    int      t_cost;
    int      lanes;
    int      keySize;
    int      saltSize;
    uint8_t  pwd_digest[32];
    uint8_t  salt[MAXKEYSIZE];
    uint8_t  material[MAXKEYSIZE + 8];
};

#define KDF_CACHE_SLOTS 4

static KdfCacheEntry g_kdf_cache[KDF_CACHE_SLOTS];
static int           g_kdf_cache_next = 0;
static int           g_kdf_pepper_ready = 0;
static uint8_t       g_kdf_pepper[32];

#ifdef _WIN32
static volatile LONG g_kdf_spin = 0;
struct KdfCacheGuard {
    KdfCacheGuard()  { while (InterlockedCompareExchange(&g_kdf_spin, 1, 0) != 0) Sleep(0); }
    ~KdfCacheGuard() { InterlockedExchange(&g_kdf_spin, 0); }
};
#else
static pthread_mutex_t g_kdf_mtx = PTHREAD_MUTEX_INITIALIZER;
struct KdfCacheGuard {
    KdfCacheGuard()  { pthread_mutex_lock(&g_kdf_mtx); }
    ~KdfCacheGuard() { pthread_mutex_unlock(&g_kdf_mtx); }
};
#endif

static void clear_kdf_cache_atexit(void)
{
#ifdef _WIN32
    if (InterlockedCompareExchange(&g_kdf_spin, 1, 0) != 0)
        return;
#else
    if (pthread_mutex_trylock(&g_kdf_mtx) != 0)
        return;
#endif
    mc_secure_zero(g_kdf_cache, sizeof(g_kdf_cache));
    mc_secure_zero(g_kdf_pepper, sizeof(g_kdf_pepper));
    g_kdf_pepper_ready = 0;
    g_kdf_cache_next = 0;
#ifdef _WIN32
    InterlockedExchange(&g_kdf_spin, 0);
#else
    pthread_mutex_unlock(&g_kdf_mtx);
#endif
}

static int kdf_hash_password_locked(const BYTE *pwd, int pwdSize, uint8_t out_digest[32])
{
    if (g_kdf_pepper_ready < 0)
        return 0;
    if (!g_kdf_pepper_ready) {
        if (systemRandomData((char*)g_kdf_pepper, sizeof(g_kdf_pepper)) != (int)sizeof(g_kdf_pepper)) {
            g_kdf_pepper_ready = -1;
            return 0;
        }
        g_kdf_pepper_ready = 1;
        atexit(clear_kdf_cache_atexit);
    }
    mc_blake2b(out_digest, 32, pwd ? pwd : (const uint8_t*)"", (size_t)(pwdSize > 0 ? pwdSize : 0),
               g_kdf_pepper, sizeof(g_kdf_pepper));
    return 1;
}

static int kdf_cache_lookup(const BYTE *pwd, int pwdSize, int kdf, int numIterations,
                            int m_kib, int t_cost, int lanes,
                            int keySize, const BYTE *salt, int saltSize,
                            BYTE *out_salt, int *out_saltSize, BYTE *out_material)
{
    KdfCacheGuard guard;
    uint8_t digest[32];
    if (!kdf_hash_password_locked(pwd, pwdSize, digest))
        return 0;
    int found = 0;
    for (int i = 0; i < KDF_CACHE_SLOTS; i++) {
        const KdfCacheEntry *e = &g_kdf_cache[i];
        if (!e->valid) continue;
        if (e->kdf != kdf || e->numIterations != numIterations ||
            e->m_kib != m_kib || e->t_cost != t_cost || e->lanes != lanes || e->keySize != keySize)
            continue;
        if (mc_ct_memcmp(e->pwd_digest, digest, 32) != 0)
            continue;
        if (salt != NULL) {
            if (e->saltSize != saltSize || mc_ct_memcmp(e->salt, salt, (size_t)saltSize) != 0)
                continue;
        } else if (!e->from_encrypt) {
            continue;
        }
        if (out_salt && out_saltSize) {
            memcpy(out_salt, e->salt, (size_t)e->saltSize);
            *out_saltSize = e->saltSize;
        }
        memcpy(out_material, e->material, (size_t)(keySize + 2));
        found = 1;
        break;
    }
    mc_secure_zero(digest, sizeof(digest));
    return found;
}

static void kdf_cache_store(const BYTE *pwd, int pwdSize, int kdf, int numIterations,
                            int m_kib, int t_cost, int lanes,
                            int keySize, const BYTE *salt, int saltSize, const BYTE *material,
                            int from_encrypt)
{
    KdfCacheGuard guard;
    KdfCacheEntry *slot = &g_kdf_cache[g_kdf_cache_next];
    g_kdf_cache_next = (g_kdf_cache_next + 1) % KDF_CACHE_SLOTS;
    mc_secure_zero(slot, sizeof(*slot));
    slot->kdf           = kdf;
    slot->numIterations = numIterations;
    slot->m_kib         = m_kib;
    slot->t_cost   = t_cost;
    slot->lanes    = lanes;
    slot->keySize  = keySize;
    slot->saltSize = saltSize;
    slot->from_encrypt = from_encrypt ? 1 : 0;
    if (!kdf_hash_password_locked(pwd, pwdSize, slot->pwd_digest)) {
        mc_secure_zero(slot, sizeof(*slot));
        return;
    }
    memcpy(slot->salt, salt, (size_t)saltSize);
    memcpy(slot->material, material, (size_t)(keySize + 2));
    slot->valid = 1;
}


/*-------------------------------------------------*/
/* KDF & Streaming Cipher Routines                 */
/*-------------------------------------------------*/

int Pbkdf2HmacChecked (const BYTE *pwd, int pwdSize, const BYTE *salt, int saltSize,
                       int numIterations, BYTE *key, int keySize)
{
    int hash = find_hash("sha512");
    if (hash < 0) return FREEARC_ERRCODE_GENERAL;
    unsigned long ulKeySize = (unsigned long)keySize;
    int rc = pkcs_5_alg2 (pwd, pwdSize, salt, saltSize, numIterations, hash, key, &ulKeySize);
    if (rc != CRYPT_OK || ulKeySize != (unsigned long)keySize) {
        mc_secure_zero (key, (size_t)keySize);
        return (rc == CRYPT_MEM) ? FREEARC_ERRCODE_NOT_ENOUGH_MEMORY : FREEARC_ERRCODE_GENERAL;
    }
    return FREEARC_OK;
}

void Pbkdf2Hmac (const BYTE *pwd, int pwdSize, const BYTE *salt, int saltSize,
                 int numIterations, BYTE *key, int keySize)
{
    (void)Pbkdf2HmacChecked (pwd, pwdSize, salt, saltSize, numIterations, key, keySize);
}

static void ltc_aes_ecb_encrypt_cb (const uint8_t in[16], uint8_t out[16], void *ctx)
{
    aes_enc_desc.ecb_encrypt (in, out, (symmetric_key *)ctx);
}

static int docrypt_gcm (enum TEncrypt DoEncryption, BYTE *key, int keysize, BYTE *base_iv,
                        CALLBACK_FUNC *callback, void *auxdata)
{
    if (keysize != 16 && keysize != 24 && keysize != 32)
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;

#if FREEARC_HAVE_AESNI_BUILD
    const int use_ni = fa_cpu_has_aesni_pclmul();
    fa_aesni_key ni_key;
    __m128i ni_h_ref = _mm_setzero_si128();
    if (use_ni) {
        if (fa_aesni_key_init (&ni_key, key, keysize) != 0)
            return FREEARC_ERRCODE_INVALID_COMPRESSOR;
        ni_h_ref = fa_gcm_bswap128 (fa_aesni_encrypt_blk (&ni_key, _mm_setzero_si128()));
    }
#else
    const int use_ni = 0;
#endif

    symmetric_key skey;
    mc_gcm_ctx gcm;
    if (!use_ni) {
        if (aes_enc_desc.setup (key, keysize, 0, &skey) != CRYPT_OK)
            return FREEARC_ERRCODE_INVALID_COMPRESSOR;
        mc_gcm_init (&gcm, ltc_aes_ecb_encrypt_cb, &skey);
    }

    int rc = FREEARC_OK;
    uint64_t chunk_idx = 0;

    if (DoEncryption == ENCRYPT)
    {
#ifndef FREEARC_DECOMPRESS_ONLY
        const size_t IN_CAP  = MC_GCM_CHUNK_SIZE + 1u;
        const size_t OUT_CAP = MC_GCM_CHUNK_SIZE + MC_GCM_TAG_SIZE;
        uint8_t *inbuf  = (uint8_t *)malloc (IN_CAP);
        uint8_t *outbuf = (uint8_t *)malloc (OUT_CAP);
        if (!inbuf || !outbuf) {
            free (inbuf); free (outbuf);
#if FREEARC_HAVE_AESNI_BUILD
            if (use_ni) mc_secure_zero (&ni_key, sizeof(ni_key));
#endif
            if (!use_ni) {
                mc_secure_zero (&gcm, sizeof(gcm));
                aes_enc_desc.done (&skey);
                mc_secure_zero (&skey, sizeof(skey));
            }
            return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        }

        size_t have = 0;
        for (;;)
        {
            while (have < IN_CAP) {
                int n = callback ("read", inbuf + have, (int)(IN_CAP - have), auxdata);
                if (n < 0) { rc = n; goto enc_done; }
                if (n == 0) break;
                have += (size_t)n;
            }

            uint8_t chunk_iv[12], aad[9];
            if (have == IN_CAP) {
                mc_gcm_chunk_iv_aad (base_iv, chunk_idx, 0, chunk_iv, aad);
#if FREEARC_HAVE_AESNI_BUILD
                if (use_ni)
                    fa_aesni_gcm_crypt_and_tag (&ni_key, ni_h_ref, 1, chunk_iv, aad, sizeof(aad),
                                                inbuf, outbuf, MC_GCM_CHUNK_SIZE, outbuf + MC_GCM_CHUNK_SIZE);
                else
#endif
                    mc_gcm_encrypt (&gcm, chunk_iv, aad, sizeof(aad),
                                    inbuf, outbuf, MC_GCM_CHUNK_SIZE, outbuf + MC_GCM_CHUNK_SIZE);
                int w = callback ("write", outbuf, (int)(MC_GCM_CHUNK_SIZE + MC_GCM_TAG_SIZE), auxdata);
                if (w < 0) { rc = w; goto enc_done; }
                inbuf[0] = inbuf[MC_GCM_CHUNK_SIZE];
                have = 1;
                chunk_idx++;
            } else {
                mc_gcm_chunk_iv_aad (base_iv, chunk_idx, 1, chunk_iv, aad);
#if FREEARC_HAVE_AESNI_BUILD
                if (use_ni)
                    fa_aesni_gcm_crypt_and_tag (&ni_key, ni_h_ref, 1, chunk_iv, aad, sizeof(aad),
                                                inbuf, outbuf, have, outbuf + have);
                else
#endif
                    mc_gcm_encrypt (&gcm, chunk_iv, aad, sizeof(aad),
                                    inbuf, outbuf, have, outbuf + have);
                int w = callback ("write", outbuf, (int)(have + MC_GCM_TAG_SIZE), auxdata);
                if (w < 0) { rc = w; goto enc_done; }
                break;
            }
        }
enc_done:
        mc_secure_zero (inbuf, IN_CAP);
        mc_secure_zero (outbuf, OUT_CAP);
        free (inbuf);
        free (outbuf);
#else
        rc = FREEARC_ERRCODE_ONLY_DECOMPRESS;
#endif
    }
    else
    {
        const size_t IN_CAP  = MC_GCM_CHUNK_SIZE + MC_GCM_TAG_SIZE + 1u;
        const size_t OUT_CAP = MC_GCM_CHUNK_SIZE;
        uint8_t *inbuf  = (uint8_t *)malloc (IN_CAP);
        uint8_t *outbuf = (uint8_t *)malloc (OUT_CAP);
        if (!inbuf || !outbuf) {
            free (inbuf); free (outbuf);
#if FREEARC_HAVE_AESNI_BUILD
            if (use_ni) mc_secure_zero (&ni_key, sizeof(ni_key));
#endif
            if (!use_ni) {
                mc_secure_zero (&gcm, sizeof(gcm));
                aes_enc_desc.done (&skey);
                mc_secure_zero (&skey, sizeof(skey));
            }
            return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        }

        size_t have = 0;
        for (;;)
        {
            while (have < IN_CAP) {
                int n = callback ("read", inbuf + have, (int)(IN_CAP - have), auxdata);
                if (n < 0) { rc = n; goto dec_done; }
                if (n == 0) break;
                have += (size_t)n;
            }

            uint8_t chunk_iv[12], aad[9];
            if (have == IN_CAP) {
                mc_gcm_chunk_iv_aad (base_iv, chunk_idx, 0, chunk_iv, aad);
#if FREEARC_HAVE_AESNI_BUILD
                if (use_ni) {
                    uint8_t calc_tag[16];
                    fa_aesni_gcm_crypt_and_tag (&ni_key, ni_h_ref, 0, chunk_iv, aad, sizeof(aad),
                                                inbuf, outbuf, MC_GCM_CHUNK_SIZE, calc_tag);
                    int bad = mc_ct_memcmp (calc_tag, inbuf + MC_GCM_CHUNK_SIZE, 16);
                    mc_secure_zero (calc_tag, sizeof(calc_tag));
                    if (bad) {
                        mc_secure_zero (outbuf, MC_GCM_CHUNK_SIZE);
                        rc = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                        goto dec_done;
                    }
                } else
#endif
                if (mc_gcm_decrypt (&gcm, chunk_iv, aad, sizeof(aad),
                                    inbuf, outbuf, MC_GCM_CHUNK_SIZE, inbuf + MC_GCM_CHUNK_SIZE) != 0) {
                    rc = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                    goto dec_done;
                }
                int w = callback ("write", outbuf, (int)MC_GCM_CHUNK_SIZE, auxdata);
                if (w < 0) { rc = w; goto dec_done; }
                inbuf[0] = inbuf[MC_GCM_CHUNK_SIZE + MC_GCM_TAG_SIZE];
                have = 1;
                chunk_idx++;
            } else {
                if (have < MC_GCM_TAG_SIZE) {
                    rc = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                    goto dec_done;
                }
                size_t ct_len = have - MC_GCM_TAG_SIZE;
                mc_gcm_chunk_iv_aad (base_iv, chunk_idx, 1, chunk_iv, aad);
#if FREEARC_HAVE_AESNI_BUILD
                if (use_ni) {
                    uint8_t calc_tag[16];
                    fa_aesni_gcm_crypt_and_tag (&ni_key, ni_h_ref, 0, chunk_iv, aad, sizeof(aad),
                                                inbuf, outbuf, ct_len, calc_tag);
                    int bad = mc_ct_memcmp (calc_tag, inbuf + ct_len, 16);
                    mc_secure_zero (calc_tag, sizeof(calc_tag));
                    if (bad) {
                        if (ct_len > 0) mc_secure_zero (outbuf, ct_len);
                        rc = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                        goto dec_done;
                    }
                } else
#endif
                if (mc_gcm_decrypt (&gcm, chunk_iv, aad, sizeof(aad),
                                    inbuf, outbuf, ct_len, inbuf + ct_len) != 0) {
                    rc = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                    goto dec_done;
                }
                if (ct_len > 0) {
                    int w = callback ("write", outbuf, (int)ct_len, auxdata);
                    if (w < 0) { rc = w; goto dec_done; }
                }
                break;
            }
        }
dec_done:
        mc_secure_zero (inbuf, IN_CAP);
        mc_secure_zero (outbuf, OUT_CAP);
        free (inbuf);
        free (outbuf);
    }

#if FREEARC_HAVE_AESNI_BUILD
    if (use_ni) {
        mc_secure_zero (&ni_key, sizeof(ni_key));
        mc_secure_zero (&ni_h_ref, sizeof(ni_h_ref));
    }
#endif
    if (!use_ni) {
        mc_secure_zero (&gcm, sizeof(gcm));
        aes_enc_desc.done (&skey);
        mc_secure_zero (&skey, sizeof(skey));
    }
    return rc;
}

int docrypt (enum TEncrypt DoEncryption, int cipher, int mode, BYTE *key, int keysize, int rounds, BYTE *iv,
             CALLBACK_FUNC *callback, void *auxdata)
{
    if (mode == ENC_MODE_GCM)
        return docrypt_gcm (DoEncryption, key, keysize, iv, callback, auxdata);

#if FREEARC_HAVE_AESNI_BUILD
    if (mode == ENC_MODE_CTR && cipher == s_aes_cipher_idx &&
        (keysize == 16 || keysize == 24 || keysize == 32) &&
        (rounds == 0 || rounds == 10 + (keysize - 16) / 4) &&
        fa_cpu_has_aesni ())
    {
        fa_aesni_ctr_ctx ni_ctr;
        fa_aesni_ctr_le_start (&ni_ctr, key, keysize, iv);
        int InSize = FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        int RemainderSize = 0;
        BYTE* Buf = (BYTE*)malloc(LARGE_BUFFER_SIZE);
        if (!Buf) {
            mc_secure_zero (&ni_ctr, sizeof(ni_ctr));
            return InSize;
        }
        while ( (InSize = callback ("read", Buf+RemainderSize, LARGE_BUFFER_SIZE-RemainderSize, auxdata)) >= 0 )
        {
            if ((InSize+=RemainderSize)==0)     break;
            fa_aesni_ctr_le_crypt (&ni_ctr, Buf, Buf, (size_t)InSize);
            int OutSize = InSize, x;
            if( (x=callback("write",Buf,OutSize,auxdata))<0 )   {InSize=x; break;}
            RemainderSize = InSize-OutSize;
            if (RemainderSize>0)                memmove (Buf, Buf+OutSize, RemainderSize);
        }
        mc_secure_zero (&ni_ctr, sizeof(ni_ctr));
        mc_secure_zero (Buf, LARGE_BUFFER_SIZE);
        free (Buf);
        return InSize;
    }
#endif

    EncryptionMode encryptor(mode);
    bool started = false;
    int InSize = FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
    int RemainderSize = 0;
    BYTE* Buf = NULL;
    if (encryptor.start (cipher, iv, key, keysize, rounds) != CRYPT_OK) {
        InSize = FREEARC_ERRCODE_INVALID_COMPRESSOR;
        goto Exit;
    }
    started = true;
    Buf = (BYTE*)malloc(LARGE_BUFFER_SIZE);
    if (!Buf)   goto Exit;

    while ( (InSize = callback ("read", Buf+RemainderSize, LARGE_BUFFER_SIZE-RemainderSize, auxdata)) >= 0 )
    {
        if ((InSize+=RemainderSize)==0)     break;

        int crypt_err = (DoEncryption==ENCRYPT)
          ? encryptor.encrypt(Buf, Buf, InSize)
          : encryptor.decrypt(Buf, Buf, InSize);
        if (crypt_err != CRYPT_OK) { InSize = FREEARC_ERRCODE_GENERAL; break; }

        int OutSize = InSize, x;
        if( (x=callback("write",Buf,OutSize,auxdata))<0 )   {InSize=x; break;}
        RemainderSize = InSize-OutSize;
        if (RemainderSize>0)                memmove (Buf, Buf+OutSize, RemainderSize);
    }
Exit:
    if (started) encryptor.done();
    mc_secure_zero (&encryptor, sizeof(encryptor));
    if (Buf) {
        mc_secure_zero (Buf, LARGE_BUFFER_SIZE);
        free (Buf);
    }
    return InSize;
}


/*-------------------------------------------------*/
/* ENCRYPTION_METHOD implementation                */
/*-------------------------------------------------*/

ENCRYPTION_METHOD::ENCRYPTION_METHOD()
{
    cipher         = -1;
    mode           = -1;
    kdf            = ENC_KDF_PBKDF2;
    argon2_mem_kib = ENC_ARGON2_DEFAULT_MEM_KIB;
    argon2_time    = ENC_ARGON2_DEFAULT_TIME;
    argon2_lanes   = ENC_ARGON2_DEFAULT_LANES;
    numIterations  = 1000;
    rounds         = 0;
    keySize        = -1;
    ivSize         = -1;
    strcpy(key,  "");
    strcpy(iv,   "");
    strcpy(salt, "");
    strcpy(code, "");
}

ENCRYPTION_METHOD::~ENCRYPTION_METHOD()
{
    mc_secure_zero(key,  sizeof(key));
    mc_secure_zero(iv,   sizeof(iv));
    mc_secure_zero(salt, sizeof(salt));
    mc_secure_zero(code, sizeof(code));
}

int ENCRYPTION_METHOD::doit (char *what, int param, void *data, CALLBACK_FUNC *callback)
{
         if (strequ (what, "encryption?"))    return 1;
    else if (strequ (what, "keySize"))        return keySize;
    else if (strequ (what, "ivSize"))         return ivSize;
    else if (strequ (what, "numIterations"))  return numIterations;
    else                                      return COMPRESSION_METHOD::doit (what, param, data, callback);
}

static int decode16_hex_val (char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static size_t decode16_bounded (const char *src, BYTE *dst, size_t dst_cap)
{
    size_t n = 0;
    for ( ; src[0] && src[1] && n < dst_cap; src += 2) {
        int hi = decode16_hex_val(src[0]);
        int lo = decode16_hex_val(src[1]);
        if (hi < 0 || lo < 0) return (size_t)-1;
        dst[n++] = (BYTE)((hi << 4) | lo);
    }
    if (src[0] != '\0') return (size_t)-1;
    return n;
}

static void decode16 (char *src, BYTE *dst)
{
    for( ; src[0] && src[1]; src+=2)
        *dst++ = char2int(src[0]) * 16 + char2int(src[1]);
}

static void encode16 (BYTE *src, int n, char *dst)
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < n; i++)
    {
        dst[i*2]   = hex[src[i] >> 4];
        dst[i*2+1] = hex[src[i] & 15];
    }
    dst[n*2] = 0;
}


int ENCRYPTION_METHOD::decompress (CALLBACK_FUNC *callback, void *auxdata)
{
    int klen = (int)strlen(key) / 2;
    int ilen = (int)strlen(iv)  / 2;
    if (klen <= 0 || klen > MAXKEYSIZE || ilen != ivSize)
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    BYTE key_bytes[MAXKEYSIZE], iv_bytes[MAXKEYSIZE];
    if (decode16_bounded(key, key_bytes, sizeof(key_bytes)) != (size_t)klen ||
        decode16_bounded(iv,  iv_bytes,  sizeof(iv_bytes))  != (size_t)ivSize) {
        mc_secure_zero (key_bytes, sizeof(key_bytes));
        mc_secure_zero (iv_bytes,  sizeof(iv_bytes));
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }
    int rc = docrypt (DECRYPT, cipher, mode, key_bytes, klen, rounds, iv_bytes, callback, auxdata);
    mc_secure_zero (key_bytes, sizeof(key_bytes));
    mc_secure_zero (iv_bytes,  sizeof(iv_bytes));
    return rc;
}

#ifndef FREEARC_DECOMPRESS_ONLY

extern "C" int GenerateEncryptionMethodEx (char *algorithm, const char *password, size_t pwd_len, char *out_method)
{
    if (!algorithm || !*algorithm)
        algorithm = (char*)"aes-256/ctr";
    COMPRESSION_METHOD *cm = ParseCompressionMethod (algorithm);
    if (!cm)
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    if (cm->doit ((char*)"encryption?", 0, NULL, NULL) != 1)
    {
        delete cm;
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }
    ENCRYPTION_METHOD *e = (ENCRYPTION_METHOD*) cm;
    // Reject KDF parameters that the decoder will always refuse without explicit override.
    if (e->kdf == ENC_KDF_ARGON2ID)
    {
        if (e->argon2_time > ENC_ARGON2_DEFAULT_MAX_TIME ||
            e->argon2_mem_kib > ENC_ARGON2_DEFAULT_DECODE_CAP_KIB)
        {
            delete cm;
            return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        }
    }
    else if (e->numIterations > ENC_PBKDF2_DEFAULT_MAX_ITER)
    {
        delete cm;
        return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
    }
    int keySize = e->keySize;
    int ivSize  = e->ivSize;
    if (keySize <= 0 || keySize > MAXKEYSIZE || ivSize <= 0 || ivSize > MAXKEYSIZE)
    {
        delete cm;
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }

    BYTE iv[MAXKEYSIZE], salt[MAXKEYSIZE], material[MAXKEYSIZE + 8];
    if (systemRandomData ((char*)iv, ivSize) != ivSize)
    {
        delete cm;
        return FREEARC_ERRCODE_READ;
    }

    if (pwd_len > (size_t)INT_MAX)
    {
        mc_secure_zero (iv, sizeof(iv));
        delete cm;
        return FREEARC_ERRCODE_GENERAL;
    }
    int pwdSize  = password ? (int)pwd_len : 0;
    int saltSize = (e->kdf == ENC_KDF_ARGON2ID) ? ENC_ARGON2_SALT_SIZE : keySize;

    if (e->kdf == ENC_KDF_ARGON2ID)
    {
        int cached_saltSize = 0;
        if (kdf_cache_lookup ((const BYTE*)(password ? password : ""), pwdSize,
                              ENC_KDF_ARGON2ID, 0,
                              e->argon2_mem_kib, e->argon2_time, e->argon2_lanes, keySize,
                              NULL, 0, salt, &cached_saltSize, material) &&
            cached_saltSize == saltSize)
        {
            /* Reuse session salt & derived key; fresh random IV is already generated per block. */
        }
        else
        {
            if (systemRandomData ((char*)salt, saltSize) != saltSize)
            {
                mc_secure_zero (iv, sizeof(iv));
                delete cm;
                return FREEARC_ERRCODE_READ;
            }
            int krc = mc_argon2id ((const uint8_t*)(password ? password : ""), (size_t)pwdSize,
                                   salt, (size_t)saltSize,
                                   (uint32_t)e->argon2_time, (uint32_t)e->argon2_mem_kib,
                                   (uint32_t)e->argon2_lanes, material, (uint32_t)(keySize + 2));
            if (krc != 0)
            {
                mc_secure_zero (iv, sizeof(iv));
                mc_secure_zero (salt, sizeof(salt));
                mc_secure_zero (material, sizeof(material));
                delete cm;
                return krc == -2 ? FREEARC_ERRCODE_NOT_ENOUGH_MEMORY : FREEARC_ERRCODE_INVALID_COMPRESSOR;
            }
            kdf_cache_store ((const BYTE*)(password ? password : ""), pwdSize,
                             ENC_KDF_ARGON2ID, 0,
                             e->argon2_mem_kib, e->argon2_time, e->argon2_lanes, keySize,
                             salt, saltSize, material, 1);
        }
    }
    else
    {
        int cached_saltSize = 0;
        if (kdf_cache_lookup ((const BYTE*)(password ? password : ""), pwdSize,
                              ENC_KDF_PBKDF2, e->numIterations,
                              0, 0, 0, keySize,
                              NULL, 0, salt, &cached_saltSize, material) &&
            cached_saltSize == saltSize)
        {
            /* Reuse session salt & derived key; fresh random IV is generated per block. */
        }
        else
        {
            if (systemRandomData ((char*)salt, saltSize) != saltSize)
            {
                mc_secure_zero (iv, sizeof(iv));
                delete cm;
                return FREEARC_ERRCODE_READ;
            }
            int krc = Pbkdf2HmacChecked ((const BYTE*)(password ? password : ""), pwdSize,
                                         salt, saltSize, e->numIterations, material, keySize + 2);
            if (krc != FREEARC_OK)
            {
                mc_secure_zero (iv, sizeof(iv));
                mc_secure_zero (salt, sizeof(salt));
                mc_secure_zero (material, sizeof(material));
                delete cm;
                return krc;
            }
            kdf_cache_store ((const BYTE*)(password ? password : ""), pwdSize,
                             ENC_KDF_PBKDF2, e->numIterations,
                             0, 0, 0, keySize,
                             salt, saltSize, material, 1);
        }
    }

    encode16 (material, keySize, e->key);
    encode16 (iv, ivSize, e->iv);
    encode16 (salt, saltSize, e->salt);
    encode16 (material + keySize, 2, e->code);
    e->ShowCompressionMethod (out_method);
    mc_secure_zero (iv, sizeof(iv));
    mc_secure_zero (salt, sizeof(salt));
    mc_secure_zero (material, sizeof(material));
    mc_secure_zero (e->key, sizeof(e->key));
    mc_secure_zero (e->iv, sizeof(e->iv));
    mc_secure_zero (e->salt, sizeof(e->salt));
    mc_secure_zero (e->code, sizeof(e->code));
    delete cm;
    return FREEARC_OK;
}

extern "C" int GenerateEncryptionMethod (char *algorithm, char *password, char *out_method)
{
    return GenerateEncryptionMethodEx (algorithm, password, password ? strlen(password) : 0, out_method);
}

int ENCRYPTION_METHOD::compress (CALLBACK_FUNC *callback, void *auxdata)
{
    int klen = (int)strlen(key) / 2;
    int ilen = (int)strlen(iv)  / 2;
    if (klen <= 0 || klen > MAXKEYSIZE || ilen != ivSize)
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    BYTE key_bytes[MAXKEYSIZE], iv_bytes[MAXKEYSIZE];
    if (decode16_bounded(key, key_bytes, sizeof(key_bytes)) != (size_t)klen ||
        decode16_bounded(iv,  iv_bytes,  sizeof(iv_bytes))  != (size_t)ivSize) {
        mc_secure_zero (key_bytes, sizeof(key_bytes));
        mc_secure_zero (iv_bytes,  sizeof(iv_bytes));
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }
    int rc = docrypt (ENCRYPT, cipher, mode, key_bytes, klen, rounds, iv_bytes, callback, auxdata);
    mc_secure_zero (key_bytes, sizeof(key_bytes));
    mc_secure_zero (iv_bytes,  sizeof(iv_bytes));
    return rc;
}

void ENCRYPTION_METHOD::ShowCompressionMethod (char *buf)
{
    if (kdf == ENC_KDF_ARGON2ID)
    {
        if (rounds != 0)
            snprintf (buf, MAX_METHOD_STRLEN, "%s-%d/%s:a1:m%d:t%d:p%d:r%d%s%s%s%s%s%s%s%s"
                        , cipher_descriptor[cipher].name, keySize*8
                        , EncryptionMode(mode).name()
                        , argon2_mem_kib, argon2_time, argon2_lanes, rounds
                        , *key ?":k":"", key
                        , *iv  ?":i":"", iv
                        , *salt?":s":"", salt
                        , *code?":c":"", code);
        else
            snprintf (buf, MAX_METHOD_STRLEN, "%s-%d/%s:a1:m%d:t%d:p%d%s%s%s%s%s%s%s%s"
                        , cipher_descriptor[cipher].name, keySize*8
                        , EncryptionMode(mode).name()
                        , argon2_mem_kib, argon2_time, argon2_lanes
                        , *key ?":k":"", key
                        , *iv  ?":i":"", iv
                        , *salt?":s":"", salt
                        , *code?":c":"", code);
    }
    else
    {
        if (mode == ENC_MODE_GCM)
            snprintf (buf, MAX_METHOD_STRLEN, "%s-%d/%s:a0:n%d:r%d%s%s%s%s%s%s%s%s"
                        , cipher_descriptor[cipher].name, keySize*8
                        , EncryptionMode(mode).name()
                        , numIterations
                        , rounds
                        , *key ?":k":"", key
                        , *iv  ?":i":"", iv
                        , *salt?":s":"", salt
                        , *code?":c":"", code);
        else
            snprintf (buf, MAX_METHOD_STRLEN, "%s-%d/%s:n%d:r%d%s%s%s%s%s%s%s%s"
                        , cipher_descriptor[cipher].name, keySize*8
                        , EncryptionMode(mode).name()
                        , numIterations
                        , rounds
                        , *key ?":k":"", key
                        , *iv  ?":i":"", iv
                        , *salt?":s":"", salt
                        , *code?":c":"", code);
    }
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

static int parse_int_checked (char *s, int *error, int minv, int maxv)
{
    MemSize v = parseInt(s, error);
    if (*error || (uint64)v < (uint64)minv || (uint64)v > (uint64)maxv) {
        *error = 1;
        return 0;
    }
    return (int)v;
}

static int parse_argon2_mem_kib (char *s, int *error)
{
    if (!s || !*s) { *error = 1; return 0; }
    size_t len = strlen(s);
    char last = (char)tolower((unsigned char)s[len - 1]);
    if (last == 'k' || last == 'm' || last == 'g' || last == 'b') {
        MemSize bytes = parseMem(s, error);
        if (*error || bytes < (MemSize)ENC_ARGON2_MIN_MEM_KIB * 1024u) { *error = 1; return 0; }
        uint64 kib = ((uint64)bytes + 1023ULL) / 1024ULL;
        if (kib > (uint64)ENC_ARGON2_MAX_MEM_KIB) { *error = 1; return 0; }
        return (int)kib;
    }
    return parse_int_checked(s, error, 8, ENC_ARGON2_MAX_MEM_KIB);
}

COMPRESSION_METHOD* parse_ENCRYPTION (char** parameters)
{
    int error = 0;

    char local_method[MAX_METHOD_STRLEN];
    strncopy (local_method, parameters[0], MAX_METHOD_STRLEN);

    char *parts[3];
    split (local_method, '/', parts, 3);
    int mode    = parts[1]? find_mode(parts[1]) : ENC_MODE_CTR;

    split (local_method, '-', parts, 3);

    int cipher  = find_cipher(parts[0]);
    int keyBits = parts[1]? parseInt (parts[1], &error) : 0;
    if (parts[1] && (keyBits <= 0 || (keyBits % 8) != 0)) error = 1;
    int keySize = keyBits / 8;
    if (mode<0 || cipher<0 || error)   return NULL;

    ENCRYPTION_METHOD *p = new ENCRYPTION_METHOD;
    p->cipher  = cipher;
    p->mode    = mode;
    p->keySize = keySize? keySize : cipher_descriptor[cipher].max_key_length;
    if (mode == ENC_MODE_GCM) {
        if (cipher != find_cipher("aes") ||
            (p->keySize != 16 && p->keySize != 24 && p->keySize != 32)) {
            delete p;
            return NULL;
        }
        p->ivSize = 12;
        p->kdf    = ENC_KDF_ARGON2ID;
    } else {
        p->ivSize = cipher_descriptor[cipher].block_length;
        p->kdf    = ENC_KDF_PBKDF2;
    }

    while (*++parameters && !error)
    {
      char* param = *parameters;
      if (strequ(param, "argon2") || strequ(param, "argon2id")) {
        p->kdf = ENC_KDF_ARGON2ID;
        continue;
      }
      if (strequ(param, "pbkdf2")) {
        p->kdf = ENC_KDF_PBKDF2;
        continue;
      }
      switch (*param) {
        case 'k':  strncopy (p->key,  param+1, sizeof (p->key));         continue;
        case 'i':  strncopy (p->iv,   param+1, sizeof (p->iv));          continue;
        case 's':  strncopy (p->salt, param+1, sizeof (p->salt));        continue;
        case 'c':  strncopy (p->code, param+1, sizeof (p->code));        continue;
        case 'n':  p->numIterations  = parse_int_checked (param+1, &error, 1, 10000000);
                   p->kdf = ENC_KDF_PBKDF2;                              continue;
        case 'r':  p->rounds         = parse_int_checked (param+1, &error, 0, 100); continue;
        case 'a':  p->kdf            = parse_int_checked (param+1, &error, 0, 1);   continue;
        case 'm':  p->argon2_mem_kib = parse_argon2_mem_kib (param+1, &error);
                   p->kdf = ENC_KDF_ARGON2ID;                            continue;
        case 't':  p->argon2_time    = parse_int_checked (param+1, &error, 1, ENC_ARGON2_MAX_TIME);
                   p->kdf = ENC_KDF_ARGON2ID;                            continue;
        case 'p':  p->argon2_lanes   = parse_int_checked (param+1, &error, 1, ENC_ARGON2_MAX_LANES);
                   p->kdf = ENC_KDF_ARGON2ID;                            continue;
        default :  error=1;                                              continue;
      }
    }
    if (!error) {
      int checked_ks = p->keySize;
      if (cipher_descriptor[p->cipher].keysize == NULL ||
          cipher_descriptor[p->cipher].keysize(&checked_ks) != CRYPT_OK ||
          checked_ks != p->keySize)
        error = 1;
      if (p->rounds < 0 || p->rounds > 100)
        error = 1;
      if (p->kdf != ENC_KDF_PBKDF2 && p->kdf != ENC_KDF_ARGON2ID)
        error = 1;
      if (p->kdf == ENC_KDF_ARGON2ID) {
        if (p->argon2_lanes < 1 || p->argon2_lanes > ENC_ARGON2_MAX_LANES ||
            p->argon2_time  < 1 || p->argon2_time  > ENC_ARGON2_MAX_TIME  ||
            p->argon2_mem_kib < 8 * p->argon2_lanes ||
            p->argon2_mem_kib > ENC_ARGON2_MAX_MEM_KIB)
          error = 1;
      } else {
        if (p->numIterations < 1 || p->numIterations > 10000000)
          error = 1;
      }
    }
    if (error)  {delete p; return NULL;}
    return p;
}

static int ENCRYPTION_x = AddCompressionMethod (parse_ENCRYPTION);

extern "C" void ClearEncryptionKdfCache(void)
{
    KdfCacheGuard guard;
    mc_secure_zero(g_kdf_cache, sizeof(g_kdf_cache));
    g_kdf_cache_next = 0;
}

extern "C" int InjectDecryptionKeyEx (char *method, const char *password, size_t pwd_len, char *out_method)
{
    if (!method || !out_method || strlen(method) >= MAX_METHOD_STRLEN)
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;

    COMPRESSION_METHOD *cm = ParseCompressionMethod (method);
    if (!cm)
    {
        strncopy (out_method, method, MAX_METHOD_STRLEN);
        return FREEARC_OK;
    }
    if (cm->doit ((char*)"encryption?", 0, NULL, NULL) != 1)
    {
        delete cm;
        strncopy (out_method, method, MAX_METHOD_STRLEN);
        return FREEARC_OK;
    }

    ENCRYPTION_METHOD *e = (ENCRYPTION_METHOD*) cm;
    if (e->key[0])
    {
        delete cm;
        strncopy (out_method, method, MAX_METHOD_STRLEN);
        return FREEARC_OK;
    }
    if (!password)
    {
        delete cm;
        return FREEARC_ERRCODE_GENERAL;
    }
    int saltSize = (int) strlen (e->salt) / 2;
    int keySize  = e->keySize > 0 ? e->keySize : saltSize;
    if (keySize <= 0 || keySize > MAXKEYSIZE || saltSize <= 0 || saltSize > MAXKEYSIZE)
    {
        delete cm;
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }

    BYTE salt[MAXKEYSIZE], material[MAXKEYSIZE + 8], code[2];
    if (decode16_bounded (e->salt, salt, sizeof(salt)) != (size_t)saltSize)
    {
        delete cm;
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }
    if (pwd_len > (size_t)INT_MAX)
    {
        delete cm;
        return FREEARC_ERRCODE_GENERAL;
    }
    int pwdSize = (int)pwd_len;

    if (e->code[0] && decode16_bounded (e->code, code, sizeof(code)) != sizeof(code))
    {
        delete cm;
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }
    if (e->kdf == ENC_KDF_ARGON2ID)
    {
        if (saltSize < 8)
        {
            delete cm;
            return FREEARC_ERRCODE_INVALID_COMPRESSOR;
        }
        uint64 need_bytes = (uint64)e->argon2_mem_kib * 1024ULL;
        if (e->argon2_time > ENC_ARGON2_DEFAULT_MAX_TIME ||
            (g_enc_decomp_mem_limit > 0 && need_bytes > g_enc_decomp_mem_limit) ||
            (g_enc_decomp_mem_limit == 0 &&
             e->argon2_mem_kib > ENC_ARGON2_DEFAULT_DECODE_CAP_KIB))
        {
            delete cm;
            return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        }
        if (!kdf_cache_lookup ((const BYTE*)password, pwdSize,
                               ENC_KDF_ARGON2ID, 0,
                               e->argon2_mem_kib, e->argon2_time, e->argon2_lanes, keySize,
                               salt, saltSize, NULL, NULL, material))
        {
            int krc = mc_argon2id ((const uint8_t*)password, (size_t)pwdSize,
                                   salt, (size_t)saltSize,
                                   (uint32_t)e->argon2_time, (uint32_t)e->argon2_mem_kib,
                                   (uint32_t)e->argon2_lanes, material, (uint32_t)(keySize + 2));
            if (krc != 0)
            {
                mc_secure_zero (material, sizeof(material));
                delete cm;
                return krc == -2 ? FREEARC_ERRCODE_NOT_ENOUGH_MEMORY : FREEARC_ERRCODE_INVALID_COMPRESSOR;
            }
            kdf_cache_store ((const BYTE*)password, pwdSize,
                             ENC_KDF_ARGON2ID, 0,
                             e->argon2_mem_kib, e->argon2_time, e->argon2_lanes, keySize,
                             salt, saltSize, material, 0);
        }
    }
    else
    {
        if (e->numIterations > ENC_PBKDF2_DEFAULT_MAX_ITER)
        {
            delete cm;
            return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        }
        if (!kdf_cache_lookup ((const BYTE*)password, pwdSize,
                               ENC_KDF_PBKDF2, e->numIterations,
                               0, 0, 0, keySize,
                               salt, saltSize, NULL, NULL, material))
        {
            int krc = Pbkdf2HmacChecked ((const BYTE*) password, pwdSize,
                                         salt, saltSize, e->numIterations, material, keySize + 2);
            if (krc != FREEARC_OK)
            {
                mc_secure_zero (material, sizeof(material));
                delete cm;
                return krc;
            }
            kdf_cache_store ((const BYTE*)password, pwdSize,
                             ENC_KDF_PBKDF2, e->numIterations,
                             0, 0, 0, keySize,
                             salt, saltSize, material, 0);
        }
    }

    if (e->code[0])
    {
        if (decode16_bounded (e->code, code, sizeof(code)) != sizeof(code))
        {
            mc_secure_zero (material, sizeof(material));
            delete cm;
            return FREEARC_ERRCODE_INVALID_COMPRESSOR;
        }
        if (mc_ct_memcmp (material + keySize, code, 2) != 0)
        {
            mc_secure_zero (material, sizeof(material));
            delete cm;
            return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
        }
    }

    char keyhex[MAXKEYSIZE * 2 + 1];
    encode16 (material, keySize, keyhex);
    mc_secure_zero (material, sizeof(material));
    delete cm;
    int n = snprintf (out_method, MAX_METHOD_STRLEN, "%s:k%s", method, keyhex);
    mc_secure_zero (keyhex, sizeof(keyhex));
    if (n < 0 || n >= MAX_METHOD_STRLEN)
        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    return FREEARC_OK;
}

extern "C" int InjectDecryptionKey (char *method, char *password, char *out_method)
{
    return InjectDecryptionKeyEx (method, password, password ? strlen(password) : 0, out_method);
}
