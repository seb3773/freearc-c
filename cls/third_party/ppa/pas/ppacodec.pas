{ Codec layer 6: a file of the PNG family -> the compressed stream, and
  back, verified at compress time.

  The stream: one byte of version, then everything through one arithmetic
  coder:
    - the file's structure (layer 1: its chunks, what each image stream's
      chunks are cut into, the bytes after the end) and, for each image
      stream, how it is kept: as an image (layers 2-5: zlib's parameters,
      what is around its deflate data, and the image's own bytes and
      filters, modelled), or as its bytes. This part is written as bytes
      (numbers as varints) and coded with the byte model;
    - each image stream's content, in order: CodeImage, or the byte model.

  An image stream is kept as an image when its deflate stream decodes, its
  image fits its header (layer 3), zlib's parameters give its very bits
  back (layer 2b) and they are checked to do so; otherwise as its bytes. A
  JNG's JPEG is kept as its bytes for now (PJA's codec will take it).

  Compress verifies: it decompresses its own stream and compares (each
  image's deflate stream as the bytes it inflates to: zlib's parameters
  were checked to give it from them, bit for bit, when planned). A file
  that is not of the family, or that does not come back, is not taken (the
  file layer stores it as it is). Decompress never raises: a damaged or
  hostile stream gives False. The size of every image is capped before it
  is decoded: deflate cannot expand more than 1032 times, so an image
  stream of L bytes holds at most about 1032 L. }
unit ppacodec;

{$I ppa.inc}
{$ifopt R-}{$fatal ppacodec: range checks ($R+) are mandatory}{$endif}
{$ifopt Q-}{$fatal ppacodec: overflow checks ($Q+) are mandatory}{$endif}

interface

uses SysUtils;

