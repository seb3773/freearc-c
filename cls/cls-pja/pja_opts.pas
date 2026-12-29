{ pja_opts - strict -mpja:... option parsing and canonical parameter string.

  Owns TPJAOpts, bounds/defaults, case-insensitive :key=value parsing and
  CLS_SET_PARAMSTR canonicalization. No I/O and no format logic. }
unit pja_opts;

{$mode objfpc}{$H+}

interface

uses
  ctypes, SysUtils, cls;

const
  MIN_BLOCK = 64 * 1024;             { 64k }
  MAX_BLOCK = 256 * 1024 * 1024;     { 256m }
  DEF_BLOCK = 16 * 1024 * 1024;      { 16m }

  MIN_MAXOUT = 1 * 1024 * 1024;      { 1m }
  MAX_MAXOUT = 1024 * 1024 * 1024;   { 1g }
  DEF_MAXOUT = 256 * 1024 * 1024;    { 256m }

  MIN_THREADS = 1;
  MAX_THREADS = 64;
  DEF_THREADS = 1;

type
  TPJAOpts = record
    block_size: QWord;
    maxout: QWord;
    threads: Integer;
    v7, fast, use_jpg, use_j2k, verify: Boolean;
  end;

procedure InitDefaults(out o: TPJAOpts);
function ParseParams(const params: AnsiString; out o: TPJAOpts): cint;
function CanonicalParams(const o: TPJAOpts): AnsiString;

implementation

procedure InitDefaults(out o: TPJAOpts);
begin
  o.block_size := DEF_BLOCK;
  o.maxout := DEF_MAXOUT;
  o.threads := DEF_THREADS;
  o.v7 := True;
  o.fast := False;
  o.use_jpg := True;
  o.use_j2k := True;
  o.verify := True;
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

function ParseUInt(const s: AnsiString; lo, hi: QWord; out val: QWord): Boolean;
var
  i, n: SizeInt;
  d, v: QWord;
begin
  Result := False;
  val := 0;
  n := Length(s);
  if n = 0 then Exit;
  v := 0;
  for i := 1 to n do
  begin
    if (s[i] < '0') or (s[i] > '9') then Exit;
    d := QWord(Ord(s[i]) - Ord('0'));
    if v > (High(QWord) - d) div 10 then Exit;
    v := v * 10 + d;
  end;
  if (v < lo) or (v > hi) then Exit;
  val := v;
  Result := True;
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
  if i = 1 then Exit;

  mult := 1;
  if i <= n then
  begin
    c := s[i];
    if (c = 'k') or (c = 'K') then mult := 1024
    else if (c = 'm') or (c = 'M') then mult := 1024 * 1024
    else if (c = 'g') or (c = 'G') then mult := 1024 * 1024 * 1024
    else Exit;
    Inc(i);
    if i <= n then Exit;
  end;

  if v > High(QWord) div mult then Exit;
  v := v * mult;
  if (v < lo) or (v > hi) then Exit;
  val := v;
  Result := True;
end;

function ParseParams(const params: AnsiString; out o: TPJAOpts): cint;
var
  p, len, segStart, segEnd, eqPos: SizeInt;
  token, key, val, rest: AnsiString;
  q: QWord;
  bv: Boolean;
begin
  InitDefaults(o);
  len := Length(params);
  if len = 0 then
  begin
    Result := CLS_OK;
    Exit;
  end;
  if params[1] = ':' then
  begin
    Result := CLS_ERROR_INVALID_COMPRESSOR;
    Exit;
  end;

  p := 1;
  while True do
  begin
    if p > len then
    begin
      Result := CLS_ERROR_INVALID_COMPRESSOR;
      Exit;
    end;
    segStart := p;
    while (p <= len) and (params[p] <> ':') do Inc(p);
    segEnd := p - 1;
    if segEnd < segStart then
    begin
      Result := CLS_ERROR_INVALID_COMPRESSOR;
      Exit;
    end;
    token := Copy(params, segStart, segEnd - segStart + 1);

    eqPos := Pos('=', token);
    if (eqPos <= 1) or (eqPos = Length(token)) then
    begin
      Result := CLS_ERROR_INVALID_COMPRESSOR;
      Exit;
    end;
    rest := Copy(token, eqPos + 1, Length(token) - eqPos);
    if Pos('=', rest) > 0 then
    begin
      Result := CLS_ERROR_INVALID_COMPRESSOR;
      Exit;
    end;
    key := LowerAscii(Copy(token, 1, eqPos - 1));
    val := rest;

    if key = 'b' then
    begin
      if not ParseSize(val, MIN_BLOCK, MAX_BLOCK, q) then
      begin
        Result := CLS_ERROR_INVALID_COMPRESSOR;
        Exit;
      end;
      o.block_size := q;
    end
    else if key = 'maxout' then
    begin
      if not ParseSize(val, MIN_MAXOUT, MAX_MAXOUT, q) then
      begin
        Result := CLS_ERROR_INVALID_COMPRESSOR;
        Exit;
      end;
      o.maxout := q;
    end
    else if key = 't' then
    begin
      if not ParseUInt(val, MIN_THREADS, MAX_THREADS, q) then
      begin
        Result := CLS_ERROR_INVALID_COMPRESSOR;
        Exit;
      end;
      o.threads := Integer(q);
    end
    else if (key = 'v7') or (key = 'fast') or (key = 'jpg') or
            (key = 'j2k') or (key = 'verify') then
    begin
      if val = '1' then bv := True
      else if val = '0' then bv := False
      else
      begin
        Result := CLS_ERROR_INVALID_COMPRESSOR;
        Exit;
      end;
      if key = 'v7' then o.v7 := bv
      else if key = 'fast' then o.fast := bv
      else if key = 'jpg' then o.use_jpg := bv
      else if key = 'j2k' then o.use_j2k := bv
      else o.verify := bv;
    end
    else
    begin
      Result := CLS_ERROR_INVALID_COMPRESSOR;
      Exit;
    end;

    if p > len then Break;
    Inc(p);
  end;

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

function CanonicalParams(const o: TPJAOpts): AnsiString;
begin
  Result := 'v7=' + FlagChar(o.v7) +
            ':fast=' + FlagChar(o.fast) +
            ':t=' + IntToStr(o.threads) +
            ':b=' + FormatSize(o.block_size) +
            ':maxout=' + FormatSize(o.maxout) +
            ':jpg=' + FlagChar(o.use_jpg) +
            ':j2k=' + FlagChar(o.use_j2k) +
            ':verify=' + FlagChar(o.verify);
end;

end.

