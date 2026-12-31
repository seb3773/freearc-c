{ cls_tovyct - Free Pascal 64-bit CLS v0.11 plugin "cls-tovyct".

  Wraps YadeWira/tovyCT 1.2.0 (MIT, format v4 frozen + optional v5/v6) for
  BWT + QLFC + text-transform compression inside the hardened TVC1 v1 stream
  container (dual IEEE CRC-32, 256 KiB slice reads).

  Built as cls-tovyct.so (Linux x86_64 and Linux ARM64) or cls-tovyct.dll
  (Windows x64). Only ClsMain is exported; every Pascal exception is
  confined inside ClsMain. No stdout/stderr output, no Halt/ExitProcess.
  The process-wide guard switch is never enabled: the process signal
  handlers stay the host's.

  Units:
    tovyct_opts.pas   options, bounds, canonical string, memory estimates;
    tovyct_probe.pas  CLS_PROBE (-2: no input magic);
    tovyct_io.pas     CLS callback read/write helpers (256 KiB slices);
    tovyct_codec.pas  tovyCT codec glue (TStream adapter, chunk compress/decode);
    tovyct_tvc1.pas   TVC1 v1 container framing, CRC and bounds;
    tovyct_heap.pas   Windows DLL heap (HeapAlloc) for FPC 3.2.2. }
library cls_tovyct;

{$mode objfpc}{$H+}

uses
  {$ifdef unix}cthreads,{$endif}
  {$ifdef windows}tovyct_heap,{$endif}
  SysUtils, ctypes, cls, tvct.bsc, tovyct_opts, tovyct_probe, tovyct_io,
  tovyct_tvc1;

{$I tvct.wincrt.inc}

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

function LoadOpts(cb: TClsCallback; inst: Pointer; out opts: TTovyctOpts): cint;
var
  params: AnsiString;
begin
  Result := GetParams(cb, inst, params);
  if Result <> CLS_OK then Exit;
  Result := ParseParams(params, opts);
end;

function ClsMain(operation: cint; callback: TClsCallback; instance: Pointer): cint; cdecl;
var
  opts: TTovyctOpts;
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
        { libbsc's static QLFC model table is filled once here, before any
          worker thread can compress. }
        bsc_coder_init(0);
        rc := ClsSetId(callback, instance, 'tovyct');
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := ClsSetVersion(callback, instance, '1.2.0-cls1');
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
                       CLS_MODE_STREAMING or CLS_MODE_BLOCK_SAFE or
                       CLS_MODE_DETERMINISTIC);
        if (rc <> CLS_OK) and (rc <> CLS_ERROR_NOT_IMPLEMENTED) then
        begin
          Result := rc;
          Exit;
        end;
        { Optional CLS v0.11 metadata hints; old hosts answer -2. }
        callback(instance, CLS_DESC, PChar('Lossless BWT/QLFC stream compressor (FPC)'), 0);
        callback(instance, CLS_HELP, PChar('Usage: -mtovyct[:b=size][:maxout=size][:blog=16..27][:c=1..3][:text=0|1|2][:verify=0|1]'), 0);
        Result := CLS_OK;
      end;

      CLS_DONE, CLS_FLUSH:
        Result := CLS_OK;

      CLS_PROBE:
        Result := DoProbe(callback, instance);

      CLS_PREPARE_METHOD:
      begin
        rc := LoadOpts(callback, instance, opts);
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
        rc := callback(instance, CLS_MEMORY, nil, CompressMemoryEstimate(opts));
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        rc := callback(instance, CLS_DECOMPRESSION_MEMORY, nil,
                       DecompressMemoryEstimate(opts));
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
        rc := LoadOpts(callback, instance, opts);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        Result := Tvc1CompressStream(callback, instance, opts);
      end;

      CLS_DECOMPRESS:
      begin
        rc := LoadOpts(callback, instance, opts);
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
        Result := Tvc1DecompressStream(callback, instance, opts);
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
  ClsMain name 'ClsMain';

begin
  IsMultiThread := True;
end.
