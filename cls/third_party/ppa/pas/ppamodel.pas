{ Codec layer 5: the context model of an image's bytes (layer 3's
  unfiltered bytes) and of its lines' filters, coded with layer 4.

  First version, a prototype to measure against: each byte is coded bit by
  bit, most significant first; each bit's probability mixes six contexts
  made of the byte's neighbours in the same channel (W, N, NW, NE, the
  gradient W + N - NW, and the residual the previous channel of the same
  pixel left), each a table of adaptive counters indexed by a hash of the
  context and the bits of the byte coded so far. The mixer's weights are
  chosen by the channel and the bit's position. A line's filter is coded
  with the previous line's filter as context.

  Integer arithmetic only, 32 bits wherever a ZPAQL decoder would need it:
  the mixer's terms are bounded so that no sum leaves 32 bits.

  CodeImage both encodes (enc given: reads px) and decodes (dec given:
  writes px.filters and px.data, px's layout already set), the same code
  for both, so that they cannot drift apart. }
unit ppamodel;

{$I ppa.inc}
{$ifdef PPA_FAST}
  {$R-}{$Q-}
{$else}
  {$ifopt R-}{$fatal ppamodel: range checks ($R+) are mandatory}{$endif}
  {$ifopt Q-}{$fatal ppamodel: overflow checks ($Q+) are mandatory}{$endif}
{$endif}

interface

uses SysUtils, ppaarith, ppapixels, ppacpu;

type
  PArithEncoder = ^TArithEncoder;
  PArithDecoder = ^TArithDecoder;

