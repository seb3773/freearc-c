{ ppa_probe - shared PNG/APNG/MNG/JNG detector and CLS_PROBE for cls-ppa.

  Owns the single format detector used by both CLS_PROBE and the compression
  prefilter, the confidence scores, and the 64-byte probe read loop.
  Options parsing lives in ppa_opts.pas. }
unit ppa_probe;

{$mode objfpc}{$H+}

interface

uses
  ctypes, SysUtils, cls, ppa_opts;

type
  TImageKind = (ikNone, ikPng, ikMng, ikJng);

function DetectImageKind(const d: TBytes; avail: SizeInt): TImageKind;
function ImageKindScore(kind: TImageKind): cint;
function ProbeScore(const d: TBytes; avail: SizeInt): cint;
function ChunkHasMagic(const d: TBytes; const o: TPPAOpts): Boolean;
function DoProbe(cb: TClsCallback; inst: Pointer): cint;

implementation

const
  PROBE_BYTES = 64;
  SIG_PNG: array[0..7] of Byte = ($89, $50, $4E, $47, $0D, $0A, $1A, $0A);
  SIG_MNG: array[0..7] of Byte = ($8A, $4D, $4E, $47, $0D, $0A, $1A, $0A);
  SIG_JNG: array[0..7] of Byte = ($8B, $4A, $4E, $47, $0D, $0A, $1A, $0A);

function SigAt(const d: TBytes; avail, off: SizeInt; const sig: array of Byte): Boolean;
var
  i: SizeInt;
begin
  if (off < 0) or (off + Length(sig) > avail) then
  begin
    Result := False;
    Exit;
  end;
  for i := 0 to High(sig) do
    if d[off + i] <> sig[i] then
    begin
      Result := False;
      Exit;
    end;
  Result := True;
end;

function DetectImageKind(const d: TBytes; avail: SizeInt): TImageKind;
begin
  Result := ikNone;
  if avail < 8 then Exit;
  { APNG and Apple CgBI PNG share the 8-byte PNG signature. }
  if SigAt(d, avail, 0, SIG_PNG) then
  begin
    Result := ikPng;
    Exit;
  end;
  if SigAt(d, avail, 0, SIG_MNG) then
  begin
    Result := ikMng;
    Exit;
  end;
  if SigAt(d, avail, 0, SIG_JNG) then
  begin
    Result := ikJng;
    Exit;
  end;
end;

function ImageKindScore(kind: TImageKind): cint;
begin
  case kind of
    ikPng, ikMng, ikJng: Result := 95;
  else
    Result := 0;
  end;
end;

function ProbeScore(const d: TBytes; avail: SizeInt): cint;
begin
  Result := ImageKindScore(DetectImageKind(d, avail));
end;

function KindEnabled(kind: TImageKind; const o: TPPAOpts): Boolean;
begin
  case kind of
    ikPng: Result := o.use_png;
    ikMng: Result := o.use_mng;
    ikJng: Result := o.use_jng;
  else
    Result := False;
  end;
end;

function ChunkHasMagic(const d: TBytes; const o: TPPAOpts): Boolean;
begin
  Result := KindEnabled(DetectImageKind(d, Length(d)), o);
end;

{ ---------------- CLS_PROBE ---------------- }

function DoProbe(cb: TClsCallback; inst: Pointer): cint;
var
  buf: TBytes;
  got, want: SizeInt;
  r: cint;
  use_full: Boolean;
begin
  buf := nil;
  got := 0;
  use_full := False;
  while got < PROBE_BYTES do
  begin
    want := PROBE_BYTES - got;
    SetLength(buf, got + want);
    if use_full then
      r := cb(inst, CLS_FULL_READ, @buf[got], cint(want))
    else
      r := cb(inst, CLS_PARTIAL_READ, @buf[got], cint(want));
    if (r = CLS_ERROR_NOT_IMPLEMENTED) and not use_full then
    begin
      use_full := True;
      r := cb(inst, CLS_FULL_READ, @buf[got], cint(want));
    end;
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
