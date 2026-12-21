{ tovyct_probe - CLS_PROBE entry for cls-tovyct.

  tovyCT is a general-purpose text/data compressor, not a precompressor with
  a single input magic, so probing an in-memory prefix says nothing useful.
  CLS_PROBE reports CLS_ERROR_NOT_IMPLEMENTED (-2), which v0.11 hosts accept
  as "no opinion". }
unit tovyct_probe;

{$mode objfpc}{$H+}

interface

uses
  ctypes, cls;

function DoProbe(cb: TClsCallback; inst: Pointer): cint;

implementation

function DoProbe(cb: TClsCallback; inst: Pointer): cint;
begin
  Result := CLS_ERROR_NOT_IMPLEMENTED;
end;

end.
