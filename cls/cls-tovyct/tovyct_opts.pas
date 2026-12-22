{ tovyct_opts - strict -mtovyct:... option parsing and canonical parameter string.

  Owns TTovyctOpts, bounds/defaults, case-insensitive :key=value parsing and
  CLS_SET_PARAMSTR canonicalization. No I/O and no container logic. }
unit tovyct_opts;

{$mode objfpc}{$H+}

interface

uses
  ctypes, SysUtils, cls;

const
  MAX_CINT   = 2147483647;            { High(cint) }

  MIN_BLOCK  = 64 * 1024;             { 64k }
  MAX_BLOCK  = 256 * 1024 * 1024;     { 256m }
  DEF_BLOCK  = 16 * 1024 * 1024;      { 16m }

  MIN_MAXOUT = 1 * 1024 * 1024;       { 1m }
  MAX_MAXOUT = 512 * 1024 * 1024;     { 512m }
  DEF_MAXOUT = 256 * 1024 * 1024;     { 256m }

  MIN_BLOG   = 16;
  MAX_BLOG   = 27;                    { tovyCT's frozen format tops out at 26 }
  DEF_BLOG   = 23;                    { 8 MiB }

  MIN_CODER  = 1;
  MAX_CODER  = 3;
  DEF_CODER  = 1;

  MIN_TEXT   = 0;
  MAX_TEXT   = 2;
  DEF_TEXT   = 1;

  MIN_SEG    = 1;
  MAX_SEG    = 8;
  DEF_SEG    = 1;

  MIN_THREADS = 1;
  MAX_THREADS = 8;
  DEF_THREADS = 1;

type
  TTovyctOpts = record
    block_size: QWord;
    maxout: QWord;
    blog: Integer;
    coder: Integer;
    text: Integer;
    no_samples: Boolean;
    segments: Integer;
    digest: Boolean;
    threads: Integer;
    verify: Boolean;
  end;

procedure InitDefaults(out o: TTovyctOpts);
function ParseParams(const params: AnsiString; out o: TTovyctOpts): cint;
function CanonicalParams(const o: TTovyctOpts): AnsiString;
function EffectiveBlockLog(const o: TTovyctOpts): Integer;

{ Option-derived CLS_PREPARE_METHOD values, owned here with the option bounds
  so block/codec semantics live in one unit. All results fit in cint. }
function ClampCInt(v: QWord): cint;
function CompressMemoryEstimate(const o: TTovyctOpts): cint;
function DecompressMemoryEstimate(const o: TTovyctOpts): cint;

implementation

procedure InitDefaults(out o: TTovyctOpts);
begin
  o.block_size := DEF_BLOCK;
  o.maxout := DEF_MAXOUT;
  o.blog := DEF_BLOG;
  o.coder := DEF_CODER;
  o.text := DEF_TEXT;
  o.no_samples := False;
  o.segments := DEF_SEG;
  o.digest := False;
  o.threads := DEF_THREADS;
  o.verify := True;
end;

{ tovyCT 1.2.0 accepts block logs 16..26 (the frozen stream format); blog=27
  is accepted here and uses the largest supported block (26). }
function EffectiveBlockLog(const o: TTovyctOpts): Integer;
begin
  if o.blog > 26 then
    Result := 26
  else
    Result := o.blog;
end;

function ClampCInt(v: QWord): cint;
begin
  if v > QWord(MAX_CINT) then
    Result := MAX_CINT
  else
    Result := cint(v);
end;

function CompressMemoryEstimate(const o: TTovyctOpts): cint;
var
  blockBytes, mem: QWord;
begin
  blockBytes := QWord(1) shl EffectiveBlockLog(o);
  { tovyCT keeps per-worker input/scratch buffers plus the LF/SA tables
    (about 4 bytes per block byte) and the text/QLFC scratch. }
  mem := blockBytes * 12 * QWord(o.threads) + o.block_size * 2 + QWord(32) * 1024 * 1024;
  Result := ClampCInt(mem);
end;

function DecompressMemoryEstimate(const o: TTovyctOpts): cint;
var
  blockBytes, mem: QWord;
begin
  blockBytes := QWord(1) shl EffectiveBlockLog(o);
  { Per worker: output block, payload copy, BWT table (4 bytes/byte) and
    inverse-BWT scratch, plus outer chunk/payload buffers. }
  mem := blockBytes * 9 * QWord(o.threads) + o.block_size * 2 + QWord(16) * 1024 * 1024;
  Result := ClampCInt(mem);
end;

function LowerAscii(const s: AnsiString): AnsiString;
var
  i: SizeInt;
begin
  Result := s;
  for i := 1 to Length(Result) do
    if (Result[i] >= 'A') and (Result[i] <= 'Z') then
      Result[i] := AnsiChar(Ord(Result[i]) + 32);
end;

function ParseSize(const s: AnsiString; lo, hi: QWord; out val: QWord): Boolean;
var
  i, n: SizeInt;
  c: AnsiChar;
  v, mult, d: QWord;
begin
  Result := False;
  val := 0;
  n := Length(s);
  if n = 0 then Exit;
  i := 1;
  v := 0;
  while (i <= n) and (s[i] >= '0') and (s[i] <= '9') do
  begin
    d := QWord(Ord(s[i]) - Ord('0'));
    if v > (High(QWord) - d) div 10 then Exit;
    v := v * 10 + d;
    Inc(i);
  end;
  if i = 1 then Exit;               { no digit at all }

  mult := 1;
  if i <= n then
  begin
    c := s[i];
    if (c = 'k') or (c = 'K') then mult := 1024
    else if (c = 'm') or (c = 'M') then mult := 1024 * 1024
    else if (c = 'g') or (c = 'G') then mult := 1024 * 1024 * 1024
    else Exit;                      { unknown suffix }
    Inc(i);
    if i <= n then Exit;            { trailing characters }
  end;

  if v > High(QWord) div mult then Exit;
  v := v * mult;
  if (v < lo) or (v > hi) then Exit;
  val := v;
  Result := True;
end;

{ Unsigned decimal integer with no sign, no space and no suffix. }
function ParseIntRange(const s: AnsiString; lo, hi: Integer; out val: Integer): Boolean;
var
  i: SizeInt;
  v: QWord;
begin
  Result := False;
  val := 0;
  if Length(s) = 0 then Exit;
  v := 0;
  for i := 1 to Length(s) do
  begin
    if (s[i] < '0') or (s[i] > '9') then Exit;
    v := v * 10 + QWord(Ord(s[i]) - Ord('0'));
    if v > 1000000 then Exit;       { far above any bound }
  end;
  if (v < QWord(lo)) or (v > QWord(hi)) then Exit;
  val := Integer(v);
  Result := True;
end;

function ParseParams(const params: AnsiString; out o: TTovyctOpts): cint;
const
  EInvalid = CLS_ERROR_INVALID_COMPRESSOR;
var
  p, len, segStart, segEnd, eqPos: SizeInt;
  token, key, val, rest: AnsiString;
  q: QWord;
  iv: Integer;
  bv: Boolean;
begin
  InitDefaults(o);
  len := Length(params);
  if len = 0 then Exit(CLS_OK);
  if params[1] = ':' then Exit(EInvalid);

  p := 1;
  while True do
  begin
    if p > len then Exit(EInvalid);              { trailing ':' }
    segStart := p;
    while (p <= len) and (params[p] <> ':') do Inc(p);
    segEnd := p - 1;
    if segEnd < segStart then Exit(EInvalid);    { empty segment ('::') }
    token := Copy(params, segStart, segEnd - segStart + 1);

    eqPos := Pos('=', token);
    if (eqPos <= 1) or (eqPos = Length(token)) then
      Exit(EInvalid);                            { missing '=' or empty key/value }
    rest := Copy(token, eqPos + 1, Length(token) - eqPos);
    if Pos('=', rest) > 0 then Exit(EInvalid);   { more than one '=' }
    key := LowerAscii(Copy(token, 1, eqPos - 1));
    val := rest;

    if key = 'b' then
    begin
      if not ParseSize(val, MIN_BLOCK, MAX_BLOCK, q) then Exit(EInvalid);
      o.block_size := q;
    end
    else if key = 'maxout' then
    begin
      if not ParseSize(val, MIN_MAXOUT, MAX_MAXOUT, q) then Exit(EInvalid);
      o.maxout := q;
    end
    else if key = 'blog' then
    begin
      if not ParseIntRange(val, MIN_BLOG, MAX_BLOG, iv) then Exit(EInvalid);
      o.blog := iv;
    end
    else if (key = 'c') or (key = 'coder') then
    begin
      if not ParseIntRange(val, MIN_CODER, MAX_CODER, iv) then Exit(EInvalid);
      o.coder := iv;
    end
    else if key = 'text' then
    begin
      if not ParseIntRange(val, MIN_TEXT, MAX_TEXT, iv) then Exit(EInvalid);
      o.text := iv;
    end
    else if key = 'seg' then
    begin
      if not ParseIntRange(val, MIN_SEG, MAX_SEG, iv) then Exit(EInvalid);
      o.segments := iv;
    end
    else if key = 't' then
    begin
      if not ParseIntRange(val, MIN_THREADS, MAX_THREADS, iv) then Exit(EInvalid);
      o.threads := iv;
    end
    else if (key = 'nosamp') or (key = 'digest') or (key = 'verify') then
    begin
      if val = '1' then bv := True
      else if val = '0' then bv := False
      else Exit(EInvalid);
      if key = 'nosamp' then o.no_samples := bv
      else if key = 'digest' then o.digest := bv
      else o.verify := bv;
    end
    else if key = 'preset' then
    begin
      val := LowerAscii(val);
      if val = 'fast' then o.coder := 3
      else if val = 'compact' then o.coder := 1
      else if val = 'max' then
      begin
        o.coder := 2;
        o.text := 2;
      end
      else Exit(EInvalid);
    end
    else Exit(EInvalid);                         { unknown key }

    if p > len then Break;
    Inc(p);                                       { skip ':' }
  end;

  { A chunk must fit under the decode anti-bomb cap. }
  if o.block_size > o.maxout then Exit(EInvalid);
  Result := CLS_OK;
end;

function FormatSize(v: QWord): AnsiString;
begin
  if (v mod (1024 * 1024 * 1024)) = 0 then
    Result := IntToStr(Int64(v div (1024 * 1024 * 1024))) + 'g'
  else if (v mod (1024 * 1024)) = 0 then
    Result := IntToStr(Int64(v div (1024 * 1024))) + 'm'
  else if (v mod 1024) = 0 then
    Result := IntToStr(Int64(v div 1024)) + 'k'
  else
    Result := IntToStr(Int64(v));
end;

function FlagChar(b: Boolean): AnsiString;
begin
  if b then Result := '1' else Result := '0';
end;

function CanonicalParams(const o: TTovyctOpts): AnsiString;
begin
  Result := 'c=' + IntToStr(o.coder) +
            ':b=' + FormatSize(o.block_size) +
            ':maxout=' + FormatSize(o.maxout) +
            ':blog=' + IntToStr(o.blog) +
            ':text=' + IntToStr(o.text) +
            ':nosamp=' + FlagChar(o.no_samples) +
            ':seg=' + IntToStr(o.segments) +
            ':digest=' + FlagChar(o.digest) +
            ':t=' + IntToStr(o.threads) +
            ':verify=' + FlagChar(o.verify);
end;

end.
