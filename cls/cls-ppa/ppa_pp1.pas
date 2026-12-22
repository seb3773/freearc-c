{ ppa_pp1 - PPA1 v1 stream container and PPA orchestration for cls-ppa.

  Owns the versioned PPA1 container: 12-byte header, 20-byte records,
  dual IEEE CRC-32, 256 KiB slice reads, kRecRaw fallback, magic prefilter,
  verify round-trip, anti-bomb limits and exact CLS error propagation. }
unit ppa_pp1;

{$mode objfpc}{$H+}

interface

uses
  ctypes, cls, ppa_opts;

function PpaCompressStream(cb: TClsCallback; inst: Pointer; const o: TPPAOpts): cint;
function PpaDecompressStream(cb: TClsCallback; inst: Pointer; const o: TPPAOpts): cint;

implementation

uses
  SysUtils, ppa_io, ppa_probe, ppa_crc32, ppacodec;

const
  PPA1_VERSION = 1;
  STREAM_HDR_SIZE = 12;
  REC_HDR_SIZE = 20;
  REC_RAW  = $00;
  REC_PPA  = $01;
  REC_END  = $FF;

  MAX_CHUNK_LIMIT = 256 * 1024 * 1024; { 256 MiB, max block size }

{ ---------------- little-endian helpers ---------------- }

function Le32P(p: PByte): LongWord; inline;
begin
  Result := LongWord(p[0]) or (LongWord(p[1]) shl 8) or
            (LongWord(p[2]) shl 16) or (LongWord(p[3]) shl 24);
end;

procedure PutLE32P(p: PByte; v: LongWord); inline;
begin
  p[0] := Byte(v);
  p[1] := Byte(v shr 8);
  p[2] := Byte(v shr 16);
  p[3] := Byte(v shr 24);
end;

function EmitRecord(cb: TClsCallback; inst: Pointer; kind: Byte;
                    raw_len, pay_len, raw_crc, pay_crc: LongWord;
                    const payload: TBytes): cint;
var
  hdr: array[0..REC_HDR_SIZE - 1] of Byte;
  rc: cint;
begin
  hdr[0] := kind;
  hdr[1] := 0;
  hdr[2] := 0;
  hdr[3] := 0;
  PutLE32P(@hdr[4], raw_len);
  PutLE32P(@hdr[8], pay_len);
  PutLE32P(@hdr[12], raw_crc);
  PutLE32P(@hdr[16], pay_crc);
  rc := WriteAll(cb, inst, @hdr[0], REC_HDR_SIZE);
  if rc <> CLS_OK then
  begin
    Result := rc;
    Exit;
  end;
  if (kind <> REC_END) and (pay_len > 0) then
  begin
    if SizeInt(pay_len) > Length(payload) then
    begin
      Result := CLS_ERROR_GENERAL;
      Exit;
    end;
    rc := WriteAll(cb, inst, @payload[0], SizeInt(pay_len));
    if rc <> CLS_OK then
    begin
      Result := rc;
      Exit;
    end;
  end;
  Result := CLS_OK;
end;

{ ---------------- PPA1 compression ---------------- }

function PpaCompressStream(cb: TClsCallback; inst: Pointer; const o: TPPAOpts): cint;
var
  hdr: array[0..STREAM_HDR_SIZE - 1] of Byte;
  chunk, ppaOut: TBytes;
  total_raw: QWord;
  stream_crc, raw_crc, pay_crc: LongWord;
  stats: TCodecStats;
  why: string;
  rlen: SizeInt;
  chunk_limit: SizeInt;
  ok: Boolean;
  rc: cint;
