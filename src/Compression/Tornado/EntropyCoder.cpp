// (c) Bulat Ziganshin <Bulat.Ziganshin@gmail.com>
// (c) Joachim Henke
// GPL'ed code for various streams and entropy codecs:
//   - in/out byte streams
//   - in/out bit streams
//   - fast & elegant huffman tree builder
//   - semi-adaptive huffman codec
//   - fast semi-adaptive arithmetic codec
// Here semi-adaptive means that statistics collected on previous symbols are
// used to encode new ones, but encoding tables are updated with some intervals
// (after each 10k-20k symbols encoded)

// Selects either encoder or decoder
enum CodecDirection {Encoder, Decoder};

// Masks out higher bits of x leaving only n lower ones (n in 0..31; maxbits is capped <= 24)
#define mask(x,n) ((UINT)(x) & ((1u << (n)) - 1u))


// Byte-aligned I/O streams ***********************************************************************

#define MAXELEM 8  /* size of maximum data element that can be read/written to byte stream */

struct OutputByteStream
{
    CALLBACK_FUNC *callback;  // Function that writes data to the outstream
    void          *auxdata;
    BYTE          *buf;       // Output buffer
    BYTE          *output;    // Current pos
    BYTE          *last_qwrite;  // Value of output pointer for last quasi-write call
    BYTE          *anchor;    // Marked position in output buffer. Shifted synchronous to buffer contents
    UINT          chunk;      // How many bytes should be written at least in each "write" call
    int           errcode;

    // chunk - how many bytes should be written each time, at least
    // pad   - how many bytes may be put to buffer between flush()/putbuf() calls
    OutputByteStream (CALLBACK_FUNC *_callback, void *_auxdata, UINT _chunk, UINT pad)
    {
        callback = _callback;  auxdata = _auxdata;  chunk = _chunk;
        // Add 512 bytes for LZ77_ByteCoder (its LZSS scheme needs to overwrite old flag words) and 4096 for rounding written chunks
        last_qwrite = output = buf = (byte*) BigAlloc (chunk+pad+512+4096);
        errcode = buf==NULL?  FREEARC_ERRCODE_NOT_ENOUGH_MEMORY : FREEARC_OK;
    }
    ~OutputByteStream()       {BigFree(buf);}
    // Returns error code if there was any problems in stream work
    int error()               {return errcode;}
    // Drop/use anchor which marks place in buffer
    void set_anchor(void *p)  {anchor=(BYTE*)p;}
    void*get_anchor()         {return anchor;};
    // Advance output pointer n bytes forward and flush buffer if required
    void advance (uint n)     {output += n;}
    // Flush buffer data to outstream
    void flush();
    // Finish working, flushing any pending data
    void finish (int n=-1);
    // Writes 8-64 bits to the buffer
    void put8   (uint c)      {          *output= c;  advance(1);}
    void put16  (uint c)      {setvalue16(output, c); advance(2);}
    void put24  (uint32 c)    {setvalue32(output, c); advance(3);}
    void put32  (uint32 c)    {setvalue32(output, c); advance(4);}
    void put64  (uint64 c)    {setvalue64(output, c); advance(8);}
    // Writes len bytes pointed by ptr
    void putbuf (void *ptr, uint len);
};

void OutputByteStream::putbuf (void *ptr, uint len)
{
    if ((output-buf)+len > chunk)    flush();
    CHECK( (output-buf)+len <= chunk, (s,"Fatal error: putbuf %d in buffer of size %d", len, chunk));
    memcpy (output, ptr, len);
    output += len;
}

void OutputByteStream::finish (int n)
{
    if (errcode==FREEARC_OK) {
        errcode = callback ("write", buf, n==-1? output-buf : n, auxdata);
        if (errcode>0)  errcode = FREEARC_OK;
    }
}

void OutputByteStream::flush()
{
    QUASIWRITE(output-last_qwrite);
    if (output-buf>512) {
        UINT n = (output-buf-512) & ~4095;  // how much bytes we can flush now (don't flush last 512 bytes due to possible LZSS use and round down to 4096-byte chunk)
        if (n >= chunk) {                   // go if this value is larger than requested chunk size
           finish (n);
           memcpy (buf, buf+n, output-(buf+n));
           output -= n;                     // Shift write pointer
           anchor -= n;                     // Shift data placed in buffer anchor too
        }
    }
    last_qwrite=output;
}


struct InputByteStream
{
    CALLBACK_FUNC *callback;    // Function that reads data from the instream
    void     *auxdata;
    UINT          bufsize;
    byte          *buf;         // Buffer (MAXELEM additional bytes are allocated for get64, see below)
    byte          *input;       // Current reading pos in buf[]
    byte          *read_point;  // Fence before next read callback
//  byte          *dataend;     // End of real data in buf[]
    int           errcode;      // Value returned by last "read" callback
    bool          eof_hit;

