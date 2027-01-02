{ Out of memory as an exception that can be caught, for libpja and the
  zpaq-std plugin.

  When FreePascal's heap cannot grow it raises EOutOfMemory, and recording
  an exception takes a little heap itself: with none left the runtime ends
  the process (Halt(217)), the host with it. Here a small block the system
  has no memory for comes from slots that exist from the start, so an
  exception can always be recorded, and only a larger one raises. (The PZA
  project found the problem; its pzareserve.pas gives address space back
  before each exception. With several threads failing at once, others take
  what is given back.)

  Threads end the process in two more ways: FreePascal does not look at
  whether the system had memory for a thread's threadvars, and glibc aborts
  when it cannot load libgcc_s, which it does when the process's first
  thread ends. So HoldRoom and RoomForCall look for the room first.
  Another thread may still take it in between: that gap is small, and it
  cannot be closed from here.

  On Windows the memory comes from pjaheap in the libraries, which returns
  nil when there is none. Until 0.9.24 that nil went to the runtime, which
  does not look at it: it wrote through it, or took the old block for a
  longer one and wrote past its end, into the host's heap. (The PTA project
  found it.) A page of stack the system has no memory for is a stack
  overflow there: RoomForCall commits some of it ahead, and our threads are
  created with theirs committed (OurThread). And a thread takes its
  threadvars when it starts, not when it is created, and it is created
  suspended: their room is held from before one to the other (HoldRoom,
  ThreadStarting).

  Nothing here acts until InstallReserve (the pja command never calls it). }
unit pjareserve;

{$mode objfpc}{$H+}

interface

{ the slots in place, from now on; more calls change nothing. A program
  with a memory manager of its own keeps it, without this. nilHeap: the
  manager in place returns nil, and leaves the block as it was, when there
  is no memory (pjaheap: the libraries on Windows) }
procedure InstallReserve(nilHeap: Boolean = False);
{ at the start of a call from the host, before its exceptions and
  threadvars (so not in a function with strings or arrays among its
  variables: those use them before its first line): False when there is no
  memory even for them, and the call has to end with its error for that }
function RoomForCall: Boolean;
{ before creating a thread: False when there is no room for one, and none
  has to be created. room: on Windows, where the thread takes its memory
  when it starts, what it will need then, held }
function HoldRoom(out room: Pointer): Boolean;
{ after creating it (suspended): waits until it has its threadvars, so that
  what its creator does next, the next thread first, does not take their
  memory }
procedure ThreadBegun;
{ around creating one: Windows, its stack committed at once }
procedure OurThread(creating: Boolean);
{ just before starting it, or freeing one never started: its room given
  back; and just after starting it, waits until the thread has what it
  needs, when there is not plenty }
procedure ThreadStarting(var room: Pointer);
procedure ThreadStarted;

{ FreeMem for a block given to the host, which may give it back on a thread
  that has no threadvars yet: with no memory for them it waits for the next
  call of these two }
procedure FreeOrLater(p: Pointer);

implementation

uses SysUtils{$ifdef unix}, BaseUnix{$endif};