begin
  hdr[0] := Ord('P');
  hdr[1] := Ord('P');
  hdr[2] := Ord('A');
  hdr[3] := Ord('1');
  hdr[4] := PPA1_VERSION;
  hdr[5] := 0;
  hdr[6] := 0;
  hdr[7] := 0;
  PutLE32P(@hdr[8], Crc32Buf(@hdr[0], 8));
  rc := WriteAll(cb, inst, @hdr[0], STREAM_HDR_SIZE);
  if rc <> CLS_OK then
  begin
    Result := rc;
    Exit;
  end;

  total_raw := 0;
  stream_crc := 0;
  { Never emit a record larger than maxout, even when the user sets b > maxout:
    otherwise the stream would be rejected by a decoder with the same options. }
  chunk_limit := SizeInt(o.block_size);
  if o.maxout < QWord(chunk_limit) then
    chunk_limit := SizeInt(o.maxout);

  while True do
  begin
    rc := ReadChunk(cb, inst, chunk, chunk_limit);
    if rc <> CLS_OK then
    begin
      Result := rc;
      Exit;
    end;
    rlen := Length(chunk);
    if rlen = 0 then Break;

    raw_crc := Crc32Buf(@chunk[0], rlen);
    Inc(total_raw, QWord(rlen));
    stream_crc := Crc32Update(stream_crc, @chunk[0], rlen);

    ok := False;
    ppaOut := nil;
    if ChunkHasMagic(chunk, o) then
    begin
      try
        { ppacodec.Compress verifies internally (decompresses and compares)
          when verify is True. On False, or a stream not smaller than the raw
          chunk, or a non-OOM exception, fall back to kRecRaw. }
        if ppacodec.Compress(chunk, ppaOut, why, stats, o.verify, 1, -1,
                             ppacodec.STREAM_VERSION, o.level) and
           (Length(ppaOut) > 0) and (Length(ppaOut) < rlen) then
          ok := True;
      except
        on E: EOutOfMemory do raise;
        on E: Exception do
        begin
          ok := False;
          ppaOut := nil;
        end;
      end;
    end;

    if ok then
    begin
      pay_crc := Crc32Buf(@ppaOut[0], Length(ppaOut));
      rc := EmitRecord(cb, inst, REC_PPA, LongWord(rlen),
                       LongWord(Length(ppaOut)), raw_crc, pay_crc, ppaOut);
    end
    else
    begin
      ppaOut := nil;
      rc := EmitRecord(cb, inst, REC_RAW, LongWord(rlen), LongWord(rlen),
                       raw_crc, raw_crc, chunk);
    end;
    chunk := nil;
    ppaOut := nil;
    if rc <> CLS_OK then
    begin
      Result := rc;
      Exit;
    end;
  end;

  Result := EmitRecord(cb, inst, REC_END,
                       LongWord(total_raw and $FFFFFFFF),
                       LongWord((total_raw shr 32) and $FFFFFFFF),
                       stream_crc, 0, nil);
end;

{ ---------------- PPA1 decompression ---------------- }

function PpaDecompressStream(cb: TClsCallback; inst: Pointer; const o: TPPAOpts): cint;
var
  hdr: array[0..STREAM_HDR_SIZE - 1] of Byte;
  rh: array[0..REC_HDR_SIZE - 1] of Byte;
  payload, decoded: TBytes;
  hr, r, rc: cint;
  kind: Byte;
  raw_len, pay_len, raw_crc, pay_crc: LongWord;
  total_raw: QWord;
  stream_crc: LongWord;
  extra: Byte;
  why: string;