    // In order to improve speed, we use MAXELEM bytes at the buffer beginning
    // to hold last bytes of previous data chunk read. This allows us
    // to implement get64 and likewise operations without worrying about
    // crossing read-chunk boundaries. Therefore, we fill buffer each time
    // starting from its MAXELEM position
    InputByteStream (CALLBACK_FUNC *_callback, void *_auxdata, UINT _bufsize)
    {
        callback   = _callback;  auxdata = _auxdata;
        bufsize    = compress_all_at_once? _bufsize+(_bufsize/4) : LARGE_BUFFER_SIZE;  // For all-at-once compression input buffer should be large enough to hold all compressed data
        buf        = (byte*) BigAlloc (MAXELEM+bufsize);
        errcode    = buf==NULL?  FREEARC_ERRCODE_NOT_ENOUGH_MEMORY : FREEARC_OK;
        input      = buf ? buf + MAXELEM : NULL;
        read_point = buf ? buf + bufsize : NULL;
        eof_hit    = false;
        if (error()==FREEARC_OK) {
            errcode = callback ("read", buf+MAXELEM, bufsize, auxdata);
            if (errcode == 0) {
                eof_hit = true;
                memset(buf + MAXELEM, 0, bufsize);
            } else if (errcode > 0 && (UINT)errcode < bufsize) {
                memset(buf + MAXELEM + errcode, 0, bufsize - (UINT)errcode);
            }
        }
    }
    ~InputByteStream()  {BigFree(buf);}
    // Returns error code if there is any problem in stream work
    int error()  {return errcode<0? errcode : FREEARC_OK;}

    // Reads next data chunk if lookahead is not enough for get64() execution
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
#endif
    byte *fill_slow_ptr (byte *cur_input)
    {
        memcpy (buf, buf+bufsize, MAXELEM);
        if (error()==FREEARC_OK) {
            if (eof_hit) {
                errcode = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
            } else {
                errcode = callback ("read", buf+MAXELEM, bufsize, auxdata);
                if (errcode == 0) {
                    eof_hit = true;
                    memset(buf + MAXELEM, 0, bufsize);
                } else if (errcode > 0 && (UINT)errcode < bufsize) {
                    memset(buf + MAXELEM + errcode, 0, bufsize - (UINT)errcode);
                }
            }
        }
        return cur_input - bufsize;
    }

#if defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
#endif
    void fill_slow()
    {
        input = fill_slow_ptr (input);
    }

    void fill_ptr (byte *&cur_input)
    {
#if defined(__GNUC__) || defined(__clang__)
        if (__builtin_expect (cur_input >= read_point, 0))
#else
        if (cur_input >= read_point)
#endif
           cur_input = fill_slow_ptr (cur_input);
    }

    void fill()
    {
        fill_ptr (input);
    }

    // Reads 8-64 bits from the buffer
    uint   get8_p  (byte *&p)  {fill_ptr(p); return *p++;}
    uint   get16_p (byte *&p)  {fill_ptr(p); uint   n = value16(p); p+=2; return n;}
    uint32 get24_p (byte *&p)  {fill_ptr(p); uint32 n = value24(p); p+=3; return n;}
    uint32 get32_p (byte *&p)  {fill_ptr(p); uint32 n = value32(p); p+=4; return n;}

    uint   getc   ()  {fill(); return *input++;}
    uint   get8   ()  {fill(); return *input++;}
    uint   get16  ()  {fill(); uint   n = value16(input); input+=2; return n;}
    uint32 get24  ()  {fill(); uint32 n = value24(input); input+=3; return n;}
    uint32 get32  ()  {fill(); uint32 n = value32(input); input+=4; return n;}
    uint64 get64  ()  {fill(); uint64 n = value64(input); input+=8; return n;}
};


// Bit-aligned I/O streams ***********************************************************************

// It's an output bit stream
struct OutputBitStream : OutputByteStream
{
#ifdef FREEARC_64BIT
    uint64 bitbuf;   // Bit buffer - written to outstream when filled
#else
    uint32 bitbuf;
#endif
    int    bitcount; // Count of lower bits already filled in current bitbuf

    // Init and finish bit stream
    OutputBitStream (CALLBACK_FUNC *callback, void *auxdata, UINT chunk, UINT pad);
    void finish();

    // Write n lower bits of x
    void putbits (int n, uint32 x)
    {
        bitbuf |=
#ifdef FREEARC_64BIT
                  (uint64)
#endif
                          x << bitcount;
        bitcount += n;
        if (bitcount >= CHAR_BIT * sizeof(bitbuf)) {
#ifdef FREEARC_64BIT
            put64 (bitbuf);
#else
            put32 (bitbuf);
#endif
            bitcount -= CHAR_BIT * sizeof(bitbuf);
            bitbuf = x >> (n-bitcount);
        }
    }

