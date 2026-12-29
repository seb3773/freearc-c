{ pja_probe - shared JPEG/JPEG-LS/JPEG 2000 prefilter for cls-pja.

  Owns ChunkHasMagic used by the PJA1 compression prefilter. CLS_PROBE
  reports CLS_ERROR_NOT_IMPLEMENTED (-2) so cls-pja stays outside
  kAutoClsOrder (cls-brunsli remains the fast default bundled $jpg filter). }
unit pja_probe;

{$mode objfpc}{$H+}

interface

uses
  ctypes, SysUtils, cls, pja_opts;

function ChunkHasMagic(const d: TBytes; const o: TPJAOpts): Boolean;
function DoProbe(cb: TClsCallback; inst: Pointer): cint;

implementation

uses
  pjaj2k;

function ChunkHasMagic(const d: TBytes; const o: TPJAOpts): Boolean;
begin
  Result := False;
  if Length(d) < 4 then Exit;
  { JPEG (baseline, extended, progressive, arithmetic, 12-bit, lossless,
    MPO, Ultra HDR) and JPEG-LS (FF D8 FF F7) all start with FF D8 FF. }
  if o.use_jpg and (d[0] = $FF) and (d[1] = $D8) and (d[2] = $FF) then
  begin
    Result := True;
    Exit;
  end;
  { JPEG 2000 family (JP2, JPX, JPM, MJ2, JPH, raw .j2k/.j2c/.jhc). }
  if o.use_j2k and (pjaj2k.J2kKind(d) <> jkNone) then
  begin
    Result := True;
    Exit;
  end;
end;

function DoProbe(cb: TClsCallback; inst: Pointer): cint;
begin
  Result := CLS_ERROR_NOT_IMPLEMENTED;
end;

end.

