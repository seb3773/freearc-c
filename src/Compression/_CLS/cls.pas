{ Canonical 64-bit FreeArc-c CLS (Compression Library Standard) v0.11 binding.
  Matches src/Compression/_CLS/cls.h exactly across Linux (.so) and Win64 (.dll). }
unit cls;

{$IFDEF FPC}
  {$MODE OBJFPC}{$H+}
  {$PACKRECORDS 1}
{$ELSE}
  {$ALIGN 1}
{$ENDIF}

interface

{$IFDEF FPC}
uses
  ctypes;
{$ELSE}
type
  cint = LongInt;
{$ENDIF}

const
  CLS_API_VERSION = 11;

  { Operations passed to ClsMain(operation, callback, instance) }
  CLS_INIT           = 1;
  CLS_DONE           = 2;
  CLS_COMPRESS       = 3;
  CLS_DECOMPRESS     = 4;
  CLS_PREPARE_METHOD = 5;
  CLS_FLUSH          = 6;
  CLS_PROBE          = 7; { Optional (v0.11): returns confidence 0..100 or -2 }

  { Callback I/O & host metadata operations }
  CLS_FULL_READ            = 4096;
  CLS_PARTIAL_READ         = 5120;
  CLS_FULL_WRITE           = 6144;
  CLS_PARTIAL_WRITE        = 7168;
  CLS_MALLOC               = 1;
  CLS_FREE                 = 2;
  CLS_GET_PARAMSTR         = 3;
  CLS_SET_PARAMSTR         = 4;
  CLS_THREADS              = 5;
  CLS_MEMORY               = 6;
  CLS_DECOMPRESSION_MEMORY = 7;
  CLS_DECOMPRESSOR_VERSION = 8;
  CLS_BLOCK                = 9;
  CLS_EXPAND_DATA          = 10;

  { INIT-stage callback operations }
  CLS_ID          = 101;
  CLS_VERSION     = 102;
  CLS_THREAD_SAFE = 103;
  CLS_STREAM_MODE = 104; { Optional (v0.11): bitmask of CLS_MODE_* flags in n }
  CLS_DESC        = 105; { Optional (v0.11): short ASCIIZ description }
  CLS_HELP        = 106; { Optional (v0.11): concise ASCIIZ usage/options help }

  { CLS_STREAM_MODE bitmask flags (0 = unspecified) }
  CLS_MODE_STREAMING     = 1 shl 0;
  CLS_MODE_WHOLE_FILE    = 1 shl 1;
  CLS_MODE_BLOCK_SAFE    = 1 shl 2;
  CLS_MODE_DETERMINISTIC = 1 shl 3;

  { Error / status codes }
  CLS_OK                          = 0;
  CLS_ERROR_GENERAL               = -1;
  CLS_ERROR_NOT_IMPLEMENTED       = -2;
  CLS_ERROR_NOT_ENOUGH_MEMORY     = -3;
  CLS_ERROR_READ                  = -4;
  CLS_ERROR_WRITE                 = -5;
  CLS_ERROR_ONLY_DECOMPRESS       = -6;
  CLS_ERROR_INVALID_COMPRESSOR    = -7;
  CLS_ERROR_BAD_COMPRESSED_DATA   = -8;
  CLS_ERROR_NO_MORE_DATA_REQUIRED = -9;
  CLS_ERROR_OUTBLOCK_TOO_SMALL    = -10;

  { Method parameter types }
  CLS_PARAM_INT       = -1;
  CLS_PARAM_STRING    = -2;
  CLS_PARAM_MEMORY_MB = -3;

  { Buffer limits }
  CLS_MAX_PARAMSTR_SIZE = 256;
  CLS_MAX_ERROR_MSG     = 256;

type
  { Host callback and exported ClsMain entry point signatures.
    Use cdecl everywhere for ABI parity across Linux, Win64, and 32-bit hosts. }
  TClsCallback = function(instance: Pointer; callback_operation: cint;
                          ptr: Pointer; n: cint): cint; cdecl;
  TClsMain     = function(operation: cint; callback: TClsCallback;
                          instance: Pointer): cint; cdecl;

