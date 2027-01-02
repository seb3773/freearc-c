{ Codec layer 3: the bytes a PNG image's zlib stream holds (filtered
  scanlines, one filter byte before each) split into each line's filter and
  the image's own bytes, and back to the SAME bytes.

  A PNG encoder chooses one filter per line (None, Sub, Up, Average,
  Paeth); with the filter recorded, filtering again is exact. Each Adam7
  pass is its own sub-image with its own lines, and a pass with no columns
  or no rows has no lines at all. The bytes are kept as the image has them:
  a line of 1, 2 or 4-bit samples keeps the bits that pad its last byte.

  What does not fit is not taken: a filter byte above 4, or fewer bytes than
  the image needs. Bytes after the image (some encoders write them) are kept
  as they are. }
unit ppapixels;

{$I ppa.inc}
{$ifopt R-}{$fatal ppapixels: range checks ($R+) are mandatory}{$endif}
{$ifopt Q-}{$fatal ppapixels: overflow checks ($Q+) are mandatory}{$endif}

interface

uses SysUtils, ppapng;

const
  { Cap on an image's bytes, filter bytes included: 1 GB. }
  MAX_IMAGE_BYTES = SizeInt(1) shl 30;

type
  TImageInfo = record
    width, height: LongWord;
    depth: Byte;        { bits per sample: 1, 2, 4, 8, 16 }
    colorType: Byte;    { 0 gray, 2 RGB, 3 palette, 4 gray+alpha, 6 RGBA }
    interlace: Byte;    { 0 none, 1 Adam7 }
  end;

  TPass = record
    width, height: SizeInt;   { in pixels; 0 = the pass has no lines }
    rowBytes: SizeInt;        { a line's bytes, without its filter byte }
    first: SizeInt;           { where its lines start in TPixels.data }
    firstLine: SizeInt;       { its first line's index in TPixels.filters }
  end;

  TPixels = record
    info: TImageInfo;
    bpp: SizeInt;                    { bytes per pixel, at least 1: the filters' distance }
    passes: array of TPass;          { 1, or 7 with Adam7 }
    filters: TBytes;                 { each line's filter, in order }
    data: TBytes;                    { the lines without their filter bytes, unfiltered }
    tail: TBytes;                    { bytes after the image }
  end;

{ Whether colour type and depth are a valid PNG pair, and its channels }
function Channels(colorType, depth: Byte): Integer;

{ The image an image stream of the file holds: an IDAT's from its IHDR (or
  a JNG's alpha channel from its JHDR), an fdAT's frame from its fcTL with
  the IHDR's depth and colour type. False when there is no such header, or
  for JDAT and JDAA (they are JPEG). }
function StreamImage(const p: TPng; s: SizeInt; out info: TImageInfo): Boolean;

{ px's layout for the image (bpp, passes, filters and data sized, not
  filled); False if the image is not valid or too large }
function InitLayout(const info: TImageInfo; out px: TPixels): Boolean;
{ How many filtered bytes the image takes (filter bytes included) }
function FilteredSize(const px: TPixels): SizeInt;
{ The same from its header, nothing allocated; False where InitLayout
  would be }
function LayoutSize(const info: TImageInfo; out size: SizeInt): Boolean;

{ The image's filtered bytes -> px. False if they do not fit the image. }
function Unfilter(const plain: TBytes; const info: TImageInfo; out px: TPixels): Boolean;
{ px -> the filtered bytes; a large image's lines on up to threads threads
  (the same bytes) }
function Refilter(const px: TPixels; threads: Integer = 1): TBytes;

{ An interlaced image of whole-byte pixels (8 or 16 bits a sample) in
  raster order (codec stream version 8: an interlaced image's pixels coded
  as a plain image's): flat is the same image, not interlaced, its pixels
  where the passes put them, its filters 0, px's tail kept. False for an
  image not interlaced or of fewer than 8 bits a sample. }
function Flatten(const px: TPixels; out flat: TPixels): Boolean;
{ The reverse: flat's pixels into px's passes (px's layout already set,
  InitLayout of the interlaced image), the passes' filters from filters
  (one a line of the passes, in order); False if they do not fit. }
function Reinterlace(const flat: TPixels; const filters: TBytes; var px: TPixels): Boolean;


var
  { a line filtered with Paeth in C (ppapixc.c); False: in Pascal, the
    reference. PPA_NOC=1 in the environment makes it False }
  UsePixC: Boolean = True;

implementation

uses ppathreads;

{$L ppapixc.o}

procedure ppap_paeth_filter(cur, prior, dst: PByte; rb, bpp: SizeInt); cdecl; external name 'ppap_paeth_filter';

const
  ADAM7_X0: array[0..6] of Integer = (0, 4, 0, 2, 0, 1, 0);
  ADAM7_Y0: array[0..6] of Integer = (0, 0, 4, 0, 2, 0, 1);
  ADAM7_DX: array[0..6] of Integer = (8, 8, 4, 4, 2, 2, 1);
  ADAM7_DY: array[0..6] of Integer = (8, 8, 8, 4, 4, 2, 2);

function Channels(colorType, depth: Byte): Integer;
begin
  Result := 0;
  case colorType of
    0: if depth in [1, 2, 4, 8, 16] then Result := 1;
    2: if depth in [8, 16] then Result := 3;
    3: if depth in [1, 2, 4, 8] then Result := 1;
    4: if depth in [8, 16] then Result := 2;
    6: if depth in [8, 16] then Result := 4;
  end;
end;

function Be32(const d: TBytes; i: SizeInt): LongWord; inline;
begin
  Result := (LongWord(d[i]) shl 24) or (LongWord(d[i + 1]) shl 16) or
            (LongWord(d[i + 2]) shl 8) or LongWord(d[i + 3]);
end;

function StreamImage(const p: TPng; s: SizeInt; out info: TImageInfo): Boolean;
var h, fr: SizeInt;
begin
  Result := False;
  info := Default(TImageInfo);
  if not (p.streams[s].kind in [skIdat, skFdat]) then Exit;
  h := p.streams[s].header;
  if h < 0 then Exit;
  with p.chunks[h] do begin
    if (typ = CT_IHDR) and (Length(data) >= 13) then begin
      info.width := Be32(data, 0); info.height := Be32(data, 4);
      info.depth := data[8]; info.colorType := data[9]; info.interlace := data[12];
    end else if (typ = CT_JHDR) and (Length(data) >= 16) then begin
      { a JNG's alpha channel in IDAT: gray, the alpha's depth }
      info.width := Be32(data, 0); info.height := Be32(data, 4);
      info.depth := data[12]; info.colorType := 0; info.interlace := data[15];
    end else Exit;
  end;
  if p.streams[s].kind = skFdat then begin
    fr := p.streams[s].frame;
    if (fr < 0) or (Length(p.chunks[fr].data) < 12) then Exit;
    info.width := Be32(p.chunks[fr].data, 4); info.height := Be32(p.chunks[fr].data, 8);
  end else if (p.streams[s].frame >= 0) then ;
  Result := True;
end;

function Paeth(a, b, c: Integer): Integer; inline;
var p, pa, pb, pc: Integer;
begin
  p := a + b - c;
  pa := Abs(p - a); pb := Abs(p - b); pc := Abs(p - c);
  if (pa <= pb) and (pa <= pc) then Result := a
  else if pb <= pc then Result := b
  else Result := c;
end;

{ One line's filter undone (Unfilter) or done (Refilter): cur the line,
  prior the line above or nil (the first line of its pass), rb its bytes.
  The callers have checked every bound, so no index is checked here. }
{$push}{$R-}{$Q-}
procedure UnfilterLine(f: Byte; src, cur, prior: PByte; rb, bpp: SizeInt);
var x: SizeInt; a, b, c: Integer;
begin
  case f of
    0: Move(src^, cur^, rb);
    1: begin
      for x := 0 to bpp - 1 do if x < rb then cur[x] := src[x];
      for x := bpp to rb - 1 do cur[x] := Byte(src[x] + cur[x - bpp]);
    end;
    2: if prior = nil then Move(src^, cur^, rb)
       else for x := 0 to rb - 1 do cur[x] := Byte(src[x] + prior[x]);
    3: if prior = nil then begin
         for x := 0 to bpp - 1 do if x < rb then cur[x] := src[x];
         for x := bpp to rb - 1 do cur[x] := Byte(src[x] + (cur[x - bpp] shr 1));
       end else begin
         for x := 0 to bpp - 1 do if x < rb then cur[x] := Byte(src[x] + (prior[x] shr 1));
         for x := bpp to rb - 1 do cur[x] := Byte(src[x] + ((cur[x - bpp] + prior[x]) shr 1));
       end;
  else
    if prior = nil then begin
      { Paeth with no line above is the byte to the left }
      for x := 0 to bpp - 1 do if x < rb then cur[x] := src[x];
      for x := bpp to rb - 1 do cur[x] := Byte(src[x] + cur[x - bpp]);
    end else begin
      for x := 0 to bpp - 1 do if x < rb then cur[x] := Byte(src[x] + prior[x]);
      for x := bpp to rb - 1 do begin
        a := cur[x - bpp]; b := prior[x]; c := prior[x - bpp];
        cur[x] := Byte(src[x] + Paeth(a, b, c));
      end;
    end;
  end;
end;

procedure FilterLine(f: Byte; cur, prior, dst: PByte; rb, bpp: SizeInt);
var x: SizeInt; a, b, c: Integer;
begin
  case f of
    0: Move(cur^, dst^, rb);
    1: begin
      for x := 0 to bpp - 1 do if x < rb then dst[x] := cur[x];
      for x := bpp to rb - 1 do dst[x] := Byte(cur[x] - cur[x - bpp]);
    end;
    2: if prior = nil then Move(cur^, dst^, rb)
       else for x := 0 to rb - 1 do dst[x] := Byte(cur[x] - prior[x]);
    3: if prior = nil then begin
         for x := 0 to bpp - 1 do if x < rb then dst[x] := cur[x];
         for x := bpp to rb - 1 do dst[x] := Byte(cur[x] - (cur[x - bpp] shr 1));
       end else begin
         for x := 0 to bpp - 1 do if x < rb then dst[x] := Byte(cur[x] - (prior[x] shr 1));
         for x := bpp to rb - 1 do dst[x] := Byte(cur[x] - ((cur[x - bpp] + prior[x]) shr 1));
       end;
  else
    if prior = nil then begin
      for x := 0 to bpp - 1 do if x < rb then dst[x] := cur[x];
      for x := bpp to rb - 1 do dst[x] := Byte(cur[x] - cur[x - bpp]);
    end else if UsePixC then
      ppap_paeth_filter(cur, prior, dst, rb, bpp)
    else begin
      for x := 0 to bpp - 1 do if x < rb then dst[x] := Byte(cur[x] - prior[x]);
      for x := bpp to rb - 1 do begin
        a := cur[x - bpp]; b := prior[x]; c := prior[x - bpp];
        dst[x] := Byte(cur[x] - Paeth(a, b, c));
      end;
    end;
  end;
end;
{$pop}

{ The passes' layout; False if the image is too large }
function Layout(var px: TPixels; bitsPerPixel: SizeInt; alloc: Boolean = True): Boolean;
var np, i: Integer; w, h, total, lines: SizeInt;
begin
  Result := False;
  if px.info.interlace = 1 then np := 7 else np := 1;
  SetLength(px.passes, np);
  total := 0; lines := 0;
  for i := 0 to np - 1 do begin
    if np = 1 then begin w := px.info.width; h := px.info.height; end
    else begin
      if px.info.width > LongWord(ADAM7_X0[i]) then
        w := (SizeInt(px.info.width) - ADAM7_X0[i] + ADAM7_DX[i] - 1) div ADAM7_DX[i] else w := 0;
      if px.info.height > LongWord(ADAM7_Y0[i]) then
        h := (SizeInt(px.info.height) - ADAM7_Y0[i] + ADAM7_DY[i] - 1) div ADAM7_DY[i] else h := 0;
    end;
    if (w = 0) or (h = 0) then begin w := 0; h := 0; end;
    px.passes[i].width := w;
    px.passes[i].height := h;
    { width up to 2^31 and 64 bits per pixel: fits in 64 bits }
    px.passes[i].rowBytes := (Int64(w) * bitsPerPixel + 7) div 8;
    px.passes[i].first := total;
    px.passes[i].firstLine := lines;
    if (h > 0) and (px.passes[i].rowBytes + 1 > (MAX_IMAGE_BYTES - total - lines) div h) then Exit;
    Inc(total, px.passes[i].rowBytes * h);
    Inc(lines, h);
  end;
  if alloc then begin
    SetLength(px.filters, lines);
    SetLength(px.data, total);
  end;
  Result := True;
end;

{ the passes' pixels and the plain image's: to flat (toFlat) or from it }
procedure MovePasses(const px: TPixels; pd, fd: PByte; toFlat: Boolean);
var p, y, x, bpp, frb, src, dst: SizeInt;
begin
  bpp := px.bpp;
  frb := SizeInt(px.info.width) * bpp;
  for p := 0 to High(px.passes) do
    with px.passes[p] do
      for y := 0 to height - 1 do begin
        src := first + y * rowBytes;
        dst := (ADAM7_Y0[p] + y * ADAM7_DY[p]) * frb + ADAM7_X0[p] * bpp;
        for x := 0 to width - 1 do begin
          if toFlat then Move(pd[src], fd[dst], bpp) else Move(fd[dst], pd[src], bpp);
          Inc(src, bpp);
          Inc(dst, ADAM7_DX[p] * bpp);
        end;
      end;
end;

function Flatten(const px: TPixels; out flat: TPixels): Boolean;
var fi: TImageInfo;
begin
  Result := False;
  flat := Default(TPixels);
  if (px.info.interlace <> 1) or (px.info.depth < 8) or (Length(px.passes) <> 7) then Exit;
  fi := px.info;
  fi.interlace := 0;
  if not InitLayout(fi, flat) then Exit;
  if Length(flat.data) <> Length(px.data) then Exit;
  if Length(px.data) > 0 then MovePasses(px, @px.data[0], @flat.data[0], True);
  FillChar(flat.filters[0], Length(flat.filters), 0);
  flat.tail := px.tail;
  Result := True;
end;

function Reinterlace(const flat: TPixels; const filters: TBytes; var px: TPixels): Boolean;
var i: SizeInt;
begin
  Result := False;
  if (px.info.interlace <> 1) or (px.info.depth < 8) or (Length(px.passes) <> 7) or
     (flat.info.width <> px.info.width) or (flat.info.height <> px.info.height) or (flat.bpp <> px.bpp) or
     (Length(flat.data) <> Length(px.data)) or (Length(filters) <> Length(px.filters)) then Exit;
  for i := 0 to High(filters) do
    if filters[i] > 4 then Exit;
  if Length(px.data) > 0 then MovePasses(px, @px.data[0], @flat.data[0], False);
  if Length(filters) > 0 then Move(filters[0], px.filters[0], Length(filters));
  Result := True;
end;

function InitLayout(const info: TImageInfo; out px: TPixels): Boolean;
var ch: Integer; bits: SizeInt;
begin
  Result := False;
  px := Default(TPixels);
  px.info := info;
  ch := Channels(info.colorType, info.depth);
  if (ch = 0) or (info.interlace > 1) or (info.width = 0) or (info.height = 0) then Exit;
  bits := SizeInt(ch) * info.depth;
  px.bpp := (bits + 7) div 8;
  Result := Layout(px, bits);
end;

function FilteredSize(const px: TPixels): SizeInt;
begin
  Result := Length(px.data) + Length(px.filters);
end;

function LayoutSize(const info: TImageInfo; out size: SizeInt): Boolean;
var px: TPixels; ch, i: Integer; bits: SizeInt;
begin
  Result := False; size := 0;
  px := Default(TPixels);
  px.info := info;
  ch := Channels(info.colorType, info.depth);
  if (ch = 0) or (info.interlace > 1) or (info.width = 0) or (info.height = 0) then Exit;
  bits := SizeInt(ch) * info.depth;
  if not Layout(px, bits, False) then Exit;
  for i := 0 to High(px.passes) do Inc(size, (px.passes[i].rowBytes + 1) * px.passes[i].height);
  Result := True;
end;

function Unfilter(const plain: TBytes; const info: TImageInfo; out px: TPixels): Boolean;
var
  need: SizeInt;
  pi_, y, rb, src, dst, bpp: SizeInt;
  f: Byte; prior: PByte;
begin
  Result := False;
  if not InitLayout(info, px) then Exit;
  bpp := px.bpp;
  need := FilteredSize(px);
  if Length(plain) < need then Exit;

  src := 0;
  for pi_ := 0 to High(px.passes) do begin
    rb := px.passes[pi_].rowBytes;
    for y := 0 to px.passes[pi_].height - 1 do begin
      f := plain[src]; Inc(src);
      if f > 4 then Exit;
      px.filters[px.passes[pi_].firstLine + y] := f;
      if rb > 0 then begin
        dst := px.passes[pi_].first + y * rb;
        if (dst < 0) or (dst + rb > Length(px.data)) or (src + rb > Length(plain)) then Exit;
        if y > 0 then prior := @px.data[dst - rb] else prior := nil;
        UnfilterLine(f, @plain[src], @px.data[dst], prior, rb, bpp);
      end;
      Inc(src, rb);
    end;
  end;
  SetLength(px.tail, Length(plain) - src);
  if Length(px.tail) > 0 then Move(plain[src], px.tail[0], Length(px.tail));
  Result := True;
end;


const
  { Refilter on several threads: only an image this large, in pieces of
    about this many bytes }
  REFILTER_PAR_MIN = 1 shl 20;
  REFILTER_PIECE = 256 * 1024;

function Refilter(const px: TPixels; threads: Integer = 1): TBytes;
var
  outFirst: array of SizeInt;   { each pass's first byte in Result }
  pieceFirst: array of SizeInt; { each piece's first line, counting every pass's }
  res: TBytes;
  pi_, o, nLines, nPieces, per, k: SizeInt;

  { the lines from line `from` (of all the passes, in order) to upTo - 1 }
  procedure Lines(from, upTo: SizeInt);
  var p, y, y0, y1, rb, oo, dst: SizeInt; f: Byte; prior: PByte;
  begin
    for p := 0 to High(px.passes) do begin
      y0 := from - px.passes[p].firstLine; if y0 < 0 then y0 := 0;
      y1 := upTo - px.passes[p].firstLine; if y1 > px.passes[p].height then y1 := px.passes[p].height;
      rb := px.passes[p].rowBytes;
      for y := y0 to y1 - 1 do begin
        f := px.filters[px.passes[p].firstLine + y];
        oo := outFirst[p] + y * (rb + 1);
        res[oo] := f; Inc(oo);
        if rb > 0 then begin
          dst := px.passes[p].first + y * rb;
          if (dst < 0) or (dst + rb > Length(px.data)) or (oo + rb > Length(res)) then
            raise ERangeError.Create('Refilter: layout');
          if y > 0 then prior := @px.data[dst - rb] else prior := nil;
          FilterLine(f, @px.data[dst], prior, @res[oo], rb, px.bpp);
        end;
      end;
    end;
  end;

  procedure Piece(i: SizeInt);
  begin
    Lines(pieceFirst[i], pieceFirst[i + 1]);
  end;

begin
  res := nil;
  SetLength(res, Length(px.data) + Length(px.filters) + Length(px.tail));
  outFirst := nil; SetLength(outFirst, Length(px.passes));
  o := 0; nLines := 0;
  for pi_ := 0 to High(px.passes) do begin
    outFirst[pi_] := o;
    Inc(o, px.passes[pi_].height * (px.passes[pi_].rowBytes + 1));
    Inc(nLines, px.passes[pi_].height);
  end;
  nPieces := 1;
  if (threads > 1) and (Length(res) >= REFILTER_PAR_MIN) and (nLines > 1) then begin
    nPieces := Length(res) div REFILTER_PIECE;
    if nPieces > nLines then nPieces := nLines;
    if nPieces < 1 then nPieces := 1;
  end;
  if nPieces = 1 then Lines(0, nLines)
  else begin
    pieceFirst := nil; SetLength(pieceFirst, nPieces + 1);
    per := (nLines + nPieces - 1) div nPieces;
    for k := 0 to nPieces do begin
      pieceFirst[k] := k * per;
      if pieceFirst[k] > nLines then pieceFirst[k] := nLines;
    end;
    ParallelFor(nPieces, threads, @Piece);
  end;
  if Length(px.tail) > 0 then Move(px.tail[0], res[o], Length(px.tail));
  Result := res;
end;

initialization
  UsePixC := GetEnvironmentVariable('PPA_NOC') <> '1';
end.