const
  SLOT_COUNT = 2048;
  SLOT_BYTES = 256;
  { who may take slots: any small block the first half; blocks of an
    exception record's sizes a quarter more; a raise from here them all.
    So a file with thousands of small parts does not leave a raise without }
  FOR_ALL = SLOT_COUNT div 2;
  FOR_RECORDS = 3 * SLOT_COUNT div 4;
  FRAMES_BYTES = 16 * SizeOf(CodePointer);   { its call stack: except.inc }
  { a call: its thread's threadvars and first heap blocks }
  CALL_ROOM = {$ifdef unix}256{$else}512{$endif} * 1024;
{$ifdef unix}
  { a thread: its stack (4 MB), its threadvars and first heap blocks }
  THREAD_ROOM = 5 * 1024 * 1024;
  { the first one, libgcc_s too }
  FIRST_ROOM = 8 * 1024 * 1024;
{$else}
  { stack committed ahead for a call: more than the deepest one and a raise
    there take }
  STACK_AHEAD = 128 * 1024;
  { left alone above the end of the stack: its guard pages }
  STACK_END = 32 * 1024;
  { committed for a thread of ours }
  STACK_COMMIT = 256 * 1024;
  { a thread: its threadvars and first heap blocks }
  THREAD_ROOM = 256 * 1024;
  { with this much free, nobody waits for a thread to start }
  MUCH = 64 * 1024 * 1024;
{$endif}

type
  TSlot = record
    case Boolean of
      False: (b: array[0..SLOT_BYTES - 1] of Byte);
      True: (q: QWord);
  end;

var
  { one more: the first on a multiple of 16 }
  slotsRaw: array[0..SLOT_COUNT] of TSlot;
  first: Pointer;
  used: array[0..SLOT_COUNT - 1] of LongInt;
  hint: LongInt = 0;
  installed: LongInt = 0;
{$ifdef unix}
  ended: LongInt = 0;          { a thread of ours has ended }
{$else}
  oldBegin: TBeginThreadHandler;
  commits: Boolean = False;    { our threads' stacks, at creation }
  sink: Byte = 0;
  nils: Boolean = False;       { InstallReserve's nilHeap }
{$endif}
  old: TMemoryManager;
  oldInit: procedure;
  entering: LongInt = 0;       { a thread is in RoomForCall }
  later: Pointer = nil;        { blocks to free, each with the next }
  begun: LongInt = 0;          { threads that have their threadvars }

threadvar
{$ifndef unix}
  ownThread: Boolean;          { the thread being created is one of ours }
  plenty: Boolean;             { there was, before starting it }
{$endif}
  raising: LongInt;            { blocks a raise from here may still take }
  seen: LongInt;               { begun, when this thread went to create one }

function Mine(p: Pointer): Boolean; inline;
begin
  { the outer PtrUInt: on 32 bits FreePascal subtracts in 64, with a sign }
  Result := PtrUInt(PtrUInt(p) - PtrUInt(first)) < PtrUInt(SLOT_COUNT * SLOT_BYTES);
end;

{ the system has no memory: a slot for a small block, else EOutOfMemory }
function Scarce(size: PtrUInt): Pointer;
var i, k, most: LongInt;
begin
  if size <= SLOT_BYTES then begin
    most := FOR_ALL;
    if (size = SizeOf(TExceptObject)) or (size = FRAMES_BYTES) then begin
      most := FOR_RECORDS;
      if raising > 0 then begin most := SLOT_COUNT; Dec(raising); end;
    end;
    for i := 1 to most do begin
      k := LongInt(LongWord(InterlockedIncrement(hint)) mod LongWord(most));
      if InterlockedCompareExchange(used[k], 1, 0) = 0 then begin
        { FreePascal's Interlocked functions order nothing else on ARM }
        ReadWriteBarrier;
        Exit(first + k * SLOT_BYTES);
      end;
    end;
  end;
  Result := nil;
  raising := 2;
  OutOfMemoryError;
end;

function RGetMem(size: PtrUInt): Pointer;
begin
  Result := {$ifdef unix}SysGetMem{$else}old.GetMem{$endif}(size);
  if Result = nil then Result := Scarce(size);
end;

function RAllocMem(size: PtrUInt): Pointer;
begin
  Result := {$ifdef unix}SysAllocMem{$else}old.AllocMem{$endif}(size);
  if Result = nil then begin
    Result := Scarce(size);
    FillChar(Result^, SLOT_BYTES, 0);
  end;
end;

function RFreeMem(p: Pointer): PtrUInt;
begin
  if not Mine(p) then Exit({$ifdef unix}SysFreeMem{$else}old.FreeMem{$endif}(p));
  ReadWriteBarrier;
  InterlockedExchange(used[(p - first) div SLOT_BYTES], 0);
  Result := SLOT_BYTES;
end;

function RFreeMemSize(p: Pointer; size: PtrUInt): PtrUInt;
begin
  if not Mine(p) then Exit({$ifdef unix}SysFreeMemSize{$else}old.FreeMemSize{$endif}(p, size));
  { as SysFreeMemSize: nothing is freed for a size of 0 }
  if size = 0 then Exit(0);
  Result := RFreeMem(p);
end;

function RMemSize(p: Pointer): PtrUInt;
begin
  if Mine(p) then Result := SLOT_BYTES else Result := {$ifdef unix}SysMemSize{$else}old.MemSize{$endif}(p);
end;

{ SysReAllocMem frees the old block even when it gets no new one: here it
  stays, since the caller still holds it when the exception passes }
function RReAllocMem(var p: Pointer; size: PtrUInt): Pointer;
{ heap.inc's blocksize and maxblocksize: a small block grows as it does there }
const BLOCK = {$ifdef cpu64}32{$else}16{$endif}; MAX_FIXED = 512 + BLOCK;
var q: Pointer; had, want: PtrUInt;
begin
  if size = 0 then begin
    if p <> nil then begin RFreeMem(p); p := nil; end;
  end else if p = nil then
    p := RGetMem(size)
  else begin
    if Mine(p) then begin
      if size <= SLOT_BYTES then Exit(p);
      had := SLOT_BYTES; want := size;
{$ifndef unix}
    end else if nils then begin
      if old.ReAllocMem(p, size) <> nil then Exit(p);
      had := old.MemSize(p); want := size;
{$endif}
    end else begin
      {$if FPC_FULLVERSION < 30300}
      if SysTryResizeMem(p, size) then Exit(p);
      {$endif}
      had := SysMemSize(p);
      want := size;
      if (had < MAX_FIXED) and (want < 2 * had + BLOCK) then want := 2 * had + BLOCK;
    end;
    q := {$ifdef unix}SysGetMem{$else}old.GetMem{$endif}(want);
    if q = nil then q := RGetMem(size);
    if had > size then had := size;
    Move(p^, q^, had);
    RFreeMem(p);
    p := q;
  end;
  Result := p;
end;

{$ifndef unix}
{ TThread asks for its stack's size as a reservation, committed page by page
  as it is used. For ours the size is what is committed at once, or the
  thread is refused; the reservation is then the one in the program's
  header, 1 MB when that is less than the size }
function RBeginThread(sa: Pointer; stackSize: PtrUInt; fn: TThreadFunc; p: Pointer;
                      flags: DWord; var id: TThreadID): TThreadID;
const STACK_SIZE_PARAM_IS_A_RESERVATION = $10000;
begin
  if ownThread and commits then begin
    stackSize := STACK_COMMIT;
    flags := flags and not DWord(STACK_SIZE_PARAM_IS_A_RESERVATION);
  end;
  Result := oldBegin(sa, stackSize, fn, p, flags, id);
end;

function GetModuleHandleW(name: PWideChar): Pointer; stdcall; external 'kernel32' name 'GetModuleHandleW';

{ the program's reservation for its threads. FreePascal's programs have
  16 MB: too much of a 32-bit one's addresses to take it for each thread,
  so there our threads keep TThread's 4 MB, and commit as they go }
function ProgramStack: PtrUInt;
var h: Pointer;
begin
  h := GetModuleHandleW(nil);
  { SizeOfStackReserve: in both kinds of header, 72 bytes into the optional one }
  Result := PPtrUInt(h + PLongInt(h + 60)^ + 24 + 72)^;
end;
{$endif}

{ in every new thread, once its threadvars are there: the wide strings'
  hook, the only one the runtime calls then on every processor (it calls
  the memory manager's InitThread on a few) }
procedure RInitThread;
begin
  if oldInit <> nil then oldInit();
  InterlockedIncrement(begun);
end;

procedure InstallReserve(nilHeap: Boolean);
var m: TMemoryManager; w: TUnicodeStringManager; {$ifndef unix}t: TThreadManager;{$endif}
begin
  if InterlockedExchange(installed, 1) <> 0 then Exit;
  first := Pointer((PtrUInt(@slotsRaw[0]) + 15) and not PtrUInt(15));
  GetMemoryManager(old);
  if (old.GetMem <> @SysGetMem) and not nilHeap then begin installed := 0; Exit; end;
{$ifndef unix}
  nils := nilHeap;
{$endif}
  m := old;
  m.GetMem := @RGetMem; m.AllocMem := @RAllocMem; m.ReAllocMem := @RReAllocMem;
  m.FreeMem := @RFreeMem; m.FreeMemSize := @RFreeMemSize; m.MemSize := @RMemSize;
  SetMemoryManager(m);
  GetUnicodeStringManager(w);
  Pointer(oldInit) := Pointer(w.ThreadInitProc);
  w.ThreadInitProc := @RInitThread;
  SetUnicodeStringManager(w);
{$ifndef unix}
  commits := {$ifdef cpu64}True{$else}ProgramStack <= 4 * 1024 * 1024{$endif};
  GetThreadManager(t);
  oldBegin := t.BeginThread;
  t.BeginThread := @RBeginThread;
  SetThreadManager(t);
{$endif}
  ReturnNilIfGrowHeapFails := True;
end;

{$ifdef unix}
{ the C library's: FreePascal's fpMmap keeps its error in a threadvar. The
  offset is 32 or 64 bits on a 32-bit system (glibc, musl), in one register
  or two words of the stack: zeros for all of them }
function cmmap(a: Pointer; n: SizeUInt; prot, flags, fd: LongInt; off, off2, off3: PtrInt): Pointer; cdecl; external 'c' name 'mmap';
function cmunmap(a: Pointer; n: SizeUInt): LongInt; cdecl; external 'c' name 'munmap';
function cyield: LongInt; cdecl; external 'c' name 'sched_yield';

{ writable, so that every limit on memory counts it; never touched }
function Fits(size: SizeUInt): Boolean;
var p: Pointer;
begin
  p := cmmap(nil, size, PROT_READ or PROT_WRITE, MAP_PRIVATE or MAP_ANONYMOUS, -1, 0, 0, 0);
  Result := p <> MAP_FAILED;
  if Result then cmunmap(p, size);
end;
{$else}
{ kernel32's, which touch no threadvar }
function VirtualAlloc(p: Pointer; size: SizeUInt; kind, protect: LongWord): Pointer; stdcall; external 'kernel32' name 'VirtualAlloc';
function VirtualFree(p: Pointer; size: SizeUInt; kind: LongWord): LongBool; stdcall; external 'kernel32' name 'VirtualFree';
procedure WinSleep(ms: LongWord); stdcall; external 'kernel32' name 'Sleep';

function cyield: LongInt; inline;
begin
  WinSleep(0);
  Result := 0;
end;

{ committed, which is what every limit on memory counts; never touched }
function Take(size: SizeUInt): Pointer;
begin
  Result := VirtualAlloc(nil, size, $3000 { MEM_COMMIT or MEM_RESERVE }, 4 { PAGE_READWRITE });
end;

procedure Give(p: Pointer);
begin
  VirtualFree(p, 0, $8000 { MEM_RELEASE });
end;

type
  TRegion = record             { MEMORY_BASIC_INFORMATION }
    base, allocation: Pointer;
    allocationProtect: LongWord;
    size: SizeUInt;
    state, protect, kind: LongWord;
  end;

function VirtualQuery(p: Pointer; out r: TRegion; size: SizeUInt): SizeUInt; stdcall; external 'kernel32' name 'VirtualQuery';

{ the next STACK_AHEAD bytes of this thread's stack, or what it has: read a
  page at a time from the top, which is how Windows commits them. Nothing
  of the caller's is there }
procedure CommitStack;
var r: TRegion; top, bottom: PtrUInt;
begin
  top := PtrUInt(@r);
  if VirtualQuery(@r, r, SizeOf(r)) = 0 then Exit;
  bottom := PtrUInt(r.allocation) + STACK_END;
  if top - STACK_AHEAD > bottom then bottom := top - STACK_AHEAD;
  while top > bottom + 4096 do begin
    Dec(top, 4096);
    sink := PByte(top)^;
  end;
end;

function Fits(size: SizeUInt): Boolean;
var p: Pointer;
begin
  p := Take(size);
  Result := p <> nil;
  if Result then Give(p);
end;
{$endif}

{ the blocks FreeOrLater left }
procedure FreeLater;
var p, q: Pointer;
begin
  p := InterlockedExchange(later, nil);
  while p <> nil do begin
    q := PPointer(p)^;
    FreeMem(p);
    p := q;
  end;
end;

{ one thread at a time, up to where this one has its threadvars (the first
  use of one makes them all): two do not count on the same room }
function RoomForThis: Boolean;
begin
  while InterlockedCompareExchange(entering, 1, 0) <> 0 do cyield;
  Result := Fits(CALL_ROOM);
  if Result then raising := 0;
  InterlockedExchange(entering, 0);
  if Result and (later <> nil) then FreeLater;
end;

function RoomForCall: Boolean;
begin
  Result := RoomForThis;
{$ifndef unix}
  if Result then CommitStack;
{$endif}
end;

procedure FreeOrLater(p: Pointer);
var q: Pointer;
begin
  if p = nil then Exit;
{$ifndef unix}
  { pjaheap frees without threadvars }
  if nils then begin FreeMem(p); Exit; end;
{$endif}
  if RoomForThis then begin FreeMem(p); Exit; end;
  repeat
    q := later;
    PPointer(p)^ := q;
    ReadWriteBarrier;
  until InterlockedCompareExchange(later, p, q) = q;
end;

{$ifdef unix}
function Nothing(p: Pointer): PtrInt;
begin
  Result := 0;
end;

function HoldRoom(out room: Pointer): Boolean;
var t, id: TThreadID;
begin
  room := nil;
  if installed = 0 then Exit(True);
  if ended = 0 then begin
    { a thread that only ends, while there is room for libgcc_s }
    if not Fits(FIRST_ROOM) then Exit(False);
    id := TThreadID(0);
    t := BeginThread(@Nothing, nil, id);
    if t = TThreadID(0) then Exit(False);
    WaitForThreadTerminate(t, 0); CloseThread(t);
    ended := 1;
  end;
  seen := begun;
  Result := Fits(THREAD_ROOM);
end;

procedure ThreadBegun;
var t: TTimeSpec; i: Integer;
begin
  if installed = 0 then Exit;
  { 0.1 s at most, whatever became of it }
  for i := 1 to 1000 do begin
    if begun <> seen then Exit;
    t.tv_sec := 0; t.tv_nsec := 20000;
    fpNanoSleep(@t, nil);
  end;
end;

procedure OurThread(creating: Boolean);
begin
end;

procedure ThreadStarting(var room: Pointer);
begin
end;

procedure ThreadStarted;
begin
end;
{$else}
{ no probe for the stack: without room for that the thread is refused }
function HoldRoom(out room: Pointer): Boolean;
begin
  room := nil;
  if installed = 0 then Exit(True);
  room := Take(THREAD_ROOM);
  Result := room <> nil;
end;

procedure ThreadBegun;
begin
end;

procedure OurThread(creating: Boolean);
begin
  ownThread := creating;
end;

procedure ThreadStarting(var room: Pointer);
begin
  if installed = 0 then Exit;
  { asked while the room is still held: not from what the thread needs }
  plenty := Fits(MUCH);
  seen := begun;
  if room <> nil then Give(room);
  room := nil;
end;

procedure ThreadStarted;
var i: Integer;
begin
  if installed = 0 then Exit;
  { 0.1 s or so at most, whatever became of it }
  if not plenty then
    for i := 1 to 150 do begin
      if begun <> seen then Break;
      if i <= 50 then WinSleep(0) else WinSleep(1);
    end;
end;
{$endif}

end.
