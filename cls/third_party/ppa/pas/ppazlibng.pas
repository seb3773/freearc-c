{ zlib-ng's deflate, exact: the stream zlib-ng writes for a stream's bytes
  with deflateInit2's parameters, called as the program that wrote it
  called it (its feed), from zlib-ng's own compressor (vendor/zlib-ng:
  zlib-ng 2.3.3's deflate, its generic C, unmodified, built by
  ppazngc.c). Recipe kind 2, encoder 4 (ppapreflate; since codec stream
  version 7) names zlib-ng, its variant, its parameters and its feed.

  Variant ZNGV_21: zlib-ng 2.1.x built without its SIMD functions, 2.2.x
  and 2.3.x with or without them, which give the same bytes (checked);
  2.0.x, and 2.1.x with them, differ at levels 1 to 5 (another variant if
  ever). Fedora links zlib-ng in zlib's place (zlib-ng-compat), as does
  python-zlib-ng.

  The feed (ppazngc.c): zlib-ng's levels 1 (deflate_quick), 5 and 6
  (deflate_medium) give other bytes when the input comes in other pieces,
  when Z_FINISH comes in a call of its own, and (more rarely) with other
  room for the output; the other levels do not. A recipe names the
  pieces (runs of rows: libpng gives one filtered row a call), where
  Z_FINISH comes and the room (none: all of it; libpng's 8 KB buffer;
  python-zlib-ng's 16 KB, doubled while full; CPython's blocks, from 3.10).
  The compressor is C only: zlib-ng
  itself is the reference (there is no Pascal path for it, and PPA_NOC
  does not change it). }
unit ppazlibng;

{$I ppa.inc}
{$ifopt R-}{$fatal ppazlibng: range checks ($R+) are mandatory}{$endif}
{$ifopt Q-}{$fatal ppazlibng: overflow checks ($Q+) are mandatory}{$endif}

interface

uses SysUtils, ppadeflate;

