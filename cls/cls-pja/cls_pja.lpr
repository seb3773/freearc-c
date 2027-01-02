{ cls_pja - Free Pascal 64-bit CLS v0.11 plugin "cls-pja".

  Wraps YadeWira/PJA v0.9.27 (MIT) for bit-exact recompression of JPEG
  (baseline, extended, progressive, arithmetic, 12-bit, lossless, MPO,
  Ultra HDR, EXIF thumbnails), JPEG-LS (2..16-bit), and JPEG 2000 / HTJ2K
  (JP2, JPX, JPM, MJ2, raw codestreams) inside the versioned PJA1 v1 stream
  container (dual IEEE CRC-32, 256 KiB slice reads).

  Built as cls-pja.so (Linux x86_64 and Linux ARM64) or cls-pja.dll
  (Windows x64). Only ClsMain is exported; every Pascal exception is
  confined inside ClsMain. No stdout/stderr output, no Halt/ExitProcess. }
library cls_pja;

{$mode objfpc}{$H+}

uses
  {$ifdef unix}cthreads,{$endif}
  {$ifdef windows}pjaheap,{$endif}
  SysUtils, ctypes, cls, pja_opts, pja_probe, pja_pj1,
  pjacodec, pjacpu, pjav7, pjaj2km, pjaj2kpx;

const
  MAX_CINT = 2147483647;

function ClampCInt(v: QWord): cint; inline;
begin
  if v > QWord(MAX_CINT) then
    Result := MAX_CINT
  else
    Result := cint(v);
end;

function GetParams(cb: TClsCallback; inst: Pointer; out params: AnsiString): cint;
var
  rc: cint;
begin
  rc := ClsGetParamStr(cb, inst, params);
  if rc = CLS_ERROR_NOT_IMPLEMENTED then
  begin
    params := '';
    Result := CLS_OK;
    Exit;
  end;
  if rc < 0 then
  begin
    Result := rc;
    Exit;
  end;
  Result := CLS_OK;
end;

function ClsMain(operation: cint; callback: TClsCallback; instance: Pointer): cint; cdecl;
var
  opts: TPJAOpts;
  params: AnsiString;
  rc: cint;
begin
  if not Assigned(callback) then
  begin
    Result := CLS_ERROR_GENERAL;
    Exit;
  end;
  try
    case operation of
      CLS_INIT:
      begin
        rc := ClsSetId(callback, instance, 'pja.freearc-c');
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ClsSetVersion(callback, instance, '0.9.27-cls1');
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ClsSetThreadSafe(callback, instance, True);
        if (rc <> CLS_OK) and (rc <> CLS_ERROR_NOT_IMPLEMENTED) then
        begin
          Result := rc;
          Exit;
        end;
        rc := callback(instance, CLS_STREAM_MODE, nil,
                       CLS_MODE_STREAMING or CLS_MODE_WHOLE_FILE or
                       CLS_MODE_DETERMINISTIC);
        if (rc <> CLS_OK) and (rc <> CLS_ERROR_NOT_IMPLEMENTED) then
        begin
          Result := rc;
          Exit;
        end;
        { Optional CLS v0.11 metadata hints; old hosts answer -2. }
        callback(instance, CLS_DESC, PChar('Lossless JPEG transcoder PJA (FPC)'), 0);
        callback(instance, CLS_HELP, PChar('Usage: -mpja[:fast=0|1][:v7=0|1][:t=1..64][:b=size][:maxout=size][:jpg=0|1]'), 0);
        Result := CLS_OK;
      end;

      CLS_DONE, CLS_FLUSH:
        Result := CLS_OK;

      CLS_PROBE:
        Result := DoProbe(callback, instance);

      CLS_PREPARE_METHOD:
      begin
        rc := GetParams(callback, instance, params);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ParseParams(params, opts);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := callback(instance, CLS_BLOCK, nil, ClampCInt(opts.block_size));
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := callback(instance, CLS_MEMORY, nil,
                       ClampCInt(opts.block_size * 4 + QWord(opts.threads) * 32 * 1024 * 1024));
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := callback(instance, CLS_DECOMPRESSION_MEMORY, nil,
                       ClampCInt(opts.block_size * 3 + QWord(opts.threads) * 32 * 1024 * 1024));
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := callback(instance, CLS_EXPAND_DATA, nil, 1);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ClsSetParamStr(callback, instance, CanonicalParams(opts));
        if (rc < 0) and (rc <> CLS_ERROR_NOT_IMPLEMENTED) then
        begin
          Result := rc;
          Exit;
        end;
        Result := CLS_OK;
      end;

      CLS_COMPRESS:
      begin
        rc := GetParams(callback, instance, params);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ParseParams(params, opts);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        Result := PjaCompressStream(callback, instance, opts);
      end;

      CLS_DECOMPRESS:
      begin
        rc := GetParams(callback, instance, params);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ParseParams(params, opts);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        Result := PjaDecompressStream(callback, instance, opts);
      end;

    else
      Result := CLS_ERROR_NOT_IMPLEMENTED;
    end;
  except
    on E: EOutOfMemory do
      Result := CLS_ERROR_NOT_ENOUGH_MEMORY;
    on E: Exception do
      Result := CLS_ERROR_GENERAL;
  end;
end;

exports
  ClsMain;

begin
  IsMultiThread := True;
end.