    // Write n lower bits of x
    void putlowerbits (int n, uint32 x)
    {
        putbits (n, mask(x,n));
    }
};

// Skip a few bytes at the start and end of buffer in order to align it like it aligned on disk
#define eat_at_start 0
#define eat_at_end   0

OutputBitStream::OutputBitStream (CALLBACK_FUNC *callback, void *auxdata, UINT chunk, UINT pad)
    : OutputByteStream (callback, auxdata, chunk, pad)
{
    bitbuf   = 0;
    bitcount = CHAR_BIT*eat_at_start;
}

void OutputBitStream::finish()
{
    while (bitcount > 0) {
        put8 (bitbuf);
        bitbuf  >>= 8;
        bitcount -= 8;
    }
    OutputByteStream::finish();
}


// And it's an input bit stream
struct InputBitStream : InputByteStream
{
    uint64  bitbuf;      // Bit buffer - filled by reading from InputByteStream
    int     bitcount;    // Count of higher bits not yet filled in current bitbuf

    // Initialize bit stream
    InputBitStream (CALLBACK_FUNC *callback, void *auxdata, UINT bufsize);

    struct DecodeState {
        uint64  bitbuf;
        int     bitcount;
        byte   *input;
    };

    DecodeState begin_state() const { DecodeState s = { bitbuf, bitcount, input }; return s; }

    uint32 ensure32_raw_s (DecodeState &s)
    {
        if (s.bitcount<=32)
            s.bitbuf |= uint64(get32_p(s.input)) << s.bitcount, s.bitcount+=32;
        return (uint32)s.bitbuf;
    }
    uint getbits_s (DecodeState &s, int n)
    {
        if (s.bitcount<=32)
            s.bitbuf |= uint64(get32_p(s.input)) << s.bitcount, s.bitcount+=32;
        uint x = mask(s.bitbuf, n);
        s.bitbuf >>= n;
        s.bitcount -= n;
        return x;
    }
    void dumpbits_s (DecodeState &s, int n)
    {
        s.bitbuf >>= n;
        s.bitcount -= n;
    }

    // Ensure bitbuf contains >32 valid bits and return lowest 32 bits unmasked
    uint32 ensure32_raw ()
    {
        if (bitcount<=32)
            bitbuf |= uint64(get32()) << bitcount, bitcount+=32;
        return (uint32)bitbuf;
    }
    // Ensure that bitbuf contains at least n valid bits (n<=32)
    uint needbits (int n)
    {
        if (bitcount<=32)
            bitbuf |= uint64(get32()) << bitcount, bitcount+=32;
        return mask(bitbuf,n);
    }
    // Throw out n used bits
    void dumpbits (int n)
    {
        bitbuf >>= n;
        bitcount -= n;
    }
    // Read next n bits of input
    uint getbits (int n)
    {
        uint x = needbits(n);
        dumpbits(n);
        return x;
    }
};

InputBitStream::InputBitStream (CALLBACK_FUNC *callback, void *auxdata, UINT bufsize)  :  InputByteStream (callback, auxdata, bufsize)
{
    bitbuf   = 0;
    bitcount = 0;
}


// Huffman tree ***********************************************************************************

#define MAXHUF    2048  /* maximum number of elements allowed in huffman tree */
#define FAST_BITS 11    /* symbols with shorter codes (<=FAST_BITS bits) are decoded much faster */

// This structure used for intermediate data when building huffman tree
struct Node {uint32 cnt, code; uint16 left, right; uint8 bits;};
// Simplified Node structure, saving counter in higher bits and index in lower ones (in order to allow stable sorting by counter!)
typedef uint Node0;
#define make_node(i,cnt)  ((cnt)*MAXHUF+(i))
#define index0(node)      ((node)%MAXHUF)
#define cnt0(node)        ((node)/MAXHUF)
// For stable sorting Nodes by counters
// Packed keys are (cnt*MAXHUF+index), unique, so an ascending integer sort
// matches qsort(by_cnt_and_index) while keys stay below 2^31 (they do:
// counters stay far under 2^20). The tail is a few dozen symbols; insertion
// sort avoids the libc indirect call. Larger tails use an 8-bit LSD radix.
static void sort_node0 (uint32 *a, int n)
{
    if (n <= 64) {
        for (int i = 1; i < n; i++) {
            uint32 v = a[i];
            int j = i;
            while (j > 0 && a[j-1] > v) { a[j] = a[j-1]; --j; }
            a[j] = v;
        }
        return;
    }
    uint32 tmp[MAXHUF];
    uint32 *src = a, *dst = tmp;
    for (int shift = 0; shift < 32; shift += 8) {
        unsigned cnt[256];
        memset (cnt, 0, sizeof(cnt));
        for (int i = 0; i < n; i++) cnt[(src[i] >> shift) & 255]++;
        unsigned sum = 0;
        for (int i = 0; i < 256; i++) { unsigned c = cnt[i]; cnt[i] = sum; sum += c; }
        for (int i = 0; i < n; i++) dst[cnt[(src[i] >> shift) & 255]++] = src[i];
        uint32 *sw = src; src = dst; dst = sw;
    }
    if (src != a) memcpy (a, src, (size_t)n * sizeof(uint32));
}