const
  { the variants: zlib-ng 2.1.x without SIMD, 2.2.x and 2.3.x }
  ZNGV_21 = 0;
  ZNGV_LAST = ZNGV_21;
  { the room for output each deflate() call has (ppazngc.c) }
  ZNG_OUT_ALL = 0;      { all the stream's }
  ZNG_OUT_FIXED = 1;    { one buffer of outSize, kept between calls (libpng, Pillow) }
  ZNG_OUT_DOUBLE = 2;   { outSize a call, then as much again as it has had while full (CPython to 3.9, python-zlib-ng) }
  ZNG_OUT_BLOCKS = 3;   { CPython's blocks from 3.10, 32 KiB first (Python's zlib over zlib-ng: Fedora's) }
  ZNG_OUT_LAST = ZNG_OUT_BLOCKS;
  { the most runs a feed's input may have (Adam7's passes: 7) }
  ZNG_RUNS_MAX = 16;
  { the largest outSize and a run's size and count }
  ZNG_SIZE_MAX = High(LongInt);
  { libpng's buffer (PNG_ZBUF_SIZE), CPython's first room (DEF_BUF_SIZE) }
  ZNG_LIBPNG_OUT = 8192;
  ZNG_PYTHON_OUT = 16384;

type
  { count pieces of size bytes each }
  TZngRun = record
    count, size: LongWord;
  end;
  TZngRuns = array of TZngRun;

  TZngParams = record
    variant: Integer;    { 0..ZNGV_LAST }
    level: Integer;      { 1..9 }
    strategy: Integer;   { 0..4: Z_DEFAULT_STRATEGY, Z_FILTERED, Z_HUFFMAN_ONLY, Z_RLE, Z_FIXED }
    memLevel: Integer;   { 1..9 }
    wbits: Integer;      { 8..15: deflateInit2's windowBits (negated for a raw stream) }
    finSep: Boolean;     { Z_FINISH in a call of its own, with no input (libpng, CPython) }
    outMode: Integer;    { ZNG_OUT_ALL..ZNG_OUT_LAST }
    outSize: LongWord;   { 1..ZNG_SIZE_MAX with ZNG_OUT_FIXED and ZNG_OUT_DOUBLE, 0 otherwise }
    runs: TZngRuns;      { the input's pieces, exactly its bytes; none: one piece }
  end;

function ZngValid(const p: TZngParams): Boolean;

{ plain -> the stream zlib-ng writes with p, framed (raw: bare deflate;
  otherwise zlib's header and Adler-32 around it); False on p ZngValid
  refuses or no memory }
function ZngDeflate(const plain: TBytes; const p: TZngParams; raw: Boolean; out stream: TBytes): Boolean;

{ The same as choices (blocks, tokens, plain: the deflate data, no
  framing), for ppadeflate.Encode with a recipe's framing. }
function ZngChoices(const plain: TBytes; const p: TZngParams; raw: Boolean; out e: TZStream): Boolean;

{ The parameters and feed whose stream is z's deflate data (a: z's
  stream, as parsed): tried only when z's first dynamic blocks have zlib's
  trees (zlib-ng builds them as zlib does), or none is dynamic (level 1
  writes static blocks). rows: the pieces a program that feeds a row at a
  time gives (an image's filtered rows, each pass's with Adam7), or none.
  choices: ZngChoices of it. }
function FindZngParams(const a: TBytes; const z: TZStream; const rows: TZngRuns; out p: TZngParams;
  out choices: TZStream): Boolean;

const
  { the dynamic blocks whose trees must be zlib's (the first ones) }
  ZNG_CHECK_BLOCKS = 2;

implementation

uses ppacorr;

{ zlib-ng's deflate (vendor/zlib-ng) and ppazngc.c, which calls it; the
  files of vendor/zlib-ng that pas/build_c.sh builds }
{$L ppazngc.o}
{$L zng_deflate.o}
{$L zng_deflate_fast.o}
{$L zng_deflate_huff.o}
{$L zng_deflate_medium.o}
{$L zng_deflate_quick.o}
{$L zng_deflate_rle.o}
{$L zng_deflate_slow.o}
{$L zng_deflate_stored.o}
{$L zng_trees.o}
{$L zng_insert_string.o}
{$L zng_insert_string_roll.o}
{$L zng_adler32.o}
{$L zng_zutil.o}
{$L zng_adler32_c.o}
{$L zng_adler32_fold_c.o}
{$L zng_compare256_c.o}
{$L zng_slide_hash_c.o}

type
  TAllocFn = function(n: SizeUInt): Pointer; cdecl;
  TReleaseFn = procedure(p: Pointer); cdecl;
  { ppazngc.c's ppa_zng_feed }
  TZngFeed = record
    level, strategy, memLevel, windowBits, finSep, outMode: LongInt;
    outSize: LongWord;
    nRuns: LongInt;
    runCount, runSize: PLongWord;
  end;

function ppa_zng_compress(constref f: TZngFeed; input: Pointer; n: SizeUInt; output: Pointer; cap: SizeUInt;
  expect: Pointer; expectLen: SizeUInt; alloc: TAllocFn; release: TReleaseFn): SizeUInt; cdecl;
  external name 'ppa_zng_compress';
function ppa_zng_bound(n: SizeUInt): SizeUInt; cdecl; external name 'ppa_zng_bound';

{ zlib-ng's memory: FreePascal's heap (thread-safe), nil when there is none }
function ZngAlloc(n: SizeUInt): Pointer; cdecl;
begin
  try
    Result := GetMem(n);
  except
    Result := nil;
  end;
end;

procedure ZngRelease(p: Pointer); cdecl;
begin
  FreeMem(p);
end;

function ZngValid(const p: TZngParams): Boolean;
var k: SizeInt;
begin
  Result := (p.variant >= 0) and (p.variant <= ZNGV_LAST) and (p.level >= 1) and (p.level <= 9) and
    (p.strategy >= 0) and (p.strategy <= 4) and (p.memLevel >= 1) and (p.memLevel <= 9) and
    (p.wbits >= 8) and (p.wbits <= 15) and (p.outMode >= ZNG_OUT_ALL) and (p.outMode <= ZNG_OUT_LAST) and
    ((p.outMode in [ZNG_OUT_FIXED, ZNG_OUT_DOUBLE]) = (p.outSize <> 0)) and (p.outSize <= ZNG_SIZE_MAX) and
    (Length(p.runs) <= ZNG_RUNS_MAX);
  if not Result then Exit;
  for k := 0 to High(p.runs) do
    if (p.runs[k].count = 0) or (p.runs[k].size = 0) or (p.runs[k].count > ZNG_SIZE_MAX) or
       (p.runs[k].size > ZNG_SIZE_MAX) then Exit(False);
end;

{ zlib-ng with p and plain; expect (the stream's deflate data, len bytes):
  the search's, which stops at the first byte that differs (0 then) }
function Compress(const plain: TBytes; const p: TZngParams; raw: Boolean; expect: Pointer; expectLen: SizeUInt;
  out stream: TBytes): Boolean;
var f: TZngFeed; cnt, sz: array[0..ZNG_RUNS_MAX - 1] of LongWord; k: SizeInt; cap, n: SizeUInt;
  src, buf: Pointer; empty: Byte;
begin
  stream := nil;
  if not ZngValid(p) then Exit(False);
  f := Default(TZngFeed);
  f.level := p.level;
  f.strategy := p.strategy;
  f.memLevel := p.memLevel;
  if raw then f.windowBits := -p.wbits else f.windowBits := p.wbits;
  f.finSep := Ord(p.finSep);
  f.outMode := p.outMode;
  f.outSize := p.outSize;
  f.nRuns := Length(p.runs);
  for k := 0 to High(p.runs) do begin
    cnt[k] := p.runs[k].count;
    sz[k] := p.runs[k].size;
  end;
  f.runCount := @cnt[0];
  f.runSize := @sz[0];
  cap := ppa_zng_bound(Length(plain));
  { not cleared (SetLength would touch every page of it), only what it
    writes copied }
  buf := GetMem(cap);
  if buf = nil then Exit(False);
  empty := 0;
  if Length(plain) > 0 then src := @plain[0] else src := @empty;
  n := ppa_zng_compress(f, src, Length(plain), buf, cap, expect, expectLen, @ZngAlloc, @ZngRelease);
  if n > 0 then begin
    SetLength(stream, n);
    Move(buf^, stream[0], n);
  end;
  FreeMem(buf);
  Result := n > 0;
end;

function ZngDeflate(const plain: TBytes; const p: TZngParams; raw: Boolean; out stream: TBytes): Boolean;
begin
  Result := Compress(plain, p, raw, nil, 0, stream);
end;

{ zlib-ng's stream of plain, read back: its deflate data (after the zlib
  header, before the Adler-32) always deflate, the same bytes; then e
  holds plain itself (nothing writes to a stream's bytes after Decode),
  not the copy read }
function ZngRead(const plain, stream: TBytes; raw: Boolean; out e: TZStream): Boolean;
var data: TBytes;
begin
  e := Default(TZStream);
  if raw then data := stream
  else begin
    if Length(stream) < 6 then Exit(False);
    data := Copy(stream, 2, Length(stream) - 6);
  end;
  Result := Decode(data, True, Length(plain), e).Ok and (Length(e.plain) = Length(plain)) and
    ((Length(plain) = 0) or CompareMem(@e.plain[0], @plain[0], Length(plain)));
  if Result then e.plain := plain;
end;

function ZngChoices(const plain: TBytes; const p: TZngParams; raw: Boolean; out e: TZStream): Boolean;
var stream: TBytes;
begin
  e := Default(TZStream);
  if not ZngDeflate(plain, p, raw, stream) then Exit(False);
  Result := ZngRead(plain, stream, raw, e);
end;

{ z's deflate data in a: where it starts (after a zlib header) and how
  many bytes it takes (up to the Adler-32 and the tail) }
procedure DeflateSpan(const a: TBytes; const z: TZStream; out first, len: SizeInt);
begin
  if z.raw then first := 0 else first := 2;
  len := Length(a) - first - Length(z.tail);
  if z.adlerOk then Dec(len, 4);
end;

function FindZngParams(const a: TBytes; const z: TZStream; const rows: TZngRuns; out p: TZngParams;
  out choices: TZStream): Boolean;
const
  { the commonest first: zlib-ng's default level, then 9 and 1 }
  LEVELS: array[0..8] of Integer = (6, 9, 1, 5, 4, 3, 2, 7, 8);
  MEMS: array[0..1] of Integer = (8, 9);
var bi, seen, first, len, li, mi, s, k, fd: SizeInt; stream: TBytes;
begin
  Result := False;
  p := Default(TZngParams);
  choices := Default(TZStream);
  { the quick test: the first dynamic blocks' trees }
  seen := 0;
  for bi := 0 to High(z.blocks) do
    if z.blocks[bi].btype = btDynamic then begin
      if not ZlibTreesAre(z, bi) then Exit;
      Inc(seen);
      if seen = ZNG_CHECK_BLOCKS then Break;
    end;
  DeflateSpan(a, z, first, len);
  if len <= 0 then Exit;
  p.variant := ZNGV_21;
  { the window: the zlib header's (a raw stream: 15) }
  if z.raw then p.wbits := 15 else p.wbits := (a[0] shr 4) + 8;
  if p.wbits > 15 then Exit;
  for mi := 0 to High(MEMS) do
    for s := 0 to 1 do
      for li := 0 to High(LEVELS) do begin
        p.memLevel := MEMS[mi];
        p.strategy := s;
        p.level := LEVELS[li];
        { the feeds, which (as measured) only levels 1, 5 and 6 tell
          apart: libpng's (a row a call, Z_FINISH alone, 8 KB), where there
          are rows; all at once; python-zlib-ng's (compressobj's compress()
          then flush(), and compress()) and CPython's from 3.10 (the same
          two). The other levels: all at once first, then libpng's. }
        for k := 0 to 5 do begin
          if p.level in [1, 5, 6] then fd := k
          else if k < 2 then fd := 1 - k
          else Break;
          if (fd = 0) and (Length(rows) = 0) then Continue;
          p.runs := nil;
          p.outSize := 0;
          case fd of
            0: begin p.finSep := True; p.outMode := ZNG_OUT_FIXED; p.outSize := ZNG_LIBPNG_OUT; p.runs := rows; end;
            1: begin p.finSep := False; p.outMode := ZNG_OUT_ALL; end;
            2: begin p.finSep := True; p.outMode := ZNG_OUT_DOUBLE; p.outSize := ZNG_PYTHON_OUT; end;
            3: begin p.finSep := False; p.outMode := ZNG_OUT_DOUBLE; p.outSize := ZNG_PYTHON_OUT; end;
            4: begin p.finSep := True; p.outMode := ZNG_OUT_BLOCKS; end;
            5: begin p.finSep := False; p.outMode := ZNG_OUT_BLOCKS; end;
          end;
          if not ZngValid(p) then Continue;
          if not Compress(z.plain, p, z.raw, @a[first], len, stream) then Continue;
          { the stream just made, read back (the caller rebuilds the whole
            stream from the recipe and compares it) }
          if ZngRead(z.plain, stream, z.raw, choices) then Exit(True);
        end;
      end;
  p := Default(TZngParams);
end;

end.