const
  { the codec stream version from which the slow model takes its second
    form: for 16-bit samples the 16-bit model (contexts on whole samples, an
    expected byte), for 8 bits or fewer two expected bytes; before it, the
    model of 0.1.0 to 0.7.x }
  SLOW7_VERSION = 7;
  { the version from which the slow model's 16-bit model takes, for the
    third channel of RGB and RGBA (blue), both channels before: the red's
    residual and changes with the green's }
  SLOW8_VERSION = 8;

{ An image with the slow model, as stream version streamVer has it
  (SLOW7_VERSION) }
procedure CodeImage(var px: TPixels; enc: PArithEncoder; dec: PArithDecoder; streamVer: Integer);
{ The same for lines firstRow .. firstRow + rows - 1 of a non-interlaced
  image (a band), with a model of its own: bands code and decode
  independently. An interlaced image is always coded whole. }
procedure CodeImageBand(var px: TPixels; firstRow, rows: SizeInt; enc: PArithEncoder; dec: PArithDecoder;
  streamVer: Integer);
{ The Adam7 model (the codec's MODE_ADAM): an interlaced image of 8- or
  16-bit samples, its passes in order as CodeImage codes them, with the same
  tables, mixer, APM and match model, but each byte's contexts taken from
  the whole image as far as it is known: the pixels of the passes before
  (the nearest on each side, below and to the right included) and those of
  its own pass before it. The canvas costs the image's size again. }
procedure CodeImageAdam(var px: TPixels; enc: PArithEncoder; dec: PArithDecoder);
{ Whether CodeImageAdam takes the image: Adam7, samples of 8 or 16 bits }
function AdamFits(const px: TPixels): Boolean;
{ the SSE4.1 copy of the slow model's loop in use ('sse4.1'), or '' }
function ModelSimd: string;

type
  { The model of plain bytes (a file's chunks, streams kept as bytes):
    orders 0 to 3, mixed. It keeps learning from one call to the next. }
  TByteModel = record
    t: array[0..3] of array of TAdaptiveBit;   { see TCounter: p xor $8000 }
    w: array[0..7, 0..4] of Integer;
    hist: Cardinal;    { the last bytes coded }
    procedure Init;
  end;

{ data[first .. first + n - 1]: encoded (enc given) or decoded into it }
procedure CodeBytes(var m: TByteModel; var data: TBytes; first, n: SizeInt;
  enc: PArithEncoder; dec: PArithDecoder);

var
  { the pixel loop in C (ppamodelc.c); False: in Pascal, the reference.
    PPA_NOC=1 in the environment makes it False: the suite codes the same
    images both ways and demands the same streams }
  UseC: Boolean = True;

{ The model's tables (128 MB, zeros) kept for the next band while anyone
  holds the pool: a band takes a block the last one gave back and zeros it,
  instead of asking the system for new memory, which zeros every page again
  as it is touched (on the corpus, a ninth of ppa x). Holds nest; the last
  release frees what is kept. The codec holds it for each call, the command
  for its whole run. }
procedure ModelPoolHold;
procedure ModelPoolRelease;

implementation

{$L ppamodelc.o}

const
  NCTX = 8;
  MATCH_BITS = 20;
  MIN_MATCH_LEN = 6;
  NIN = NCTX + 2;               { the contexts, the match model and a bias }
  NINP = 12;                    { a weight set's row in memory: NIN and zeros, whole vectors for the C }
  TABLE_BITS = 22;
  TABLE_MASK = (1 shl TABLE_BITS) - 1;
  { a table is buckets of 16 counters, 64 bytes: the 15 nodes of one
    nibble's binary tree, so that a nibble's 4 bits read one cache line }
  BUCKET_BITS = TABLE_BITS - 4;
  TABLE_ALIGN = 2 * 1024 * 1024;
  COUNTER_LIMIT = 60;
  MIXER_SETS = 16 * 8 + 8 * 8;  { channel (up to 16 bytes a pixel) x bit position; activity x bit position }
  W_MAX = 1 shl 19;
  LEARNING_RATE = 12;
  FILTER_LIMIT = 30;

type
  { TAdaptiveBit's counter, its probability kept as p xor $8000: memory
    filled with zeros (as SetLength gives it) is every counter at 1/2, so a
    model of millions of counters starts without a loop over them }
  TCounter = record
    q: Word;
    n: Byte;
    pad: Byte;      { 4 bytes: 16 to a cache line }
  end;

function CounterP(const c: TCounter): Integer; inline;
begin
  Result := c.q xor $8000;
end;

{ TAdaptiveBit.Update, on the stored form }
procedure CounterUpdate(var c: TCounter; bit, limit: Integer); inline;
var p, target: Integer; q: Int64;
begin
  p := c.q xor $8000;
  if bit <> 0 then target := PROB_ONE - 1 else target := 1;
  q := Int64(target - p) * RECIPROCAL[c.n];
  q := SarInt64(q + (SarInt64(q, 63) and $FFFF), 16);
  c.q := Word(p + q) xor $8000;
  if (c.n < limit) and (c.n < MAX_LIMIT) then Inc(c.n);
end;

type
  PCounter = ^TCounter;
  TCounterArray = array of TCounter;
  TModel = record
    tall: TCounterArray;                      { the tables' memory, with room to align }
    t: array[0..NCTX - 1] of PCounter;        { the tables, in tall }
    { a table's buckets (2^bucketBits) and the match model's positions
      (2^mbits): BandBits }
    bucketBits, mbits: Integer;
    w: array[0..MIXER_SETS - 1, 0..NINP - 1] of Integer;
    filt: array[0..5, 1..7] of TAdaptiveBit;
    apm: array of Word;     { [16][256][33] }
    mtab: array of Cardinal;
    mm: array[0..31] of TCounter;
    mptr, mlen: SizeInt;
    { the expected bytes of stream version 7: [24 states][2], 0 to 7 the
      16-bit model's, 8 to 15 and 16 to 23 the two of 8-bit samples }
    e16c: array[0..47] of TCounter;
    { an image of 8-bit samples or fewer takes them (version 7) }
    expect8: Boolean;
    { the 16-bit model: 0 none, 1 versions up to 6's, 2 version 7's, 3
      version 8's (RGB and RGBA, not on the Adam7 model's canvas) }
    sample16: Integer;
    { the Adam7 model's canvas (CodeImageAdam), else nil }
    cv: TBytes;
    cvW, cvH, pass, yy: SizeInt;
    { the bytes of tables this model counts against TABLES_BUDGET (0: none) }
    slot: SizeInt;
  end;

type
  { ppamodelc.c's rowargs_t }
  TRowArgs = record
    row, prior: PByte;
    rb, bpp, hasPrior: SizeInt;
    t: array[0..NCTX - 1] of Pointer;
    w: PInteger;
    recip: PInteger;
    stretchTab: PSmallInt;
    squashTab: PWord;
    bucketBits, limit, wMax, rate, stretchMax: SizeInt;
    x1, x2, x: PCardinal;
    buf: PByte;
    pos: PSizeInt;
    len: SizeInt;
    encoding: SizeInt;
    apm: PWord;
    prior2: PByte;
    data: PByte;
    rowPos: SizeInt;
    mtab: PCardinal;
    mbits: SizeInt;
    mptr, mlen: PSizeInt;
    mm: Pointer;
    sample16: SizeInt;
    bandStart: SizeInt;
    cv: PByte;
    cvW, cvH, pass, yy: SizeInt;
    passOf: PByte;
    e16c: Pointer;
    expect8: SizeInt;
  end;

procedure ppam_row(var a: TRowArgs); cdecl; external name 'ppam_row';
{ ppamodelc.c's SSE4.1 copy of ppam_row (x86-64): whether it runs (0: not;
  1: where the processor has it), and its name ('sse4.1' or '') }
procedure ppam_set_simd(allow: SizeInt); cdecl; external name 'ppam_set_simd';
function ppam_simd: PAnsiChar; cdecl; external name 'ppam_simd';

type
  { ppamodelc.c's bytesargs_t: CodeBytes in C }
  TBytesArgs = record
    t: array[0..3] of Pointer;
    w: PInteger;
    hist: PCardinal;
    data: PByte; n: SizeInt;
    recip: PInteger; stretchTab: PSmallInt; squashTab: PWord;
    x1, x2, x: PCardinal;
    buf: PByte;
    pos: PSizeInt;
    len: SizeInt;
    encoding: SizeInt;
  end;

procedure ppam_bytes(var a: TBytesArgs); cdecl; external name 'ppam_bytes';

const
  { the slow model's tables in use at once, on every thread, at most: an
    eighth of the machine's memory, 512 MiB at least (a band's tables take
    136 MB at their largest: three of those), and 512 MiB in a 32-bit
    process, whose address space is the limit (TablesBudget). One is
    always let through, and a thread holding tables already takes more
    without waiting, so a single large band, or one too many, never waits
    for ever; the others wait their turn. Only the threads' order changes,
    never a byte }
  TABLES_BUDGET_MIN = SizeInt(512) shl 20;

var
  PoolLock: TRTLCriticalSection;
  PoolHolds: Integer = 0;
  PoolFree: array of TCounterArray;   { blocks given back, of any size }
  TablesOut: SizeInt = 0;             { the bytes of tables counted now }
  TablesBudgetNow: SizeInt = 0;       { TablesBudget's, once known }

threadvar
  TablesMine: Integer;                { the tables this thread holds }

procedure ModelPoolHold;
begin
  EnterCriticalSection(PoolLock);
  Inc(PoolHolds);
  LeaveCriticalSection(PoolLock);
end;

procedure ModelPoolRelease;
begin
  EnterCriticalSection(PoolLock);
  Dec(PoolHolds);
  if PoolHolds <= 0 then begin PoolHolds := 0; PoolFree := nil; end;
  LeaveCriticalSection(PoolLock);
end;

{ the tables' block, of need counters at least: one given back, if it is
  that large (else it is freed), or a new one (zeros). The tables are
  zeroed in InitModel, not the whole block: a small image's tables in a
  block a large one left touch only their own memory }
function TablesBudget: SizeInt;
var phys: Int64;
begin
  if TablesBudgetNow = 0 then begin
    Result := TABLES_BUDGET_MIN;
    {$ifdef CPU64}
    phys := PhysMemBytes div 8;
    if phys > Result then Result := phys;
    {$endif}
    { for the tests: the budget in MiB (its waits, on a machine of plenty) }
    phys := StrToInt64Def(GetEnvironmentVariable('PPA_TEST_TABLES_MB'), 0);
    if phys > 0 then Result := SizeInt(phys) shl 20;
    TablesBudgetNow := Result;
  end;
  Result := TablesBudgetNow;
end;

procedure TakeTables(var m: TModel; need: SizeInt);
var n, bytes: SizeInt; ok: Boolean;
begin
  m.tall := nil;
  { a turn within TABLES_BUDGET first (waited for in short sleeps: it is
    rare, and a band takes far longer) }
  bytes := need * SizeOf(TCounter);
  repeat
    EnterCriticalSection(PoolLock);
    ok := (TablesMine > 0) or (TablesOut = 0) or (TablesOut + bytes <= TablesBudget);
    if ok then Inc(TablesOut, bytes);
    LeaveCriticalSection(PoolLock);
    if not ok then Sleep(2);
  until ok;
  m.slot := bytes;
  Inc(TablesMine);
  EnterCriticalSection(PoolLock);
  n := Length(PoolFree);
  if n > 0 then begin
    m.tall := PoolFree[n - 1];
    PoolFree[n - 1] := nil;
    SetLength(PoolFree, n - 1);
  end;
  LeaveCriticalSection(PoolLock);
  if Length(m.tall) < need then begin
    m.tall := nil;
    SetLength(m.tall, need);   { on failure, the caller's GiveTables gives the turn back }
  end;
end;

{ the block back to the pool, while it is held; else freed }
procedure GiveTables(var m: TModel);
begin
  EnterCriticalSection(PoolLock);
  if (PoolHolds > 0) and (m.tall <> nil) then begin
    SetLength(PoolFree, Length(PoolFree) + 1);
    PoolFree[High(PoolFree)] := m.tall;
  end;
  if m.slot > 0 then Dec(TablesOut, m.slot);
  LeaveCriticalSection(PoolLock);
  if m.slot > 0 then Dec(TablesMine);
  m.slot := 0;
  m.tall := nil;
end;

procedure InitModel(var m: TModel; bucketBits, mbits: Integer);
var i, j: Integer; a, al: PtrUInt; tlen: SizeInt;
begin
  { one block for every table, zeros (every counter at 1/2), the tables
    aligned to 2 MiB when they fill it (a bucket is then one cache line, and
    a system that backs memory with large pages can back all of it), else
    to a cache line }
  m.bucketBits := bucketBits; m.mbits := mbits;
  tlen := SizeInt(1) shl (bucketBits + 4);
  if NCTX * tlen * SizeOf(TCounter) >= TABLE_ALIGN then al := TABLE_ALIGN else al := 64;
  TakeTables(m, NCTX * tlen + SizeInt(al div SizeOf(TCounter)));
  a := (al - PtrUInt(@m.tall[0]) mod al) mod al;
  for i := 0 to NCTX - 1 do
    m.t[i] := PCounter(PByte(@m.tall[0]) + a) + i * tlen;
  FillChar(m.t[0]^, NCTX * tlen * SizeOf(TCounter), 0);
  for i := 0 to MIXER_SETS - 1 do
    for j := 0 to NINP - 1 do
      if j < NIN then m.w[i, j] := (1 shl 16) div NCTX else m.w[i, j] := 0;
  for i := 0 to 5 do for j := 1 to 7 do m.filt[i, j].Init;
  m.mtab := nil;
  SetLength(m.mtab, SizeInt(1) shl mbits);
  FillChar(m.mm, SizeOf(m.mm), 0);
  FillChar(m.e16c, SizeOf(m.e16c), 0);
  m.expect8 := False;
  m.sample16 := 0;
  m.mptr := 0; m.mlen := 0;
  m.apm := nil;
  SetLength(m.apm, 16 * 256 * 33);
  for i := 0 to 16 * 256 - 1 do
    for j := 0 to 32 do m.apm[i * 33 + j] := Squash(j * 128 - 2048);
end;

{ hashes wrap around on purpose }
{$push}{$Q-}{$R-}
function Hash(a, b, c: Cardinal): Cardinal;
begin
  Result := (a * Cardinal(2654435761)) xor (b * Cardinal(2246822519)) xor (c * Cardinal(3266489917));
  Result := Result xor (Result shr 15);
end;

{ the hash of a context and a nibble (0: the byte's first; 16 + the first
  nibble: its second): its high bits choose the bucket, its low 16 bits
  are the bucket's check }
function BucketHash(ctx, nib: Cardinal): Cardinal; inline;
begin
  Result := ctx xor (nib * Cardinal(2654435761));
  Result := Result xor (Result shr 13) * Cardinal(2246822519);
end;
{$pop}

{ a 16-bit sample, high byte first }
function Sample16At(const px: TPixels; i: SizeInt): Integer; inline;
begin
  Result := (Integer(px.data[i]) shl 8) or px.data[i + 1];
end;

function Clamp16(v: Integer): Integer; inline;
begin
  if v < 0 then Result := 0 else if v > 65535 then Result := 65535 else Result := v;
end;

function Clamp255(v: Integer): Integer; inline;
begin
  if v < 0 then Result := 0 else if v > 255 then Result := 255 else Result := v;
end;

{ The first counter of the bucket for hash h. Its counter 0 is not a tree
  node (a check there, emptying a bucket another context has, was tried:
  worse, 31/10/2026). }
{$push}{$Q-}{$R-}
{ the match model's hash of the MINLEN bytes before pos+1 (wraps around on
  purpose) }
function MatchHash(const d: TBytes; pos: SizeInt; bits: Integer): Cardinal;
var i: Integer;
begin
  Result := 0;
  for i := 1 to MIN_MATCH_LEN do Result := (Result + d[pos + 1 - i] + 1) * Cardinal(2654435761);
  Result := Result shr (32 - bits);
end;

function PixelKey(k, cur: Cardinal): Cardinal; inline;
begin
  Result := (k * Cardinal($1000193)) xor cur;
end;
{$pop}

function BucketOf(h: Cardinal; bits: Integer): Cardinal; inline;
begin
  Result := ((h shr (32 - bits)) and ((Cardinal(1) shl bits) - 1)) shl 4;
end;

{ The tables of a band (stream version 7): its filtered bytes n (its lines,
  each with its filter byte; an interlaced image's every pass), L the
  smallest with 2^L >= n, a table 2^(L + 2) buckets (from 2^10 to 2^18,
  BUCKET_BITS) and the match model 2^(L + 1) positions (2^10 to 2^20,
  MATCH_BITS): as small as the band leaves them, at a loss of a few bytes
  in tens of megabytes, for the memory a small image touches. Versions up
  to 6: the largest always. }
procedure BandBits(n: SizeInt; streamVer: Integer; out bucketBits, mbits: Integer);
var L: Integer;
begin
  if streamVer < SLOW7_VERSION then begin bucketBits := BUCKET_BITS; mbits := MATCH_BITS; Exit; end;
  L := 0;
  while (L < 40) and ((SizeInt(1) shl L) < n) do Inc(L);
  bucketBits := L + 2;
  if bucketBits < 10 then bucketBits := 10;
  if bucketBits > BUCKET_BITS then bucketBits := BUCKET_BITS;
  mbits := L + 1;
  if mbits < 10 then mbits := 10;
  if mbits > MATCH_BITS then mbits := MATCH_BITS;
end;

{ The Adam7 model's canvas: where the pixel being coded is, its nearest
  known neighbours (first bytes on the canvas, -1: none), each channel's
  average around it; ppamodelc.c's cv_known, cv_near and canvas branch }
type
  TCanvasPos = record
    cX, me, nL, nR, nU, nD, nUL, nUU, nLL: SizeInt;
    a4prev: array[0..15] of Integer;
  end;

const
  ADAM_X0: array[0..6] of Integer = (0, 4, 0, 2, 0, 1, 0);
  ADAM_DX: array[0..6] of Integer = (8, 8, 4, 4, 2, 2, 1);
  ADAM_Y0: array[0..6] of Integer = (0, 0, 4, 0, 2, 0, 1);
  ADAM_DY: array[0..6] of Integer = (8, 8, 8, 4, 4, 2, 2);

var
  AdamPassOf: array[0..63] of Byte;   { the pass of each pixel of an 8x8 block }

function CvKnown(const m: TModel; x, y: SizeInt; p: Integer; X0, Y0: SizeInt): Boolean; inline;
var q: Integer;
begin
  if (x < 0) or (y < 0) or (x >= m.cvW) or (y >= m.cvH) then Exit(False);
  q := AdamPassOf[(y and 7) * 8 + (x and 7)];
  Result := (q < p) or ((q = p) and ((y < Y0) or ((y = Y0) and (x < X0))));
end;

function CvNear(const m: TModel; bpp: SizeInt; stepX, stepY, p: Integer; X0, Y0: SizeInt): SizeInt;
var t: SizeInt;
begin
  for t := 1 to 8 do
    if CvKnown(m, X0 + stepX * t, Y0 + stepY * t, p, X0, Y0) then
      Exit(((Y0 + stepY * t) * m.cvW + X0 + stepX * t) * bpp);
  Result := -1;
end;

{ a 16-bit sample of the canvas, its high byte at o }
function CvSample(const m: TModel; o: SizeInt): Integer; inline;
begin
  Result := (Integer(m.cv[o]) shl 8) or m.cv[o + 1];
end;

{ the rounded average of the neighbours known }
function Avg4(l, r, u, d: Integer; hl, hr, hu, hd: Boolean): Integer;
var t, n: Integer;
begin
  t := 0; n := 0;
  if hl then begin Inc(t, l); Inc(n); end;
  if hr then begin Inc(t, r); Inc(n); end;
  if hu then begin Inc(t, u); Inc(n); end;
  if hd then begin Inc(t, d); Inc(n); end;
  if n > 0 then Result := (t + n div 2) div n else Result := 0;
end;

procedure CanvasContexts(const m: TModel; var c: TCanvasPos; bpp, x, k: SizeInt;
  out base: array of Cardinal; out act: Integer; var e16, e16b: Integer);
var
  Y, uy, y2, leftX, x2, i, nb, sh, s1: SizeInt;
  L, U, R, D, UL, a2, a3, a4, s4, cp, ip, dL, dU, UU, LL, hR, hD, q, i1, j1, dd, p: Integer;
  L16, U16, R16, D16, UL16, UU16, LL16, b2, b3, b4, r1, dL1, dU1, p6, q16, l1, u1, rr1, dd1: Integer;
  lob, ch, cl, hb, fw, fn, l6: Integer;
  npU, npD, cur: Cardinal;
begin
  Y := m.yy; p := m.pass;
  if k = 0 then begin
    c.cX := ADAM_X0[p] + (x div bpp) * ADAM_DX[p];
    c.me := (Y * m.cvW + c.cX) * bpp;
    c.nL := CvNear(m, bpp, -1, 0, p, c.cX, Y); c.nR := CvNear(m, bpp, 1, 0, p, c.cX, Y);
    c.nU := CvNear(m, bpp, 0, -1, p, c.cX, Y); c.nD := CvNear(m, bpp, 0, 1, p, c.cX, Y);
    c.nUL := CvNear(m, bpp, -1, -1, p, c.cX, Y);
    c.nUU := -1; c.nLL := -1;
    if c.nU >= 0 then begin
      uy := c.nU div bpp div m.cvW; y2 := 2 * uy - Y;
      if CvKnown(m, c.cX, y2, p, c.cX, Y) then c.nUU := (y2 * m.cvW + c.cX) * bpp;
    end;
    if c.nL >= 0 then begin
      leftX := (c.nL div bpp) mod m.cvW; x2 := 2 * leftX - c.cX;
      if CvKnown(m, x2, Y, p, c.cX, Y) then c.nLL := (Y * m.cvW + x2) * bpp;
    end;
  end;
  if c.nL >= 0 then L := m.cv[c.nL + k] else if c.nU >= 0 then L := m.cv[c.nU + k] else L := 0;
  if c.nU >= 0 then U := m.cv[c.nU + k] else U := L;
  if c.nR >= 0 then R := m.cv[c.nR + k] else R := L;
  if c.nD >= 0 then D := m.cv[c.nD + k] else D := U;
  if c.nUL >= 0 then UL := m.cv[c.nUL + k] else UL := U;
  if c.nUU >= 0 then UU := m.cv[c.nUU + k] else UU := U;
  if c.nLL >= 0 then LL := m.cv[c.nLL + k] else LL := L;
  hR := Ord(c.nR >= 0); hD := Ord(c.nD >= 0);
  if hR = 1 then a2 := (L + R + 1) shr 1 else a2 := Clamp255(L + U - UL);
  if hD = 1 then a3 := (U + D + 1) shr 1 else a3 := U;
  s4 := 0; a4 := 0;
  if c.nL >= 0 then begin Inc(a4, L); Inc(s4); end;
  if hR = 1 then begin Inc(a4, R); Inc(s4); end;
  if c.nU >= 0 then begin Inc(a4, U); Inc(s4); end;
  if hD = 1 then begin Inc(a4, D); Inc(s4); end;
  if s4 > 0 then a4 := (a4 + s4 div 2) div s4 else a4 := 0;
  cp := 0; ip := 0; dL := 0; dU := 0;
  if k > 0 then begin
    q := m.cv[c.me + k - 1];
    cp := q; ip := c.a4prev[(k - 1) and 15];
    if c.nL >= 0 then i1 := m.cv[c.nL + k - 1] else i1 := q;
    if c.nU >= 0 then j1 := m.cv[c.nU + k - 1] else j1 := i1;
    dL := q - i1; dU := q - j1;
  end;
  c.a4prev[k and 15] := a4;
  dd := Abs(L - R) * hR + Abs(U - D) * hD + Abs(L - U);
  if dd = 0 then act := 0 else if dd < 4 then act := 1 else if dd < 8 then act := 2
  else if dd < 16 then act := 3 else if dd < 32 then act := 4 else if dd < 64 then act := 5
  else if dd < 128 then act := 6 else act := 7;
  npU := 0; npD := 0; cur := 0;
  if bpp < 4 then nb := bpp else nb := 4;
  for i := 0 to nb - 1 do begin
    npU := npU shl 8; npD := npD shl 8;
    if c.nU >= 0 then npU := npU or m.cv[c.nU + i];
    if hD = 1 then npD := npD or m.cv[c.nD + i]
    else if hR = 1 then npD := npD or m.cv[c.nR + i];
  end;
  for i := 0 to k - 1 do cur := (cur shl 8) or m.cv[c.me + i];
  base[0] := Hash(k, Clamp255(U + dU), 3);
  base[1] := Hash(k, Clamp255(L + dL), 5);
  base[2] := Hash(k, Cardinal(Clamp255(2 * U - UU)) or (Cardinal(Clamp255(2 * L - LL)) shl 8), 7);
  base[3] := Hash(PixelKey(k, cur), npU, 8);
  base[4] := Hash(k, Cardinal(a2) or (Cardinal(hR) shl 8), 9);
  base[5] := Hash(k, Cardinal(a3) or (Cardinal(hD) shl 8), 10);
  base[6] := Hash(k, Cardinal(Clamp255(a4 + cp - ip)) or (Cardinal(cp - ip + 256) shl 8), 12);
  base[7] := Hash(PixelKey(k, cur), npD, Cardinal(14 + hD));
  if m.sample16 = 2 then begin
    { ppamodelc.c's 16-bit samples on the canvas }
    lob := k and 1; ch := k shr 1; sh := k - lob;
    if c.nL >= 0 then L16 := CvSample(m, c.nL + sh) else if c.nU >= 0 then L16 := CvSample(m, c.nU + sh) else L16 := 0;
    if c.nU >= 0 then U16 := CvSample(m, c.nU + sh) else U16 := L16;
    if c.nR >= 0 then R16 := CvSample(m, c.nR + sh) else R16 := L16;
    if c.nD >= 0 then D16 := CvSample(m, c.nD + sh) else D16 := U16;
    if c.nUL >= 0 then UL16 := CvSample(m, c.nUL + sh) else UL16 := U16;
    if c.nUU >= 0 then UU16 := CvSample(m, c.nUU + sh) else UU16 := U16;
    if c.nLL >= 0 then LL16 := CvSample(m, c.nLL + sh) else LL16 := L16;
    if hR = 1 then b2 := (L16 + R16 + 1) shr 1 else b2 := Clamp16(L16 + U16 - UL16);
    if hD = 1 then b3 := (U16 + D16 + 1) shr 1 else b3 := U16;
    b4 := Avg4(L16, R16, U16, D16, c.nL >= 0, hR = 1, c.nU >= 0, hD = 1);
    r1 := 0; dL1 := 0; dU1 := 0;
    if ch > 0 then begin
      s1 := sh - 2;
      q16 := CvSample(m, c.me + s1);
      if c.nL >= 0 then l1 := CvSample(m, c.nL + s1) else if c.nU >= 0 then l1 := CvSample(m, c.nU + s1) else l1 := 0;
      if c.nU >= 0 then u1 := CvSample(m, c.nU + s1) else u1 := l1;
      if c.nR >= 0 then rr1 := CvSample(m, c.nR + s1) else rr1 := l1;
      if c.nD >= 0 then dd1 := CvSample(m, c.nD + s1) else dd1 := u1;
      r1 := q16 - Avg4(l1, rr1, u1, dd1, c.nL >= 0, hR = 1, c.nU >= 0, hD = 1);
      dL1 := q16 - l1; dU1 := q16 - u1;
    end;
    dd := Abs(L16 - R16) * hR + Abs(U16 - D16) * hD + Abs(L16 - U16);
    if dd = 0 then act := 0 else if dd < 16 then act := 1 else if dd < 64 then act := 2
    else if dd < 256 then act := 3 else if dd < 1024 then act := 4 else if dd < 4096 then act := 5
    else if dd < 16384 then act := 6 else act := 7;
    p6 := Clamp16(b4 + r1);
    if lob = 0 then begin
      if ch > 0 then begin
        if r1 < -255 then cl := 0 else if r1 > 255 then cl := 2 else cl := 1;
      end else cl := 3;
      base[0] := Hash(k, Cardinal(Clamp16(U16 + dU1)) shr 8, 41);
      base[1] := Hash(k, Cardinal(Clamp16(L16 + dL1)) shr 8, 42);
      base[2] := Hash(k, (Cardinal(Clamp16(2 * U16 - UU16)) shr 8) or ((Cardinal(Clamp16(2 * L16 - LL16)) shr 8) shl 8), 43);
      base[4] := Hash(k, (Cardinal(b2) shr 8) or (Cardinal(hR) shl 8), 44);
      base[5] := Hash(k, (Cardinal(b3) shr 8) or (Cardinal(hD) shl 8), 45);
      base[6] := Hash(k, (Cardinal(p6) shr 8) or (Cardinal(cl) shl 8), 46);
      e16 := p6 shr 8;
      if act > 3 then e16b := 7 else e16b := 4 + act;
    end else begin
      hb := m.cv[c.me + sh];
      fw := Ord((c.nL >= 0) and (m.cv[c.nL + sh] = m.cv[c.nL + sh + 1]));
      fn := Ord((c.nU >= 0) and (m.cv[c.nU + sh] = m.cv[c.nU + sh + 1]));
      l6 := p6 - (hb shl 8);
      if l6 < -1 then l6 := -1;
      if l6 > 256 then l6 := 256;
      base[6] := Hash(k, Cardinal(l6 + 1) or (Cardinal(act) shl 9), 56);
      if (fw = 1) and (fn = 1) then e16 := hb
      else if (p6 shr 8) = hb then e16 := p6 and 255
      else if (p6 shr 8) > hb then e16 := 255
      else e16 := 0;
      e16b := fw + 2 * fn;
    end;
  end;
end;

{ One line of pixels, the Pascal reference of ppamodelc.c's ppam_row: the
  same arithmetic, step by step, so that both give the same stream. }
procedure PascalRow(var m: TModel; var px: TPixels; row, prior, rb: SizeInt; y, y0, bandStart: SizeInt;
  enc: PArithEncoder; dec: PArithDecoder);
var
  bpp, x, k, i, s0, p0, nb, bpos, mptr, mlen, cand, l, ai: SizeInt;
  hasPrior: Boolean;
  W, N, NW, NE, NN, WW, grad, avg, res, res2, dW, dN, act, d, jj, nd, b: Integer;
  w16, n16, nw16, g16, a16, hi, lg, la: Integer;
  ne16, nn16, ww16, r1, dw1, dn1, lob, ch, hb, fw, fn, cl, e16, e16b, eexp, e2, e2b, eexp2: Integer;
  pr16, lv: array[0..7] of Integer;
  base, bkt, idx: array[0..NCTX - 1] of Cardinal;
  st: array[0..NIN + 1] of Integer;
  np, cur, partial, h: Cardinal;
  value, expected, mbucket, j, node, dot, dot2, p, pm, bit, err, mexp, sp, sidx, lo, wt, pa, g, v, ws, ws2, byteV: Integer;
  apBase: SizeInt;
  cs: TCanvasPos;
begin
  bpp := px.bpp;
  cs := Default(TCanvasPos);
  { the band's first line has none above: bands decode independently }
  hasPrior := y > y0;
  k := bpp - 1;
  for x := 0 to rb - 1 do begin
    Inc(k); if k = bpp then k := 0;
    e16 := -1; e16b := 0; e2 := -1; e2b := 0;
    if m.cv <> nil then CanvasContexts(m, cs, bpp, x, k, base, act, e16, e16b)
    else begin
      if x >= bpp then W := px.data[row + x - bpp] else W := 0;
      if hasPrior then N := px.data[prior + x] else N := W;
      if hasPrior and (x >= bpp) then NW := px.data[prior + x - bpp] else NW := N;
      if hasPrior and (x + bpp < rb) then NE := px.data[prior + x + bpp] else NE := N;
      grad := Clamp255(W + N - NW);
      d := Abs(W - NW) + Abs(N - NW) + Abs(N - NE);
      if d = 0 then act := 0 else if d < 4 then act := 1 else if d < 8 then act := 2
      else if d < 16 then act := 3 else if d < 32 then act := 4 else if d < 64 then act := 5
      else if d < 128 then act := 6 else act := 7;
      avg := (W + N + 1) shr 1;
      dW := 0; dN := 0; res2 := 0;
      if k > 1 then begin
        i := x - 2;
        if i >= bpp then jj := px.data[row + i - bpp] else jj := 0;
        if hasPrior then nd := px.data[prior + i] else nd := jj;
        if hasPrior and (i >= bpp) then b := px.data[prior + i - bpp] else b := nd;
        res2 := px.data[row + i] - Clamp255(jj + nd - b);
      end;
      if k > 0 then begin
        i := x - 1;
        res := px.data[row + i];
        if i >= bpp then jj := px.data[row + i - bpp] else jj := 0;
        if hasPrior then nd := px.data[prior + i] else nd := jj;
        if hasPrior and (i >= bpp) then b := px.data[prior + i - bpp] else b := nd;
        dW := res - jj;
        dN := res - nd;
        res := res - Clamp255(jj + nd - b);
      end else res := 0;
      base[0] := Hash(k, W, 1);
      base[1] := Hash(k, N, 2);
      base[2] := Hash(k, Clamp255(N + dN), 3);
      base[3] := Hash(k, Cardinal(avg) + (Cardinal(Clamp255(NE)) shl 8), 4);
      base[4] := Hash(k, Clamp255(W + dW), 5);
      if hasPrior and (y > y0 + 1) then NN := px.data[prior - rb + x] else NN := N;
      if x >= 2 * bpp then WW := px.data[row + x - 2 * bpp] else WW := W;
      if k > 1 then v := (res + res2) div 2 else v := res;
      base[5] := Hash(k, Cardinal(Clamp255(grad + v)) or (Cardinal(res2 + 256) shl 8), 7);
      base[6] := Hash(k, Cardinal(Clamp255(2 * N - NN)) or (Cardinal(Clamp255(2 * W - WW)) shl 8), 8);
      if m.expect8 then begin
        { ppamodelc.c's two expected bytes of 8-bit samples (version 7) }
        if k > 1 then v := (res + res2) div 2 else v := res;
        e16 := Clamp255(grad + v); e16b := 8 + act;
        e2 := Clamp255(N + dN); e2b := 16 + act;
      end;
      if m.sample16 = 1 then begin
        s0 := x - (k and 1);
        if s0 >= bpp then w16 := (px.data[row + s0 - bpp] shl 8) or px.data[row + s0 - bpp + 1] else w16 := 0;
        if hasPrior then n16 := (px.data[prior + s0] shl 8) or px.data[prior + s0 + 1] else n16 := w16;
        if hasPrior and (s0 >= bpp) then nw16 := (px.data[prior + s0 - bpp] shl 8) or px.data[prior + s0 - bpp + 1]
        else nw16 := n16;
        g16 := w16 + n16 - nw16;
        if g16 < 0 then g16 := 0;
        if g16 > 65535 then g16 := 65535;
        a16 := (w16 + n16 + 1) shr 1;
        if (k and 1) = 0 then begin
          base[5] := Hash(k, g16 shr 4, 11);
          base[6] := Hash(k, a16 shr 4, 12);
        end else begin
          hi := px.data[row + s0] shl 8; lg := g16 - hi; la := a16 - hi;
          if lg < -1 then lg := -1;
          if lg > 256 then lg := 256;
          if la < -1 then la := -1;
          if la > 256 then la := 256;
          base[5] := Hash(k, lg + 1, 13);
          base[6] := Hash(k, Cardinal(la + 1) or (Cardinal(lg + 1) shl 9), 14);
        end;
      end;
      if m.sample16 >= 2 then begin
        { ppamodelc.c's 16-bit model of version 7 (and 8) }
        lob := k and 1; ch := k shr 1;
        s0 := x - lob;
        if s0 >= bpp then w16 := Sample16At(px, row + s0 - bpp) else w16 := 0;
        if hasPrior then n16 := Sample16At(px, prior + s0) else n16 := w16;
        if hasPrior and (s0 >= bpp) then nw16 := Sample16At(px, prior + s0 - bpp) else nw16 := n16;
        if hasPrior and (s0 + bpp < rb) then ne16 := Sample16At(px, prior + s0 + bpp) else ne16 := n16;
        if hasPrior and (y > y0 + 1) then nn16 := Sample16At(px, prior - rb + s0) else nn16 := n16;
        if s0 >= 2 * bpp then ww16 := Sample16At(px, row + s0 - 2 * bpp) else ww16 := w16;
        g16 := Clamp16(w16 + n16 - nw16);
        d := Abs(w16 - nw16) + Abs(n16 - nw16) + Abs(n16 - ne16);
        if d = 0 then act := 0 else if d < 16 then act := 1 else if d < 64 then act := 2
        else if d < 256 then act := 3 else if d < 1024 then act := 4 else if d < 4096 then act := 5
        else if d < 16384 then act := 6 else act := 7;
        r1 := 0; dw1 := 0; dn1 := 0;
        if ch > 0 then begin
          i := s0 - 2;
          v := Sample16At(px, row + i);
          if i >= bpp then jj := Sample16At(px, row + i - bpp) else jj := 0;
          if hasPrior then nd := Sample16At(px, prior + i) else nd := jj;
          if hasPrior and (i >= bpp) then b := Sample16At(px, prior + i - bpp) else b := nd;
          r1 := v - Clamp16(jj + nd - b); dw1 := v - jj; dn1 := v - nd;
          if (m.sample16 = 3) and (ch = 2) then begin
            { version 8: blue by green and red, the residual 2 to 1 }
            i := s0 - 4;
            v := Sample16At(px, row + i);
            if i >= bpp then jj := Sample16At(px, row + i - bpp) else jj := 0;
            if hasPrior then nd := Sample16At(px, prior + i) else nd := jj;
            if hasPrior and (i >= bpp) then b := Sample16At(px, prior + i - bpp) else b := nd;
            r1 := (2 * r1 + (v - Clamp16(jj + nd - b))) div 3;
            dw1 := (dw1 + (v - jj)) div 2; dn1 := (dn1 + (v - nd)) div 2;
          end;
        end;
        pr16[0] := w16; pr16[1] := n16; pr16[2] := Clamp16(n16 + dn1); pr16[3] := (w16 + n16 + 1) shr 1;
        pr16[4] := Clamp16(w16 + dw1); pr16[5] := Clamp16(g16 + r1); pr16[6] := Clamp16(2 * n16 - nn16);
        pr16[7] := (w16 + ne16 + 1) shr 1;
        if lob = 0 then begin
          if ch > 0 then begin
            if r1 < -255 then cl := 0 else if r1 > 255 then cl := 2 else cl := 1;
          end else cl := 3;
          base[0] := Hash(k, Cardinal(pr16[0]) shr 8, 21);
          base[1] := Hash(k, Cardinal(pr16[1]) shr 8, 22);
          base[2] := Hash(k, Cardinal(pr16[2]) shr 8, 23);
          base[3] := Hash(k, (Cardinal(pr16[3]) shr 8) or (Cardinal(ne16 shr 8) shl 12), 24);
          base[4] := Hash(k, Cardinal(pr16[4]) shr 8, 25);
          base[5] := Hash(k, (Cardinal(pr16[5]) shr 8) or (Cardinal(cl) shl 12), 26);
          base[6] := Hash(k, (Cardinal(pr16[6]) shr 8) or ((Cardinal(Clamp16(2 * w16 - ww16)) shr 8) shl 12), 27);
          e16 := pr16[5] shr 8;
          if act > 3 then e16b := 7 else e16b := 4 + act;
        end else begin
          hb := px.data[row + s0];
          fw := Ord((s0 >= bpp) and (px.data[row + s0 - bpp] = px.data[row + s0 - bpp + 1]));
          fn := Ord(hasPrior and (px.data[prior + s0] = px.data[prior + s0 + 1]));
          for i := 0 to 7 do begin
            lv[i] := pr16[i] - (hb shl 8);
            if lv[i] < -1 then lv[i] := -1;
            if lv[i] > 256 then lv[i] := 256;
            Inc(lv[i]);
          end;
          base[3] := Hash(k, Cardinal(lv[3]) or (Cardinal(act) shl 9), 34);
          base[5] := Hash(k, Cardinal(lv[5]) or (Cardinal(act) shl 9), 36);
          base[6] := Hash(k, Cardinal(lv[6]) or (Cardinal(lv[7]) shl 9), 37);
          if (fw = 1) and (fn = 1) then e16 := hb
          else if (g16 shr 8) = hb then e16 := g16 and 255
          else if (g16 shr 8) > hb then e16 := 255
          else e16 := 0;
          e16b := fw + 2 * fn;
        end;
      end;
      np := 0; cur := 0;
      p0 := x - k;
      if bpp < 4 then nb := bpp else nb := 4;
      for i := 0 to nb - 1 do begin
        np := np shl 8;
        if hasPrior then np := np or px.data[prior + p0 + i];
      end;
      for i := 0 to k - 1 do cur := (cur shl 8) or px.data[row + p0 + i];
      base[7] := Hash(PixelKey(k, cur), np, 10);
    end;

    if enc <> nil then value := px.data[row + x] else value := 0;
    partial := 1;
    bpos := row + x;
    mptr := m.mptr; mlen := m.mlen;
    if mlen > 0 then expected := px.data[mptr] else expected := 0;
    if mlen > 15 then mbucket := 15 else mbucket := mlen;
    for i := 0 to NCTX - 1 do bkt[i] := BucketOf(BucketHash(base[i], 0), m.bucketBits);
    for j := 7 downto 0 do begin
      if j = 3 then
        for i := 0 to NCTX - 1 do bkt[i] := BucketOf(BucketHash(base[i], partial), m.bucketBits);
      if j >= 4 then node := partial
      else node := (1 shl (3 - j)) or Integer(partial and ((1 shl (3 - j)) - 1));
      ws := (k and 15) * 8 + j;
      ws2 := 128 + act * 8 + j;
      dot := 0; dot2 := 0;
      for i := 0 to NCTX - 1 do begin
        idx[i] := bkt[i] + Cardinal(node);
        st[i] := STRETCH_TAB[(m.t[i][idx[i]].q xor $8000) shr 4];
        Inc(dot, (m.w[ws, i] * st[i]) div 8192);
        Inc(dot2, (m.w[ws2, i] * st[i]) div 8192);
      end;
      mexp := -1;
      if (mlen > 0) and ((Cardinal(expected or 256) shr (j + 1)) = partial) then begin
        mexp := (expected shr j) and 1;
        sp := STRETCH_TAB[(m.mm[mbucket * 2 + mexp].q xor $8000) shr 4];
        if mexp = 1 then st[NCTX] := sp else st[NCTX] := -sp;
      end else st[NCTX] := 0;
      Inc(dot, (m.w[ws, NCTX] * st[NCTX]) div 8192);
      Inc(dot2, (m.w[ws2, NCTX] * st[NCTX]) div 8192);
      st[NCTX + 1] := 256;
      Inc(dot, (m.w[ws, NCTX + 1] * st[NCTX + 1]) div 8192);
      Inc(dot2, (m.w[ws2, NCTX + 1] * st[NCTX + 1]) div 8192);
      eexp := -1;
      if (e16 >= 0) and ((Cardinal(e16 or 256) shr (j + 1)) = partial) then begin
        eexp := (e16 shr j) and 1;
        sp := STRETCH_TAB[(m.e16c[e16b * 2 + eexp].q xor $8000) shr 4];
        if eexp = 1 then st[NCTX + 2] := sp else st[NCTX + 2] := -sp;
      end else st[NCTX + 2] := 0;
      Inc(dot, (m.w[ws, NCTX + 2] * st[NCTX + 2]) div 8192);
      Inc(dot2, (m.w[ws2, NCTX + 2] * st[NCTX + 2]) div 8192);
      eexp2 := -1;
      if (e2 >= 0) and ((Cardinal(e2 or 256) shr (j + 1)) = partial) then begin
        eexp2 := (e2 shr j) and 1;
        sp := STRETCH_TAB[(m.e16c[e2b * 2 + eexp2].q xor $8000) shr 4];
        if eexp2 = 1 then st[NCTX + 3] := sp else st[NCTX + 3] := -sp;
      end else st[NCTX + 3] := 0;
      Inc(dot, (m.w[ws, NCTX + 3] * st[NCTX + 3]) div 8192);
      Inc(dot2, (m.w[ws2, NCTX + 3] * st[NCTX + 3]) div 8192);
      dot := (dot + dot2) div 16;
      if dot > STRETCH_MAX then dot := STRETCH_MAX;
      if dot < -STRETCH_MAX - 1 then dot := -STRETCH_MAX - 1;
      p := SQUASH_TAB[dot + 2048];
      if p < 1 then p := 1;
      if p > 65535 then p := 65535;
      sidx := dot + 2048; lo := sidx shr 7; wt := sidx and 127;
      apBase := ((k and 15) * 256 + SizeInt(partial)) * 33;
      pa := (m.apm[apBase + lo] * (128 - wt) + m.apm[apBase + lo + 1] * wt) shr 7;
      pm := p;
      p := (p + 3 * pa) shr 2;
      if p < 1 then p := 1;
      if p > 65535 then p := 65535;
      if enc <> nil then begin bit := (value shr j) and 1; enc^.Encode(bit, p); end
      else bit := dec^.Decode(p);
      ai := lo + (wt shr 6);
      if bit = 1 then g := 65535 else g := 0;
      m.apm[apBase + ai] := Word(m.apm[apBase + ai] + (g - m.apm[apBase + ai]) div 64);
      err := ((bit shl 16) - pm) div 16;
      for i := 0 to NIN + 1 do begin
        v := m.w[ws, i] + (st[i] * err * LEARNING_RATE) div 65536;
        if v > W_MAX then v := W_MAX;
        if v < -W_MAX then v := -W_MAX;
        m.w[ws, i] := v;
        v := m.w[ws2, i] + (st[i] * err * LEARNING_RATE) div 65536;
        if v > W_MAX then v := W_MAX;
        if v < -W_MAX then v := -W_MAX;
        m.w[ws2, i] := v;
      end;
      for i := 0 to NCTX - 1 do CounterUpdate(m.t[i][idx[i]], bit, COUNTER_LIMIT);
      if mexp >= 0 then CounterUpdate(m.mm[mbucket * 2 + mexp], Ord(bit = mexp), COUNTER_LIMIT);
      if eexp >= 0 then CounterUpdate(m.e16c[e16b * 2 + eexp], Ord(bit = eexp), COUNTER_LIMIT);
      if eexp2 >= 0 then CounterUpdate(m.e16c[e2b * 2 + eexp2], Ord(bit = eexp2), COUNTER_LIMIT);
      partial := partial * 2 + Cardinal(bit);
    end;
    byteV := Integer(partial and $FF);
    if dec <> nil then px.data[row + x] := byteV;
    if m.cv <> nil then m.cv[cs.me + k] := byteV;
    if (mlen > 0) and (px.data[mptr] = byteV) then begin Inc(mlen); Inc(mptr); end else mlen := 0;
    if bpos + 1 - bandStart >= MIN_MATCH_LEN then begin
      h := MatchHash(px.data, bpos, m.mbits);
      if mlen = 0 then begin
        cand := m.mtab[h];
        if cand > 0 then begin
          l := 0;
          while (l < 32) and (cand - 1 - l >= bandStart) and (px.data[cand - 1 - l] = px.data[bpos - l]) do Inc(l);
          if l >= MIN_MATCH_LEN then begin mlen := l; mptr := cand; end;
        end;
      end;
      m.mtab[h] := Cardinal(bpos + 1);
    end;
    if mlen > 65535 then mlen := 65535;
    m.mptr := mptr; m.mlen := mlen;
  end;
end;

procedure CodeImage(var px: TPixels; enc: PArithEncoder; dec: PArithDecoder; streamVer: Integer);
begin
  CodeImageBand(px, 0, High(SizeInt), enc, dec, streamVer);
end;

procedure CodeImageCore(var px: TPixels; firstRow, rows: SizeInt; enc: PArithEncoder; dec: PArithDecoder;
  adam: Boolean; streamVer: Integer); forward;

procedure CodeImageBand(var px: TPixels; firstRow, rows: SizeInt; enc: PArithEncoder; dec: PArithDecoder;
  streamVer: Integer);
begin
  CodeImageCore(px, firstRow, rows, enc, dec, False, streamVer);
end;

function AdamFits(const px: TPixels): Boolean;
begin
  Result := (px.info.interlace = 1) and (px.info.depth in [8, 16]) and (Length(px.passes) = 7);
end;

procedure CodeImageAdam(var px: TPixels; enc: PArithEncoder; dec: PArithDecoder);
begin
  if not AdamFits(px) then raise Exception.Create('the Adam7 model takes interlaced images of 8- or 16-bit samples');
  CodeImageCore(px, 0, High(SizeInt), enc, dec, True, SLOW7_VERSION);
end;

procedure CodeImageCore(var px: TPixels; firstRow, rows: SizeInt; enc: PArithEncoder; dec: PArithDecoder;
  adam: Boolean; streamVer: Integer);
var
  y0, y1: SizeInt;
  m: TModel;
  pi_, y, rb, bpp, row, prior: SizeInt;
  prevFilter, f, node, bit, j, i: Integer;
  ra: TRowArgs;
  nBand: SizeInt; bBits, mBits: Integer;

  function CodeBit(var c: TAdaptiveBit; bitIn, limit: Integer): Integer;
  begin
    if enc <> nil then begin enc^.Encode(bitIn, c.p); Result := bitIn; end
    else Result := dec^.Decode(c.p);
    c.Update(Result, limit);
  end;

begin
  { the band's filtered bytes: its lines of a non-interlaced image (as the
    loop below takes them), every line of an interlaced one }
  nBand := 0;
  if Length(px.passes) = 1 then begin
    y := px.passes[0].height - firstRow;
    if rows < y then y := rows;
    if y > 0 then nBand := y * (px.passes[0].rowBytes + 1);
  end else
    for pi_ := 0 to High(px.passes) do
      nBand := nBand + px.passes[pi_].height * (px.passes[pi_].rowBytes + 1);
  BandBits(nBand, streamVer, bBits, mBits);
  { InitModel inside: what it took is given back even if it fails }
  m.slot := 0;
  try
  InitModel(m, bBits, mBits);
  bpp := px.bpp;
  prevFilter := 5;
  ra := Default(TRowArgs);
  ra.bpp := bpp;
  for i := 0 to NCTX - 1 do ra.t[i] := m.t[i];
  ra.w := @m.w[0, 0];
  ra.recip := @RECIPROCAL[0];
  ra.stretchTab := @STRETCH_TAB[0];
  ra.squashTab := @SQUASH_TAB[0];
  ra.bucketBits := m.bucketBits; ra.limit := COUNTER_LIMIT; ra.wMax := W_MAX;
  ra.rate := LEARNING_RATE; ra.stretchMax := STRETCH_MAX;
  ra.encoding := Ord(enc <> nil);
  ra.apm := @m.apm[0];
  if Length(px.data) > 0 then ra.data := @px.data[0] else ra.data := nil;
  ra.mtab := @m.mtab[0]; ra.mbits := m.mbits;
  ra.mptr := @m.mptr; ra.mlen := @m.mlen; ra.mm := @m.mm[0];
  if px.info.depth <> 16 then m.sample16 := 0
  else if (streamVer >= SLOW8_VERSION) and not adam and (px.info.colorType in [2, 6]) then m.sample16 := 3
  else if streamVer >= SLOW7_VERSION then m.sample16 := 2
  else m.sample16 := 1;
  ra.sample16 := m.sample16;
  ra.e16c := @m.e16c[0];
  { the expected bytes of 8-bit samples: version 7's slow model, not the
    canvas of the Adam7 model }
  m.expect8 := (px.info.depth <> 16) and (streamVer >= SLOW7_VERSION) and not adam;
  ra.expect8 := Ord(m.expect8);
  m.cv := nil;
  if adam then begin
    m.cvW := px.info.width; m.cvH := px.info.height;
    SetLength(m.cv, m.cvW * m.cvH * bpp);
    ra.cv := @m.cv[0]; ra.cvW := m.cvW; ra.cvH := m.cvH;
    ra.passOf := @AdamPassOf[0];
    { the canvas has the contexts: no 16-bit ones of the slow model's }
    { the 16-bit model of the canvas is version 7's, as the Adam7 model }
  end else ra.cv := nil;
  for pi_ := 0 to High(px.passes) do begin
    rb := px.passes[pi_].rowBytes;
    { a band of a non-interlaced image, or every line }
    y0 := 0; y1 := px.passes[pi_].height - 1;
    if Length(px.passes) = 1 then begin
      if firstRow > y0 then y0 := firstRow;
      if (rows < High(SizeInt) - firstRow) and (firstRow + rows - 1 < y1) then y1 := firstRow + rows - 1;
    end;
    for y := y0 to y1 do begin
      { the line's filter: 3 bits, a binary tree }
      if enc <> nil then f := px.filters[px.passes[pi_].firstLine + y] else f := 0;
      node := 1;
      for j := 2 downto 0 do begin
        bit := CodeBit(m.filt[prevFilter, node], (f shr j) and 1, FILTER_LIMIT);
        node := node * 2 + bit;
      end;
      f := node - 8;
      { a damaged stream can give 5 to 7, which no PNG has: refused here
        (the filter is a context's index below, and the release build checks
        no ranges) }
      if f > 4 then raise Exception.Create('damaged stream: a line filter above 4');
      if dec <> nil then px.filters[px.passes[pi_].firstLine + y] := f;
      prevFilter := f;
      row := px.passes[pi_].first + y * rb;
      prior := row - rb;
      if adam then begin
        m.pass := pi_; m.yy := ADAM_Y0[pi_] + y * ADAM_DY[pi_];
        ra.pass := pi_; ra.yy := m.yy;
      end;
      if UseC then begin
        if rb = 0 then Continue;
        ra.row := @px.data[row];
        if y > y0 then begin ra.prior := @px.data[prior]; ra.hasPrior := 1; end
        else begin ra.prior := @px.data[row]; ra.hasPrior := 0; end;
        if y > y0 + 1 then ra.prior2 := @px.data[prior - rb] else ra.prior2 := nil;
        ra.bandStart := px.passes[pi_].first + y0 * rb;
        ra.rowPos := row;
        ra.rb := rb;
        if enc <> nil then begin
          { room for the worst: 16 bits out for every bit in }
          if enc^.n + 16 * rb + 64 > Length(enc^.d) then SetLength(enc^.d, 2 * (enc^.n + 16 * rb + 64));
          ra.x1 := @enc^.x1; ra.x2 := @enc^.x2; ra.x := nil;
          ra.buf := @enc^.d[0]; ra.pos := @enc^.n; ra.len := Length(enc^.d);
        end else begin
          ra.x1 := @dec^.x1; ra.x2 := @dec^.x2; ra.x := @dec^.x;
          if Length(dec^.d) > 0 then ra.buf := @dec^.d[0] else ra.buf := nil;
          ra.pos := @dec^.p; ra.len := Length(dec^.d);
        end;
        ppam_row(ra);
        Continue;
      end;
      PascalRow(m, px, row, prior, rb, y, y0, px.passes[pi_].first + y0 * rb, enc, dec);
    end;
  end;
  finally
    GiveTables(m);
    m.cv := nil;
  end;
end;

const
  BYTE_TABLE_BITS = 18;
  BYTE_TABLE_MASK = (1 shl BYTE_TABLE_BITS) - 1;
  BYTE_LIMIT = 127;

procedure TByteModel.Init;
var i, j: Integer;
begin
  for i := 0 to 3 do begin
    t[i] := nil;
    SetLength(t[i], BYTE_TABLE_MASK + 1);   { zeros: every counter at 1/2 }
  end;
  for i := 0 to 7 do for j := 0 to 4 do w[i, j] := (1 shl 16) div 4;
  hist := 0;
end;

{$push}{$Q-}{$R-}
function ByteSlot(order: Integer; hist, partial: Cardinal): Cardinal; inline;
var h: Cardinal;
begin
  case order of
    0: h := 0;
    1: h := hist and $FF;
    2: h := hist and $FFFF;
  else h := hist and $FFFFFF;
  end;
  h := (h + Cardinal(order) shl 24) * Cardinal(2654435761);
  Result := ((h shr (32 - BYTE_TABLE_BITS)) xor ((partial * Cardinal(2246822519)) shr (32 - BYTE_TABLE_BITS))) and BYTE_TABLE_MASK;
end;
{$pop}

{ CodeBytes in C (ppamodelc.c's ppam_bytes), the same bits: the encoder's
  buffer made large enough for each piece first (a bit's probability is at
  least 1/65536, and a range may be down to one value: at most four
  bytes out a bit) }
procedure CodeBytesC(var m: TByteModel; var data: TBytes; first, n: SizeInt;
  enc: PArithEncoder; dec: PArithDecoder);
const PIECE = 4096;
var a: TBytesArgs; i: Integer; k, need: SizeInt;
begin
  a := Default(TBytesArgs);
  for i := 0 to 3 do a.t[i] := @m.t[i][0];
  a.w := @m.w[0, 0]; a.hist := @m.hist;
  a.recip := @RECIPROCAL[0]; a.stretchTab := @STRETCH_TAB[0]; a.squashTab := @SQUASH_TAB[0];
  a.encoding := Ord(enc <> nil);
  while n > 0 do begin
    k := n; if k > PIECE then k := PIECE;
    a.data := @data[first]; a.n := k;
    if enc <> nil then begin
      need := enc^.n + 33 * k + 16;
      if Length(enc^.d) < need then
        if 2 * Length(enc^.d) > need then SetLength(enc^.d, 2 * Length(enc^.d)) else SetLength(enc^.d, need);
      a.x1 := @enc^.x1; a.x2 := @enc^.x2; a.buf := @enc^.d[0]; a.pos := @enc^.n;
    end else begin
      a.x1 := @dec^.x1; a.x2 := @dec^.x2; a.x := @dec^.x; a.pos := @dec^.p;
      a.len := Length(dec^.d);
      if a.len > 0 then a.buf := @dec^.d[0] else a.buf := nil;
    end;
    ppam_bytes(a);
    first := first + k; n := n - k;   { (Dec is the decoder here) }
  end;
end;

procedure CodeBytes(var m: TByteModel; var data: TBytes; first, n: SizeInt;
  enc: PArithEncoder; dec: PArithDecoder);
var
  q: SizeInt; j, i, bit, dot, p, err, value: Integer;
  partial: Cardinal; idx: array[0..3] of Cardinal; st: array[0..4] of Integer;
begin
  if UseC and (n > 0) then begin CodeBytesC(m, data, first, n, enc, dec); Exit; end;
  { the Pascal reference }
  for q := first to first + n - 1 do begin
    if enc <> nil then value := data[q] else value := 0;
    partial := 1;
    for j := 7 downto 0 do begin
      dot := 0;
      for i := 0 to 3 do begin
        idx[i] := ByteSlot(i, m.hist, partial);
        st[i] := Stretch(m.t[i][idx[i]].p xor $8000);
        Inc(dot, (m.w[j, i] * st[i]) div 8192);
      end;
      st[4] := 256;
      Inc(dot, (m.w[j, 4] * st[4]) div 8192);
      p := Squash(dot div 8);
      if enc <> nil then begin bit := (value shr j) and 1; enc^.Encode(bit, p); end
      else bit := dec^.Decode(p);
      err := ((bit shl 16) - p) div 16;
      for i := 0 to 4 do begin
        m.w[j, i] := m.w[j, i] + (st[i] * err * LEARNING_RATE) div 65536;
        if m.w[j, i] > W_MAX then m.w[j, i] := W_MAX;
        if m.w[j, i] < -W_MAX then m.w[j, i] := -W_MAX;
      end;
      for i := 0 to 3 do begin
        m.t[i][idx[i]].p := m.t[i][idx[i]].p xor $8000;
        m.t[i][idx[i]].Update(bit, BYTE_LIMIT);
        m.t[i][idx[i]].p := m.t[i][idx[i]].p xor $8000;
      end;
      partial := partial * 2 + Cardinal(bit);
    end;
    value := Integer(partial and $FF);
    if dec <> nil then data[q] := value;
    m.hist := ((m.hist shl 8) or Cardinal(value)) and $FFFFFF;
  end;
end;

function ModelSimd: string;
begin
  Result := StrPas(ppam_simd);
end;

procedure InitAdamPassOf;
var i, x, y: Integer;
begin
  for i := 0 to 6 do
    for y := 0 to 7 do
      for x := 0 to 7 do
        if (y mod ADAM_DY[i] = ADAM_Y0[i]) and (x mod ADAM_DX[i] = ADAM_X0[i]) then AdamPassOf[y * 8 + x] := i;
end;

initialization
  InitAdamPassOf;
  UseC := GetEnvironmentVariable('PPA_NOC') <> '1';
  if GetEnvironmentVariable('PPA_NOSSE41') = '1' then ppam_set_simd(0);
  InitCriticalSection(PoolLock);
finalization
  PoolFree := nil;
  DoneCriticalSection(PoolLock);
end.