// Huffman tree for dynamic encoding.
// If you want to work with block-wise static encoding, you need to
// make a few trivial changes marked by STATIC
struct HuffmanTree
{
    CodecDirection type;              // Determines whether this tree used for encoding or decoding
    int    n;                         // Number of symbols in huffman tree
    uint   counter[MAXHUF];           // Symbol counters used to build huffman tree
                                      // Built huffman tree:
    int    maxbits;                   //   Maximum number of bits in any code of current table
    int    maxbits_so_far;            //   Maximum maxbits encountered so far
    uint8  bits[MAXHUF];              //   Number of bits for each symbol
    uint32 code[MAXHUF];              //   Code (bit sequence) for each symbol
    short  fast_index[1<<FAST_BITS];  //   Direct decoding table for short codes (<=FAST_BITS);
                                      //   for a longer code it holds -(prefix_block+2)
    uint16 *index;                    //   Per-prefix second-level tables for long codes
                                      //   (index[block<<shift | bits FAST_BITS..])
    int    index_maxbits;             //   Size of the blocks currently allocated in index[]
    int    long_blocks;               //   Number of first-level prefixes owned by long codes
    bool   build_error;               //   True if decoder tree build failed (corrupt/OOM)
    uint8  seen[1<<(FAST_BITS-3)];    //   Build-time marker for those prefixes

    HuffmanTree (CodecDirection _type, int _n);
    ~HuffmanTree()                                {free(index);}
    void Inc (int s, int i=1)                     {counter[s] += i;}
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
#endif
    void build_tree (int rescale_mode);
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
#endif
    void halve_and_rebuild (int rescale_mode);

    // Decode value by code (todo: and return its bitsize)
    int Decode (UINT code)
    {
        // Codes of at most FAST_BITS bits resolve with one lookup in fast_index[].
        // Longer codes are rare; they resolve through the small second-level table
        // belonging to their FAST_BITS-bit prefix.  Bytes of the code below bit
        // FAST_BITS do not matter here because every code sharing those bits is
        // already disambiguated by the first table (exactly as before).
        int x = fast_index[mask(code,FAST_BITS)];
        if (x >= 0)  return x;
        return index[((-x-2) << (maxbits-FAST_BITS)) | (code>>FAST_BITS)];
    }

    // Fast decode directly from unmasked >=32-bit lookahead: skips variable (1<<maxbits)-1 mask on the >95% short-code path
    int DecodeRaw (uint32 raw_bits)
    {
        int x = fast_index[mask(raw_bits,FAST_BITS)];
#if defined(__GNUC__) || defined(__clang__)
        if (__builtin_expect (x >= 0, 1))  return x;
#else
        if (x >= 0)  return x;
#endif
        return index[((-x-2) << (maxbits-FAST_BITS)) | (mask(raw_bits,maxbits)>>FAST_BITS)];
    }
};

HuffmanTree::HuffmanTree (CodecDirection _type, int _n)
{
    CHECK( _n<=MAXHUF, (s,"Fatal error: HuffmanTree::n=%d is larger than maximum allowed value %d", _n, MAXHUF));
    if (_n==0) return;
    type  = _type;
    n     = _n;
    index = NULL;
    index_maxbits = 0;
    long_blocks = 0;
    build_error = false;
    maxbits_so_far = 0;
    iterate_var(s,n) counter[s]=1;   // STATIC: counter[s]=0
    build_tree(0);                   // STATIC: remove this line
}

// It seems this is the only original implementation of "build huffman tree"
// procedure, all other compressors borrow zip's one :)
// The algorithm is obvious - instead of using heap for searching of nodes with
// smallest counters, we keep nodes in two separate lists - first includes
// "original" nodes - i.e. those correspoding to symbols, second list
// includes constructed intermediate nodes. We keep both lists sorted
// by counters ascending - first list is sorted by qsort, while second
// remains sorted due to its construction algorithm - each new node inserted
// in this list has higher count than all previous nodes. So, each new node
// may be constructed in one of only 3 ways - from two first original nodes,
// or two first combined nodes, or one node from each list, depending on
// comparison of their counters. It is the main part of algorithm.
// INT_MAX values used as fence at end of each list. Don't tell me that i'm genie :)
void HuffmanTree::halve_and_rebuild (int rescale_mode)
{
    iterate_var(k, n) counter[k] = (counter[k] + 1u) >> 1;
    build_tree (rescale_mode);
}