const
  { The first byte of every stream. A new version never stops reading the
    older ones: 1, PPA 0.1.0's; 2, the static model's 320 contexts (the
    channel before's residual among them); 3, each image's deflate recipe
    in ppapreflate's RecipeBytes (kinds 0 to 3: zlib with its flushes,
    miniz, and any deflate stream through a predictor and its
    corrections); 4, version 3's and kind 2's libdeflate (encoder 2: the
    same layout, a value a version 3 reader refuses); 5, and kind 2's
    zopfli (encoder 3); 6, and zopfli's variant 1 (the Rust port: oxipng's
    --zopfli); 7, and the Adam7 model (MODE_ADAM), the slow model's second
    form (SLOW7_VERSION) and kind 2's zlib-ng (encoder 4), written when an
    image takes the slow or the Adam7 model or its recipe is zlib-ng's;
    8, an interlaced image of 8- or 16-bit samples coded as the same image
    not interlaced (FLAT_VERSION), its passes' filters in the structure,
    and the slow model's 16-bit model of RGB and RGBA taking blue by green
    and red (SLOW8_VERSION), written when an image is so or takes it;
    9, a palette (PLTE) of more than 16 colours in the structure as its
    colours' differences (PAL_VERSION), written when the file has one. }
  STREAM_VERSION = 9;
  { the first version with the Adam7 model }
  ADAM_VERSION = 7;
  { the first version whose interlaced images may be coded flat: each
    image stream's parameters in the structure end with a byte, 1 for such
    an image (then its passes' filters: their count and the bytes), else 0 }
  FLAT_VERSION = 8;
  { the first version whose PLTE chunk, when it is the file's only one and
    of more than PAL_MIN_BYTES bytes (16 colours), is in the structure as
    its colours' differences (PalForward; a last entry of fewer than 3
    bytes as it is). A smaller palette gains nothing, and the many copies
    of an animation's palette are found again better as they are (the byte
    model's matches): such files stay an older version }
  PAL_VERSION = 9;
  PAL_MIN_BYTES = 48;
  CT_PLTE = $504C5445;
  { the oldest version Compress writes: what every file needs (version 1's
    static model is not written any more). A file writes the oldest
    version that holds everything in it, so a file the zlib parameters
    give back is a version 2 stream also when newer versions exist. }
  OLDEST_WRITTEN_VERSION = 2;

const
  { Compress's levels (ppa -1 to -5, since 0.8.0; Wira's, 17/12/2026: five,
    each against one of packPNG's modes): how the model of each image is
    chosen. None is written in the stream (each image's model is), so any
    PPA reads a file of any level. Of an image ppafast takes (8-bit
    samples, not a palette): LEVEL_FASTEST, the static or the fast model as
    a sample shows, never the slow one, so it extracts about ten times as
    quick as with the slow one (ppa --fast); LEVEL_FAST, the same on a
    smaller sample, where the static model's tables weigh more, so the
    fast one more often (smaller, a little slower); LEVEL_DEFAULT, also the
    slow one where the sample shows it gains much (drawings); LEVEL_HIGH,
    the slow one where it gains less (5%); LEVEL_MAX, every image with the
    slow model, a few percent smaller still (ppa --max). }
  LEVEL_FASTEST = 1;
  LEVEL_FAST = 2;
  LEVEL_DEFAULT = 3;
  LEVEL_HIGH = 4;
  LEVEL_MAX = 5;
  LEVEL_NAMES: array[LEVEL_FASTEST..LEVEL_MAX] of string = ('fastest', 'fast', 'default', 'high', 'max');
  { zopfli's recipe (kind 2, encoder 3) costs a zopfli run to find and to
    rebuild (about 0.2 MB/s): by level, the most bytes an image stream may
    have for it to be tried. Wira's choice (16/11/2026): the fast levels
    never, the default small images (64 KiB: about a second to extract at
    most), the highest every image. }
  ZOP_MAX_BY_LEVEL: array[LEVEL_FASTEST..LEVEL_MAX] of SizeInt = (0, 0, 64 * 1024, 256 * 1024, High(SizeInt));

var
  { For the tests and ppa selftest only: every image a model can take goes
    with MODE_IMAGE, MODE_FAST or MODE_STATIC instead of the one
    ChooseModel picks (-1), so small samples run each model (the stream
    says each image's model: it decodes as any other). From the
    environment: PPA_TEST_MODEL=slow, fast or static. }
  TestModel: Integer = -1;
  { For pas/tests/test_zpaqlargs only: with a model given, every image the
    model takes stays with it, even when the file would be smaller with
    it as bytes (CompressRaw's last choice skipped), so the tests' tiny
    images still give the decoder static images of every size. }
  KeepGivenModel: Boolean = False;

const
  { how each image stream is kept, the byte the stream writes for it }
  MODE_BYTES = 0;
  { the slow model (ppamodel) }
  MODE_IMAGE = 1;
  { a JNG's JPEG through PJA's codec }
  MODE_JPEG = 2;
  { the fast adaptive model (ppafast) }
  MODE_FAST = 3;
  { the static model (ppastatic) }
  MODE_STATIC = 4;
  { the Adam7 model (ppamodel.CodeImageAdam): an interlaced image of 8- or
    16-bit samples, from stream version 7 }
  MODE_ADAM = 5;
  { Compress's model for the zpaq-std plugin's ppa3: each image the static
    model or the fast one, whichever codes ChooseModel's sample smaller
    (never the slow one; an image neither takes goes as the slow one would,
    which ppa3 refuses) }
  MODEL_SMALLER = -2;
  MODE_NAMES: array[MODE_BYTES..MODE_ADAM] of string = ('bytes', 'slow model', 'JPEG (PJA)', 'fast model',
    'static model', 'Adam7 model');

type
  { the zpaq-std plugin's check that ppa2's ZPAQL decodes a JPEG's PJA
    stream (pjazpaqlargs), which ppacodec does not link }
  TJpegZpaqlTakes = function(const stream: TBytes): Boolean;

var
  { set once by the plugin as it loads; nil: no JPEG for ppa2 }
  JpegZpaqlTakes: TJpegZpaqlTakes = nil;

type
  TCodecStats = record
    images, imageBytes: Integer;      { image streams kept as images, and their bytes }
    rawStreams, rawBytes: Integer;    { image streams kept as bytes }
    { the image streams kept each way, and the bands the images were cut into }
    modes: array[MODE_BYTES..MODE_ADAM] of Integer;
    bands: Integer;
  end;

{ data -> stream; False (with why) if the file is not taken. threads: one
  file's image streams (their zlib parameters) and bands go to as many; 1:
  everything in the calling thread. The stream is the same whatever the
  threads. model: -1, each image the model ChooseModel picks (TestModel
  for the tests); MODE_STATIC, MODE_FAST or MODE_IMAGE, every image that
  model can take with it (the zpaq-std plugin's ppa1: the static model,
  the one its ZPAQL decodes). A parameter, not a global: the plugin's
  calls run on several threads at once, and the ppa command's streams do
  not change. maxVersion: the newest stream version it may write (from
  OLDEST_WRITTEN_VERSION to STREAM_VERSION); an image stream whose recipe
  needs a newer one goes as bytes. ppa1 (the zpaq-std plugin) passes 2: its
  ZPAQL decodes version 2 only. level: LEVEL_FASTEST to LEVEL_MAX, how the
  model of an image is chosen when model is -1 (a parameter too, for the
  library's threads). jpegZpaql: a JNG's JPEG as the zpaq-std plugin's
  ppa2 decodes it (PJA's version 7 stream of its model 0, no parts, and
  only when JpegZpaqlTakes, which the plugin sets, takes it), else as
  bytes; False: PJA's stream as the ppa command writes it. }
function Compress(const data: TBytes; out stream: TBytes; out why: string;
  out stats: TCodecStats; verify: Boolean = True; threads: Integer = 1; model: Integer = -1;
  maxVersion: Integer = STREAM_VERSION; level: Integer = LEVEL_DEFAULT; jpegZpaql: Boolean = False): Boolean;
{ stream -> data; maxOut caps the file. False (with why) on any damage.
  threads: the bands decoded and the deflate streams rebuilt on as many. }
function Decompress(const stream: TBytes; maxOut: Int64; out data: TBytes; out why: string;
  threads: Integer = 1): Boolean;

type
  { why a stream did not decode: damaged (or not a stream); written by a
    newer PPA (its version byte, or a JNG's JPEG stream of a newer PJA:
    damage on that byte looks the same); memory the system did not give }
  TDecodeFailure = (dfNone, dfDamaged, dfFuture, dfMemory);

{ The settings the tests read from the environment (PPA_TEST_BAND_BYTES,
  PPA_TEST_BANDS_REVERSE, PPA_TEST_MODEL, PPA_TEST_PAR_BYTES) back to their
  defaults: a library loaded into another program
  (libppa) must not take them from that program's environment, where
  PPA_TEST_BAND_BYTES would even make streams others cannot read. }
procedure ResetTestSettings;

type
  { DecodeWork's answer: per mode, the work in its stream (an image's
    filtered bytes, a JNG JPEG's PJA stream, a stream kept as bytes) and
    its longest band, the part one thread decodes alone }
  TDecodeWork = record
    fullLen: Int64;  { in: the whole stream's length (head may be its start) }
    work, band: array[MODE_BYTES..MODE_ADAM] of Int64;
  end;

{ For the ppa command's ordering of x and t: from the start of a stream
  (its substream table and structure: head need not hold the bands), the
  work it holds, nothing decoded but the structure. False if head does not
  hold the structure or it is damaged. }
function DecodeWork(const head: TBytes; maxOut: Int64; var w: TDecodeWork): Boolean;

{ Decompress, and why it failed }
function DecompressEx(const stream: TBytes; maxOut: Int64; out data: TBytes; out why: string;
  out failure: TDecodeFailure; threads: Integer = 1): Boolean;

implementation

uses Math, ppapng, ppadeflate, ppazlib, ppapreflate, ppazopfli, ppazlibng, ppapixels, ppaarith, ppamodel, ppafast, ppastatic, ppathreads, ppastage,
  pjablake3, pjacodec, pjamodel, pjav7;

const
  IMAGE_MODES = [MODE_IMAGE, MODE_FAST, MODE_STATIC, MODE_ADAM];
  { A non-interlaced image goes in horizontal bands of at least this many
    unfiltered bytes, at most MAX_BANDS, each its own arithmetic stream with
    its own model, coded and decoded in parallel. The count depends only on
    the image: the same file on every machine and with any threads.
    Measured on 01/11/2026: a 7.2 MB photo in 2, 4, 8 bands costs 0.3%,
    0.7%, 1.2%; a 1.9 MB RGBA frame in 2 bands 1.6%. }
  BAND_BYTES = 2 * 1024 * 1024;
  MAX_BANDS = 16;
  { the model of an image of 8-bit samples (ChooseModel), by its size on a
    sample of SAMPLE_BYTES: the static one unless STATIC_LOSS percent larger
    than the fast one; the slow one where SLOW_GAIN percent smaller than
    the fast one; by level (LEVEL_FASTEST to LEVEL_HIGH; the two fastest
    take no slow model, LEVEL_FAST's sample is SAMPLE_BYTES_FAST) }
  SLOW_GAIN: array[LEVEL_FASTEST..LEVEL_HIGH] of Integer = (0, 0, 10, 5);
  STATIC_LOSS: array[LEVEL_FASTEST..LEVEL_HIGH] of Integer = (15, 15, 5, 5);
  STATIC_MIN_BYTES = 256 * 1024;
  SAMPLE_BYTES = 256 * 1024;
  SAMPLE_BYTES_FAST = 16 * 1024;
  INTERLACED_TRY_BYTES = 1024 * 1024;

var
  { For the tests only, from the environment: PPA_TEST_BAND_BYTES makes the
    bands smaller (so that small samples have several; a stream made so
    decodes only with the same value), PPA_TEST_BANDS_REVERSE=1 decodes
    them last first on one thread (a band that read another's bytes would
    fail), as PJA's PJA_BANDS_REVERSE. }
  BandBytes: Int64 = BAND_BYTES;
  BandsReverse: Boolean = False;

const
  { deflate's largest expansion is 1032:1, plus room for small streams }
  MAX_INFLATE_RATIO = 1100;
  { all the images of one file together, filtered: the compressor keeps the
    ones past it as bytes, and the decompressor refuses a stream that asks
    for more (a few hundred bytes could otherwise make it allocate many
    gigabytes, each image within its own stream's bound). The same on every
    platform: it decides the stream. }
  MAX_TOTAL_IMAGE_BYTES = Int64(2) shl 30;
  { the structure (meta) may be this much longer than the file, no more:
    the decompressor (and ppa1's ZPAQL decoder) refuses a longer one. Only
    the images' pixel tails (bytes a zlib stream holds after the image) can
    make it so: the compressor keeps such images as bytes }
  META_SLACK = 1024 * 1024;
  { each band coded at once takes its own model, about 140 MB: a 32-bit
    process (2 GB of addresses, on Windows) codes at most this many }
  MAX_BANDS_AT_ONCE_32 = 4;

{ the threads for bands: the codec's, fewer on 32 bits (memory) }
function BandThreads(threads: Integer): Integer;
begin
  Result := threads;
  if (SizeOf(Pointer) = 4) and (Result > MAX_BANDS_AT_ONCE_32) then Result := MAX_BANDS_AT_ONCE_32;
end;

{ ---------------------------------------------------------------- the structure as bytes }

type
  TWriter = record
    b: TBytes;
    n: SizeInt;
    procedure Put(x: Byte);
    procedure PutVar(x: QWord);
    procedure PutBytes(const a: TBytes; first, len: SizeInt);
    function Bytes: TBytes;
  end;

  TReader = record
    b: TBytes;
    pos: SizeInt;
    ok: Boolean;
    function Get: Byte;
    function GetVar(max: QWord): QWord;
    function GetBytes(len: SizeInt): TBytes;
  end;

procedure TWriter.Put(x: Byte);
begin
  if n = Length(b) then SetLength(b, 2 * n + 256);
  b[n] := x; Inc(n);
end;

procedure TWriter.PutVar(x: QWord);
begin
  while x >= 128 do begin Put(Byte(x and 127) or 128); x := x shr 7; end;
  Put(Byte(x));
end;

procedure TWriter.PutBytes(const a: TBytes; first, len: SizeInt);
var i: SizeInt;
begin
  for i := first to first + len - 1 do Put(a[i]);
end;

function TWriter.Bytes: TBytes;
begin
  Result := Copy(b, 0, n);
end;

function TReader.Get: Byte;
begin
  if (not ok) or (pos >= Length(b)) then begin ok := False; Exit(0); end;
  Result := b[pos]; Inc(pos);
end;

{ a varint up to max; anything above, or cut short, sets ok False }
function TReader.GetVar(max: QWord): QWord;
var x: Byte; shift: Integer;
begin
  Result := 0; shift := 0;
  repeat
    x := Get;
    if not ok then Exit(0);
    { at most 9 bytes, and minimal: a last byte of 0 after another is a
      longer form of a shorter number, refused (one encoding a number) }
    if (shift > 56) or ((x = 0) and (shift > 0)) then begin ok := False; Exit(0); end;
    Result := Result or (QWord(x and 127) shl shift);
    Inc(shift, 7);
  until x < 128;
  if Result > max then begin ok := False; Result := 0; end;
end;

function TReader.GetBytes(len: SizeInt): TBytes;
begin
  Result := nil;
  if (not ok) or (len < 0) or (len > Length(b) - pos) then begin ok := False; Exit; end;
  Result := Copy(b, pos, len);
  Inc(pos, len);
end;

procedure PutBe32(var w: TWriter; v: LongWord);
begin
  w.Put(Byte(v shr 24)); w.Put(Byte(v shr 16)); w.Put(Byte(v shr 8)); w.Put(Byte(v));
end;

function GetBe32(var r: TReader): LongWord;
begin
  Result := LongWord(r.Get) shl 24;
  Result := Result or (LongWord(r.Get) shl 16);
  Result := Result or (LongWord(r.Get) shl 8);
  Result := Result or LongWord(r.Get);
end;

{ ---------------------------------------------------------------- bands }

type
  TBandJob = record
    s: SizeInt;              { the image stream }
    firstRow, rows: SizeInt;
  end;

{ the lines per band of an image (all of them: one band) }
function BandRows(const px: TPixels): SizeInt;
var nb, h: SizeInt;
begin
  h := px.passes[0].height;
  Result := h;
  if (Length(px.passes) <> 1) or (h = 0) then Exit;
  nb := FilteredSize(px) div BandBytes;
  if nb > MAX_BANDS then nb := MAX_BANDS;
  if nb < 1 then nb := 1;
  Result := (h + nb - 1) div nb;
end;

procedure AddBands(var jobs: array of TBandJob; var n: SizeInt; s: SizeInt; const px: TPixels);
var r, y: SizeInt;
begin
  r := BandRows(px);
  y := 0;
  repeat
    jobs[n].s := s; jobs[n].firstRow := y; jobs[n].rows := r;
    Inc(n);
    Inc(y, r);
  until y >= px.passes[0].height;
end;

function BandCount(const px: TPixels): SizeInt;
var r: SizeInt;
begin
  r := BandRows(px);
  if r <= 0 then Exit(1);
  Result := (px.passes[0].height + r - 1) div r;
  if Result < 1 then Result := 1;
end;

{ ---------------------------------------------------------------- what each image stream keeps }

type
  TStreamPlan = record
    mode: Integer;
    recipe: TDeflRecipe;  { how its deflate stream is made from the bytes (ppapreflate) }
    z: TZStream;          { encoder: the decoded stream }
    px: TPixels;          { encoder: the image }
    jpeg: TBytes;         { encoder: PJA's stream of a JNG's JPEG }
    flat: Boolean;        { an interlaced image coded flat (px: Flatten's) }
    ilFilters: TBytes;    { then the passes' filters }
  end;

{ Whether stream s is a JNG's JPEG that PJA's codec takes and makes smaller
  (it verifies its own stream), and its plan. threads: PJA's bands. }
function PlanJpeg(const p: TPng; s: SizeInt; threads: Integer; out plan: TStreamPlan): Boolean;
var r: TCodecResult;
begin
  Result := False;
  plan := Default(TStreamPlan);
  plan.mode := MODE_BYTES;
  if not (p.streams[s].kind in [skJdat, skJdaa]) or (Length(p.streams[s].data) = 0) then Exit;
  r := pjacodec.Compress(p.streams[s].data, plan.jpeg, True, threads, False, True, True);
  if not r.Ok or (Length(plan.jpeg) >= Length(p.streams[s].data)) then begin plan.jpeg := nil; Exit; end;
  plan.mode := MODE_JPEG;
  Result := True;
end;

{ PlanJpeg for the zpaq-std plugin's ppa2: PJA's version 7 stream with no
  parts (pjacodec.Compress verifies it), of its model 0 (the one huff.zl's
  decoder reads), smaller than the JPEG and decoded by ppa2's ZPAQL
  (JpegZpaqlTakes: 8 bits, Huffman, its scans and memory) }
function PlanJpegZpaql(const p: TPng; s: SizeInt; threads: Integer; out plan: TStreamPlan): Boolean;
var r: TCodecResult;
begin
  Result := False;
  plan := Default(TStreamPlan);
  plan.mode := MODE_BYTES;
  if not (p.streams[s].kind in [skJdat, skJdaa]) or (Length(p.streams[s].data) = 0) or
     (JpegZpaqlTakes = nil) then Exit;
  r := pjacodec.Compress(p.streams[s].data, plan.jpeg, True, threads, False, False, True);
  if not r.Ok or (Length(plan.jpeg) < 2) or (plan.jpeg[1] <> 0) or
     (Length(plan.jpeg) >= Length(p.streams[s].data)) or not JpegZpaqlTakes(plan.jpeg) then begin
    plan.jpeg := nil; Exit;
  end;
  plan.mode := MODE_JPEG;
  Result := True;
end;

{ Which model an image of 8-bit samples takes: the three code a sample of
  it (the lines in the middle, SAMPLE_BYTES of them, or all of it when
  small). The static one, the quickest by far to decompress, unless it is
  more than STATIC_LOSS percent larger than the fast one (drawings); then
  the slow one if it is SLOW_GAIN percent smaller than the fast one, else
  the fast one. Photographs take the static model. }
function ChooseModel(var px: TPixels; level: Integer; adam: Boolean; maxVersion: Integer;
  smaller: Boolean = False): Integer;
var y0, rows, rb, h: SizeInt; e: TArithEncoder; sStatic, sFast, sSlow: SizeInt; slow: Boolean;
begin
  Result := MODE_FAST;
  rb := px.passes[0].rowBytes; h := px.passes[0].height;
  if (rb = 0) or (h = 0) then Exit;
  slow := (level >= LEVEL_DEFAULT) and not smaller;
  if Length(px.passes) <> 1 then begin
    { interlaced: no band to take, the whole image or nothing }
    if FilteredSize(px) > INTERLACED_TRY_BYTES then Exit(MODE_STATIC);
    y0 := 0; rows := High(SizeInt);
  end else begin
    if level = LEVEL_FAST then rows := SAMPLE_BYTES_FAST div rb else rows := SAMPLE_BYTES div rb;
    if rows < 8 then rows := 8;
    if rows >= h then begin y0 := 0; rows := h; end else y0 := (h - rows) div 2;
  end;
  e.Init; CodeImageFast(px, y0, rows, @e, nil); sFast := Length(e.Finish);
  { a small image: its tables would weigh, and its time does not matter }
  if smaller then begin
    { MODEL_SMALLER: whichever is smaller, whatever the image's size }
    if Length(EncodeImageStatic(px, y0, rows)) <= sFast then Result := MODE_STATIC;
    Exit;
  end;
  if FilteredSize(px) >= STATIC_MIN_BYTES then begin
    sStatic := Length(EncodeImageStatic(px, y0, rows));
    if Int64(sStatic) * 100 <= Int64(sFast) * (100 + STATIC_LOSS[level]) then Exit(MODE_STATIC);
  end;
  if not slow then Exit;
  if adam and AdamFits(px) then begin
    { interlaced: the Adam7 model is the slow one }
    e.Init; CodeImageAdam(px, @e, nil); sSlow := Length(e.Finish);
    if Int64(sSlow) * 100 < Int64(sFast) * (100 - SLOW_GAIN[level]) then Result := MODE_ADAM;
    Exit;
  end;
  e.Init; CodeImageBand(px, y0, rows, @e, nil, maxVersion); sSlow := Length(e.Finish);
  if Int64(sSlow) * 100 < Int64(sFast) * (100 - SLOW_GAIN[level]) then Result := MODE_IMAGE;
end;

{ the recipe kinds a stream version holds }
function MaxRecipeKind(streamVer: Integer): Integer;
begin
  if streamVer >= 3 then Result := RECIPE_KIND_LAST else Result := RECIPE_ZLIB;
end;

{ zopfli's variants a stream version holds }
function MaxZopVariant(streamVer: Integer): Integer;
begin
  if streamVer >= 6 then Result := ZOPV_LAST else Result := ZOPV_103;
end;

{ kind 2's encoders a stream version holds }
function MaxRecipeEncoder(streamVer: Integer): Integer;
begin
  if streamVer >= 7 then Result := ENC_ZLIBNG
  else if streamVer >= 5 then Result := ENC_ZOPFLI
  else if streamVer >= 4 then Result := ENC_LIBDEFLATE
  else Result := ENC_MINIZ;
end;

{ Whether stream s can be kept as an image, and its plan. model: Compress's
  (-1: TestModel's, which is -1 outside the tests); maxVersion: the newest
  stream version Compress may write; threads: the recipe search's (the same
  plan with any) }
{ the pieces a program that deflates an image a filtered row at a time
  (libpng) gives deflate: each pass's rows, the passes with none left out }
function RowRuns(const px: TPixels): TZngRuns;
var k, n: SizeInt;
begin
  Result := nil;
  n := 0;
  SetLength(Result, Length(px.passes));
  for k := 0 to High(px.passes) do
    with px.passes[k] do
      if (width > 0) and (height > 0) and (rowBytes + 1 <= ZNG_SIZE_MAX) and (height <= ZNG_SIZE_MAX) then begin
        Result[n].count := height;
        Result[n].size := rowBytes + 1;
        Inc(n);
      end;
  SetLength(Result, n);
end;

function PlanImage(const p: TPng; s: SizeInt; model, maxVersion, threads, level: Integer; out plan: TStreamPlan): Boolean;
var info: TImageInfo; a: TBytes; adam: Boolean; flatPx: TPixels; need: SizeInt;
begin
  if model = -1 then model := TestModel;
  Result := False;
  plan := Default(TStreamPlan);
  plan.mode := MODE_BYTES;
  if not (p.streams[s].kind in [skIdat, skFdat]) then Exit;
  a := p.streams[s].data;
  if Length(a) = 0 then Exit;
  if not StreamImage(p, s, info) then Exit;
  if not LayoutSize(info, need) then need := 0;
  if not ppapreflate.Parse(a, dfAuto, MAX_IMAGE_BYTES, plan.z, need).Ok then Exit;
  if not Unfilter(plan.z.plain, info, plan.px) then Exit;
  { a recipe whose rebuild is the stream, bit for bit (checked); one the
    stream version the caller allows can hold (kind 0 is looked for
    first: a file of zlib's streams stays a version 2 stream) }
  if FindRecipe(a, plan.z, plan.recipe, MaxRecipeKind(maxVersion), threads, MaxRecipeEncoder(maxVersion),
    ZOP_MAX_BY_LEVEL[level], MaxZopVariant(maxVersion), RowRuns(plan.px)) <> dsOk then Exit;
  if RecipeVersion(plan.recipe) > maxVersion then Exit;
  { the stream's tokens and blocks served the recipe's search alone: let
    them go before the model's tables come (its inflated bytes stay, for
    the verification) }
  plan.z.tokLen := nil; plan.z.tokVal := nil; plan.z.blocks := nil;
  { an interlaced image of whole bytes a pixel: its pixels coded in raster
    order, as the same image not interlaced (neighbours of the image, not of
    the pass, for every model), the passes' filters kept apart; unless the
    Adam7 model is asked for (the tests') }
  if (maxVersion >= FLAT_VERSION) and (model <> MODE_ADAM) and (info.interlace = 1) and (info.depth >= 8) then begin
    plan.ilFilters := plan.px.filters;
    if not Flatten(plan.px, flatPx) then Exit;
    plan.px := flatPx;
    plan.flat := True;
    info.interlace := 0;
  end;
  { a model given takes every image it can (ChooseModel's trials skipped) }
  adam := (maxVersion >= ADAM_VERSION) and AdamFits(plan.px);
  if model = MODEL_SMALLER then begin
    if FastEligible(info) then plan.mode := ChooseModel(plan.px, LEVEL_FASTEST, False, maxVersion, True)
    else plan.mode := MODE_IMAGE;
  end else if (model = MODE_IMAGE) or ((model in [MODE_FAST, MODE_STATIC]) and FastEligible(info)) or
     ((model = MODE_ADAM) and adam) then
    plan.mode := model
  else if (level <> LEVEL_MAX) and FastEligible(info) then plan.mode := ChooseModel(plan.px, level, adam, maxVersion)
  else if adam then plan.mode := MODE_ADAM
  else plan.mode := MODE_IMAGE;
  Result := True;
end;

{ ---------------------------------------------------------------- compress }

{ the chunk PAL_VERSION keeps as its colours' differences: the file's only
  PLTE, when it is larger than PAL_MIN_BYTES; else -1 }
function PalChunk(const p: TPng): SizeInt;
var i, n: SizeInt;
begin
  Result := -1; n := 0;
  for i := 0 to High(p.chunks) do
    if p.chunks[i].typ = CT_PLTE then begin Inc(n); Result := i; end;
  if (n <> 1) or (p.chunks[Result].stream >= 0) or (p.chunks[Result].len <= PAL_MIN_BYTES) then Result := -1;
end;

{ a palette's bytes as PAL_VERSION keeps them in the structure, and back:
  each entry's red less the entry before's red; its green less its red,
  less the same difference of the entry before; its blue less its green,
  less the same of the entry before; modulo 256, the entry before the
  first all zeros (a gray palette, or one along a ramp, is then mostly
  zeros) }
function PalForward(const a: TBytes): TBytes;
var i, n: SizeInt; pr, pg, pb: Byte;
begin
  Result := Copy(a);
  n := Length(a) div 3; pr := 0; pg := 0; pb := 0;
  for i := 0 to n - 1 do begin
    Result[3 * i] := Byte(a[3 * i] - pr);
    Result[3 * i + 1] := Byte(Byte(a[3 * i + 1] - a[3 * i]) - Byte(pg - pr));
    Result[3 * i + 2] := Byte(Byte(a[3 * i + 2] - a[3 * i + 1]) - Byte(pb - pg));
    pr := a[3 * i]; pg := a[3 * i + 1]; pb := a[3 * i + 2];
  end;
end;

function PalBackward(const a: TBytes): TBytes;
var i, n: SizeInt; pr, pg, pb: Byte;
begin
  Result := Copy(a);
  n := Length(a) div 3; pr := 0; pg := 0; pb := 0;
  for i := 0 to n - 1 do begin
    Result[3 * i] := Byte(a[3 * i] + pr);
    Result[3 * i + 1] := Byte(Byte(a[3 * i + 1] + Byte(pg - pr)) + Result[3 * i]);
    Result[3 * i + 2] := Byte(Byte(a[3 * i + 2] + Byte(pb - pg)) + Result[3 * i + 1]);
    pr := Result[3 * i]; pg := Result[3 * i + 1]; pb := Result[3 * i + 2];
  end;
end;
type
  { what Compress's verification knows of an image stream already: its
    inflated bytes and its deflate stream, which zlib's parameters were
    checked, bit for bit, to give from them (PlanImage); nothing (data nil)
    for a stream of another recipe kind, which the verification rebuilds }
  TKnownStream = record
    plain, data: TBytes;
  end;
  TKnownStreams = array of TKnownStream;
  PKnownStreams = ^TKnownStreams;

function CompressRaw(const data: TBytes; out stream: TBytes; out why: string;
  out stats: TCodecStats; threads, model, maxVersion, level: Integer; jpegZpaql: Boolean;
  out known: TKnownStreams): Boolean;
var
  p: TPng; r: TPngResult; w: TWriter; meta: TBytes;
  plans: array of TStreamPlan;
  i, s: SizeInt;
  sub0: TBytes;
  jobs: array of TBandJob; subs: array of TBytes; nJobs, nJpeg: SizeInt;
  total: Int64; big: SizeInt; grew: Boolean; coded: array of Int64;
  drop: array of Boolean; anyDrop: Boolean; saved: array of TStreamPlan; meta2, sub0b: TBytes;
  jpegLens: array of SizeInt; oldLen, newLen: Int64; k: SizeInt; streamVer: Integer;
  nDefl: SizeInt; planThreads: Integer;

  procedure PlanOne(k: SizeInt);
  begin
    if p.streams[k].kind in [skJdat, skJdaa] then begin
      if jpegZpaql then PlanJpegZpaql(p, k, 1, plans[k]) else PlanJpeg(p, k, 1, plans[k]);
    end else begin
      PlanImage(p, k, model, maxVersion, planThreads, level, plans[k]);
      { ppa2: what the static model does not take (a JNG's alpha of 1, 2, 4
        or 16 bits) as bytes, the one other mode its ZPAQL decodes }
      if jpegZpaql and (plans[k].mode <> model) then plans[k] := Default(TStreamPlan);
    end;
  end;

  procedure CodeBand(k: SizeInt);
  var e: TArithEncoder;
  begin
    if plans[jobs[k].s].mode = MODE_STATIC then begin
      subs[k] := EncodeImageStatic(plans[jobs[k].s].px, jobs[k].firstRow, jobs[k].rows);
      Exit;
    end;
    e.Init;
    if plans[jobs[k].s].mode = MODE_FAST then CodeImageFast(plans[jobs[k].s].px, jobs[k].firstRow, jobs[k].rows, @e, nil)
    else if plans[jobs[k].s].mode = MODE_ADAM then CodeImageAdam(plans[jobs[k].s].px, @e, nil)
    else CodeImageBand(plans[jobs[k].s].px, jobs[k].firstRow, jobs[k].rows, @e, nil, maxVersion);
    subs[k] := e.Finish;
  end;

  { the stream's version: the oldest that holds every image stream's recipe }
  function StreamVersionOf: Integer;
  var s: SizeInt; pd: TBytes;
  begin
    Result := OLDEST_WRITTEN_VERSION;
    { a palette: its colours' differences }
    if maxVersion >= PAL_VERSION then begin
      { only when the differences are other bytes: a palette they leave as it
        is (all zeros) gains nothing, and its file stays an older version }
      s := PalChunk(p);
      if s >= 0 then begin
        pd := PalForward(p.chunks[s].data);
        if CompareByte(pd[0], p.chunks[s].data[0], Length(pd)) <> 0 then Result := PAL_VERSION;
      end;
    end;
    for s := 0 to High(p.streams) do
      if plans[s].mode in IMAGE_MODES then begin
        Result := Max(Result, RecipeVersion(plans[s].recipe));
        if plans[s].mode = MODE_ADAM then Result := Max(Result, ADAM_VERSION);
        if plans[s].flat then Result := Max(Result, FLAT_VERSION);
        { an image with the slow model: coded with the slow model of the
          newest version allowed (CodeBand) }
        if (plans[s].mode = MODE_IMAGE) and (maxVersion >= SLOW7_VERSION) then
          Result := Max(Result, SLOW7_VERSION);
        { and its 16-bit model of RGB and RGBA, version 8's }
        if (plans[s].mode = MODE_IMAGE) and (maxVersion >= SLOW8_VERSION) and (plans[s].px.info.depth = 16) and
           (plans[s].px.info.colorType in [2, 6]) then
          Result := Max(Result, SLOW8_VERSION);
      end;
  end;

  { the structure: the chunks (each one's own data, or its stream's
    number), the bytes after them, each stream's mode and parameters }
  function BuildMeta: TBytes;
  var w: TWriter; i, s, pc: SizeInt; c: TChunk; rb: TBytes; ver: Integer;
  begin
    ver := StreamVersionOf;
    if ver >= PAL_VERSION then pc := PalChunk(p) else pc := -1;
    w := Default(TWriter);
    w.Put(Ord(p.kind));
    w.PutVar(Length(p.chunks));
    for i := 0 to High(p.chunks) do begin
      c := p.chunks[i];
      PutBe32(w, c.typ);
      w.PutVar(c.len);
      w.Put(Ord(c.crcOk) or (Ord(c.stream >= 0) shl 1));
      if not c.crcOk then PutBe32(w, c.crc);
      if c.stream >= 0 then begin
        w.PutVar(c.stream);
        if c.typ = CT_fdAT then PutBe32(w, c.seq);
      end else if i = pc then begin
        rb := PalForward(c.data);
        w.PutBytes(rb, 0, Length(rb));
      end else
        w.PutBytes(c.data, 0, Length(c.data));
    end;
    w.PutVar(Length(p.trailer));
    w.PutBytes(p.trailer, 0, Length(p.trailer));
    w.PutVar(Length(p.streams));
    for s := 0 to High(p.streams) do begin
      w.Put(Ord(p.streams[s].kind));
      w.PutVar(p.streams[s].header + 1);
      w.PutVar(p.streams[s].frame + 1);
      w.Put(plans[s].mode);
      if plans[s].mode in IMAGE_MODES then
        with plans[s] do begin
          { its deflate stream's recipe: version 2, kind 0 (zlib's
            parameters and the framing) in its own layout; version 3, any
            kind in RecipeBytes', after its length }
          if ver >= 3 then begin
            rb := RecipeBytes(recipe);
            w.PutVar(Length(rb));
          end else
            rb := RecipeBytesV2(recipe);
          w.PutBytes(rb, 0, Length(rb));
          w.PutVar(Length(px.tail)); w.PutBytes(px.tail, 0, Length(px.tail));
          if ver >= FLAT_VERSION then begin
            w.Put(Ord(flat));
            if flat then begin w.PutVar(Length(ilFilters)); w.PutBytes(ilFilters, 0, Length(ilFilters)); end;
          end;
        end;
    end;
    Result := w.Bytes;
  end;

  { what the verification knows, and the stats, of the plans }
  procedure Tally;
  var s: SizeInt;
  begin
    stats := Default(TCodecStats);
    known := nil;
    SetLength(known, Length(p.streams));
    for s := 0 to High(p.streams) do begin
      { kind 0 only: a recipe of kind 1 or 3 is rebuilt by the verification
        from what the stream holds, as a reader has it (its bytes read back) }
      if (plans[s].mode in IMAGE_MODES) and (plans[s].recipe.kind = RECIPE_ZLIB) then begin
        known[s].plain := plans[s].z.plain;
        known[s].data := p.streams[s].data;
      end;
      Inc(stats.modes[plans[s].mode]);
      if plans[s].mode in IMAGE_MODES + [MODE_JPEG] then begin Inc(stats.images); Inc(stats.imageBytes, Length(p.streams[s].data)); end
      else begin Inc(stats.rawStreams); Inc(stats.rawBytes, Length(p.streams[s].data)); end;
    end;
  end;

  { substream 0: the structure m, and the streams kept as bytes }
  function Sub0Of(m: TBytes): TBytes;
  var enc: TArithEncoder; bm, rm: TByteModel; s: SizeInt;
  begin
    enc.Init;
    enc.Direct(Length(m), 32);
    bm.Init;
    CodeBytes(bm, m, 0, Length(m), @enc, nil);
    rm.Init;
    for s := 0 to High(p.streams) do
      if plans[s].mode = MODE_BYTES then CodeBytes(rm, p.streams[s].data, 0, Length(p.streams[s].data), @enc, nil);
    Result := enc.Finish;
  end;

  function VarLen(x: QWord): Integer;
  begin
    Result := 1;
    while x >= 128 do begin Inc(Result); x := x shr 7; end;
  end;

  { the stream's length: its header, substream 0 of n0 bytes, the bands of
    the images not in skip (nil: all of them), the JPEGs }
  function StreamLen(n0: SizeInt; const skip: array of Boolean): Int64;
  var i, n: SizeInt;
  begin
    n := 1 + Length(jpegLens);
    Result := n0 + VarLen(n0);
    for i := 0 to nJobs - 1 do
      if (Length(skip) = 0) or not skip[jobs[i].s] then begin
        Inc(n);
        Inc(Result, Int64(Length(subs[i])) + VarLen(Length(subs[i])));
      end;
    for i := 0 to High(jpegLens) do Inc(Result, Int64(jpegLens[i]) + VarLen(jpegLens[i]));
    Inc(Result, 1 + VarLen(n));
  end;

begin
  Result := False;
  stream := nil;
  stats := Default(TCodecStats);
  StageEnter(stParse);
  r := ppapng.Decompose(data, p);
  if not r.Ok then begin why := 'not a PNG, MNG or JNG file'; Exit; end;

  plans := nil;
  SetLength(plans, Length(p.streams));
  { each stream's plan on its own: the zlib parameter search is the slow
    part, and the streams' are independent; the threads left to each, to
    its recipe search (a large image's, alone, on all of them) }
  nDefl := 0;
  for s := 0 to High(p.streams) do
    if p.streams[s].kind in [skIdat, skFdat] then Inc(nDefl);
  planThreads := threads;
  if nDefl > 1 then begin
    if nDefl < threads then planThreads := threads div nDefl else planThreads := 1;
  end;
  ParallelFor(Length(p.streams), threads, @PlanOne);
  { past MAX_TOTAL_IMAGE_BYTES of images, the rest as bytes }
  total := 0;
  for s := 0 to High(p.streams) do
    if plans[s].mode in IMAGE_MODES then begin
      Inc(total, FilteredSize(plans[s].px) + Int64(Length(plans[s].px.tail)));
      { a flat image: the interlaced one's size, as the decompressor counts }
      if plans[s].flat then Inc(total, Length(plans[s].ilFilters) - Length(plans[s].px.filters));
      if total > MAX_TOTAL_IMAGE_BYTES then begin
        plans[s].mode := MODE_BYTES;
        plans[s].px := Default(TPixels);
        plans[s].z := Default(TZStream);
      end;
    end;
  { a model given (the plugin's): an image whose coding with it comes out
    much larger than its own deflate stream (a quarter and 4 KiB more), or
    of 64 KiB or more and not smaller, goes again as bytes: noise takes the
    static model badly, up to four times its stream, past what the plugin
    may return, and a group of zpaq-std's files must not grow for one of
    them (zpaq-std's owner saw 9 files go from 1,345,329 to 1,534,422
    bytes). A small image a little larger keeps the model (its tables cost
    more than its pixels).
    The ppa command's streams (model -1) do not take this path. }
  repeat
  grew := False;
  { a structure longer than the decoders take: the images with the
    longest pixel tails as bytes, until it fits (a file the decoder could
    not give back otherwise; no other file's stream changes) }
  meta := BuildMeta;
  while Int64(Length(meta)) > Int64(Length(data)) + META_SLACK do begin
    big := -1;
    for s := 0 to High(p.streams) do
      if (plans[s].mode in IMAGE_MODES) and (Length(plans[s].px.tail) > 0) and
         ((big < 0) or (Length(plans[s].px.tail) > Length(plans[big].px.tail))) then big := s;
    if big < 0 then begin why := 'structure larger than the file may be'; Exit; end;
    plans[big].mode := MODE_BYTES;
    plans[big].px := Default(TPixels);
    plans[big].z := Default(TZStream);
    meta := BuildMeta;
  end;
  Tally;

  { substream 0: the structure, and the streams kept as bytes }
  sub0 := Sub0Of(meta);
  { then each band of each image, in order, in parallel }
  nJobs := 0;
  for s := 0 to High(p.streams) do
    if plans[s].mode in IMAGE_MODES then Inc(nJobs, BandCount(plans[s].px));
  jobs := nil; SetLength(jobs, nJobs);
  nJobs := 0;
  for s := 0 to High(p.streams) do
    if plans[s].mode in IMAGE_MODES then AddBands(jobs, nJobs, s, plans[s].px);
  subs := nil; SetLength(subs, nJobs);
  stats.bands := nJobs;
  StageEnter(stEncode);
  ParallelForGrow(nJobs, BandThreads(threads), BandThreads(High(Integer)), @CodeBand);
  coded := nil; SetLength(coded, Length(p.streams));
  for i := 0 to nJobs - 1 do Inc(coded[jobs[i].s], Length(subs[i]));
  { an image whose recipe is not kind 0 (version 3: zlib with flushes, or a
    predictor's corrections) goes as bytes unless its bands and its recipe
    come out smaller than its deflate stream: corrections can cost more
    than the pixels save (noise). Kind 0 does not take this path: the
    streams version 2 writes do not change. }
  for s := 0 to High(p.streams) do
    if (plans[s].mode in IMAGE_MODES) and (plans[s].recipe.kind <> RECIPE_ZLIB) and
       (coded[s] + Length(RecipeBytes(plans[s].recipe)) >= Length(p.streams[s].data)) then begin
      plans[s].mode := MODE_BYTES;
      plans[s].px := Default(TPixels);
      plans[s].z := Default(TZStream);
      grew := True;
    end;
  { MODEL_SMALLER (ppa3) is a model given as well }
  if (model >= 0) or (model = MODEL_SMALLER) then begin
    for s := 0 to High(p.streams) do
      if (plans[s].mode in IMAGE_MODES) and ((coded[s] > Int64(Length(p.streams[s].data)) * 5 div 4 + 4096) or
          ((Length(p.streams[s].data) >= 65536) and (coded[s] >= Length(p.streams[s].data)))) then begin
        plans[s].mode := MODE_BYTES;
        plans[s].px := Default(TPixels);
        plans[s].z := Default(TZStream);
        grew := True;
      end;
  end;
  until not grew;

  { then, with a model given (unless KeepGivenModel): the file as a whole.
    An image of that model whose coding does not beat its own deflate
    bytes (a small frame's tables, noise) goes as bytes if the file
    comes out smaller
    so: an APNG or MNG of many small frames paid each frame's tables, up
    to twice the file, under the rule above (those 9 files: 1,534,422
    bytes before this, 1,294,937 with it). Only substream 0 is coded
    again (whatever the threads, the same stream): the other images'
    bands do not change. The ppa command's streams (model -1) do not take
    this path. }
  jpegLens := nil;
  for s := 0 to High(p.streams) do
    if plans[s].mode = MODE_JPEG then begin
      SetLength(jpegLens, Length(jpegLens) + 1);
      jpegLens[High(jpegLens)] := Length(plans[s].jpeg);
    end;
  if ((model >= 0) or (model = MODEL_SMALLER)) and not KeepGivenModel then begin
    drop := nil; SetLength(drop, Length(p.streams));
    anyDrop := False;
    for s := 0 to High(p.streams) do
      if ((plans[s].mode = model) or ((model = MODEL_SMALLER) and (plans[s].mode in [MODE_STATIC, MODE_FAST]))) and
         (coded[s] >= Length(p.streams[s].data)) then begin
        drop[s] := True; anyDrop := True;
      end;
    if anyDrop then begin
      saved := Copy(plans, 0, Length(plans));
      for s := 0 to High(p.streams) do
        if drop[s] then plans[s].mode := MODE_BYTES;
      meta2 := BuildMeta;
      sub0b := Sub0Of(meta2);
      oldLen := StreamLen(Length(sub0), []);
      newLen := StreamLen(Length(sub0b), drop);
      if newLen < oldLen then begin
        for s := 0 to High(p.streams) do
          if drop[s] then begin
            plans[s].px := Default(TPixels);
            plans[s].z := Default(TZStream);
          end;
        meta := meta2;
        sub0 := sub0b;
        k := 0;
        for i := 0 to nJobs - 1 do
          if not drop[jobs[i].s] then begin
            jobs[k] := jobs[i]; subs[k] := subs[i]; Inc(k);
          end;
        nJobs := k;
        SetLength(jobs, nJobs); SetLength(subs, nJobs);
        Tally;
        stats.bands := nJobs;
      end else
        plans := saved;
      saved := nil;
    end;
  end;

  { then each JNG JPEG's PJA stream, in order }
  nJpeg := 0;
  for s := 0 to High(p.streams) do
    if plans[s].mode = MODE_JPEG then Inc(nJpeg);
  SetLength(subs, nJobs + nJpeg);
  i := nJobs;
  for s := 0 to High(p.streams) do
    if plans[s].mode = MODE_JPEG then begin subs[i] := plans[s].jpeg; Inc(i); end;

  { the stream: version, the substreams' count and lengths, the substreams.
    The version: the oldest that holds every image stream's recipe (the
    one BuildMeta wrote the structure in) }
  streamVer := StreamVersionOf;
  if streamVer > maxVersion then begin why := 'a stream version newer than allowed (a PPA bug)'; Exit; end;
  w := Default(TWriter);
  w.Put(streamVer);
  w.PutVar(1 + Length(subs));
  w.PutVar(Length(sub0));
  for i := 0 to High(subs) do w.PutVar(Length(subs[i]));
  w.PutBytes(sub0, 0, Length(sub0));
  for i := 0 to High(subs) do w.PutBytes(subs[i], 0, Length(subs[i]));
  stream := w.Bytes;
  Result := True;
end;

function DecompressRaw(const stream: TBytes; maxOut: Int64; out data: TBytes; out why: string;
  threads: Integer; stages: Boolean; known: PKnownStreams; out future: Boolean;
  est: Pointer = nil): Boolean; forward;
function DecompressSafe(const stream: TBytes; maxOut: Int64; out data: TBytes; out why: string;
  threads: Integer; stages: Boolean; known: PKnownStreams; out failure: TDecodeFailure): Boolean; forward;

function Compress(const data: TBytes; out stream: TBytes; out why: string;
  out stats: TCodecStats; verify: Boolean; threads, model, maxVersion, level: Integer;
  jpegZpaql: Boolean): Boolean;
var back: TBytes; why2: string; was: TStage; known: TKnownStreams; fail: TDecodeFailure;
begin
  why := '';
  stream := nil;
  stats := Default(TCodecStats);
  if (maxVersion < OLDEST_WRITTEN_VERSION) or (maxVersion > STREAM_VERSION) then begin
    why := Format('stream version %d is not one this PPA writes (%d to %d)',
      [maxVersion, OLDEST_WRITTEN_VERSION, STREAM_VERSION]);
    Exit(False);
  end;
  if (level < LEVEL_FASTEST) or (level > LEVEL_MAX) then begin
    why := Format('level %d is not one of %d to %d', [level, LEVEL_FASTEST, LEVEL_MAX]);
    Exit(False);
  end;
  was := StageEnter(stNone);
  StageEnter(was);
  { the slow model's tables kept from band to band (ppamodel's pool) }
  ModelPoolHold;
  try
  Result := CompressRaw(data, stream, why, stats, threads, model, maxVersion, level, jpegZpaql, known);
  if not Result or not verify then begin StageEnter(was); Exit; end;
  { The stream decompressed and compared with the file, whole. An image's
    deflate stream of a kind-0 recipe is not written again: what the decoder
    refilters is compared with the inflated bytes instead, whose deflate
    stream zlib's parameters were checked, bit for bit, to give (PlanImage),
    and the same code would give it here; a quarter of the compression's
    time. One of kind 1 or 3 is rebuilt from the recipe as the stream holds
    it (its bytes read back), as any reader will. }
  StageEnter(stVerify);
  if not DecompressSafe(stream, Length(data), back, why2, threads, False, @known, fail) or (Length(back) <> Length(data)) or
     ((Length(data) > 0) and not CompareMem(@back[0], @data[0], Length(data))) then begin
    why := 'the codec did not give the same file back (a PPA bug: please report it)';
    if why2 <> '' then why := why + ': ' + why2;
    stream := nil;
    Result := False;
  end;
  StageEnter(was);
  finally
    ModelPoolRelease;
  end;
end;

{ ---------------------------------------------------------------- decompress }

{ CodeBytes decoding n bytes, in pieces: False as soon as the decoder has
  read past the end of its data. The encoder's stream never makes it:
  the decoder takes a byte exactly where the encoder wrote one, and
  Finish wrote the last four, so it never goes past their end. A damaged
  stream reads zeros there (ppaarith) and, without this, decoded all of
  the structure's length before anything checked it: a megabyte through
  the byte model from a stream of a few bytes, half a second, for every
  file of a filter's stream (found by fuzzing). }
function DecodeBytes(var m: TByteModel; var data: TBytes; n: SizeInt; var dec: TArithDecoder): Boolean;
const PIECE = 4096;
var q, k: SizeInt;
begin
  q := 0;
  while q < n do begin
    k := n - q;
    if k > PIECE then k := PIECE;
    CodeBytes(m, data, q, k, nil, @dec);
    Inc(q, k);
    if dec.p > Length(dec.d) then Exit(False);
  end;
  Result := True;
end;

{ the image a flat image's model sees: info not interlaced; False for one
  that may not be flat (not interlaced, fewer than 8 bits a sample) }
function FlatInfo(var info: TImageInfo): Boolean;
begin
  Result := (info.interlace = 1) and (info.depth >= 8);
  info.interlace := 0;
end;

function DecompressRaw(const stream: TBytes; maxOut: Int64; out data: TBytes; out why: string;
  threads: Integer; stages: Boolean; known: PKnownStreams; out future: Boolean; est: Pointer): Boolean;
var
  ew: ^TDecodeWork; fullLen, nb, rows, bandLen, nBands: Int64;
  dec: TArithDecoder; bm, rm: TByteModel;
  metaLen: Cardinal; meta: TBytes; r: TReader;
  p: TPng; nChunks, nStreams, total, len: Int64; i, s: SizeInt;
  flags: Byte; c: TChunk;
  modes: array of Integer; recipes: array of TDeflRecipe; pxTails: array of TBytes;
  recipeRaw: array of TBytes; rpos: SizeInt;
  streamLen: array of Int64;
  flats: array of Boolean; ilFilters: array of TBytes; il: TPixels;
  info: TImageInfo; pxs: array of TPixels; plains: array of TBytes;
  maxSmall: Int64;
  nSubs: Int64; subLen, subPos: array of Int64;
  jobs: array of TBandJob; nJobs, nJpeg: SizeInt; jpegSub: array of SizeInt;
  bandBad: array of Boolean;
  nImages, zThreads: Integer;
  imgSize: SizeInt; allImages: Int64;

  function Bad(const s: string): Boolean;
  begin
    why := s; Result := False;
  end;

  procedure DecodeBand(k: SizeInt);
  var d: TArithDecoder;
  begin
    if modes[jobs[k].s] = MODE_STATIC then begin
      if not DecodeImageStatic(pxs[jobs[k].s], jobs[k].firstRow, jobs[k].rows, stream, subPos[k + 1], subLen[k + 1],
                               stream[0]) then
        bandBad[k] := True;
      Exit;
    end;
    d.Init(Copy(stream, subPos[k + 1], subLen[k + 1]), 0);
    if modes[jobs[k].s] = MODE_FAST then CodeImageFast(pxs[jobs[k].s], jobs[k].firstRow, jobs[k].rows, nil, @d)
    else if modes[jobs[k].s] = MODE_ADAM then CodeImageAdam(pxs[jobs[k].s], nil, @d)
    else CodeImageBand(pxs[jobs[k].s], jobs[k].firstRow, jobs[k].rows, nil, @d, stream[0]);
  end;

  procedure RebuildStream(k: SizeInt);
  var r: TCodecResult; j: TBytes;
  begin
    if modes[k] = MODE_JPEG then begin
      { PJA's stream back to the JPEG, which must be exactly as long as
        the chunks say }
      r := pjacodec.Decompress(Copy(stream, subPos[jpegSub[k]], subLen[jpegSub[k]]), j,
        streamLen[k] + 1024, 1, streamLen[k]);
      if r.Ok then p.streams[k].data := j else p.streams[k].data := nil;
      if r.err = ceFutureVersion then future := True;
      Exit;
    end;
    if not (modes[k] in IMAGE_MODES) then Exit;
    if (known <> nil) and (k <= High(known^)) and (known^[k].data <> nil) then begin
      { Compress's verification: the refiltered bytes must be the inflated
        ones, whose stream is known }
      if (Length(plains[k]) = Length(known^[k].plain)) and (Length(plains[k]) > 0) and
         CompareMem(@plains[k][0], @known^[k].plain[0], Length(plains[k])) then
        p.streams[k].data := known^[k].data
      else p.streams[k].data := nil;
      plains[k] := nil;
      Exit;
    end;
    { the recipe was checked as it was read: Rebuild takes it }
    if not ppapreflate.Rebuild(plains[k], recipes[k], j, zThreads) then j := nil;
    p.streams[k].data := j;
    plains[k] := nil;
  end;

begin
  Result := False;
  data := nil; why := ''; future := False;
  if Length(stream) < 1 then Exit(Bad('empty stream'));
  { a version this release does not know: a newer PPA's (a new version
    never stops reading the older ones; 0 is none) }
  if stream[0] > STREAM_VERSION then begin
    future := True;
    Exit(Bad(Format('stream version %d: made by a newer PPA', [stream[0]])));
  end;
  if stream[0] < 1 then Exit(Bad(Format('stream version %d not known', [stream[0]])));
  { the substreams' count and lengths: they must fit in the stream }
  r := Default(TReader);
  r.b := stream; r.pos := 1; r.ok := True;
  { DecodeWork: the stream's start only, its length given }
  ew := est;
  fullLen := Length(stream);
  if ew <> nil then fullLen := ew^.fullLen;
  nSubs := r.GetVar(fullLen);
  if not r.ok or (nSubs < 1) then Exit(Bad('bad substream table'));
  subLen := nil; SetLength(subLen, nSubs);
  total := 0;
  for i := 0 to nSubs - 1 do begin
    subLen[i] := r.GetVar(fullLen);
    Inc(total, subLen[i]);
    if not r.ok or (total > fullLen) then Exit(Bad('bad substream table'));
  end;
  if r.pos + total <> fullLen then Exit(Bad('bad substream table'));
  if r.pos + subLen[0] > Length(stream) then Exit(Bad('the structure is not all here'));
  subPos := nil; SetLength(subPos, nSubs);
  subPos[0] := r.pos;
  for i := 1 to nSubs - 1 do subPos[i] := subPos[i - 1] + subLen[i - 1];
  if stages then StageEnter(stDecode);
  dec.Init(Copy(stream, subPos[0], subLen[0]), 0);
  metaLen := dec.Direct(32);
  { the structure holds the file's chunks other than the image data, and
    little more }
  if Int64(metaLen) > maxOut + META_SLACK then Exit(Bad('structure larger than the file may be'));
  meta := nil; SetLength(meta, metaLen);
  bm.Init;
  if not DecodeBytes(bm, meta, metaLen, dec) then Exit(Bad('bad structure'));

  r := Default(TReader);
  r.b := meta; r.pos := 0; r.ok := True;
  p := Default(TPng);
  i := r.Get;
  if i > Ord(High(TPngKind)) then Exit(Bad('bad file kind'));
  p.kind := TPngKind(i);
  maxSmall := maxOut;
  { a chunk is at least 12 bytes of the file: no more than the declared
    size holds (a few bytes of stream must not allocate for millions) }
  nChunks := r.GetVar(Min(MAX_CHUNKS, maxOut div 12 + 1));
  if not r.ok then Exit(Bad('bad structure'));
  SetLength(p.chunks, nChunks);
  total := 8;
  for i := 0 to nChunks - 1 do begin
    c := Default(TChunk);
    c.typ := GetBe32(r);
    c.len := r.GetVar(MAX_CHUNK_LEN);
    flags := r.Get;
    if not r.ok or (flags > 3) then Exit(Bad('bad structure'));
    Inc(total, 12 + c.len);
    if total > maxOut then Exit(Bad('the file would be larger than declared'));
    c.crcOk := (flags and 1) <> 0;
    if not c.crcOk then c.crc := GetBe32(r);
    if (flags and 2) <> 0 then begin
      c.stream := r.GetVar(MAX_CHUNKS);
      if c.typ = CT_fdAT then begin
        if c.len < 4 then Exit(Bad('bad structure'));
        c.seq := GetBe32(r);
      end;
    end else begin
      c.stream := -1;
      c.data := r.GetBytes(c.len);
    end;
    if not r.ok then Exit(Bad('bad structure'));
    p.chunks[i] := c;
  end;
  { the palette kept as its colours' differences (version 9), the chunks
    all known now }
  if stream[0] >= PAL_VERSION then begin
    i := PalChunk(p);
    if i >= 0 then p.chunks[i].data := PalBackward(p.chunks[i].data);
  end;
  len := r.GetVar(maxSmall);
  p.trailer := r.GetBytes(len);
  Inc(total, len);
  if not r.ok or (total > maxOut) then Exit(Bad('bad structure'));

  { each stream comes from one chunk or more }
  nStreams := r.GetVar(nChunks);
  if not r.ok then Exit(Bad('bad structure'));
  SetLength(p.streams, nStreams);
  modes := nil; SetLength(modes, nStreams);
  recipes := nil; SetLength(recipes, nStreams);
  recipeRaw := nil; SetLength(recipeRaw, nStreams);
  pxTails := nil; SetLength(pxTails, nStreams);
  streamLen := nil; SetLength(streamLen, nStreams);
  flats := nil; SetLength(flats, nStreams);
  ilFilters := nil; SetLength(ilFilters, nStreams);
  for i := 0 to nChunks - 1 do
    with p.chunks[i] do
      if stream >= 0 then begin
        if stream >= nStreams then Exit(Bad('bad structure'));
        if typ = CT_fdAT then Inc(streamLen[stream], len - 4) else Inc(streamLen[stream], len);
      end;
  for s := 0 to nStreams - 1 do begin
    i := r.Get;
    if i > Ord(High(TStreamKind)) then Exit(Bad('bad structure'));
    p.streams[s].kind := TStreamKind(i);
    p.streams[s].header := Int64(r.GetVar(nChunks)) - 1;
    p.streams[s].frame := Int64(r.GetVar(nChunks)) - 1;
    modes[s] := r.Get;
    if not r.ok or (modes[s] > MODE_ADAM) then Exit(Bad('bad structure'));
    if (modes[s] = MODE_ADAM) and (stream[0] < ADAM_VERSION) then Exit(Bad('bad structure'));
    if (modes[s] = MODE_JPEG) and not (p.streams[s].kind in [skJdat, skJdaa]) then Exit(Bad('bad structure'));
    if modes[s] in IMAGE_MODES then begin
      if stream[0] >= 3 then begin
        { its deflate stream's recipe in RecipeBytes' format (ppapreflate),
          read once the image's size is known: a flow's events are checked
          against the bytes it is for }
        len := r.GetVar(Length(meta));
        recipeRaw[s] := r.GetBytes(len);
        if not r.ok then Exit(Bad('bad structure'));
      end else
        { its deflate stream's recipe, as version 2 writes it (ppapreflate) }
        case ReadRecipeV2(r.b, r.pos, streamLen[s], recipes[s]) of
          rrBadParams: Exit(Bad('bad zlib parameters'));
          rrBad: Exit(Bad('bad structure'));
        end;
      len := r.GetVar(MAX_IMAGE_BYTES);
      pxTails[s] := r.GetBytes(len);
      if not r.ok then Exit(Bad('bad structure'));
      if stream[0] >= FLAT_VERSION then begin
        i := r.Get;
        if not r.ok or (i > 1) then Exit(Bad('bad structure'));
        flats[s] := i = 1;
        if flats[s] then begin
          { the passes' filters, as many as the image's lines (checked
            against its layout), each up to 4 (Reinterlace) }
          if modes[s] = MODE_ADAM then Exit(Bad('bad structure'));
          len := r.GetVar(Length(meta));
          ilFilters[s] := r.GetBytes(len);
          if not r.ok then Exit(Bad('bad structure'));
        end;
      end;
    end;
  end;
  if r.pos <> Length(meta) then Exit(Bad('bad structure'));

  if ew <> nil then begin
    { DecodeWork: each image's filtered bytes and bands as AddBands cuts
      them (BandRows), the JPEGs' substreams after the bands' }
    nJobs := 0; nJpeg := 0;
    for s := 0 to nStreams - 1 do
      if modes[s] in IMAGE_MODES then begin
        if not StreamImage(p, s, info) or not LayoutSize(info, imgSize) then Exit(Bad('bad image header'));
        if flats[s] then begin
          if not FlatInfo(info) or not LayoutSize(info, imgSize) then Exit(Bad('bad structure'));
        end;
        nBands := 1; bandLen := imgSize;
        if info.interlace = 0 then begin
          nb := imgSize div BandBytes;
          if nb > MAX_BANDS then nb := MAX_BANDS;
          if nb < 1 then nb := 1;
          rows := (Int64(info.height) + nb - 1) div nb;
          nBands := (Int64(info.height) + rows - 1) div rows;
          bandLen := rows * (imgSize div info.height);
        end;
        Inc(nJobs, nBands);
        Inc(ew^.work[modes[s]], imgSize);
        if bandLen > ew^.band[modes[s]] then ew^.band[modes[s]] := bandLen;
      end else if modes[s] = MODE_BYTES then begin
        Inc(ew^.work[MODE_BYTES], streamLen[s]);
        Inc(ew^.band[MODE_BYTES], streamLen[s]);
      end else if modes[s] = MODE_JPEG then Inc(nJpeg);
    if nJobs + nJpeg <> nSubs - 1 then Exit(Bad('substreams for another number of bands'));
    for i := 1 + nJobs to nSubs - 1 do begin
      Inc(ew^.work[MODE_JPEG], subLen[i]);
      if subLen[i] > ew^.band[MODE_JPEG] then ew^.band[MODE_JPEG] := subLen[i];
    end;
    Exit(True);
  end;

  { the streams kept as bytes, from substream 0; each image's layout }
  rm.Init;
  plains := nil; SetLength(plains, nStreams);
  pxs := nil; SetLength(pxs, nStreams);
  nJobs := 0; allImages := 0;
  for s := 0 to nStreams - 1 do begin
    if modes[s] = MODE_BYTES then begin
      SetLength(p.streams[s].data, streamLen[s]);
      if not DecodeBytes(rm, p.streams[s].data, streamLen[s], dec) then Exit(Bad('bad structure'));
    end else if modes[s] in IMAGE_MODES then begin
      { the image's size checked before anything is allocated for it, and
        all the images' together: deflate expands 1032 times at most, so
        their streams, inside the declared size, bound them }
      if not StreamImage(p, s, info) or not LayoutSize(info, imgSize) then Exit(Bad('bad image header'));
      if (modes[s] in [MODE_FAST, MODE_STATIC]) and not FastEligible(info) then Exit(Bad('bad structure'));
      if (modes[s] = MODE_ADAM) and not ((info.interlace = 1) and (info.depth in [8, 16])) then Exit(Bad('bad structure'));
      if imgSize + Int64(Length(pxTails[s])) > MAX_INFLATE_RATIO * streamLen[s] + 1024 then
        Exit(Bad('image larger than its stream can hold'));
      Inc(allImages, imgSize + Int64(Length(pxTails[s])));
      if (allImages > MAX_TOTAL_IMAGE_BYTES) or (allImages > MAX_INFLATE_RATIO * maxOut + 1024) then
        Exit(Bad('images larger than the file can hold'));
      if stream[0] >= 3 then begin
        { the recipe, for the image's filtered bytes and its tail; it must
          be all its bytes }
        rpos := 0;
        case ReadRecipe(recipeRaw[s], rpos, imgSize + Length(pxTails[s]), streamLen[s], recipes[s]) of
          rrBadParams: Exit(Bad('bad zlib parameters'));
          rrBad: Exit(Bad('bad deflate recipe'));
        end;
        if rpos <> Length(recipeRaw[s]) then Exit(Bad('bad deflate recipe'));
        { a recipe its stream's version does not hold (encoder 2 in a
          version 3 stream): damage, never written so }
        if RecipeVersion(recipes[s]) > stream[0] then Exit(Bad('bad deflate recipe'));
        recipeRaw[s] := nil;
      end;
      { a flat image: the model's layout, that of the image not interlaced }
      if flats[s] and not FlatInfo(info) then Exit(Bad('bad structure'));
      if not InitLayout(info, pxs[s]) then Exit(Bad('bad image header'));
      Inc(nJobs, BandCount(pxs[s]));
    end;
  end;
  nJpeg := 0;
  for s := 0 to nStreams - 1 do
    if modes[s] = MODE_JPEG then Inc(nJpeg);
  if nJobs + nJpeg <> nSubs - 1 then Exit(Bad('substreams for another number of bands'));
  { each JNG JPEG's substream }
  jpegSub := nil; SetLength(jpegSub, nStreams);
  i := 1 + nJobs;
  for s := 0 to nStreams - 1 do
    if modes[s] = MODE_JPEG then begin jpegSub[s] := i; Inc(i); end;
  { each band from its own substream, in parallel }
  jobs := nil; SetLength(jobs, nJobs);
  bandBad := nil; SetLength(bandBad, nJobs);
  nJobs := 0;
  for s := 0 to nStreams - 1 do
    if modes[s] in IMAGE_MODES then AddBands(jobs, nJobs, s, pxs[s]);
  if BandsReverse then
    for i := nJobs - 1 downto 0 do DecodeBand(i)
  else
    ParallelForGrow(nJobs, BandThreads(threads), BandThreads(High(Integer)), @DecodeBand);
  for i := 0 to nJobs - 1 do
    if bandBad[i] then Exit(Bad('image band damaged'));
  if stages then StageEnter(stRebuild);
  for s := 0 to nStreams - 1 do
    if modes[s] in IMAGE_MODES then begin
      if flats[s] then begin
        { the flat image's pixels back into the passes, with their filters }
        if not StreamImage(p, s, info) or not InitLayout(info, il) then Exit(Bad('bad image header'));
        if not Reinterlace(pxs[s], ilFilters[s], il) then Exit(Bad('bad structure'));
        pxs[s] := il; il := Default(TPixels);
        ilFilters[s] := nil;
      end;
      pxs[s].tail := pxTails[s];
      plains[s] := Refilter(pxs[s], threads);
      pxs[s] := Default(TPixels);
    end;
  { then each image's deflate stream, zlib's choices written: independent,
    on as many threads as given; and the threads left to each, to cut its
    deflate stream into segments (ppazlib's parallel rebuild: a photo's,
    alone, on all of them) }
  nImages := 0;
  for s := 0 to nStreams - 1 do
    if modes[s] in IMAGE_MODES then Inc(nImages);
  zThreads := threads;
  if nImages > 1 then begin
    if nImages < threads then zThreads := threads div nImages else zThreads := 1;
  end;
  ParallelFor(nStreams, threads, @RebuildStream);
  for s := 0 to nStreams - 1 do
    if (modes[s] in IMAGE_MODES + [MODE_JPEG]) and (Length(p.streams[s].data) <> streamLen[s]) then
      Exit(Bad('image stream damaged or of another length'));

  data := Compose(p);
  Result := True;
end;

function Decompress(const stream: TBytes; maxOut: Int64; out data: TBytes; out why: string;
  threads: Integer): Boolean;
var fail: TDecodeFailure;
begin
  Result := DecompressEx(stream, maxOut, data, why, fail, threads);
end;

function DecompressEx(const stream: TBytes; maxOut: Int64; out data: TBytes; out why: string;
  out failure: TDecodeFailure; threads: Integer): Boolean;
var was: TStage;
begin
  was := StageEnter(stNone);
  StageEnter(was);
  Result := DecompressSafe(stream, maxOut, data, why, threads, True, nil, failure);
  StageEnter(was);
end;

function DecompressSafe(const stream: TBytes; maxOut: Int64; out data: TBytes; out why: string;
  threads: Integer; stages: Boolean; known: PKnownStreams; out failure: TDecodeFailure): Boolean;
var future: Boolean;
begin
  failure := dfNone;
  future := False;
  ModelPoolHold;
  try
  try
    Result := DecompressRaw(stream, maxOut, data, why, threads, stages, known, future);
    if not Result then
      if future then failure := dfFuture else failure := dfDamaged;
  except
    { memory the system did not give: said so (a 32-bit host on a large
      image), not taken for damage }
    on e: EOutOfMemory do begin
      data := nil;
      why := 'out of memory';
      failure := dfMemory;
      Result := False;
    end;
    on e: Exception do begin
      { a damaged stream must not get here; if one does, it is refused, not
        crashed on }
      data := nil;
      why := 'damaged stream (' + e.ClassName + ')';
      failure := dfDamaged;
      Result := False;
    end;
  end;
  finally
    ModelPoolRelease;
  end;
end;

function DecodeWork(const head: TBytes; maxOut: Int64; var w: TDecodeWork): Boolean;
var data: TBytes; why: string; future: Boolean; m: Integer;
begin
  for m := MODE_BYTES to MODE_ADAM do begin w.work[m] := 0; w.band[m] := 0; end;
  try
    Result := DecompressRaw(head, maxOut, data, why, 1, False, nil, future, @w);
  except
    Result := False;
  end;
end;

procedure ResetTestSettings;
begin
  BandBytes := BAND_BYTES;
  BandsReverse := False;
  TestModel := -1;
  ppazlib.PAR_MIN_BYTES := 1024 * 1024;
  ppazlib.PAR_SEG_MIN := 256 * 1024;
end;

initialization
  { PJA's codec, called from the codec's threads, keeps models in threadvars }
  OnThreadEnd := @ReleaseThreadModels;
  BandBytes := StrToInt64Def(GetEnvironmentVariable('PPA_TEST_BAND_BYTES'), BAND_BYTES);
  if BandBytes < 1 then BandBytes := BAND_BYTES;
  BandsReverse := GetEnvironmentVariable('PPA_TEST_BANDS_REVERSE') = '1';
  if GetEnvironmentVariable('PPA_TEST_MODEL') = 'slow' then TestModel := MODE_IMAGE
  else if GetEnvironmentVariable('PPA_TEST_MODEL') = 'adam' then TestModel := MODE_ADAM
  else if GetEnvironmentVariable('PPA_TEST_MODEL') = 'fast' then TestModel := MODE_FAST
  else if GetEnvironmentVariable('PPA_TEST_MODEL') = 'static' then TestModel := MODE_STATIC;
end.
