{ A whole file to a .pja and back: the codec (pjacodec) inside the format
  (pjaformat), in the order doc/FORMAT.md gives.

  Pack: compress (which verifies its own stream), hash the original, write;
  a stream no smaller than the original is not worth it, and the original
  is stored instead (pjaformat.FLAG_STORED).
  Unpack: open the format, refuse a declared size above the caller's cap,
  decode with that size as the decoder's cap, check the length and the hash.
  What comes out of Unpack with ukOk is the original, byte for byte. }
unit pjapack;

{$I pja.inc}
{$ifopt R-}{$fatal pjapack: range checks ($R+) are mandatory}{$endif}
{$ifopt Q-}{$fatal pjapack: overflow checks ($Q+) are mandatory}{$endif}

interface

uses SysUtils, pjablake3, pjaformat, pjacodec;

type
  TPackError = (
    ukOk,
    { the .pja is malformed (detail in fmt) }
    ukFormat,
    { the codec refused the input, or the stream (detail in codec) }
    ukCodec,
    { the declared size is above the caller's cap }
    ukTooLarge,
    { decoded, but not to the declared length or hash: damaged }
    ukSizeMismatch, ukHashMismatch);

  TPackResult = record
    err: TPackError;
    fmt: TPjaResult;
    codec: TCodecResult;
    { Unpack: the original's extension the .pja keeps, without the dot; ''
      when it has none (a version 3 .pja, or one that was not kept) }
    ext: string;
    function Ok: Boolean;
    { "Format(RatioExceeded)", "Codec(Jpeg(Unsupported(F7)@6))", "HashMismatch" }
    function Text: string;
  end;

{ The original file (JPEG or JPEG-LS) -> .pja. fast: the codec's fast model
  (pjacodec.Compress). verify: decompress the stream and compare it with
  the original before writing (the default); without it, a codec bug would
  only show when extracting, where the hash catches it. The JPEG's own round
  trip (pjajpeg.VerifyRoundTrip) runs either way. ext: the original's
  extension without the dot, kept for the extracted name when the format
  allows it (pjaformat.ValidExtension); any other is left out. v7: a JPEG's
  coefficients with stream version 7's model (pjacodec.Compress), which
  needs pjav7 in the program. }
function Pack(const original: TBytes; out pja: TBytes; threads: Integer = 1; fast: Boolean = False;
              verify: Boolean = True; const ext: string = ''; v7: Boolean = False): TPackResult;

{ .pja -> the original. maxOutput: the largest original accepted. With
  ukHashMismatch or ukSizeMismatch, `original` holds what was decoded and
  `expected` the hash it should have had, for a caller that keeps damaged
  output under another name; with any other error it is empty. salvage
  (x --keep-corrupt): the size the descriptor declares may be what is
  damaged, so a stream that runs past it is decoded again, up to
  maxOutput, and is a SizeMismatch; without it, a codec error. }
function Unpack(const pja: TBytes; maxOutput: QWord; out original: TBytes; out expected: THash16;
                threads: Integer = 1; salvage: Boolean = False): TPackResult;

implementation

uses pjastage;

const
  ERROR_NAMES: array[TPackError] of string = ('Ok', 'Format', 'Codec', 'TooLarge', 'SizeMismatch', 'HashMismatch');

function TPackResult.Ok: Boolean;
begin Result := err = ukOk; end;

function TPackResult.Text: string;
begin
  Result := ERROR_NAMES[err];
  case err of
    ukFormat: Result := Result + '(' + fmt.Text + ')';
    ukCodec: Result := Result + '(' + codec.Text + ')';
  end;
end;

function PackFail(e: TPackError): TPackResult;
begin
  Result := Default(TPackResult);
  Result.err := e;
end;

function Pack(const original: TBytes; out pja: TBytes; threads: Integer; fast: Boolean;
              verify: Boolean; const ext: string; v7: Boolean): TPackResult;
var stream: TBytes; e: string;
begin
  e := ext;
  if not ValidExtension(e) then e := '';
  pja := nil;
  Result := PackFail(ukOk);
  Result.codec := Compress(original, stream, verify, threads, fast, True, v7);
  if not Result.codec.Ok then begin Result.err := ukCodec; Exit; end;
  StageEnter(stHash);
  if Length(stream) >= Length(original) then
    Result.fmt := WritePja(original, Blake3_128(original), Length(original), pja, True, e)
  else
    Result.fmt := WritePja(stream, Blake3_128(original), Length(original), pja, False, e);
  if not Result.fmt.Ok then begin pja := nil; Result.err := ukFormat; end;
end;

function Unpack(const pja: TBytes; maxOutput: QWord; out original: TBytes; out expected: THash16;
                threads: Integer; salvage: Boolean): TPackResult;
var p: TPja; actual: THash16; cap: QWord; again: TCodecResult; at: SizeInt;
begin
  original := nil;
  FillChar(expected, SizeOf(expected), 0);
  Result := PackFail(ukOk);
  { the payload read in place, not copied (pja's tail) }
  Result.fmt := OpenAt(pja, p, at);
  if not Result.fmt.Ok then begin Result.err := ukFormat; Exit; end;
  expected := p.hash;
  Result.ext := p.ext;
  if p.orig_size > maxOutput then Exit(PackFail(ukTooLarge));
  { the raw part of the stream can never be longer than the whole file }
  cap := p.orig_size;
  if cap > QWord(High(SizeInt)) then cap := QWord(High(SizeInt));
  StageEnter(stDecode);
  if p.stored then original := Copy(pja, at, Length(pja) - at)
  else begin
    Result.codec := DecompressPayload(pja, at, original, SizeInt(cap), threads, SizeInt(cap));
    { longer than it declares: a damaged orig_size, or a damaged stream.
      Decoded again up to the caller's cap, it is a SizeMismatch with what
      it gives; the first answer stands if that fails too }
    if salvage and (Result.codec.err = ceTooLarge) and (p.orig_size < maxOutput) then begin
      cap := maxOutput;
      if cap > QWord(High(SizeInt)) then cap := QWord(High(SizeInt));
      again := DecompressPayload(pja, at, original, SizeInt(cap), threads, 0);
      if again.Ok then Result.codec := again;
    end;
    if not Result.codec.Ok then begin original := nil; Result.err := ukCodec; Exit; end;
  end;
  if QWord(Length(original)) <> p.orig_size then begin
    { the codec's cap is on the raw part only: the caller's is on the whole }
    if QWord(Length(original)) > maxOutput then begin original := nil; Exit(PackFail(ukTooLarge)); end;
    Result.err := ukSizeMismatch;
    Exit;
  end;
  StageEnter(stHash);
  actual := Blake3_128(original);
  if not CompareMem(@actual[0], @expected[0], SizeOf(THash16)) then Result.err := ukHashMismatch;
end;

end.
