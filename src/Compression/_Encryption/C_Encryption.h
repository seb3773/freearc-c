#include "Compression.h"

// Maximum key/IV/salt size in bytes
#define MAXKEYSIZE 64

enum TEncrypt {ENCRYPT, DECRYPT};
int docrypt (enum TEncrypt DoEncryption, int cipher, int mode, BYTE *key, int keysize, int rounds, BYTE *iv,
             CALLBACK_FUNC *callback, void *auxdata);


#ifdef __cplusplus

// Standard COMPRESSION_METHOD implementation for FreeArc encryption (legacy CTR/CFB + modern AES-GCM & Argon2id)
class ENCRYPTION_METHOD : public COMPRESSION_METHOD
{
public:
  // Encryption parameters
  int  cipher;                   // Cipher ID (aes, blowfish, twofish, serpent)
  int  mode;                     // Mode ID: 0=ctr, 1=cfb, 2=gcm (AEAD, AES only)
  int  kdf;                      // KDF ID:  0=PBKDF2-HMAC-SHA512, 1=Argon2id v1.3
  int  argon2_mem_kib;           // Argon2id memory cost in KiB (default 65536 = 64 MiB)
  int  argon2_time;              // Argon2id time cost / passes (default 3)
  int  argon2_lanes;             // Argon2id parallelism / lanes (default 1)
  char key [MAXKEYSIZE*2+1];     // Derived key in hex
  char iv  [MAXKEYSIZE*2+1];     // Initialization vector / nonce in hex
  char salt[MAXKEYSIZE*2+1];     // KDF salt in hex
  char code[MAXKEYSIZE*2+1];     // 2-byte password check code in hex
  int  numIterations;            // PBKDF2 iteration count (default 1000)
  int  rounds;                   // Cipher rounds (0 = cipher default)
  int  keySize;                  // Key length in bytes (0 = cipher max)
  int  ivSize;                   // IV length in bytes (16 for CTR/CFB AES, 12 for GCM)

  ENCRYPTION_METHOD();
  virtual ~ENCRYPTION_METHOD();

  virtual int doit (char *what, int param, void *data, CALLBACK_FUNC *callback);
  virtual int decompress (CALLBACK_FUNC *callback, void *auxdata);
#ifndef FREEARC_DECOMPRESS_ONLY
  virtual int compress   (CALLBACK_FUNC *callback, void *auxdata);
  virtual void ShowCompressionMethod (char *buf);

  virtual MemSize GetCompressionMem     (void)         {return kdf == 1 ? (MemSize)((uint64)argon2_mem_kib * 1024ULL) : 0;}
  virtual uint64  GetCompressionMem64   (void)         {return kdf == 1 ? (uint64)argon2_mem_kib * 1024ULL : 0;}
  virtual MemSize GetDictionary         (void)         {return 0;}
  virtual MemSize GetBlockSize          (void)         {return 0;}
  virtual void    SetCompressionMem     (MemSize mem)  {}
  virtual void    SetDecompressionMem   (MemSize mem)  {}
  virtual void    SetDictionary         (MemSize dict) {}
  virtual void    SetBlockSize          (MemSize bs)   {}
#endif
  virtual MemSize GetDecompressionMem   (void)         {return kdf == 1 ? (MemSize)((uint64)argon2_mem_kib * 1024ULL) : 0;}
  virtual uint64  GetDecompressionMem64 (void)         {return kdf == 1 ? (uint64)argon2_mem_kib * 1024ULL : 0;}
};

COMPRESSION_METHOD* parse_ENCRYPTION (char** parameters);

#endif  // __cplusplus
