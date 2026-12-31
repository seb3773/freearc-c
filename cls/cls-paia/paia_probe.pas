{ paia_probe - shared image-format detector and CLS_PROBE for cls-paia.

  Owns the single format detector used by both CLS_PROBE and the compression
  prefilter, the confidence scores, and the 4096-byte partial-read loop.
  Options parsing lives in paia_opts.pas. }
unit paia_probe;

{$mode objfpc}{$H+}

interface

uses
  ctypes, SysUtils, cls, paia_opts;

type
  TImageKind = (ikNone, ikGif, ikWebp, ikFlif, ikAni, ikAnim, ikFlic);

function DetectImageKind(const d: TBytes; avail: SizeInt): TImageKind;
function ImageKindScore(kind: TImageKind): cint;
function ProbeScore(const d: TBytes; avail: SizeInt): cint;
function ChunkHasMagic(const d: TBytes; const o: TPaiaOpts): Boolean;
function DoProbe(cb: TClsCallback; inst: Pointer): cint;

implementation

{ ---------------- little-endian helpers ---------------- }

function Le16At(const d: TBytes; off: SizeInt): Integer; inline;
begin
  Result := Integer(d[off]) or (Integer(d[off + 1]) shl 8);
end;

function Le32At(const d: TBytes; off: SizeInt): LongWord; inline;
begin
  Result := LongWord(d[off]) or (LongWord(d[off + 1]) shl 8) or
            (LongWord(d[off + 2]) shl 16) or (LongWord(d[off + 3]) shl 24);
end;

{ ---------------- shared format detector ---------------- }

function TagAt(const d: TBytes; avail, off: SizeInt; const tag: AnsiString): Boolean; inline;
begin
  Result := (off >= 0) and (off + 4 <= avail) and
            (CompareByte(d[off], tag[1], 4) = 0);
end;

function GifAt(const d: TBytes; avail, off: SizeInt): Boolean; inline;
begin
  Result := (off >= 0) and (off + 6 <= avail) and
            (d[off] = Ord('G')) and (d[off + 1] = Ord('I')) and
            (d[off + 2] = Ord('F')) and (d[off + 3] = Ord('8')) and
            ((d[off + 4] = Ord('7')) or (d[off + 4] = Ord('9'))) and
            (d[off + 5] = Ord('a'));
end;

function FlicMagic(m: Integer): Boolean; inline;
begin
  Result := (m = $AF11) or (m = $AF12) or (m = $AF44) or
            (m = $AF30) or (m = $AF31);
end;

function DetectImageKind(const d: TBytes; avail: SizeInt): TImageKind;
var
  fsize: Int64;
  magic: Integer;
begin
  Result := ikNone;
  if avail <= 0 then Exit;

  { GIF87a/GIF89a at offset 0. }
  if GifAt(d, avail, 0) then
  begin
    Result := ikGif;
    Exit;
  end;

  { RIFF + size + WEBP. }
  if TagAt(d, avail, 0, 'RIFF') and TagAt(d, avail, 8, 'WEBP') then
  begin
    Result := ikWebp;
    Exit;
  end;

  { FLIF at offset 0. }
  if TagAt(d, avail, 0, 'FLIF') then
  begin
    Result := ikFlif;
    Exit;
  end;

  { RIFF + size + ACON (ANI). }
  if TagAt(d, avail, 0, 'RIFF') and TagAt(d, avail, 8, 'ACON') then
  begin
    Result := ikAni;
    Exit;
  end;

  { FORM + size + ANIM (IFF ANIM). }
  if TagAt(d, avail, 0, 'FORM') and TagAt(d, avail, 8, 'ANIM') then
  begin
    Result := ikAnim;
    Exit;
  end;

  { FLIC: magic at offset 4, coherent header size/dims/depth/flags (avoid random FP). }
  if avail >= 16 then
  begin
    magic := Le16At(d, 4);
    fsize := Int64(Le32At(d, 0));
    if FlicMagic(magic) and (fsize >= 128) and (fsize <= 64 * 1024 * 1024) and
       (Le16At(d, 6) >= 1) and (Le16At(d, 6) <= 4096) and
       (Le16At(d, 8) >= 1) and (Le16At(d, 8) <= 4096) and
       (Le16At(d, 10) <= 8) and ((Le16At(d, 12) and not $0007) = 0) then
    begin
      Result := ikFlic;
      Exit;
    end;
  end;

  { GIF87a/GIF89a at offset 128 after a MacBinary header. Checked last so a
    primary signature at offset 0 (e.g. RIFF/WEBP) is never shadowed by bytes
    inside the payload. }
  if GifAt(d, avail, 128) then
  begin
    Result := ikGif;
    Exit;
  end;
end;

function ImageKindScore(kind: TImageKind): cint;
begin
  case kind of
    ikGif, ikWebp, ikFlif, ikAni, ikAnim: Result := 95;
    ikFlic: Result := 65;
  else
    Result := 0;
  end;
end;

function ProbeScore(const d: TBytes; avail: SizeInt): cint;
begin
  Result := ImageKindScore(DetectImageKind(d, avail));
end;

function KindEnabled(kind: TImageKind; const o: TPaiaOpts): Boolean;
begin
  case kind of
    ikGif:  Result := o.use_gif;
    ikWebp: Result := o.use_webp;
    ikFlif: Result := o.use_flif;
    ikAni:  Result := o.use_ani;
    ikAnim: Result := o.use_anim;
    ikFlic: Result := o.use_fli;
  else
    Result := False;
  end;
end;

function ChunkHasMagic(const d: TBytes; const o: TPaiaOpts): Boolean;
begin
  Result := KindEnabled(DetectImageKind(d, Length(d)), o);
end;

{ ---------------- CLS_PROBE ---------------- }

function DoProbe(cb: TClsCallback; inst: Pointer): cint;
var
  buf: TBytes;
  got, want: SizeInt;
  r: cint;
begin
  buf := nil;
  got := 0;
  while got < 4096 do
  begin
    want := 4096 - got;
    SetLength(buf, got + want);
    r := cb(inst, CLS_PARTIAL_READ, @buf[got], cint(want));
    if r = CLS_ERROR_NOT_IMPLEMENTED then
      r := cb(inst, CLS_FULL_READ, @buf[got], cint(want));
    if r < 0 then
    begin
      buf := nil;
      Result := r;
      Exit;
    end;
    if SizeInt(r) > want then
    begin
      buf := nil;
      Result := CLS_ERROR_GENERAL;
      Exit;
    end;
    if r = 0 then Break;
    Inc(got, SizeInt(r));
  end;
  SetLength(buf, got);
  Result := ProbeScore(buf, got);
  buf := nil;
end;

end.
