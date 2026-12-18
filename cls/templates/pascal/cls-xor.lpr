{ Reference 64-bit Free Pascal CLS v0.10 plugin template (cls-xor).
  Demonstrates:
    - Exact CLS ABI binding via src/Compression/_CLS/cls.pas
    - cthreads initialization on UNIX so CLS_THREAD_SAFE = 1 works under -m4x4
    - Strict exception guard (no Pascal exception escapes ClsMain)
    - Parameter parsing and validation in CLS_PREPARE_METHOD
    - Negative CLS_FULL_WRITE propagation (CLS_ERROR_NO_MORE_DATA_REQUIRED = -9)
    - Explicit 'ClsMain' export symbol }
library cls_xor;

{$IFDEF FPC}
  {$MODE OBJFPC}{$H+}
{$ENDIF}

uses
  {$IFDEF UNIX}
  cthreads, { Must be first when CLS_THREAD_SAFE = 1 on Linux/POSIX }
  {$ENDIF}
  SysUtils, ctypes, cls;

const
  DEFAULT_XOR_KEY = $AA;
  IO_BUFSZ        = 65536;

function ParseKeyParam(cb: TClsCallback; inst: Pointer; out Key: Byte): cint;
var
  ParamStr: AnsiString;
  Trimmed: String;
  Val: Integer;
  Rc: cint;
begin
  Key := DEFAULT_XOR_KEY;
  Rc := ClsGetParamStr(cb, inst, ParamStr);
  if Rc < 0 then
    Exit(Rc);

  Trimmed := Trim(String(ParamStr));
  if Trimmed = '' then
    Exit(CLS_OK);

  { Support optional k=<val> prefix as well as bare decimal / 0xNN / $NN }
  if (Length(Trimmed) >= 2) and
     ((Trimmed[1] = 'k') or (Trimmed[1] = 'K')) and (Trimmed[2] = '=') then
    Delete(Trimmed, 1, 2);

  if not TryStrToInt(Trimmed, Val) or (Val < 0) or (Val > 255) then
    Exit(CLS_ERROR_INVALID_COMPRESSOR);

  Key := Byte(Val);
  Result := CLS_OK;
end;

function RunXor(cb: TClsCallback; inst: Pointer): cint;
var
  Key: Byte;
  Rc, N, W, I: cint;
  Buf: PByte;
begin
  Rc := ParseKeyParam(cb, inst, Key);
  if Rc <> CLS_OK then
    Exit(Rc);

  Buf := GetMem(IO_BUFSZ);
  if Buf = nil then
    Exit(CLS_ERROR_NOT_ENOUGH_MEMORY);
  try
    while True do
    begin
      N := ClsPartialRead(cb, inst, Buf, IO_BUFSZ);
      if N < 0 then
        Exit(N);
      if N = 0 then
        Break;

      for I := 0 to N - 1 do
        Buf[I] := Buf[I] xor Key;

      W := ClsFullWrite(cb, inst, Buf, N);
      if W <> N then
      begin
        { Preserve CLS_ERROR_NO_MORE_DATA_REQUIRED (-9) during solid subset extract }
        if W < 0 then
          Exit(W);
        Exit(CLS_ERROR_WRITE);
      end;
    end;
    Result := CLS_OK;
  finally
    FreeMem(Buf);
  end;
end;

function ClsMain(operation: cint; callback: TClsCallback; instance: Pointer): cint; cdecl; export;
var
  DummyKey: Byte;
begin
  try
    case operation of
      CLS_INIT:
        begin
          ClsSetId(callback, instance, 'example.pascal.xor');
          ClsSetVersion(callback, instance, '1.0.0');
          ClsSetThreadSafe(callback, instance, True);
          Result := CLS_OK;
        end;

      CLS_DONE,
      CLS_FLUSH:
        Result := CLS_OK;

      CLS_PREPARE_METHOD:
        Result := ParseKeyParam(callback, instance, DummyKey);

      CLS_COMPRESS,
      CLS_DECOMPRESS:
        Result := RunXor(callback, instance);

      else
        Result := CLS_ERROR_NOT_IMPLEMENTED;
    end;
  except
    on EOutOfMemory do
      Result := CLS_ERROR_NOT_ENOUGH_MEMORY;
    on Exception do
      Result := CLS_ERROR_GENERAL;
  end;
end;

exports
  ClsMain name 'ClsMain';

begin
end.

