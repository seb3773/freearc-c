{ One deflate stream at a time, as libppa's ppa_deflate_* (ppa.h) give it
  to a C program: PDA's PDF and ZIP streams. A stream -> the bytes it holds
  and a recipe (ppapreflate's, behind a byte of version), and back to the
  same bits.

  A context (TDeflCtx) is one thread's: it holds the size cap and the last
  stream's recipe, tried first on the next stream (a document's streams are
  mostly made by the same encoder with the same settings: PDA's batch),
  and the predictor's parameters of the last kind-3 recipe searched for
  on a stream of code lengths neither zlib's nor libdeflate's, tried on
  the next such stream (an encoder PPA does not emulate, PKZIP's in a
  ZIP: its corrections, while not many more than the search's, instead of
  the search; not at LEVEL_MAX). A
  recipe is the same whichever context made or reads it; what the hint
  changes is how long the search takes, and which of the recipes that give
  the stream back is found when there are several.

  A recipe's bytes: the codec stream version that holds it (3 to
  STREAM_VERSION: ppapreflate.RecipeVersion, kind 0's taken as 3), then
  RecipeBytes (doc/PREFLATE.md) with no tail. A reader refuses a version
  above its own STREAM_VERSION (DC_VERSION): a later PPA's encoder. }
unit ppadeflctx;

{$I ppa.inc}

interface

uses SysUtils, ppadeflate, ppazlib, ppapreflate, ppacodec, ppacorr;

const
  { the results, ppa.h's codes }
  DC_OK = 0;
  DC_NOT_TAKEN = 1;
  DC_DATA = 2;
  DC_MEMORY = 3;
  DC_ARG = 6;
  DC_VERSION = 7;
  { the flags: the framing (bits 0-1), the level (bits 4-5: 1 LEVEL_FAST,
    2 or 0 LEVEL_DEFAULT, 3 LEVEL_MAX; ppa.h's PPA_DEFLATE_LEVEL_*, three
    levels as before the five of 0.8.0) }
  DEFL_RAW = 1;
  DEFL_ZLIB = 2;
  DEFL_AUTO = 3;
  DEFL_LEVEL_SHIFT = 4;
  DEFL_FLAGS_KNOWN = 3 or (3 shl DEFL_LEVEL_SHIFT);
  { the cap on a stream's bytes when the caller gives none }
  DEFL_MAX_PLAIN_DEFAULT = SizeInt(1) shl 30;
  { the most tokens a context keeps between streams (4 bytes each) }
  SCRATCH_TOKENS_KEPT = 1 shl 20;

type
  TDeflCtx = class
    maxPlain: SizeInt;
    { the last stream's recipe, when it is of a kind worth trying again
      (zlib's parameters, miniz, libdeflate: each costs one encode) }
    havePrev: Boolean;
    prev: TDeflRecipe;
    { the predictor's parameters of the last kind-3 recipe the search found
      for a stream of trees of its own (OwnTrees: an encoder PPA does not
      emulate, PKZIP's in a ZIP), tried on the next such streams, and its
      corrections' bytes per stream byte: the hint's taken while its
      corrections are at most 16 bytes and twice that rate (not at
      LEVEL_MAX) }
    haveCorr: Boolean;
    corrPrm: TPredParams;
    corrRate: Double;
    { how many streams the hint gave (the tests') }
    hits: SizeInt;
    { zlib's tables, kept from one stream to the next }
    scratch: TZlibScratch;
    constructor Create(aMaxPlain: SizeUInt);
    { the scratch's tokens let go when a long stream grew them (a context
      is kept for a file's streams: a gigabyte's would stay) }
    procedure TrimScratch;
    { src[0..n) -> plain, recipe; consumed: where the deflate data ends
      (with the Adler-32 when zlib-framed and it is the right one): the
      bytes after it are the caller's, not in the recipe. DC_DATA: not a
      deflate stream, errPos the byte where that showed. }
    function Analyze(src: PByte; n: SizeUInt; flags: LongInt; out plain, recipe: TBytes;
      out consumed, errPos: SizeUInt): LongInt;
    { plain and a recipe of Analyze's -> the stream. maxOut caps it (0: no
      cap). }
    function Rebuild(plain: PByte; plainSize: SizeUInt; rec: PByte; recSize: SizeUInt;
      maxOut: SizeUInt; out stream: TBytes; out errPos: SizeUInt): LongInt;
  end;

{ the version byte a recipe is written with }
function DeflRecipeVersion(const r: TDeflRecipe): Integer;

implementation

function DeflRecipeVersion(const r: TDeflRecipe): Integer;
begin
  Result := RecipeVersion(r);
  if Result < 3 then Result := 3;
end;

constructor TDeflCtx.Create(aMaxPlain: SizeUInt);
begin
  inherited Create;
  if (aMaxPlain = 0) or (aMaxPlain > SizeUInt(DEFL_MAX_PLAIN_DEFAULT)) then maxPlain := DEFL_MAX_PLAIN_DEFAULT
  else maxPlain := aMaxPlain;
end;

function Same(const a, b: TBytes): Boolean;
begin
  Result := (Length(a) = Length(b)) and ((Length(a) = 0) or CompareMem(@a[0], @b[0], Length(a)));
end;

{ a zlib header but for FDICT (a preset dictionary: not taken) }
function IsFdictHeader(src: PByte; n: SizeUInt): Boolean;
var b0, b1: Byte;
begin
  if n < 2 then Exit(False);
  { the bytes into locals first: FreePascal widens `src[1] and $20` to a
    4-byte load, past the caller's 2 bytes }
  b0 := src[0]; b1 := src[1];
  Result := ((b0 and $0F) = 8) and ((b0 shr 4) <= 7) and
            ((b1 and $20) <> 0) and (((LongWord(b0) shl 8) or b1) mod 31 = 0);
end;

{ Whether z's first dynamic block has code lengths neither zlib (nor
  zlib-ng, miniz: the same) nor libdeflate builds: an encoder of its own.
  False with no dynamic block. }
function OwnTrees(const z: TZStream): Boolean;
var bi: SizeInt;
begin
  for bi := 0 to High(z.blocks) do
    if z.blocks[bi].btype = btDynamic then
      Exit(not ZlibTreesAre(z, bi) and not LibdeflateTrees(z, bi));
  Result := False;
end;

function TDeflCtx.Analyze(src: PByte; n: SizeUInt; flags: LongInt; out plain, recipe: TBytes;
  out consumed, errPos: SizeUInt): LongInt;
var a, back, rb, c: TBytes; z: TZStream; res: TZResult; r: TDeflRecipe; framing: TDeflFraming;
    level: Integer; found, own: Boolean;
begin
  plain := nil; recipe := nil; consumed := 0; errPos := 0;
  r := Default(TDeflRecipe); back := nil;
  if (flags and not DEFL_FLAGS_KNOWN) <> 0 then Exit(DC_ARG);
  case flags and 3 of
    DEFL_RAW: framing := dfRaw;
    DEFL_ZLIB: framing := dfZlib;
    DEFL_AUTO: framing := dfAuto;
  else Exit(DC_ARG);
  end;
  case (flags shr DEFL_LEVEL_SHIFT) and 3 of
    1: level := LEVEL_FAST;
    3: level := LEVEL_MAX;
  else level := LEVEL_DEFAULT;
  end;
  if n = 0 then Exit(DC_DATA);
  { a preset dictionary: the stream needs bytes it does not hold }
  if (framing <> dfRaw) and IsFdictHeader(src, n) then Exit(DC_NOT_TAKEN);
  SetLength(a, n);
  Move(src^, a[0], n);
  res := Parse(a, framing, maxPlain, z);
  if res.err = zeTooLarge then Exit(DC_MEMORY);
  if not res.Ok then begin
    errPos := res.pos;
    Exit(DC_DATA);
  end;
  { what follows is the caller's }
  consumed := n - SizeUInt(Length(z.tail));
  if Length(z.tail) > 0 then begin
    SetLength(a, consumed);
    z.tail := nil;
  end;
  found := False;
  { the last stream's recipe, on this one's bytes and framing }
  if havePrev then begin
    r := prev;
    r.raw := z.raw; r.adlerOk := z.adlerOk; r.header := z.header;
    r.endPad := z.endPad; r.tail := nil;
    found := ppapreflate.Rebuild(z.plain, r, back, 1, @scratch) and Same(back, a);
    TrimScratch;
    if found then Inc(hits);
  end;
  { the last kind-3 recipe's parameters, on a stream of trees of its own:
    their corrections, while not many more than the search's were (the
    trees keep the hint off a file's zlib streams, whose search finds a
    recipe of a few bytes) }
  own := not found and OwnTrees(z);
  if own and haveCorr and (level <> LEVEL_MAX) then begin
    r := Default(TDeflRecipe);
    r.kind := RECIPE_CORR;
    r.pred := corrPrm;
    r.raw := z.raw; r.adlerOk := z.adlerOk; r.header := z.header;
    r.endPad := z.endPad; r.tail := nil;
    try
      c := CorrEncode(z, r.pred);
    except
      on EOutOfMemory do raise;
      on Exception do c := nil;
    end;
    if (Length(c) > 0) and (Length(c) <= 16 + 2 * corrRate * Length(a)) then begin
      r.corr := c;
      found := ppapreflate.Rebuild(z.plain, r, back, 1, @scratch) and Same(back, a);
      TrimScratch;
    end;
    if found then Inc(hits);
  end;
  if not found then begin
    if FindRecipe(a, z, r, RECIPE_KIND_LAST, 1, ENC_LAST, ZOP_MAX_BY_LEVEL[level]) <> dsOk then
      Exit(DC_NOT_TAKEN);
    if (r.kind = RECIPE_ZLIB) or
      ((r.kind = RECIPE_ENCODER) and (r.encoder in [ENC_MINIZ, ENC_LIBDEFLATE, ENC_ZLIBNG])) then begin
      havePrev := True;
      prev := r;
    end else if (r.kind = RECIPE_CORR) and own then begin
      haveCorr := True;
      corrPrm := r.pred;
      corrRate := Length(r.corr) / Length(a);
    end;
  end;
  rb := RecipeBytes(r);
  SetLength(recipe, Length(rb) + 1);
  recipe[0] := DeflRecipeVersion(r);
  Move(rb[0], recipe[1], Length(rb));
  plain := z.plain;
  Result := DC_OK;
end;

procedure TDeflCtx.TrimScratch;
begin
  if Length(scratch.tokLen) > SCRATCH_TOKENS_KEPT then begin
    scratch.tokLen := nil;
    scratch.tokVal := nil;
  end;
end;

function TDeflCtx.Rebuild(plain: PByte; plainSize: SizeUInt; rec: PByte; recSize: SizeUInt;
  maxOut: SizeUInt; out stream: TBytes; out errPos: SizeUInt): LongInt;
var b, p: TBytes; pos: SizeInt; r: TDeflRecipe; ver: Byte; ok: Boolean;
begin
  stream := nil; errPos := 0;
  if recSize = 0 then Exit(DC_DATA);
  ver := rec[0];
  if ver > STREAM_VERSION then Exit(DC_VERSION);
  if ver < 3 then Exit(DC_DATA);
  SetLength(b, recSize);
  Move(rec^, b[0], recSize);
  pos := 1;
  if ReadRecipe(b, pos, plainSize, 0, r) <> rrOk then begin
    errPos := 1;
    Exit(DC_DATA);
  end;
  if (SizeUInt(pos) <> recSize) or (DeflRecipeVersion(r) <> ver) then begin
    errPos := pos;
    Exit(DC_DATA);
  end;
  SetLength(p, plainSize);
  if plainSize > 0 then Move(plain^, p[0], plainSize);
  ok := ppapreflate.Rebuild(p, r, stream, 1, @scratch);
  TrimScratch;
  if not ok then begin
    errPos := 1;
    Exit(DC_DATA);
  end;
  if (maxOut > 0) and (SizeUInt(Length(stream)) > maxOut) then begin
    stream := nil;
    Exit(DC_MEMORY);
  end;
  Result := DC_OK;
end;

end.
