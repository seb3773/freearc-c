{ From PJA (pas/pjacpu.pas), the same code under another name.

  How many processors this process may use. FreePascal 3.2's
  TThread.ProcessorCount says 1 on every Unix, so the command's default
  (every processor, up to 8) was one thread on Linux and macOS: here Linux
  counts the CPUs of the process's affinity mask (what a container or
  taskset leaves it), other Unixes ask sysconf, and Windows keeps the RTL's
  answer, which is right there.

  And (PPA's own) the machine's physical memory, for the slow model's
  budget of tables (ppamodel): sysconf on Linux and macOS,
  GlobalMemoryStatusEx on Windows; 0 where it cannot tell. }
unit ppacpu;
{$I ppa.inc}

interface

function CpuCount: Integer;
{ the physical memory in bytes; 0 when unknown }
function PhysMemBytes: Int64;

implementation

uses Classes {$ifdef UNIX}, ctypes{$endif};

{$ifdef UNIX}
function sysconf(name: cint): clong; cdecl; external 'c';
{$ifdef LINUX}
function sched_getaffinity(pid: cint; size: csize_t; mask: Pointer): cint; cdecl; external 'c';
const SC_NPROCESSORS_ONLN = 84; SC_PAGESIZE = 30; SC_PHYS_PAGES = 85;
{$else}
{ macOS and the BSDs }
const SC_NPROCESSORS_ONLN = 58;
{$ifdef DARWIN}
const SC_PAGESIZE = 29; SC_PHYS_PAGES = 200;
{$else}
{ FreeBSD's }
const SC_PAGESIZE = 47; SC_PHYS_PAGES = 121;
{$endif}
{$endif}
{$endif}

{$ifdef WINDOWS}
type
  TMemStatusEx = record
    dwLength, dwMemoryLoad: LongWord;
    ullTotalPhys, ullAvailPhys, ullTotalPageFile, ullAvailPageFile,
    ullTotalVirtual, ullAvailVirtual, ullAvailExtendedVirtual: QWord;
  end;
function GlobalMemoryStatusEx(var m: TMemStatusEx): LongBool; stdcall; external 'kernel32' name 'GlobalMemoryStatusEx';
{$endif}

function CpuCount: Integer;
{$ifdef LINUX}
var mask: array[0..127] of Byte; i, b: Integer;
{$endif}
begin
  Result := 0;
  {$ifdef LINUX}
  FillChar(mask, SizeOf(mask), 0);
  if sched_getaffinity(0, SizeOf(mask), @mask) = 0 then
    for i := 0 to High(mask) do
      for b := 0 to 7 do
        if mask[i] and (1 shl b) <> 0 then Inc(Result);
  {$endif}
  {$ifdef UNIX}
  if Result < 1 then Result := sysconf(SC_NPROCESSORS_ONLN);
  {$else}
  Result := TThread.ProcessorCount;
  {$endif}
  if Result < 1 then Result := 1;
end;

function PhysMemBytes: Int64;
{$ifdef UNIX}
var pages, size: clong;
{$endif}
{$ifdef WINDOWS}
var m: TMemStatusEx;
{$endif}
begin
  Result := 0;
  {$ifdef UNIX}
  pages := sysconf(SC_PHYS_PAGES); size := sysconf(SC_PAGESIZE);
  if (pages > 0) and (size > 0) then Result := Int64(pages) * size;
  {$endif}
  {$ifdef WINDOWS}
  FillChar(m, SizeOf(m), 0);
  m.dwLength := SizeOf(m);
  if GlobalMemoryStatusEx(m) then Result := Int64(m.ullTotalPhys);
  {$endif}
  if Result < 0 then Result := 0;
end;

end.
