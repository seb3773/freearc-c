{ tovyct_tvc1 - TVC1 v1 hardened stream container around tovyCT 1.2.0.

  Stream header (12 bytes): magic "TVC1", version=1, flags=0, reserved u16=0,
  hdr_crc32 (IEEE CRC-32 of bytes 0..7).

  Records (20-byte header + payload):
    kind u8 (0x00 raw, 0x01 tovyCT stream, 0xFF end), reserved[3]=0,
    raw_len u32 LE, pay_len u32 LE, raw_crc32 u32 LE, pay_crc32 u32 LE.
    REC_RAW  : raw_len == pay_len and raw_crc32 == pay_crc32.
    REC_TVCT : pay_crc32 is checked BEFORE the tovyCT decoder runs; raw_len
               and pay_len are bounded by maxout; the decoded size must equal
               raw_len, and raw_crc32 is checked when verify=1.
    REC_END  : every field zero; any trailing byte is rejected.

  Payloads are read in 256 KiB slices (tovyct_io.ReadPayload) so a forged
  length never causes a large upfront allocation. Negative callback codes,
  including CLS_ERROR_NO_MORE_DATA_REQUIRED (-9), are returned verbatim.

  The codec glue lives in tovyct_codec; this unit only frames records,
  verifies CRCs/bounds and moves bytes through the CLS callbacks. The
  process-wide guard switch is never enabled: guard state stays 0. All
  hostile-input safety comes from the bounded container checks above and
  tovyCT's own bounds. }
unit tovyct_tvc1;

{$mode objfpc}{$H+}

interface

uses
  ctypes, SysUtils, cls, tovyct_opts, tovyct_io, tovyct_codec;

function Crc32Ieee(crc: LongWord; p: Pointer; len: SizeInt): LongWord;
function Tvc1CompressStream(cb: TClsCallback; inst: Pointer; const o: TTovyctOpts): cint;
function Tvc1DecompressStream(cb: TClsCallback; inst: Pointer; const o: TTovyctOpts): cint;

implementation

const
  TVC1_VERSION = 1;
  STREAM_HDR_SIZE = 12;
  REC_HDR_SIZE = 20;
  REC_RAW  = $00;
  REC_TVCT = $01;
  REC_END  = $FF;

  CRC_TABLE: array[0..255] of LongWord = (
    $00000000, $77073096, $EE0E612C, $990951BA, $076DC419, $706AF48F, $E963A535, $9E6495A3,
    $0EDB8832, $79DCB8A4, $E0D5E91E, $97D2D988, $09B64C2B, $7EB17CBD, $E7B82D07, $90BF1D91,
    $1DB71064, $6AB020F2, $F3B97148, $84BE41DE, $1ADAD47D, $6DDDE4EB, $F4D4B551, $83D385C7,
    $136C9856, $646BA8C0, $FD62F97A, $8A65C9EC, $14015C4F, $63066CD9, $FA0F3D63, $8D080DF5,
    $3B6E20C8, $4C69105E, $D56041E4, $A2677172, $3C03E4D1, $4B04D447, $D20D85FD, $A50AB56B,
    $35B5A8FA, $42B2986C, $DBBBC9D6, $ACBCF940, $32D86CE3, $45DF5C75, $DCD60DCF, $ABD13D59,
    $26D930AC, $51DE003A, $C8D75180, $BFD06116, $21B4F4B5, $56B3C423, $CFBA9599, $B8BDA50F,
    $2802B89E, $5F058808, $C60CD9B2, $B10BE924, $2F6F7C87, $58684C11, $C1611DAB, $B6662D3D,
    $76DC4190, $01DB7106, $98D220BC, $EFD5102A, $71B18589, $06B6B51F, $9FBFE4A5, $E8B8D433,
    $7807C9A2, $0F00F934, $9609A88E, $E10E9818, $7F6A0DBB, $086D3D2D, $91646C97, $E6635C01,
    $6B6B51F4, $1C6C6162, $856530D8, $F262004E, $6C0695ED, $1B01A57B, $8208F4C1, $F50FC457,
    $65B0D9C6, $12B7E950, $8BBEB8EA, $FCB9887C, $62DD1DDF, $15DA2D49, $8CD37CF3, $FBD44C65,
    $4DB26158, $3AB551CE, $A3BC0074, $D4BB30E2, $4ADFA541, $3DD895D7, $A4D1C46D, $D3D6F4FB,
    $4369E96A, $346ED9FC, $AD678846, $DA60B8D0, $44042D73, $33031DE5, $AA0A4C5F, $DD0D7CC9,
    $5005713C, $270241AA, $BE0B1010, $C90C2086, $5768B525, $206F85B3, $B966D409, $CE61E49F,
    $5EDEF90E, $29D9C998, $B0D09822, $C7D7A8B4, $59B33D17, $2EB40D81, $B7BD5C3B, $C0BA6CAD,
    $EDB88320, $9ABFB3B6, $03B6E20C, $74B1D29A, $EAD54739, $9DD277AF, $04DB2615, $73DC1683,
    $E3630B12, $94643B84, $0D6D6A3E, $7A6A5AA8, $E40ECF0B, $9309FF9D, $0A00AE27, $7D079EB1,
    $F00F9344, $8708A3D2, $1E01F268, $6906C2FE, $F762575D, $806567CB, $196C3671, $6E6B06E7,
    $FED41B76, $89D32BE0, $10DA7A5A, $67DD4ACC, $F9B9DF6F, $8EBEEFF9, $17B7BE43, $60B08ED5,
    $D6D6A3E8, $A1D1937E, $38D8C2C4, $4FDFF252, $D1BB67F1, $A6BC5767, $3FB506DD, $48B2364B,
    $D80D2BDA, $AF0A1B4C, $36034AF6, $41047A60, $DF60EFC3, $A867DF55, $316E8EEF, $4669BE79,
    $CB61B38C, $BC66831A, $256FD2A0, $5268E236, $CC0C7795, $BB0B4703, $220216B9, $5505262F,
    $C5BA3BBE, $B2BD0B28, $2BB45A92, $5CB36A04, $C2D7FFA7, $B5D0CF31, $2CD99E8B, $5BDEAE1D,
    $9B64C2B0, $EC63F226, $756AA39C, $026D930A, $9C0906A9, $EB0E363F, $72076785, $05005713,
    $95BF4A82, $E2B87A14, $7BB12BAE, $0CB61B38, $92D28E9B, $E5D5BE0D, $7CDCEFB7, $0BDBDF21,
    $86D3D2D4, $F1D4E242, $68DDB3F8, $1FDA836E, $81BE16CD, $F6B9265B, $6FB077E1, $18B74777,
    $88085AE6, $FF0F6A70, $66063BCA, $11010B5C, $8F659EFF, $F862AE69, $616BFFD3, $166CCF45,
    $A00AE278, $D70DD2EE, $4E048354, $3903B3C2, $A7672661, $D06016F7, $4969474D, $3E6E77DB,
    $AED16A4A, $D9D65ADC, $40DF0B66, $37D83BF0, $A9BCAE53, $DEBB9EC5, $47B2CF7F, $30B5FFE9,
    $BDBDF21C, $CABAC28A, $53B39330, $24B4A3A6, $BAD03605, $CDD70693, $54DE5729, $23D967BF,
    $B3667A2E, $C4614AB8, $5D681B02, $2A6F2B94, $B40BBE37, $C30C8EA1, $5A05DF1B, $2D02EF8D);

function Crc32Ieee(crc: LongWord; p: Pointer; len: SizeInt): LongWord;
var
  c: LongWord;
  b: PByte;
  i: SizeInt;
begin
  c := not crc;
  b := PByte(p);
  i := 0;
  while i < len do
  begin
    c := CRC_TABLE[(c xor b[i]) and $FF] xor (c shr 8);
    Inc(i);
  end;
  Result := not c;
end;

procedure PutU32(p: PByte; v: LongWord); inline;
begin
  p[0] := Byte(v);
  p[1] := Byte(v shr 8);
  p[2] := Byte(v shr 16);
  p[3] := Byte(v shr 24);
end;

function GetU32(p: PByte): LongWord; inline;
begin
  Result := LongWord(p[0]) or (LongWord(p[1]) shl 8) or
            (LongWord(p[2]) shl 16) or (LongWord(p[3]) shl 24);
end;

procedure BuildRec(var r: array of Byte; kind: Byte;
  raw_len, pay_len, raw_crc, pay_crc: LongWord);
begin
  FillChar(r[0], REC_HDR_SIZE, 0);
  r[0] := kind;
  PutU32(@r[4], raw_len);
  PutU32(@r[8], pay_len);
  PutU32(@r[12], raw_crc);
  PutU32(@r[16], pay_crc);
end;

function EmitRecord(cb: TClsCallback; inst: Pointer; kind: Byte;
  raw_len, pay_len, raw_crc, pay_crc: LongWord; payload: Pointer): cint;
var
  rh: array[0..REC_HDR_SIZE - 1] of Byte;
begin
  BuildRec(rh, kind, raw_len, pay_len, raw_crc, pay_crc);
  Result := WriteAll(cb, inst, @rh[0], REC_HDR_SIZE);
  if Result <> CLS_OK then Exit;
  if pay_len > 0 then
    Result := WriteAll(cb, inst, payload, SizeInt(pay_len));
end;

{ ---------------- TVC1 compression ---------------- }

function Tvc1CompressStream(cb: TClsCallback; inst: Pointer; const o: TTovyctOpts): cint;
var
  hdr: array[0..STREAM_HDR_SIZE - 1] of Byte;
  chunk, pay: TBytes;
  rlen, plen: SizeInt;
  raw_crc, pay_crc: LongWord;
  rc: cint;
begin
  FillChar(hdr[0], STREAM_HDR_SIZE, 0);
  hdr[0] := Ord('T');
  hdr[1] := Ord('V');
  hdr[2] := Ord('C');
  hdr[3] := Ord('1');
  hdr[4] := TVC1_VERSION;
  hdr[5] := 0;                        { flags }
  hdr[6] := 0;                        { reserved u16 LE }
  hdr[7] := 0;
  PutU32(@hdr[8], Crc32Ieee(0, @hdr[0], 8));
  rc := WriteAll(cb, inst, @hdr[0], STREAM_HDR_SIZE);
  if rc <> CLS_OK then
  begin
    Result := rc;
    Exit;
  end;

  while True do
  begin
    { Partial reads: a chunk ends at EOF or at block_size. }
    rc := ReadChunk(cb, inst, chunk, SizeInt(o.block_size));
    if rc <> CLS_OK then
    begin
      Result := rc;
      Exit;
    end;
    rlen := Length(chunk);
    if rlen = 0 then Break;

    raw_crc := Crc32Ieee(0, @chunk[0], rlen);
    if TvctCompressChunk(chunk, rlen, o, pay) then
    begin
      plen := Length(pay);
      pay_crc := Crc32Ieee(0, @pay[0], plen);
      rc := EmitRecord(cb, inst, REC_TVCT, LongWord(rlen), LongWord(plen),
                       raw_crc, pay_crc, @pay[0]);
    end
    else
      rc := EmitRecord(cb, inst, REC_RAW, LongWord(rlen), LongWord(rlen),
                       raw_crc, raw_crc, @chunk[0]);
    chunk := nil;
    pay := nil;
    if rc <> CLS_OK then
    begin
      Result := rc;
      Exit;
    end;
  end;

  Result := EmitRecord(cb, inst, REC_END, 0, 0, 0, 0, nil);
end;

{ ---------------- TVC1 decompression ---------------- }

function Tvc1DecompressStream(cb: TClsCallback; inst: Pointer; const o: TTovyctOpts): cint;
var
  hdr: array[0..STREAM_HDR_SIZE - 1] of Byte;
  rh: array[0..REC_HDR_SIZE - 1] of Byte;
  payload, decoded: TBytes;
  hr, r, rc: cint;
  kind, extra: Byte;
  raw_len, pay_len, raw_crc, pay_crc: LongWord;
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
  if (hdr[0] <> Ord('T')) or (hdr[1] <> Ord('V')) or
     (hdr[2] <> Ord('C')) or (hdr[3] <> Ord('1')) or
     (hdr[4] <> TVC1_VERSION) or (hdr[5] <> 0) or
     (hdr[6] <> 0) or (hdr[7] <> 0) then
  begin
    Result := CLS_ERROR_BAD_COMPRESSED_DATA;
    Exit;
  end;
  if GetU32(@hdr[8]) <> Crc32Ieee(0, @hdr[0], 8) then
  begin
    Result := CLS_ERROR_BAD_COMPRESSED_DATA;
    Exit;
  end;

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
    raw_len := GetU32(@rh[4]);
    pay_len := GetU32(@rh[8]);
    raw_crc := GetU32(@rh[12]);
    pay_crc := GetU32(@rh[16]);

    if kind = REC_END then
    begin
      if (raw_len <> 0) or (pay_len <> 0) or (raw_crc <> 0) or (pay_crc <> 0) then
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

    if (kind <> REC_RAW) and (kind <> REC_TVCT) then
    begin
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;
    { Anti-bomb: reject forged or oversized lengths before reading anything.
      This also catches 0xFFFFFFFF without allocating. }
    if (QWord(raw_len) > o.maxout) or (QWord(pay_len) > o.maxout) then
    begin
      Result := CLS_ERROR_BAD_COMPRESSED_DATA;
      Exit;
    end;

    if kind = REC_RAW then
    begin
      if (raw_len <> pay_len) or (raw_crc <> pay_crc) then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      rc := ReadPayload(cb, inst, payload, SizeInt(pay_len));
      if rc <> CLS_OK then
      begin
        Result := rc;
        Exit;
      end;
      if raw_len > 0 then
      begin
        if o.verify and (Crc32Ieee(0, @payload[0], SizeInt(raw_len)) <> raw_crc) then
        begin
          Result := CLS_ERROR_BAD_COMPRESSED_DATA;
          Exit;
        end;
        rc := WriteAll(cb, inst, @payload[0], SizeInt(raw_len));
        if rc <> CLS_OK then
        begin
          Result := rc;
          Exit;
        end;
      end
      else if o.verify and (raw_crc <> 0) then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
    end
    else
    begin
      if (raw_len = 0) or (pay_len = 0) then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      rc := ReadPayload(cb, inst, payload, SizeInt(pay_len));
      if rc <> CLS_OK then
      begin
        Result := rc;
        Exit;
      end;
      { Stored payload CRC is verified before the tovyCT decoder is entered. }
      if Crc32Ieee(0, @payload[0], SizeInt(pay_len)) <> pay_crc then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;

      if not TvctDecompressChunk(payload, SizeInt(raw_len), o, decoded) then
      begin
        Result := CLS_ERROR_BAD_COMPRESSED_DATA;
        Exit;
      end;
      if o.verify and (Crc32Ieee(0, @decoded[0], SizeInt(raw_len)) <> raw_crc) then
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
      decoded := nil;
    end;
    payload := nil;
  end;
end;

end.
