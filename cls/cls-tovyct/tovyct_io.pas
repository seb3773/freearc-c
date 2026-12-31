{ tovyct_io - CLS callback I/O helpers for cls-tovyct.

  Owns chunked 256 KiB read/write loops (trickle-safe), exact full reads and
  verbatim propagation of negative callback codes (including -9). No TVC1
  framing and no tovyCT codec logic. }
unit tovyct_io;

{$mode objfpc}{$H+}

interface

uses
  ctypes, SysUtils, cls, tovyct_opts;

const
  IO_QUANTUM = 256 * 1024;             { 256 KiB read slices }

function WriteAll(cb: TClsCallback; inst: Pointer; p: Pointer; len: SizeInt): cint;
function ReadFull(cb: TClsCallback; inst: Pointer; p: Pointer; len: SizeInt): cint;
function ReadChunk(cb: TClsCallback; inst: Pointer; var chunk: TBytes;
                   maxLen: SizeInt): cint;
function ReadPayload(cb: TClsCallback; inst: Pointer; var dst: TBytes;
                     len: SizeInt): cint;

implementation

function WriteAll(cb: TClsCallback; inst: Pointer; p: Pointer; len: SizeInt): cint;
var
  off, chunk: SizeInt;
  rc: cint;
begin
  off := 0;
  while off < len do
  begin
    chunk := len - off;
    if chunk > MAX_CINT then chunk := MAX_CINT;
    rc := cb(inst, CLS_FULL_WRITE, PByte(p) + off, cint(chunk));
    if rc < 0 then
    begin
      Result := rc;                 { verbatim, including -9 }
      Exit;
    end;
    if rc = 0 then
    begin
      Result := CLS_ERROR_WRITE;
      Exit;
    end;
    if SizeInt(rc) > chunk then
    begin
      Result := CLS_ERROR_WRITE;
      Exit;
    end;
    Inc(off, SizeInt(rc));
  end;
  Result := CLS_OK;
end;

function ReadFull(cb: TClsCallback; inst: Pointer; p: Pointer; len: SizeInt): cint;
var
  off, chunk: SizeInt;
  rc: cint;
begin
  off := 0;
  while off < len do
  begin
    chunk := len - off;
    if chunk > MAX_CINT then chunk := MAX_CINT;
    rc := cb(inst, CLS_FULL_READ, PByte(p) + off, cint(chunk));
    if rc < 0 then
    begin
      Result := rc;
      Exit;
    end;
    if rc = 0 then Break;
    if SizeInt(rc) > chunk then
    begin
      Result := CLS_ERROR_READ;
      Exit;
    end;
    Inc(off, SizeInt(rc));
  end;
  if off > MAX_CINT then
  begin
    Result := CLS_ERROR_READ;
    Exit;
  end;
  Result := cint(off);
end;

{ Read up to maxLen bytes for one compression chunk, one 256 KiB slice at
  a time, using CLS_PARTIAL_READ. Short reads are retried until maxLen or
  EOF (0). }
function ReadChunk(cb: TClsCallback; inst: Pointer; var chunk: TBytes;
                   maxLen: SizeInt): cint;
var
  got, cap, want, newCap: SizeInt;
  r: cint;
  useFull: Boolean;
begin
  chunk := nil;
  got := 0;
  cap := 0;
  useFull := False;
  while got < maxLen do
  begin
    want := maxLen - got;
    if want > IO_QUANTUM then want := IO_QUANTUM;
    if got + want > cap then
    begin
      newCap := cap * 2;
      if newCap < got + want then newCap := got + want;
      if newCap > maxLen then newCap := maxLen;
      SetLength(chunk, newCap);
      cap := newCap;
    end;
    if useFull then
      r := cb(inst, CLS_FULL_READ, @chunk[got], cint(want))
    else
    begin
      r := cb(inst, CLS_PARTIAL_READ, @chunk[got], cint(want));
      if r = CLS_ERROR_NOT_IMPLEMENTED then
      begin
        useFull := True;
        r := cb(inst, CLS_FULL_READ, @chunk[got], cint(want));
      end;
    end;
    if r < 0 then
    begin
      chunk := nil;
      Result := r;
      Exit;
    end;
    if SizeInt(r) > want then
    begin
      chunk := nil;
      Result := CLS_ERROR_READ;
      Exit;
    end;
    if r = 0 then Break;
    Inc(got, SizeInt(r));
  end;
  SetLength(chunk, got);
  Result := CLS_OK;
end;

{ Read exactly len bytes into dst, growing dst geometrically in 256 KiB read
  slices so a forged header that claims a huge payload but ends early fails
  after the first slice without a large allocation or O(n^2) copying. }
function ReadPayload(cb: TClsCallback; inst: Pointer; var dst: TBytes;
                     len: SizeInt): cint;
var
  got, cap, take, newCap: SizeInt;
  r: cint;
begin
  dst := nil;
  got := 0;
  cap := 0;
  while got < len do
  begin
    take := len - got;
    if take > IO_QUANTUM then take := IO_QUANTUM;
    if got + take > cap then
    begin
      newCap := cap * 2;
      if newCap < got + take then newCap := got + take;
      if newCap > len then newCap := len;
      SetLength(dst, newCap);
      cap := newCap;
    end;
    r := ReadFull(cb, inst, @dst[got], take);
    if r < 0 then
    begin
      dst := nil;
      Result := r;
      Exit;
    end;
    if SizeInt(r) <> take then
    begin
      dst := nil;
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;
    Inc(got, take);
  end;
  if got <> cap then SetLength(dst, got);
  Result := CLS_OK;
end;

end.
