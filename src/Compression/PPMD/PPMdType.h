/****************************************************************************
 *  This file is part of PPMd project                                       *
 *  Written and distributed to public domain by Dmitry Shkarin 1997,        *
 *  1999-2001                                                               *
 *  Contents: compilation parameters and miscelaneous definitions           *
 *  Comments: system & compiler dependent file                              *
 ****************************************************************************/
#if !defined(_PPMDTYPE_H_)
#define _PPMDTYPE_H_

#include <stdio.h>

#ifdef FREEARC_WIN
#include <windows.h>
#else
typedef int   BOOL;
#define FALSE 0
#define TRUE  1
typedef unsigned char  BYTE;
typedef unsigned short WORD;
typedef unsigned int   DWORD;
typedef unsigned int   UINT;
#endif

const DWORD PPMdSignature=0x84ACAF8F, Variant='I';
const int MAX_O=128;                         /* maximum allowed model order  */

#define _USE_PREFETCHING                    /* for puzzling mainly          */

#if !defined(_UNKNOWN_ENVIRONMENT_) && !defined(__GNUC__)
#define _FASTCALL __fastcall
#define _STDCALL  __stdcall
#else
#define _FASTCALL
#define _STDCALL
#endif /* !defined(_UNKNOWN_ENVIRONMENT_) && !defined(__GNUC__) */

#if defined(__GNUC__)
#define _PACK_ATTR __attribute__ ((packed))
#else /* "#pragma pack" is used for other compilers */
#define _PACK_ATTR
#endif /* defined(__GNUC__) */

/* PPMd module works with file streams via ...GETC/...PUTC macros only      */
#include "../Compression.h"
class PRIME_STREAM {
public:
    CALLBACK_FUNC *callback;  void *auxdata;
    PRIME_STREAM (CALLBACK_FUNC *_callback, void *_auxdata): Error(0), StrPos(0), Count(0), eof_reads(0), p(Buf) {
      callback = _callback;  auxdata = _auxdata;
    }
    int  get(     ) { return (--Count >= 0)?(*p++    ):( fill( )); }
    int  put(int c) { return (--Count >= 0)?(*p++ = c):(flush(),put(c)); }
    /* One byte already sitting in Buf. Same p/Count update as a successful get(). */
    bool readByte(DWORD &b) {
        if (Count <= 0) return false;
        b = *p++;
        --Count;
        return true;
    }
    /* k = 1..3 bytes already in Buf, packed big-endian (first byte is the MSB).
       Same p/Count updates as k successful get() calls. A refill is not attempted. */
    bool readPacked(unsigned k, DWORD &be) {
        if (k - 1u > 2u || Count < (int)k) return false;
        const BYTE *s = p;
        DWORD v = s[0];
        if (k > 1) v = (v << 8) | s[1];
        if (k > 2) v = (v << 8) | s[2];
        p += k;
        Count -= (int)k;
        be = v;
        return true;
    }
    int  getErr() const { return Error; }
    /* Encoder side of the rangecoder normalize loop (ARI_ENC_NORMALIZE in
       Coder.hpp), with low, range, the buffer cursor and the free count in
       locals for the whole loop. Because the emitted byte is stored through a
       local pointer and not through a member, the compiler does not have to
       assume that store aliases low and range, so the loop needs no memory
       traffic for them. top and bot are the rangecoder's TOP and BOT.
       Returns false when the buffer is too full to finish the loop: the caller
       then runs the generic loop, which flushes and restarts the work.
       Invariant that makes that hand-over safe: a range set here is always
       -low & (bot-1), so it is below bot and depends on low only, which the
       retry either uses directly or recomputes to the same value. */
    bool encNormalize(DWORD &low, DWORD &range, DWORD top, DWORD bot) {
        DWORD l = low, r = range;
        BYTE *q = p;
        int n = Count;
        bool finished = true;
        for (;;) {
            DWORD t = l ^ (l + r);
            if (t >= top && r >= bot) break;
            if (t >= top) r = (DWORD)(0u - l) & (bot - 1);
            if (n <= 0) { finished = false; break; }
            --n;
            *q++ = (BYTE)(l >> 24);
            r <<= 8;                            l <<= 8;
        }
        p = q;  Count = n;  low = l;  range = r;
        return finished;
    }
    int    tell() const { return StrPos+(p-Buf); }
    BOOL  atEOS() const { return (Count < 0); }
    void flush() {                            // it must remove (p-Buf) bytes
      if(Error>=0 && p>Buf)  { int i = callback ("write", Buf, p-Buf, auxdata); if(i<0) Error=i; }
      p = Buf;
      Count = BUFFER_SIZE;
    }
    void setErr(int e) { if (Error >= 0) Error = e; }
protected:
    int Error, StrPos, Count, eof_reads;
    BYTE *p, Buf[BUFFER_SIZE];
    int  fill() {                             // it must fill Buf[]
      if (Error<0) return EOF;
      Count = callback ("read", Buf, BUFFER_SIZE, auxdata);
      p = Buf;
      if (Count<0) { Error=Count; return EOF; }
      if (Count==0) {
        // Bound consecutive EOF reads so truncated/corrupt streams cannot loop forever.
        if (++eof_reads > 16) Error = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
        return EOF;
      }
      eof_reads = 0;
      return (--Count >= 0)?(*p++):EOF;
    }
};
typedef PRIME_STREAM _PPMD_FILE;
#define _PPMD_E_GETC(pps)   (pps)->get()
#define _PPMD_E_PUTC(c,pps) (pps)->put(c)
#define _PPMD_D_GETC(pps)   (pps)->get()
#define _PPMD_D_PUTC(c,pps) (pps)->put(c)
#define _PPMD_ERROR_CODE(pps) (pps)->getErr()

#endif /* !defined(_PPMDTYPE_H_) */