void HuffmanTree::build_tree (int rescale_mode)
{
    debug (printf ("=== BUILD_TREE rescale_mode=%d ===\n", rescale_mode));

    Node buf [2*MAXHUF+4];              // Intermediate data used to build huffman tree
    int *places = (int*) (buf+MAXHUF);  // Part of the buffer reused for better caching
    int b = 0;                          // This var will contain count of non-zero symbols

    // Nodes with small counters (<CHUNKS) sorted by counting, remaining nodes (<10%) sorted by STL sort()
    const int CHUNKS = 250;
    iterate_var(i,CHUNKS+1)
        places[i] = 0;
    iterate_var(i,n) {               // STATIC: add "if (counter[i])"
        if (counter[i] < CHUNKS)
            places[counter[i] + 1]++;
        b++;
    }
    iterate_var(i,CHUNKS)
        places[i + 1] += places[i];
    // code[] is reused here as a temporary buffer for better caching  (== Node0 rest[b - places[CHUNKS]])
    Node0 *rest = (Node0 *)code, *r = rest;
    uint max_cnt = 0;
    iterate_var(i,n)                 // STATIC: add "if (counter[i])"
        if (counter[i] < CHUNKS) {
            int p = places[counter[i]]++;
            buf[p].cnt = counter[i];
            buf[p].left = i;
        } else {
            max_cnt |= counter[i];
            *r++ = make_node(i, counter[i]);
        }
    if (__builtin_expect (max_cnt >= (1u << 19), 0)) {
        halve_and_rebuild (rescale_mode);
        return;
    }
    // Stable sorting of nodes by counter (== std::sort (rest, r))
    sort_node0 (rest, (int)(r - rest));
    iterate_var(i, r - rest) {
        int p = i + places[CHUNKS];
        buf[p].cnt = cnt0(rest[i]);
        buf[p].left = index0(rest[i]);
    }
    // Now buf[0..b-1] contains nodes stable-sorted by counter.

    // The merge peeks only one node past each cursor. Two fences per list
    // suffice; the combined-list fence slides with p3.
    buf[b].cnt = buf[b+1].cnt = buf[b+2].cnt = buf[b+3].cnt = INT_MAX;
    int p1 = 0,    // Index of first remaining original node
        p2 = b+2,  // Index of first remaining combined node
        p3 = b+2;  // Index of next combined node to create

    // Cycle finished when all original nodes are used and
    // only one combined node remains - zero-length code will be assigned to it
    while (! (p1==b && p3-p2==1)) {
        // Join two nodes with smallest counters. We select among
        // buf[p1], buf[p1+1], buf[p2], buf[p2+1], knowing that
        // buf[p1].cnt < buf[p1+1].cnt  and  buf[p2].cnt < buf[p2+1].cnt
        if (buf[p1+1].cnt < buf[p2].cnt) {             // Smallest nodes are p1, p1+1
            buf[p3].cnt = buf[p1].cnt + buf[p1+1].cnt;
            buf[p3].left  = p1;
            buf[p3].right = p1+1;
            p1 += 2;
        } else if (buf[p1].cnt > buf[p2+1].cnt) {      // Smallest nodes are p2, p2+1
            buf[p3].cnt = buf[p2].cnt + buf[p2+1].cnt;
            buf[p3].left  = p2;
            buf[p3].right = p2+1;
            p2 += 2;
        } else {                                       // Otherwise smallest nodes are p1, p2
            buf[p3].cnt = buf[p1].cnt + buf[p2].cnt;
            buf[p3].left  = p1;
            buf[p3].right = p2;
            p1++, p2++;
        }
        p3++;
        buf[p3+1].cnt = INT_MAX;
    }
    // Now huffman tree is built.

    // The last remaining node got zero-length code, all other nodes got codes
    // of their parents with additional bit '0' for left child and '1' for right one
    buf[p2].bits = 0;
    buf[p2].code = 0;
    for (int i=p2; i >= b+2; i--) {
        buf [buf[i].left].bits = buf[i].bits+1;
        buf [buf[i].left].code = buf[i].code;
        buf [buf[i].right].bits = buf[i].bits+1;
        buf [buf[i].right].code = buf[i].code+(1u<<(buf[i].bits & 31));
    }
    // Move bits/code values to the arrays indexed by symbol
    if (type==Encoder) {
        iterate_var(i,b)  {int s=buf[i].left; bits[s]=buf[i].bits; code[s]=buf[i].code;}
    } else {
        // Use symbol with smallest frequency to determine maximum number of bits in any code
        maxbits = buf[0].bits;
        if (maxbits > 24) {
            build_error = true;
            return;
        }
        // Decode tables.  Short codes fill their range of the 2048-entry first-level
        // table.  Long codes get a small second-level table per FAST_BITS-bit prefix,
        // sized for the current maxbits: that is n_blocks<<(maxbits-FAST_BITS) entries
        // instead of the old flat 1<<maxbits, which is rebuilt every HUFBLOCKSIZE
        // symbols and used to be the most expensive part of this function.
        if (maxbits > FAST_BITS) {
            if (maxbits > index_maxbits) {
                size_t new_elems = (size_t)1u << maxbits;
                uint16 *new_index = (uint16*) realloc (index, new_elems * sizeof(*index));
                if (!new_index) { build_error = true; return; }
                index = new_index;
                index_maxbits = maxbits;
            }
            // Assign one block per distinct prefix of a long code; -1 means "still free",
            // any other value is -(block+2) and can only be produced below.
            // 'seen' is only 256 bytes per rebuild, versus clearing the whole 4 KB
            // first-level table: every one of its slots is rewritten below anyway
            // (short codes fill their range, long codes write their block id).
            long_blocks = 0;
            memset (seen, 0, sizeof(seen));
            iterate_var(i,b) if (buf[i].bits > FAST_BITS) {
                UINT pfx = mask(buf[i].code,FAST_BITS);
                if (!(seen[pfx>>3] & (1<<(pfx&7)))) {
                    seen[pfx>>3] |= 1<<(pfx&7);
                    fast_index[pfx] = -(short)(++long_blocks+1);
                }
            }
        }
        iterate_var(i,b) {
            UINT s     = buf[i].left;
            UINT sbits = buf[i].bits;
            UINT scode = buf[i].code;
            bits[s] = sbits;
            if (sbits<=FAST_BITS) {
                iterate_var(j, 1u<<(FAST_BITS-sbits))   fast_index [scode + (j<<sbits)] = s;
            } else {
                int blk = -fast_index[mask(scode,FAST_BITS)]-2;
                iterate_var(j, 1u<<(maxbits-sbits))
                    index [(blk << (maxbits-FAST_BITS)) + (scode>>FAST_BITS) + (j<<(sbits-FAST_BITS))] = s;
            }
        }
    }
    // Prepare counters for next block. STATIC: counter[s]=0
#define rescale(FACTOR)  iterate_var(s,n)  counter[s] -= (counter[s]>1 && counter[s]<FACTOR)? 1 : counter[s]/FACTOR
    switch (rescale_mode) {
    case 0:  rescale(2); break;
    case 1:  rescale(3); break;
    case 2:  rescale(4); break;
    case 3:  rescale(6); break;
    case 4:  rescale(8); break;
    case 5:  rescale(10); break;
    case 6:  rescale(12); break;
    case 7:  rescale(16); break;
    }
}


