{ cls_ppa - Free Pascal 64-bit CLS v0.11 plugin "cls-ppa".

  Wraps YadeWira/PPA 0.9.0 (MIT) for bit-exact recompression of PNG, APNG,
  MNG, JNG and Apple CgBI PNG inside the versioned PPA1 v1 stream container
  (dual IEEE CRC-32, 256 KiB slice reads).

  Built as cls-ppa.so (Linux x86_64 and Linux ARM64) or cls-ppa.dll
  (Windows x64). Only ClsMain is exported; every Pascal exception is
  confined inside ClsMain. No stdout/stderr output, no Halt/ExitProcess.

  Units:
    ppa_opts.pas   options parsing and canonical params;
    ppa_probe.pas  shared format detector and CLS_PROBE;
    ppa_io.pas     CLS callback read/write helpers (256 KiB slices);
    ppa_pp1.pas    PPA1 v1 container + PPA compression/decompression;
    ppa_crc32.pas  CRC-32 IEEE table unit. }
library cls_ppa;

{$mode objfpc}{$H+}

uses
  {$ifdef unix}cthreads,{$endif}
  {$ifdef windows}ppaheap,{$endif}
  SysUtils, ctypes, cls, ppa_opts, ppa_probe, ppa_pp1,
  ppacodec, ppaformat, ppastage, ppasysinfo, ppaminiz, ppacorr;

const
  MAX_CINT = 2147483647;

{ ppamodelc.c's SIMD switch (also a no-op stub on non-x86-64 targets). }
procedure ppam_set_simd(allow: PtrInt); cdecl; external name 'ppam_set_simd';

function ClampCInt(v: QWord): cint; inline;
begin
  if v > QWord(MAX_CINT) then
    Result := MAX_CINT
  else
    Result := cint(v);
end;

{ Put PPA's test/env overrides back to their production defaults, as
  ppalib.pas does, so the host's environment never changes the streams. }
procedure NeutralizeEnv;
begin
  ppacodec.ResetTestSettings;
  ppacodec.TestModel := -1;
  ppacodec.KeepGivenModel := False;
  ppaformat.TestKeepStream := False;
  ppastage.StagesOn := False;
  ppasysinfo.SetCodePath(cpC);
  ppaminiz.UseMinizC := True;
  ppacorr.UseCorrC := True;
  ppam_set_simd(1);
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
  opts: TPPAOpts;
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
        NeutralizeEnv;
        rc := ClsSetId(callback, instance, 'ppa.freearc-c');
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ClsSetVersion(callback, instance, '0.9.0-cls1');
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
        callback(instance, CLS_DESC, PChar('Lossless PNG/MNG/JNG preprocessor PPA (FPC)'), 0);
        callback(instance, CLS_HELP, PChar('Usage: -mppa[:l=1..5][:b=size][:maxout=size][:png=0|1][:mng=0|1][:jng=0|1][:verify=0|1]'), 0);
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
                       ClampCInt(opts.block_size * 4 + QWord(256) * 1024 * 1024));
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := callback(instance, CLS_DECOMPRESSION_MEMORY, nil,
                       ClampCInt(opts.block_size * 3 + QWord(256) * 1024 * 1024));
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
        Result := PpaCompressStream(callback, instance, opts);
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
        Result := PpaDecompressStream(callback, instance, opts);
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