{ Thin convenience wrappers around TClsCallback }
function ClsPartialRead(cb: TClsCallback; inst: Pointer; Buf: Pointer; Len: cint): cint; inline;
function ClsFullRead(cb: TClsCallback; inst: Pointer; Buf: Pointer; Len: cint): cint; inline;
function ClsFullWrite(cb: TClsCallback; inst: Pointer; Buf: Pointer; Len: cint): cint; inline;
function ClsPartialWrite(cb: TClsCallback; inst: Pointer; Buf: Pointer; Len: cint): cint; inline;
function ClsGetParamStr(cb: TClsCallback; inst: Pointer; out Params: AnsiString): cint;
function ClsSetParamStr(cb: TClsCallback; inst: Pointer; const Params: AnsiString): cint;
function ClsSetId(cb: TClsCallback; inst: Pointer; const IdStr: AnsiString): cint; inline;
function ClsSetVersion(cb: TClsCallback; inst: Pointer; const VerStr: AnsiString): cint; inline;
function ClsSetThreadSafe(cb: TClsCallback; inst: Pointer; IsSafe: Boolean): cint; inline;

implementation

function ClsPartialRead(cb: TClsCallback; inst: Pointer; Buf: Pointer; Len: cint): cint; inline;
begin
  Result := cb(inst, CLS_PARTIAL_READ, Buf, Len);
end;

function ClsFullRead(cb: TClsCallback; inst: Pointer; Buf: Pointer; Len: cint): cint; inline;
begin
  Result := cb(inst, CLS_FULL_READ, Buf, Len);
end;

function ClsFullWrite(cb: TClsCallback; inst: Pointer; Buf: Pointer; Len: cint): cint; inline;
begin
  Result := cb(inst, CLS_FULL_WRITE, Buf, Len);
end;

function ClsPartialWrite(cb: TClsCallback; inst: Pointer; Buf: Pointer; Len: cint): cint; inline;
begin
  Result := cb(inst, CLS_PARTIAL_WRITE, Buf, Len);
end;

function ClsGetParamStr(cb: TClsCallback; inst: Pointer; out Params: AnsiString): cint;
var
  Buf: array[0..CLS_MAX_PARAMSTR_SIZE - 1] of AnsiChar;
begin
  FillChar(Buf, SizeOf(Buf), 0);
  Params := '';
  Result := cb(inst, CLS_GET_PARAMSTR, @Buf[0], SizeOf(Buf));
  if Result >= 0 then
  begin
    Buf[CLS_MAX_PARAMSTR_SIZE - 1] := #0;
    Params := PAnsiChar(@Buf[0]);
  end;
end;

function ClsSetParamStr(cb: TClsCallback; inst: Pointer; const Params: AnsiString): cint;
var
  Buf: array[0..CLS_MAX_PARAMSTR_SIZE - 1] of AnsiChar;
  CopyLen: SizeInt;
begin
  FillChar(Buf, SizeOf(Buf), 0);
  CopyLen := Length(Params);
  if CopyLen >= CLS_MAX_PARAMSTR_SIZE then
    CopyLen := CLS_MAX_PARAMSTR_SIZE - 1;
  if CopyLen > 0 then
    Move(Params[1], Buf[0], CopyLen);
  Result := cb(inst, CLS_SET_PARAMSTR, @Buf[0], cint(CopyLen + 1));
end;

function ClsSetId(cb: TClsCallback; inst: Pointer; const IdStr: AnsiString): cint; inline;
begin
  Result := cb(inst, CLS_ID, PAnsiChar(IdStr), 0);
end;

function ClsSetVersion(cb: TClsCallback; inst: Pointer; const VerStr: AnsiString): cint; inline;
begin
  Result := cb(inst, CLS_VERSION, PAnsiChar(VerStr), 0);
end;

function ClsSetThreadSafe(cb: TClsCallback; inst: Pointer; IsSafe: Boolean): cint; inline;
begin
  if IsSafe then
    Result := cb(inst, CLS_THREAD_SAFE, nil, 1)
  else
    Result := cb(inst, CLS_THREAD_SAFE, nil, 0);
end;

end.

