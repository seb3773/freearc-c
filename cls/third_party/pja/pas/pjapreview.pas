{ The camera's own preview of a photo, out of its .pja without decoding the
  photo: the largest of the JPEGs its camera put inside it that are meant
  for showing (an MPF large thumbnail, or the EXIF thumbnail).

  Only the raw bytes' model is decoded (the headers, where the EXIF and MPF
  segments say where those JPEGs are), and the stream of the one part that
  holds the preview, when version 6 took it out. A file stored as it is
  needs nothing decoded; one as bytes or repaired (PATCH) is decoded whole
  and checked against its hash first, since its offsets are not the
  original's until then. The preview itself has no hash of its own: what
  comes out is checked to be a JPEG (pjajpeg.Decompose), nothing more. }
unit pjapreview;

{$mode objfpc}{$H+}

interface

uses SysUtils;

type
  TPreviewError = (peOk, peFormat, peTooLarge, peNone, peNotJpeg, peDamaged);
  TPreview = record
    err: TPreviewError;
    { why, for an error; the kind of preview when it went through }
    text: string;
    width, height: Integer;
    { the whole file was decoded for it }
    whole: Boolean;
  end;

{ jpg: the preview, or nil. maxOutput: as x's cap, on the original's
  declared size. }
function FindPreview(const pja: TBytes; maxOutput: QWord; threads: Integer; out jpg: TBytes): TPreview;

implementation

uses Math, pjablake3, pjaformat, pjacodec, pjajpeg, pjapack;

const
  { doc/CODEC.md, version 6 }
  V6_QUIRKS = 1; V6_BYTES = 2; V6_CORRECTION = 4; V6_PATCH = 8; V6_WRAP = 16;
  PART_ENTRY = 13;
  PART_ZEROS = 1; PART_COPY = 2;
  MAX_PARTS = 4096;
  MAX_CANDIDATES = 64;
  { MPF (CIPA DC-007) image types: large thumbnails, VGA and full HD }
  MP_THUMB_VGA = $010001; MP_THUMB_HD = $010002;