// Semi-adaptive huffman coder ********************************************************************

#define HUFBLOCKSIZE 5000

// Encode symbols using huffman coder
template <int EOB>
struct HuffmanEncoder : OutputBitStream
{
    HuffmanTree  huf;           // Huffman tree used to encode symbols
    int          remainder;     // Count symbols remaining before huffman tree rebuild

    HuffmanEncoder (CALLBACK_FUNC *callback, void *auxdata, UINT chunk, UINT pad, int n)
        : OutputBitStream (callback,auxdata,chunk,pad), huf(Encoder,n) {remainder=HUFBLOCKSIZE/4;}

    // Encode symbol and count it in huffman tree
    void encode (UINT x)
    {
        if (--remainder==0)  {      // Rebuild huffman tree periodically
            const int rescale_mode = 3;  // Statistics update rate
            putbits (huf.bits[EOB], huf.code[EOB]);
            putbits (3, rescale_mode);
            huf.build_tree (rescale_mode);
            remainder = HUFBLOCKSIZE;
        }
        huf.Inc (x);
        putbits (huf.bits[x], huf.code[x]);
    }
};

// Decode symbols using huffman coder
template <int EOB>
struct HuffmanDecoder : InputBitStream
{
    HuffmanTree  huf;           // Huffman tree used to decode symbols

    HuffmanDecoder (CALLBACK_FUNC *callback, void *auxdata, UINT bufsize, int n)
        : InputBitStream (callback, auxdata, bufsize), huf(Decoder,n) {}

    // Decode symbol and count it in huffman tree
    UINT decode()
    {
        DecodeState s = begin_state();
        UINT x = decode_s (s);
        bitbuf = s.bitbuf; bitcount = s.bitcount; input = s.input;
        return x;
    }
    UINT decode_s (DecodeState &s)
    {
        UINT x;
        while (1) {
            x = huf.DecodeRaw (ensure32_raw_s(s));
            dumpbits_s (s, huf.bits[x]);
#if defined(__GNUC__) || defined(__clang__)
            if (__builtin_expect (x != EOB, 1)) break;
#else
            if (x != EOB) break;
#endif
            huf.build_tree (getbits_s(s, 3));  // Rebuild huffman tree on EOB code
            if (__builtin_expect (huf.build_error, 0)) {
                errcode = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                memset (huf.fast_index, 0, sizeof(huf.fast_index));
                huf.bits[0] = 1;
                return 0;
            }
        }
        huf.Inc (x);
        return x;
    }
};


