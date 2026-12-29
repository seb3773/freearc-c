{ PJA inside another FreePascal program: libpja's four calls (pja.h:
  pja_version, pja_compress, pja_decompress, pja_free) as a unit, so a
  program compiled with PJA's units gets exactly what the library does,
  without the library. libpja (lib/pjalib.pas) exports these same functions.

  Using this unit also links what the codec finds at run time and does not
  name in its own uses: the version 7 model (pjav7: without it a version 7
  stream does not come back, Codec(NoRoundTrip) when compressing), JPEG
  2000's modes (pjaj2km, pjaj2kpx) and the CPU check (pjacpu). A program
  that calls pjapack directly should use this unit too, or those four.

  Build with PJA's options: -O3 -dPJA_FAST, and the C objects of
  pas/build_c.sh found through -Fo (position-independent in a library).
  The results and errors are pja.h's (doc/LIBRARY.md). }
unit pjaembed;

{$mode objfpc}{$H+}

interface

uses SysUtils;

const
  PJA_OK = 0;
  PJA_E_NOT_TAKEN = 1;
  PJA_E_DATA = 2;
  PJA_E_MEMORY = 3;
  PJA_E_ARG = 6;
  PJA_E_VERSION = 7;

{ "pja <version>" }
function pja_version: PChar; cdecl;
{ a whole file to a .pja (stream version 7); PJA_E_NOT_TAKEN when PJA does
  not take it or would only keep it as bytes. *output: a buffer for
  pja_free. threads: 1 to 64 (outside that, the nearest). }
function pja_compress(input: PByte; size: SizeUInt; output: PPByte; outSize: PSizeUInt;
                      threads: LongInt): LongInt; cdecl;
{ a .pja back to the file; maxSize: the largest original taken (0: 2 GB) }
function pja_decompress(input: PByte; size: SizeUInt; output: PPByte; outSize: PSizeUInt;
                        maxSize: SizeUInt; threads: LongInt): LongInt; cdecl;
procedure pja_free(p: Pointer); cdecl;

{ the helpers libpja shares with these }
function HostAlloc(size: SizeUInt): Pointer; cdecl;
procedure HostRelease(p: Pointer); cdecl;
function PjaHand(const b: TBytes; out output: PByte; out outSize: SizeUInt): Boolean;
function PjaInBytes(input: PByte; size: SizeUInt): TBytes;
function Threads1to64(threads: LongInt): LongInt;

implementation

uses pjacodec, pjapack, pjaformat, pjablake3, pjamodel, pjacpu, pjav7, pjaj2km, pjaj2kpx, pjareserve;

const
  { pja_decompress's own cap on an original's size }
  MAX_ORIGINAL = QWord(1) shl 31;
  { pjacodec's: this unit's pja_version is the same name to Pascal }
  VERSION_TEXT = 'pja ' + pjacodec.PJA_VERSION;

function HostAlloc(size: SizeUInt): Pointer; cdecl;
begin
  try
    Result := GetMem(size);
  except
    Result := nil;
  end;
end;

procedure HostRelease(p: Pointer); cdecl;
begin
  FreeMem(p);
end;

{ bytes -> a fresh buffer for the caller, nil when there is no memory }
function PjaHand(const b: TBytes; out output: PByte; out outSize: SizeUInt): Boolean;
begin
  outSize := Length(b);
  output := HostAlloc(outSize + 1);
  Result := output <> nil;
  if Result and (outSize > 0) then Move(b[0], output^, outSize);
end;

function PjaInBytes(input: PByte; size: SizeUInt): TBytes;
begin
  SetLength(Result, size);
  if size > 0 then Move(input^, Result[0], size);
end;

{ a caller's thread count: 1 to 64, as the 7-Zip plugin takes them; the
  filter keeps 8 jobs a thread, and a count past that would overflow }
function Threads1to64(threads: LongInt): LongInt;
begin
  if threads < 1 then Result := 1
  else if threads > 64 then Result := 64
  else Result := threads;
end;

function pja_version: PChar; cdecl;
begin
  Result := PChar(VERSION_TEXT);
end;

{ pja_compress and pja_decompress run the codec on the caller's thread,
  which keeps its models in threadvars (about 18 MB) that nothing frees when
  a thread of the host ends: parked before returning (pjamodel), and taken
  back by the next call on any thread, which then does not allocate them
  again. out and outSize are pointers, not out parameters, so that a null
  one is an error and not a crash. }
function DoCompress(input: PByte; size: SizeUInt; output: PPByte; outSize: PSizeUInt;
                      threads: LongInt): LongInt;
var pja: TBytes; r: TPackResult;
begin
  threads := Threads1to64(threads);
  try
    UnparkThreadModels;
    try
      r := Pack(PjaInBytes(input, size), pja, threads, False, True, '', True);
      if not r.Ok or r.codec.asBytes then Exit(PJA_E_NOT_TAKEN);
      if PjaHand(pja, output^, outSize^) then Result := PJA_OK else Result := PJA_E_MEMORY;
    finally
      ParkThreadModels;
    end;
  except
    Result := PJA_E_MEMORY;
  end;
end;

function pja_compress(input: PByte; size: SizeUInt; output: PPByte; outSize: PSizeUInt;
                      threads: LongInt): LongInt; cdecl;
begin
  if (output = nil) or (outSize = nil) then Exit(PJA_E_ARG);
  output^ := nil; outSize^ := 0;
  if (input = nil) and (size > 0) then Exit(PJA_E_ARG);
  InstallReserve;
  if not RoomForCall then Exit(PJA_E_MEMORY);
  Result := DoCompress(input, size, output, outSize, threads);
end;

function DoDecompress(input: PByte; size: SizeUInt; output: PPByte; outSize: PSizeUInt;
                        maxSize: SizeUInt; threads: LongInt): LongInt;
var original: TBytes; expected: THash16; r: TPackResult; cap: QWord;
begin
  threads := Threads1to64(threads);
  cap := MAX_ORIGINAL;
  if (maxSize > 0) and (maxSize < cap) then cap := maxSize;
  try
    UnparkThreadModels;
    try
      r := Unpack(PjaInBytes(input, size), cap, original, expected, threads);
      if r.err = ukTooLarge then Exit(PJA_E_MEMORY);
      { a newer PJA's .pja, or codec stream inside it }
      if ((r.err = ukFormat) and (r.fmt.err = peFutureVersion)) or
         ((r.err = ukCodec) and (r.codec.err = ceFutureVersion)) then Exit(PJA_E_VERSION);
      if not r.Ok then Exit(PJA_E_DATA);
      if PjaHand(original, output^, outSize^) then Result := PJA_OK else Result := PJA_E_MEMORY;
    finally
      ParkThreadModels;
    end;
  except
    Result := PJA_E_MEMORY;
  end;
end;

function pja_decompress(input: PByte; size: SizeUInt; output: PPByte; outSize: PSizeUInt;
                        maxSize: SizeUInt; threads: LongInt): LongInt; cdecl;
begin
  if (output = nil) or (outSize = nil) then Exit(PJA_E_ARG);
  output^ := nil; outSize^ := 0;
  if (input = nil) and (size > 0) then Exit(PJA_E_ARG);
  InstallReserve;
  if not RoomForCall then Exit(PJA_E_MEMORY);
  Result := DoDecompress(input, size, output, outSize, maxSize, threads);
end;

procedure pja_free(p: Pointer); cdecl;
begin
  FreeOrLater(p);
end;

end.
