{ paia_opts - strict -mpaia:... option parsing and canonical parameter string.

  Owns TPaiaOpts, bounds/defaults, case-insensitive :key=value parsing and
  CLS_SET_PARAMSTR canonicalization. No I/O and no image-format logic. }
unit paia_opts;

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

type
  TPaiaOpts = record
    block_size: QWord;
    maxout: QWord;
    use_gif, use_webp, use_fli, use_ani, use_anim, use_flif, verify: Boolean;
  end;

procedure InitDefaults(out o: TPaiaOpts);
function ParseParams(const params: AnsiString; out o: TPaiaOpts): cint;
function CanonicalParams(const o: TPaiaOpts): AnsiString;

implementation

procedure InitDefaults(out o: TPaiaOpts);
begin
  o.block_size := DEF_BLOCK;
  o.maxout := DEF_MAXOUT;
  o.use_gif := True;
  o.use_webp := True;
  o.use_fli := True;
  o.use_ani := True;
  o.use_anim := True;
  o.use_flif := True;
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

function ParseParams(const params: AnsiString; out o: TPaiaOpts): cint;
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
      Result := CLS_ERROR_INVALID_COMPRESSOR;   { trailing ':' }
      Exit;
    end;
    segStart := p;
    while (p <= len) and (params[p] <> ':') do Inc(p);
    segEnd := p - 1;
    if segEnd < segStart then
    begin
      Result := CLS_ERROR_INVALID_COMPRESSOR;   { empty segment ('::') }
      Exit;
    end;
    token := Copy(params, segStart, segEnd - segStart + 1);

    eqPos := Pos('=', token);
    if (eqPos <= 1) or (eqPos = Length(token)) then
    begin
      Result := CLS_ERROR_INVALID_COMPRESSOR;   { missing '=' or empty key/value }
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
    else if (key = 'gif') or (key = 'webp') or (key = 'fli') or
            (key = 'ani') or (key = 'anim') or (key = 'flif') or
            (key = 'verify') then
    begin
      if val = '1' then bv := True
      else if val = '0' then bv := False
      else
      begin
        Result := CLS_ERROR_INVALID_COMPRESSOR;
        Exit;
      end;
      if key = 'gif' then o.use_gif := bv
      else if key = 'webp' then o.use_webp := bv
      else if key = 'fli' then o.use_fli := bv
      else if key = 'ani' then o.use_ani := bv
      else if key = 'anim' then o.use_anim := bv
      else if key = 'flif' then o.use_flif := bv
      else o.verify := bv;
    end
    else
    begin
      Result := CLS_ERROR_INVALID_COMPRESSOR;   { unknown key }
      Exit;
    end;

    if p > len then Break;
    Inc(p);                                     { skip ':' }
  end;

  Result := CLS_OK;
end;

function FormatSize(v: QWord): AnsiString;
begin
  if (v mod (1024 * 1024)) = 0 then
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

function CanonicalParams(const o: TPaiaOpts): AnsiString;
begin
  Result := 'b=' + FormatSize(o.block_size) +
            ':maxout=' + FormatSize(o.maxout) +
            ':gif=' + FlagChar(o.use_gif) +
            ':webp=' + FlagChar(o.use_webp) +
            ':fli=' + FlagChar(o.use_fli) +
            ':ani=' + FlagChar(o.use_ani) +
            ':anim=' + FlagChar(o.use_anim) +
            ':flif=' + FlagChar(o.use_flif) +
            ':verify=' + FlagChar(o.verify);
end;

end.