begin
  hr := ReadFull(cb, inst, @hdr[0], STREAM_HDR_SIZE);
  if hr < 0 then
  begin
    Result := hr;
    Exit;
  end;
  if hr <> STREAM_HDR_SIZE then
  begin
    Result := CLS_ERROR_BAD_COMPRESSED_DATA;
    Exit;
  end;
  if (hdr[0] <> Ord('P')) or (hdr[1] <> Ord('P')) or
     (hdr[2] <> Ord('A')) or (hdr[3] <> Ord('1')) or
     (hdr[4] <> PPA1_VERSION) or (hdr[5] <> 0) or
     (hdr[6] <> 0) or (hdr[7] <> 0) then
  begin
    Result := CLS_ERROR_BAD_COMPRESSED_DATA;
    Exit;
  end;
  if Le32P(@hdr[8]) <> Crc32Buf(@hdr[0], 8) then
  begin
    Result := CLS_ERROR_BAD_COMPRESSED_DATA;
    Exit;
  end;

  total_raw := 0;
  stream_crc := 0;

  while True do
  begin
    hr := ReadFull(cb, inst, @rh[0], REC_HDR_SIZE);
    if hr < 0 then
    begin
      Result := hr;
      Exit;
    end;
    if hr <> REC_HDR_SIZE then
    begin
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;
    if (rh[1] <> 0) or (rh[2] <> 0) or (rh[3] <> 0) then
    begin
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;

    kind := rh[0];
    raw_len := Le32P(@rh[4]);
    pay_len := Le32P(@rh[8]);
    raw_crc := Le32P(@rh[12]);
    pay_crc := Le32P(@rh[16]);

    if kind = REC_END then
    begin
      if (QWord(raw_len) or (QWord(pay_len) shl 32)) <> total_raw then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      if raw_crc <> stream_crc then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      if pay_crc <> 0 then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      extra := 0;
      r := cb(inst, CLS_PARTIAL_READ, @extra, 1);
      if r = CLS_ERROR_NOT_IMPLEMENTED then
        r := cb(inst, CLS_FULL_READ, @extra, 1);
      if r < 0 then
      begin
        Result := r;
        Exit;
      end;
      if r <> 0 then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      Result := CLS_OK;
      Exit;
    end;

    if (kind <> REC_RAW) and (kind <> REC_PPA) then
    begin
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;
    if (raw_len = 0) or (QWord(raw_len) > o.maxout) or
       (QWord(raw_len) > MAX_CHUNK_LIMIT) then
    begin
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;
    if QWord(pay_len) > o.maxout then
    begin
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;
    if kind = REC_RAW then
    begin
      if (pay_len <> raw_len) or (pay_crc <> raw_crc) then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
    end
    else
    begin
      if pay_len = 0 then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
    end;

    rc := ReadPayload(cb, inst, payload, SizeInt(pay_len));
    if rc <> CLS_OK then
    begin
      Result := rc;
      Exit;
    end;

    { Verify stored payload CRC before any decoder is entered. }
    if Crc32Buf(@payload[0], SizeInt(pay_len)) <> pay_crc then
    begin
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;

    if kind = REC_RAW then
    begin
      rc := WriteAll(cb, inst, @payload[0], SizeInt(pay_len));
      if rc <> CLS_OK then
      begin
        Result := rc;
        Exit;
      end;
      stream_crc := Crc32Update(stream_crc, @payload[0], SizeInt(pay_len));
      Inc(total_raw, QWord(raw_len));
    end
    else
    begin
      decoded := nil;
      try
        if not ppacodec.Decompress(payload, Int64(raw_len), decoded, why, 1) then
        begin
          Result := CLS_ERROR_BAD_COMPRESSED_DATA;
          Exit;
        end;
      except
        on E: EOutOfMemory do raise;
        on E: Exception do
        begin
          Result := CLS_ERROR_BAD_COMPRESSED_DATA;
          Exit;
        end;
      end;
      if Length(decoded) <> SizeInt(raw_len) then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      if Crc32Buf(@decoded[0], SizeInt(raw_len)) <> raw_crc then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      rc := WriteAll(cb, inst, @decoded[0], SizeInt(raw_len));
      if rc <> CLS_OK then
      begin
        Result := rc;
        Exit;
      end;
      stream_crc := Crc32Update(stream_crc, @decoded[0], SizeInt(raw_len));
      Inc(total_raw, QWord(raw_len));
      decoded := nil;
    end;
    payload := nil;
  end;
end;

end.