// Shindler's rangecoder **************************************************************************

class TRangeCoder : public OutputByteStream
{
private:
  int64 low;
  unsigned int range;
  unsigned int buffer;
  unsigned int help;

  inline void ShiftLow() {
    if ((low ^ 0xff000000) >= (1 << 24)) {
      unsigned int c = static_cast<unsigned int>(low >> 32);
      put8(buffer + c);
      c += 255;
      for (; help > 0; help--)
        put8(c);
      buffer = static_cast<unsigned int>(low) >> 24;
    }
    else
      help++;
    low = static_cast<unsigned int>(low) << 8;
  }

public:
  TRangeCoder (CALLBACK_FUNC *callback, void *auxdata, UINT chunk, UINT pad) :
    OutputByteStream (callback, auxdata, chunk, pad),
    low(0), range(0xffffffff), buffer(0), help(0) {}

  void Encode(unsigned int cum, unsigned int cnt, unsigned int bits) {
    low += (cum * (range >>= bits));
    range *= cnt;
    while (range < (1 << 24)) {
      range <<= 8;
      ShiftLow();
    }
  }

  // Finish working, flushing any pending data
  void finish()
  {
    for (int i = 0; i < 5; i++)
      ShiftLow();
    OutputByteStream::finish();
  }
};


class TRangeDecoder : public InputByteStream
{
private:
  unsigned int range;
  unsigned int buffer;

public:
  TRangeDecoder (CALLBACK_FUNC *callback, void *auxdata, UINT bufsize) : InputByteStream (callback, auxdata, bufsize), range(0xffffffff), buffer(0)
  {
    for (int i = 0; i < 5; i++)
      buffer = (buffer << 8) + getc();
  }

#if defined(__GNUC__) || defined(__clang__)
  __attribute__((noinline))
#endif
  void bad_data()
  {
    errcode = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
  }

  struct DecodeState {
    unsigned int range;
    unsigned int buffer;
    byte        *input;
  };

  DecodeState begin_state() const { DecodeState s = { range, buffer, input }; return s; }

  unsigned int GetCount_s(DecodeState &s, unsigned int bits)
  {
    unsigned int count = s.buffer / (s.range >>= bits);
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_expect (count >= (1u<<bits), 0))
#else
    if (count >= (1u<<bits))
#endif
    { bad_data(); s.range = 0xffffffff; s.buffer = 0; return 0; }
    return (count);
  }

  void Update_s(DecodeState &s, unsigned int cum, unsigned int cnt)
  {
    s.buffer -= (cum * s.range);
    s.range *= cnt;
    while (s.range < (1 << 24)) {
      s.range <<= 8;
      s.buffer = (s.buffer << 8) + get8_p(s.input);
    }
  }

  unsigned int GetCount(unsigned int bits)
  {
    unsigned int r = (range >>= bits);
    if (r == 0) { bad_data(); return (unsigned int)-1; }
    unsigned int count = buffer / r;
    if (count >= (1u<<bits))
    { bad_data(); return (unsigned int)-1; }
    return (count);
  }

  void Update(unsigned int cum, unsigned int cnt)
  {
    buffer -= (cum * range);
    range *= cnt;
    while (range < (1 << 24)) {
      range <<= 8;
      buffer = (buffer << 8) + getc();
    }
  }
};


// Semi-adaptive arithmetic coder ******************************************************************
//   This coder updates counters after (de)coding each symbol,
//   but keeps to use previous encoding. After some amount of
//   symbols encoded it recalculates encoding using counters
//   gathered to this moment. So, each time it uses for encoding
//   stats of previous block. Actually, counters for new block
//   are started from 5/6 of previous counters, so algorithm
//   is more resistant to temporary statistic changes

#define NUM        2048             /* maximum number of symbols + 1 */
#define INDEXES    2048             /* amount of indexes used for fast searching in cum[] table */
#define RANGE      (1u<<RANGE_BITS) /* automagically, on each recalculation there are just RANGE symbols counted in livecnt[] */
#define RANGE_BITS 14               /* the higher this value, тем реже происходят обновления статистики, но она при этом точнее */

template <CodecDirection type>
struct TCounter
{
    UINT n, remainder;
    UINT cnt[NUM], cum[NUM], livecnt[NUM], index[INDEXES];

    TCounter (unsigned _n);

    // Count one more occurence of symbol s
    // and recalculate encoding tables if enough symbols was counted since last recalculation
    // so that sum(livecnt[])==RANGE now
    void Inc (unsigned s)
    {
        livecnt[s]++;
#if defined(__GNUC__) || defined(__clang__)
        if (__builtin_expect (--remainder==0, 0))  Rescale();
#else
        if (--remainder==0)  Rescale();
#endif
    }

