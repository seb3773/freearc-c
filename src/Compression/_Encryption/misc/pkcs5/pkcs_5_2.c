/* LibTomCrypt, modular cryptographic library -- Tom St Denis
 *
 * LibTomCrypt is a library that provides various cryptographic
 * algorithms in a highly modular and flexible manner.
 *
 * The library is free for all purposes without any express
 * guarantee it works.
 *
 * Tom St Denis, tomstdenis@gmail.com, http://libtom.org
 */
#include <tomcrypt.h>

/**
   @file pkcs_5_2.c
   LTC_PKCS #5, Algorithm #2, Tom St Denis
*/
#ifdef LTC_PKCS_5

/**
   Execute LTC_PKCS #5 v2
   @param password          The input password (or key)
   @param password_len      The length of the password (octets)
   @param salt              The salt (or nonce)
   @param salt_len          The length of the salt (octets)
   @param iteration_count   # of iterations desired for LTC_PKCS #5 v2 [read specs for more]
   @param hash_idx          The index of the hash desired
   @param out               [out] The destination for this algorithm
   @param outlen            [in/out] The max size and resulting size of the algorithm output
   @return CRYPT_OK if successful
*/
int pkcs_5_alg2(const unsigned char *password, unsigned long password_len,
                const unsigned char *salt,     unsigned long salt_len,
                int iteration_count,           int hash_idx,
                unsigned char *out,            unsigned long *outlen)
{
   int err, itts;
   ulong32  blkno;
   unsigned long stored, left, x, y, blocksize, hashsize, keylen;
   unsigned char *buf[2];
   unsigned char *key_block = NULL;
   unsigned char *pad       = NULL;
   unsigned char *isha      = NULL;
   hash_state    *ipad_md   = NULL;
   hash_state    *opad_md   = NULL;
   hash_state    *md        = NULL;

   LTC_ARGCHK(password != NULL);
   LTC_ARGCHK(salt     != NULL);
   LTC_ARGCHK(out      != NULL);
   LTC_ARGCHK(outlen   != NULL);

   /* test hash IDX */
   if ((err = hash_is_valid(hash_idx)) != CRYPT_OK) {
      return err;
   }
   if (password_len == 0) {
      return CRYPT_INVALID_KEYSIZE;
   }

   blocksize = hash_descriptor[hash_idx].blocksize;
   hashsize  = hash_descriptor[hash_idx].hashsize;

   buf[0]    = (unsigned char *) XMALLOC(MAXBLOCKSIZE * 2);
   key_block = (unsigned char *) XMALLOC(blocksize);
   pad       = (unsigned char *) XMALLOC(blocksize);
   isha      = (unsigned char *) XMALLOC(hashsize);
   ipad_md   = (hash_state *)    XMALLOC(sizeof(hash_state));
   opad_md   = (hash_state *)    XMALLOC(sizeof(hash_state));
   md        = (hash_state *)    XMALLOC(sizeof(hash_state));
   if (!buf[0] || !key_block || !pad || !isha || !ipad_md || !opad_md || !md) {
      if (buf[0])    XFREE(buf[0]);
      if (key_block) XFREE(key_block);
      if (pad)       XFREE(pad);
      if (isha)      XFREE(isha);
      if (ipad_md)   XFREE(ipad_md);
      if (opad_md)   XFREE(opad_md);
      if (md)        XFREE(md);
      return CRYPT_MEM;
   }
   /* buf[1] points to the second block of MAXBLOCKSIZE bytes */
   buf[1] = buf[0] + MAXBLOCKSIZE;

   /* Prepare HMAC key_block once and precompute inner/outer padded hash states */
   if (password_len > blocksize) {
      keylen = blocksize;
      if ((err = hash_memory(hash_idx, password, password_len, key_block, &keylen)) != CRYPT_OK) {
         goto LBL_ERR;
      }
      if (hashsize < blocksize) {
         zeromem(key_block + hashsize, (size_t)(blocksize - hashsize));
      }
   } else {
      XMEMCPY(key_block, password, (size_t)password_len);
      if (password_len < blocksize) {
         zeromem(key_block + password_len, (size_t)(blocksize - password_len));
      }
   }

   for (y = 0; y < blocksize; y++) pad[y] = key_block[y] ^ 0x36;
   if ((err = hash_descriptor[hash_idx].init(ipad_md)) != CRYPT_OK) goto LBL_ERR;
   if ((err = hash_descriptor[hash_idx].process(ipad_md, pad, blocksize)) != CRYPT_OK) goto LBL_ERR;

   for (y = 0; y < blocksize; y++) pad[y] = key_block[y] ^ 0x5C;
   if ((err = hash_descriptor[hash_idx].init(opad_md)) != CRYPT_OK) goto LBL_ERR;
   if ((err = hash_descriptor[hash_idx].process(opad_md, pad, blocksize)) != CRYPT_OK) goto LBL_ERR;

   left   = *outlen;
   blkno  = 1;
   stored = 0;
   while (left != 0) {
       /* process block number blkno */
       zeromem(buf[0], MAXBLOCKSIZE*2);

       /* store current block number and increment for next pass */
       STORE32H(blkno, buf[1]);
       ++blkno;

       /* get PRF(P, S||int(blkno)) using precomputed ipad/opad states */
       XMEMCPY(md, ipad_md, sizeof(hash_state));
       if ((err = hash_descriptor[hash_idx].process(md, salt, salt_len)) != CRYPT_OK) goto LBL_ERR;
       if ((err = hash_descriptor[hash_idx].process(md, buf[1], 4)) != CRYPT_OK) goto LBL_ERR;
       if ((err = hash_descriptor[hash_idx].done(md, isha)) != CRYPT_OK) goto LBL_ERR;

       XMEMCPY(md, opad_md, sizeof(hash_state));
       if ((err = hash_descriptor[hash_idx].process(md, isha, hashsize)) != CRYPT_OK) goto LBL_ERR;
       if ((err = hash_descriptor[hash_idx].done(md, buf[0])) != CRYPT_OK) goto LBL_ERR;
       x = hashsize;

       /* now compute repeated and XOR it in buf[1] */
       XMEMCPY(buf[1], buf[0], x);
       for (itts = 1; itts < iteration_count; ++itts) {
           XMEMCPY(md, ipad_md, sizeof(hash_state));
           if ((err = hash_descriptor[hash_idx].process(md, buf[0], x)) != CRYPT_OK) goto LBL_ERR;
           if ((err = hash_descriptor[hash_idx].done(md, isha)) != CRYPT_OK) goto LBL_ERR;

           XMEMCPY(md, opad_md, sizeof(hash_state));
           if ((err = hash_descriptor[hash_idx].process(md, isha, hashsize)) != CRYPT_OK) goto LBL_ERR;
           if ((err = hash_descriptor[hash_idx].done(md, buf[0])) != CRYPT_OK) goto LBL_ERR;

           for (y = 0; y < x; y++) {
               buf[1][y] ^= buf[0][y];
           }
       }

       /* now emit upto x bytes of buf[1] to output */
       for (y = 0; y < x && left != 0; ++y) {
           out[stored++] = buf[1][y];
           --left;
       }
   }
   *outlen = stored;

   err = CRYPT_OK;
LBL_ERR:
   zeromem(buf[0],    MAXBLOCKSIZE*2);
   zeromem(key_block, blocksize);
   zeromem(pad,       blocksize);
   zeromem(isha,      hashsize);
   zeromem(ipad_md,   sizeof(hash_state));
   zeromem(opad_md,   sizeof(hash_state));
   zeromem(md,        sizeof(hash_state));

   XFREE(md);
   XFREE(opad_md);
   XFREE(ipad_md);
   XFREE(isha);
   XFREE(pad);
   XFREE(key_block);
   XFREE(buf[0]);

   return err;
}

#endif


/* $Source: /cvs/libtom/libtomcrypt/src/misc/pkcs5/pkcs_5_2.c,v $ */
/* $Revision: 1.7 $ */
/* $Date: 2007/05/12 14:32:35 $ */
