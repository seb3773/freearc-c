{ cls_paia - Free Pascal 64-bit CLS v0.11 plugin "cls-paia".

  Wraps YadeWira/PAIA (MIT) for bit-exact recompression of GIF, WebP,
  FLI/FLC, ANI, IFF ANIM and FLIF inside the versioned PAI1 v1 stream
  container (dual IEEE CRC-32, 256 KiB slice reads).

  Built as cls-paia.so (Linux x86_64 and Linux ARM64) or cls-paia.dll
  (Windows x64). Only ClsMain is exported; every Pascal exception is
  confined inside ClsMain. No stdout/stderr output, no Halt/ExitProcess.

  Units:
    paia_opts.pas   options parsing and canonical params;
    paia_probe.pas  shared format detector and CLS_PROBE;
    paia_io.pas     CLS callback read/write helpers (256 KiB slices);
    paia_pai1.pas   PAI1 v1 container + PAIA compression/decompression;
    paia_crc32.pas  CRC-32 IEEE table unit. }
library cls_paia;

{$mode objfpc}{$H+}

uses
  {$ifdef unix}cthreads,{$endif}
  {$ifdef windows}paiaheap,{$endif}
  SysUtils, ctypes, cls, paia_opts, paia_probe, paia_pai1;

const
  MAX_CINT = 2147483647;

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
  opts: TPaiaOpts;
  params: AnsiString;
  rc: cint;
  memv: QWord;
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
        rc := ClsSetId(callback, instance, 'paia.freearc-c');
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ClsSetVersion(callback, instance, '0.2.0-cls1');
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
        { Old CLS v0.10 hosts answer -2 here; ignore it. }
        rc := callback(instance, CLS_STREAM_MODE, nil,
                       CLS_MODE_STREAMING or CLS_MODE_WHOLE_FILE or
                       CLS_MODE_DETERMINISTIC);
        if (rc <> CLS_OK) and (rc <> CLS_ERROR_NOT_IMPLEMENTED) then
        begin
          Result := rc;
          Exit;
        end;
        { Optional CLS v0.11 metadata hints; old hosts answer -2. }
        callback(instance, CLS_DESC, PChar('Lossless GIF/WebP/FLI/ANI animation codec (FPC)'), 0);
        callback(instance, CLS_HELP, PChar('Usage: -mpaia[:b=size][:maxout=size][:gif=0|1][:webp=0|1][:fli=0|1][:ani=0|1]'), 0);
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
        if opts.block_size > QWord(MAX_CINT) then memv := QWord(MAX_CINT)
        else memv := opts.block_size;
        rc := callback(instance, CLS_BLOCK, nil, cint(memv));
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        memv := opts.block_size * 4 + QWord(64) * 1024 * 1024;
        if memv > QWord(MAX_CINT) then memv := QWord(MAX_CINT);
        rc := callback(instance, CLS_MEMORY, nil, cint(memv));
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        memv := opts.block_size * 3 + QWord(64) * 1024 * 1024;
        if memv > QWord(MAX_CINT) then memv := QWord(MAX_CINT);
        rc := callback(instance, CLS_DECOMPRESSION_MEMORY, nil, cint(memv));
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
        Result := PaiaCompressStream(callback, instance, opts);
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
        Result := PaiaDecompressStream(callback, instance, opts);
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