    // Recalculate (de)coding tables according to last gathered stats
    // and prepare to collect stats on next block
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((noinline))
#endif
    void Rescale();

    // Find symbol corresponding to code 'count'
    UINT Decode (UINT count)
    {
        // index[] gives us a quick hint and then we search for a first symbol
        // whose end of range is greater than or equal to 'count'
        UINT s = index [count/(RANGE/INDEXES)];
        while (cum[s]+cnt[s]-1 < count)  s++;
        debug (printf("symbol %x, count %x of %x-%x\n", s, count, cum[s], cum[s]+cnt[s]-1));
        return s;
    }
};

template <CodecDirection type>
TCounter<type> :: TCounter (unsigned _n)
{
    n = _n;
    // Initially, allot RANGE points equally to n symbols
    // (superfluous RANGE-RANGE/n*n points are assigned to first symbols)
    for (int s = 0; s < n; s++)
        livecnt[s] = RANGE/n + (s < RANGE-RANGE/n*n? 1 : 0);
    Rescale();
}

template <CodecDirection type>
void TCounter<type> :: Rescale ()
{
    UINT total = 0;
    remainder = RANGE;
    for (int s=0, ind=0; s < n; s++) {
        cnt[s]      = livecnt[s],
        cum[s]      = total,
        total      += cnt[s],
        livecnt[s] -= (livecnt[s]>1 && livecnt[s]<6)? 1 : livecnt[s]/6;
        remainder  -= livecnt[s];
        // While last element of this symbol range may be mapped to index[ind]
        // fill index[ind] with this symbol. Finally, each index[n]
        // will contain *first* possible symbol whose first N bits equal to n
        // (N = logb(INDEXES)), which is used for quick symbol decoding
        if (type==Decoder)
            while (cum[s]+cnt[s]-1 >= RANGE/INDEXES*ind)
                index[ind++] = s;
    }
    debug (printf("total %d\n",total));
}


// Semi-adaptive arithmetic coder ******************************************************************

template <int EOB>
struct ArithCoder : TRangeCoder
{
    TCounter<Encoder> c;   // Provides stats about symbol frequencies

    ArithCoder (CALLBACK_FUNC *callback, void *auxdata, UINT chunk, UINT pad, int n)
        : TRangeCoder (callback,auxdata,chunk,pad), c(n) {}

    // Encode symbol x using TCounter stats
    void encode (UINT x)
    {
        debug (printf("symbol %x, count %x-%x\n",x,c.cum[x], c.cum[x]+c.cnt[x]-1));
        Encode (c.cum[x], c.cnt[x], RANGE_BITS);
        c.Inc (x);
    }

    // Write n lower bits of x
    void putlowerbits (int n, UINT x)
    {
        debug (printf("putbits %d of %x\n",n,x));
        if (n<=24) {
            Encode (mask(x,n), 1, n);
            return;
        }
        Encode (mask(x,15), 1, 15);
        debug (printf("encoded %x, %x ==> %x\n",mask(x,15),mask(x>>15,n-15),x));
        x>>=15, n-=15;
        Encode (mask(x,n), 1, n);
    }
};


template <int EOB>
struct ArithDecoder : TRangeDecoder
{
    TCounter<Decoder> c;   // Provides stats about symbol frequencies

    ArithDecoder (CALLBACK_FUNC *callback, void *auxdata, UINT bufsize, int elements)
        : TRangeDecoder (callback, auxdata, bufsize), c(elements) {}

    // Decode next symbol using TCounter stats
    UINT decode()
    {
        DecodeState s = begin_state();
        UINT x = decode_s(s);
        range = s.range; buffer = s.buffer; input = s.input;
        return x;
    }
    UINT decode_s(DecodeState &s)
    {
        UINT count = GetCount_s (s, RANGE_BITS);
        UINT x = c.Decode (count);
        Update_s (s, c.cum[x], c.cnt[x]);
        c.Inc (x);
        return x;
    }

    // Read next n bits of input
    UINT getbits_s (DecodeState &s, int n)
    {
        debug (printf("getbits %d\n",n));
        if (n<=24) {
            UINT x = GetCount_s (s, n);
            Update_s (s, x, 1);
            return x;
        } else {
            UINT x1 = GetCount_s (s, 15);
            Update_s (s, x1, 1);
            UINT x2 = GetCount_s (s, n-15);
            Update_s (s, x2, 1);
            debug (printf("decoded %x, %x ==> %x\n",x1,x2,(x2<<15) + x1));
            return (x2<<15) + x1;
        }
    }
    UINT getbits (int n)
    {
        DecodeState s = begin_state();
        UINT x = getbits_s(s, n);
        range = s.range; buffer = s.buffer; input = s.input;
        return x;
    }
};