type
  TPartRef = record
    off, len: Int64;      { in the original }
    mode: Byte;
    at, slen: Int64;      { its stream in the payload }
    copyOf: Integer;      { a copy of an earlier part, or -1 }
  end;

  TCandidate = record
    off, len: Int64;      { in the original }
    kind: string;
  end;

  { where the original's bytes can be had without decoding the photo }
  TSource = record
    raw: TBytes;          { the host's raw bytes, or the whole original }
    whole: Boolean;
    prefix: Int64;        { raw[0..prefix) is the original's start, as it is }
    tailFrom: Int64;      { raw from here on is the host's end... }
    hostLen: Int64;       { ...which is this long }
    parts: array of TPartRef;
  end;

function GetU32(const s: TBytes; p: Int64): Int64;
begin
  Result := Int64(s[p]) or (Int64(s[p + 1]) shl 8) or (Int64(s[p + 2]) shl 16) or (Int64(s[p + 3]) shl 24);
end;

function Fail(e: TPreviewError; const t: string): TPreview;
begin
  Result := Default(TPreview);
  Result.err := e; Result.text := t;
end;

{ ---------- where the previews are: the EXIF and MPF segments ---------- }

{ an unsigned TIFF number of n bytes at p, inside [lo, hi) }
function TiffU(const b: TBytes; p, n: Int64; le: Boolean; lo, hi: Int64; out v: Int64): Boolean;
var i: Integer;
begin
  v := 0;
  Result := (p >= lo) and (p + n <= hi);
  if not Result then Exit;
  for i := 0 to n - 1 do
    if le then v := v or (Int64(b[p + i]) shl (8 * i))
    else v := (v shl 8) or b[p + i];
end;

procedure Add(var c: array of TCandidate; var n: Integer; off, len: Int64; const kind: string);
begin
  if (n > High(c)) or (off <= 0) or (len < 4) then Exit;
  c[n].off := off; c[n].len := len; c[n].kind := kind;
  Inc(n);
end;

{ the EXIF thumbnail: IFD1's JPEGInterchangeFormat and its length, from the
  TIFF header at t, in a segment ending at e }
procedure ExifThumb(const b: TBytes; t, e: Int64; var c: array of TCandidate; var n: Integer);
var le: Boolean; ifd, cnt, nxt, k, tag, off, len, v: Int64;
begin
  if t + 8 > e then Exit;
  if (b[t] = Ord('I')) and (b[t + 1] = Ord('I')) then le := True
  else if (b[t] = Ord('M')) and (b[t + 1] = Ord('M')) then le := False
  else Exit;
  if not TiffU(b, t + 4, 4, le, t, e, ifd) then Exit;
  if not TiffU(b, t + ifd, 2, le, t, e, cnt) then Exit;
  if not TiffU(b, t + ifd + 2 + 12 * cnt, 4, le, t, e, nxt) or (nxt = 0) then Exit;
  if not TiffU(b, t + nxt, 2, le, t, e, cnt) then Exit;
  off := 0; len := 0;
  k := 0;
  while k < cnt do begin
    if not TiffU(b, t + nxt + 2 + 12 * k, 2, le, t, e, tag) then Exit;
    if (tag = $0201) or (tag = $0202) then begin
      if not TiffU(b, t + nxt + 2 + 12 * k + 8, 4, le, t, e, v) then Exit;
      if tag = $0201 then off := v else len := v;
    end;
    Inc(k);
  end;
  if (off > 0) and (len > 0) then Add(c, n, t + off, len, 'EXIF thumbnail');
end;

{ MPF: the large thumbnails of its MP entries (offsets from the TIFF header
  at t) }
procedure MpfThumbs(const b: TBytes; t, e: Int64; var c: array of TCandidate; var n: Integer);
var le: Boolean; ifd, cnt, k, tag, num, at, q, attr, size, off: Int64;
begin
  if t + 8 > e then Exit;
  if (b[t] = Ord('I')) and (b[t + 1] = Ord('I')) then le := True
  else if (b[t] = Ord('M')) and (b[t + 1] = Ord('M')) then le := False
  else Exit;
  if not TiffU(b, t + 4, 4, le, t, e, ifd) then Exit;
  if not TiffU(b, t + ifd, 2, le, t, e, cnt) then Exit;
  k := 0;
  while k < cnt do begin
    if not TiffU(b, t + ifd + 2 + 12 * k, 2, le, t, e, tag) then Exit;
    if tag = $B002 then begin
      if not TiffU(b, t + ifd + 2 + 12 * k + 4, 4, le, t, e, num) then Exit;
      if not TiffU(b, t + ifd + 2 + 12 * k + 8, 4, le, t, e, at) then Exit;
      q := 0;
      while q < Min(num div 16, MAX_CANDIDATES) do begin
        if not TiffU(b, t + at + 16 * q, 4, le, t, e, attr) then Exit;
        if not TiffU(b, t + at + 16 * q + 4, 4, le, t, e, size) then Exit;
        if not TiffU(b, t + at + 16 * q + 8, 4, le, t, e, off) then Exit;
        attr := attr and $FFFFFF;
        if (off > 0) and ((attr = MP_THUMB_VGA) or (attr = MP_THUMB_HD)) then
          Add(c, n, t + off, size, 'camera preview (MPF)');
        Inc(q);
      end;
    end;
    Inc(k);
  end;
end;

{ the segments before the first scan, in b[0..limit) }
function Candidates(const b: TBytes; limit: Int64; out c: array of TCandidate): Integer;
var p, len, d: Int64; m: Byte;
begin
  Result := 0;
  limit := Min(limit, Length(b));
  if (limit < 4) or (b[0] <> $FF) or (b[1] <> $D8) then Exit;
  p := 2;
  while p + 4 <= limit do begin
    if b[p] <> $FF then Exit;
    while (p < limit) and (b[p] = $FF) do Inc(p);
    if p + 3 > limit then Exit;
    m := b[p];
    if (m = $DA) or (m = $D9) then Exit;
    if (m >= $D0) and (m <= $D7) then begin Inc(p); Continue; end;
    len := (Int64(b[p + 1]) shl 8) or b[p + 2];
    if (len < 2) or (p + 1 + len > limit) then Exit;
    d := p + 3;   { the segment's data }
    if (m = $E1) and (len >= 8) and (b[d] = Ord('E')) and (b[d + 1] = Ord('x')) and (b[d + 2] = Ord('i')) and
       (b[d + 3] = Ord('f')) and (b[d + 4] = 0) and (b[d + 5] = 0) then
      ExifThumb(b, d + 6, p + 1 + len, c, Result)
    else if (m = $E2) and (len >= 6) and (b[d] = Ord('M')) and (b[d + 1] = Ord('P')) and (b[d + 2] = Ord('F')) and
       (b[d + 3] = 0) then
      MpfThumbs(b, d + 4, p + 1 + len, c, Result);
    p := p + 1 + len;
  end;
end;

{ ---------- the bytes of one candidate ---------- }

function Resolve(const pay: TBytes; const s: TSource; const c: TCandidate; threads: Integer; out jpg: TBytes): Boolean;
var i, k: Integer; ho, ro: Int64; ps: TBytes;
begin
  jpg := nil;
  Result := False;
  { a part version 6 took out: its own stream }
  for i := 0 to High(s.parts) do
    if s.parts[i].off = c.off then begin
      k := i;
      if s.parts[k].copyOf >= 0 then k := s.parts[k].copyOf;
      ps := Copy(pay, s.parts[k].at, s.parts[k].slen);
      if not Decompress(ps, jpg, SizeInt(s.parts[i].len), threads, SizeInt(s.parts[i].len)).Ok or
         (Length(jpg) <> s.parts[i].len) then begin jpg := nil; Exit; end;
      Exit(True);
    end;
  if s.whole then begin
    if c.off + c.len > Length(s.raw) then Exit;
    jpg := Copy(s.raw, c.off, c.len);
    Exit(True);
  end;
  if c.off + c.len <= s.prefix then begin
    jpg := Copy(s.raw, c.off, c.len);
    Exit(True);
  end;
  { after the image: the host's end, the parts cut out of it before it }
  ho := c.off;
  for i := 0 to High(s.parts) do
    if s.parts[i].mode and PART_ZEROS = 0 then begin
      if s.parts[i].off + s.parts[i].len <= c.off then Dec(ho, s.parts[i].len)
      else if s.parts[i].off < c.off + c.len then Exit;   { overlaps one: not this }
    end;
  ro := Length(s.raw) - (s.hostLen - ho);
  if (ro < s.tailFrom) or (ro + c.len > Length(s.raw)) then Exit;
  jpg := Copy(s.raw, ro, c.len);
  Result := True;
end;

{ ---------- the .pja ---------- }

function PartsSource(const pay: TBytes; origSize, cap: Int64; var s: TSource; out j: TJpeg): TPreview;
var flags, i, n: Integer; p, k, cut: Int64; host: TBytes;
begin
  Result := Fail(peDamaged, 'its stream is damaged');
  flags := pay[1];
  if (Length(pay) < 6) or (GetU32(pay, 2) > MAX_PARTS) then Exit;
  n := Integer(GetU32(pay, 2));
  if 6 + Int64(PART_ENTRY) * n > Length(pay) then Exit;
  SetLength(s.parts, n);
  p := 6 + Int64(PART_ENTRY) * n;
  if flags and V6_QUIRKS <> 0 then begin
    if p + 4 > Length(pay) then Exit;
    p := p + 4 + 4 * GetU32(pay, p);
  end;
  if flags and V6_CORRECTION <> 0 then begin
    if p + 4 > Length(pay) then Exit;
    p := p + 4 + 8 * GetU32(pay, p);
  end;
  if flags and V6_WRAP <> 0 then begin
    if p + 4 > Length(pay) then Exit;
    p := p + 4 + 4 * GetU32(pay, p);
  end;
  cut := 0;
  for i := 0 to n - 1 do begin
    k := 6 + Int64(PART_ENTRY) * i;
    s.parts[i].off := GetU32(pay, k); s.parts[i].len := GetU32(pay, k + 4);
    s.parts[i].mode := pay[k + 12];
    if (s.parts[i].len < 4) or (s.parts[i].mode > PART_ZEROS or PART_COPY) or
       ((i > 0) and (s.parts[i].off < s.parts[i - 1].off + s.parts[i - 1].len)) then Exit;
    if s.parts[i].mode and PART_COPY <> 0 then begin
      s.parts[i].copyOf := Integer(Min(GetU32(pay, k + 8), MAX_PARTS));
      if (s.parts[i].copyOf >= i) or (s.parts[s.parts[i].copyOf].mode and PART_COPY <> 0) then Exit;
      s.parts[i].at := 0; s.parts[i].slen := 0;
    end else begin
      s.parts[i].copyOf := -1;
      s.parts[i].at := p; s.parts[i].slen := GetU32(pay, k + 8);
      if (s.parts[i].slen < 1) or (p + s.parts[i].slen > Length(pay)) then Exit;
      p := p + s.parts[i].slen;
    end;
    if s.parts[i].mode and PART_ZEROS = 0 then cut := cut + s.parts[i].len;
  end;
  if (p >= Length(pay)) or (cut > origSize) then Exit;
  host := Copy(pay, p, Length(pay) - p);
  if not StreamHeaders(host, j, SizeInt(cap)).Ok then Exit;
  s.hostLen := origSize - cut;
  Result := Fail(peOk, '');
end;

function FindPreview(const pja: TBytes; maxOutput: QWord; threads: Integer; out jpg: TBytes): TPreview;
var p: TPja; r: TPjaResult; pr: TPackResult; s: TSource; j: TJpeg; c: array[0..MAX_CANDIDATES - 1] of TCandidate;
    n, i, best: Integer; cap: Int64; used: array[0..MAX_CANDIDATES - 1] of Boolean; b: TBytes; jj: TJpeg;
    h: THash16; flags: Byte;
begin
  jpg := nil;
  r := Open(pja, p);
  if not r.Ok then Exit(Fail(peFormat, r.Text));
  if p.orig_size > maxOutput then Exit(Fail(peTooLarge, 'the original is larger than --max-output'));
  cap := Int64(Min(p.orig_size, QWord(High(SizeInt))));
  s := Default(TSource);
  j := Default(TJpeg);
  if p.stored then begin
    s.raw := p.payload; s.whole := True;
  end else begin
    if Length(p.payload) < 2 then Exit(Fail(peDamaged, 'its stream is damaged'));
    case p.payload[0] of
      STREAM_VERSION, STREAM_V7: begin
          if not StreamHeaders(p.payload, j, SizeInt(cap)).Ok then
            Exit(Fail(peNotJpeg, 'not a JPEG (JPEG-LS, or a damaged stream)'));
          s.hostLen := p.orig_size;
        end;
      STREAM_PARTS: begin
          flags := p.payload[1];
          if (flags = V6_BYTES) or (flags = V6_PATCH) then begin
            { its offsets are the original's only once decoded: all of it }
            pr := Unpack(pja, maxOutput, b, h, threads, False);
            if not pr.Ok then Exit(Fail(peDamaged, pr.Text));
            s.raw := b; s.whole := True;
          end else begin
            Result := PartsSource(p.payload, p.orig_size, cap, s, j);
            if Result.err <> peOk then Exit;
          end;
        end;
      STREAM_J2K: Exit(Fail(peNotJpeg, 'a JPEG 2000 file: cameras put no previews in those'));
    else
      Exit(Fail(peFormat, 'a stream version this PJA does not know'));
    end;
  end;
  if s.whole then n := Candidates(s.raw, Length(s.raw), c)
  else begin
    s.raw := j.raw;
    if Length(j.scans) = 0 then Exit(Fail(peDamaged, 'its stream is damaged'));
    s.prefix := j.scans[0].cut;
    s.tailFrom := j.scans[High(j.scans)].cut;
    n := Candidates(s.raw, s.prefix, c);
  end;
  { the largest that is there and is a JPEG }
  FillChar(used, SizeOf(used), 0);
  while True do begin
    best := -1;
    for i := 0 to n - 1 do
      if not used[i] and ((best < 0) or (c[i].len > c[best].len)) then best := i;
    if best < 0 then Break;
    used[best] := True;
    if Resolve(p.payload, s, c[best], threads, b) and (Length(b) >= 4) and (b[0] = $FF) and (b[1] = $D8) and
       Decompose(b, jj).Ok then begin
      { up to its EOI: an EXIF length may count padding }
      jpg := Copy(b, 0, jj.eoi);
      Result := Fail(peOk, c[best].kind);
      Result.width := jj.width; Result.height := jj.height;
      Result.whole := s.whole and not p.stored;
      Exit;
    end;
  end;
  Result := Fail(peNone, 'no preview inside: its camera wrote none');
end;

end.
