{ tovyct_codec - tovyCT 1.2.0 codec glue for cls-tovyct.

  Owns the in-memory TStream adapter, the mapping from TTovyctOpts to
  TCodecOptions, one-chunk compression (with automatic RAW fallback when the
  tovyCT stream is not strictly smaller) and one-chunk decompression (declared
  stream size checked before allocating the output buffer, exact decoded size
  checked afterwards). No TVC1 framing, no CLS callbacks and no CRC logic. }
unit tovyct_codec;

{$mode objfpc}{$H+}

interface

uses
  SysUtils, Classes, tvct.codec, tovyct_opts;

{ Compress one raw chunk with tovyCT. Returns True only when the tovyCT
  stream is strictly smaller than the raw chunk. A codec exception other
  than EOutOfMemory is treated as "no take" and the caller stores REC_RAW. }
function TvctCompressChunk(const src: TBytes; n: SizeInt; const o: TTovyctOpts;
  out pay: TBytes): Boolean;

{ Decode one tovyCT payload whose container raw length is rawLen. The
  stream's own declared size must equal rawLen before the output buffer is
  allocated; the decoded size must be exactly rawLen. Returns False on any
  codec error (EOutOfMemory is re-raised). }
function TvctDecompressChunk(const payload: TBytes; rawLen: SizeInt;
  const o: TTovyctOpts; out decoded: TBytes): Boolean;

implementation

{ Buffer-backed TStream, as in upstream tvct.api.lpr: the codec reads and
  writes the caller's memory in place, no extra copy of the payload. }
type
  TBufferStream = class(TStream)
  private
    FBuf: PByte;
    FCap, FLen, FPos: SizeInt;
    FReadOnly: Boolean;
  public
    constructor Create(ABuf: PByte; ACap: SizeInt; AReadOnly: Boolean; ALen: SizeInt);
    function Read(var Buffer; Count: LongInt): LongInt; override;
    function Write(const Buffer; Count: LongInt): LongInt; override;
    function Seek(const Offset: Int64; Origin: TSeekOrigin): Int64; override;
    function GetSize: Int64; override;
    property Len: SizeInt read FLen;
  end;

constructor TBufferStream.Create(ABuf: PByte; ACap: SizeInt; AReadOnly: Boolean;
  ALen: SizeInt);
begin
  inherited Create;
  FBuf := ABuf;
  FCap := ACap;
  FReadOnly := AReadOnly;
  FPos := 0;
  if AReadOnly then
    FLen := ALen
  else
    FLen := 0;
end;

function TBufferStream.Read(var Buffer; Count: LongInt): LongInt;
var
  N: SizeInt;
begin
  N := FLen - FPos;
  if Count < N then
    N := Count;
  if N <= 0 then
    Exit(0);
  Move(FBuf[FPos], Buffer, N);
  Inc(FPos, N);
  Result := N;
end;

function TBufferStream.Write(const Buffer; Count: LongInt): LongInt;
begin
  if FReadOnly then
    Exit(0);
  if FPos + Count > FCap then
    Exit(0);
  Move(Buffer, FBuf[FPos], Count);
  Inc(FPos, Count);
  if FPos > FLen then
    FLen := FPos;
  Result := Count;
end;

function TBufferStream.Seek(const Offset: Int64; Origin: TSeekOrigin): Int64;
var
  NewPos: Int64;
begin
  case Origin of
    soBeginning: NewPos := Offset;
    soCurrent: NewPos := FPos + Offset;
    soEnd: NewPos := FLen + Offset;
  else
    NewPos := FPos;
  end;
  if NewPos < 0 then
    NewPos := 0;
  FPos := SizeInt(NewPos);
  Result := FPos;
end;

function TBufferStream.GetSize: Int64;
begin
  Result := FLen;
end;

function BuildCodecOptions(const o: TTovyctOpts): TCodecOptions;
begin
  Result := DefaultOptions;
  Result.BlockLog := EffectiveBlockLog(o);
  Result.Coder := o.coder;
  Result.UseSamples := not o.no_samples;
  Result.Text := o.text;
  Result.Digest := o.digest;
  Result.Segments := o.segments;
end;

function TvctCompressChunk(const src: TBytes; n: SizeInt; const o: TTovyctOpts;
  out pay: TBytes): Boolean;
var
  cap, plen: SizeInt;
  inS, outS: TBufferStream;
  st: TCodecStats;
  opts: TCodecOptions;
begin
  Result := False;
  pay := nil;
  cap := n + (n div 32) + 65536;      { tvct_compress_bound }
  SetLength(pay, cap);
  opts := BuildCodecOptions(o);
  inS := TBufferStream.Create(@src[0], n, True, n);
  outS := TBufferStream.Create(@pay[0], cap, False, 0);
  try
    try
      if CompressStream(inS, outS, opts, o.threads, st) then
      begin
        plen := outS.Len;
        if (plen > 0) and (plen < n) then
        begin
          SetLength(pay, plen);
          Result := True;
        end;
      end;
    except
      on E: EOutOfMemory do raise;
      on E: Exception do Result := False;
    end;
  finally
    inS.Free;
    outS.Free;
  end;
  if not Result then pay := nil;
end;

function TvctDecompressChunk(const payload: TBytes; rawLen: SizeInt;
  const o: TTovyctOpts; out decoded: TBytes): Boolean;
var
  inS, outS: TBufferStream;
  st: TCodecStats;
  decl: Int64;
  plen: SizeInt;
begin
  Result := False;
  decoded := nil;
  plen := Length(payload);
  if (rawLen <= 0) or (plen = 0) then Exit;

  { The stream's own declared size must match raw_len, so a forged raw_len
    cannot make us allocate before the codec sees the stream. }
  decl := -1;
  inS := TBufferStream.Create(@payload[0], plen, True, plen);
  try
    try
      decl := StreamDataSize(inS);
    except
      on E: EOutOfMemory do raise;
      on E: Exception do decl := -1;
    end;
  finally
    inS.Free;
  end;
  if decl <> Int64(rawLen) then Exit;

  SetLength(decoded, rawLen);
  inS := TBufferStream.Create(@payload[0], plen, True, plen);
  outS := TBufferStream.Create(@decoded[0], rawLen, False, 0);
  try
    try
      Result := DecompressStream(inS, outS, o.threads, st) and
                (outS.Len = rawLen);
    except
      on E: EOutOfMemory do raise;
      on E: Exception do Result := False;
    end;
  finally
    inS.Free;
    outS.Free;
  end;
  if not Result then decoded := nil;
end;

end.
