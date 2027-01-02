{ A parallel for: Run(i) for i = 0 .. n - 1 on up to `threads` threads
  (the calling one among them), each taking the next i as it finishes. With
  one thread, or one item, everything runs here, in order, without a thread.
  An exception in an item is caught and given back: the first one raised
  again in the caller once all are done (an EOutOfMemory as one, the others
  as Exception). The program needs cthreads first
  in its uses on Unix (the ppa command has it). }
unit ppathreads;

{$I ppa.inc}

interface

uses SysUtils, Classes, ppajoin;

type
  TItemProc = procedure(i: SizeInt) is nested;

procedure ParallelFor(n: SizeInt; threads: Integer; run: TItemProc);

{ ParallelFor that may also take more threads while items are left, up to
  maxThreads, one at a time from GrowTake (each given back by GrowGive when
  its thread ends): the ppa command's -th tokens that other files have
  given back, so that a file whose images take long is not left on the
  threads it started with. Without GrowTake (the library, 7-Zip, zpaq-std),
  ParallelFor. The items' results do not depend on the threads. }
procedure ParallelForGrow(n: SizeInt; threads, maxThreads: Integer; run: TItemProc);

var
  { set once, before any thread runs, by the program that shares out its
    threads (the ppa command); nil: no thread more than asked for }
  GrowTake: function: Boolean = nil;
  GrowGive: procedure = nil;

  { run by every worker thread as it ends: PJA's codec keeps its models in
    threadvars, which FreePascal does not free when a thread ends; ppacodec
    sets this to pjamodel.ReleaseThreadModels }
  OnThreadEnd: procedure = nil;

implementation

type
  TWorker = class;

  TShared = record
    next: LongInt;     { LongInt: what InterlockedIncrement takes everywhere }
    n: LongInt;
    run: TItemProc;
    failure: string;
    failed: LongInt;
    { the first failure was memory the system did not give }
    noMemory: Boolean;
    { the threads (pool, nThreads with the caller's), and whether more may
      be taken (grow: up to maxThreads; closed once the caller joins) }
    lock: TRTLCriticalSection;
    pool: array of TWorker;
    nThreads, maxThreads: Integer;
    grow, closed: Boolean;
  end;
  PShared = ^TShared;

  { joined without TThread.WaitFor's 100 ms naps (ppajoin) }
  TWorker = class(TJoinThread)
    sh: PShared;
    { a thread taken by GrowTake, given back by GrowGive as it ends }
    token: Boolean;
    procedure Execute; override;
  end;

{ one thread more, started, if it may grow and items are left for it }
procedure MaybeGrow(sh: PShared);
var t: TWorker;
begin
  if not sh^.grow then Exit;
  EnterCriticalSection(sh^.lock);
  try
    if sh^.closed or (sh^.nThreads >= sh^.maxThreads) or (sh^.n - sh^.next <= sh^.nThreads) then Exit;
    if not GrowTake() then Exit;
    try
      t := TWorker.Create(True);
    except
      { refused, or no memory for it: no more threads }
      GrowGive(); sh^.grow := False; Exit;
    end;
    t.sh := sh; t.token := True;
    { no memory for the list: the thread, never started, goes }
    try
      SetLength(sh^.pool, Length(sh^.pool) + 1);
    except
      t.Free; GrowGive(); sh^.grow := False; Exit;
    end;
    sh^.pool[High(sh^.pool)] := t;
    Inc(sh^.nThreads);
    t.Start;
  finally
    LeaveCriticalSection(sh^.lock);
  end;
end;

procedure Work(sh: PShared);
var i: LongInt;
begin
  repeat
    MaybeGrow(sh);
    i := InterlockedIncrement(sh^.next) - 1;
    if i >= sh^.n then Break;
    try
      sh^.run(i);
    except
      on e: Exception do
        if InterlockedIncrement(sh^.failed) = 1 then begin
          sh^.noMemory := e is EOutOfMemory;
          { the message takes memory too: with none, an exception from here
            would leave the pool with its threads still on sh }
          try
            sh^.failure := e.ClassName + ': ' + e.Message;
          except
            sh^.noMemory := True;
          end;
        end;
    end;
  until False;
end;

procedure TWorker.Execute;
begin
  Work(sh);
  if Assigned(OnThreadEnd) then OnThreadEnd;
  if token then GrowGive();
end;

procedure RunPool(n: SizeInt; threads, maxThreads: Integer; run: TItemProc; grow: Boolean);
var sh: TShared; i, k: Integer; t: TWorker;
begin
  if n <= 0 then Exit;
  if n > High(LongInt) then raise ERangeError.Create('ParallelFor: too many items');
  if threads > maxThreads then threads := maxThreads;
  if ((threads <= 1) and not grow) or (n = 1) then begin
    for i := 0 to n - 1 do run(i);
    Exit;
  end;
  sh.next := 0; sh.n := n; sh.run := run; sh.failure := ''; sh.failed := 0; sh.noMemory := False;
  sh.pool := nil; sh.nThreads := 1; sh.maxThreads := maxThreads; sh.grow := grow; sh.closed := False;
  InitCriticalSection(sh.lock);
  try
    k := threads;
    if k > n then k := n;
    { a thread the system refuses (a host at its limit) leaves the items to
      the ones it gave and to this one: the same result, only slower }
    EnterCriticalSection(sh.lock);
    try
      while sh.nThreads < k do begin
        try
          t := TWorker.Create(True);
        except
          { refused, or no memory for it: those there are run the
            items, and the ones started are joined below }
          sh.grow := False; Break;
        end;
        t.sh := @sh; t.token := False;
        { no memory for the list: the thread, never started, goes, and the
          items are left to the ones there are }
        try
          SetLength(sh.pool, Length(sh.pool) + 1);
        except
          t.Free; sh.grow := False; Break;
        end;
        sh.pool[High(sh.pool)] := t;
        Inc(sh.nThreads);
        t.Start;
      end;
    finally
      LeaveCriticalSection(sh.lock);
    end;
    Work(@sh);
    { no item is left: no thread is added after this (closed), and every
      one there is gets joined }
    EnterCriticalSection(sh.lock);
    sh.closed := True;
    LeaveCriticalSection(sh.lock);
    for i := 0 to High(sh.pool) do begin sh.pool[i].Join; sh.pool[i].Free; end;
  finally
    DoneCriticalSection(sh.lock);
  end;
  { memory stays memory (the caller tells it from a damaged input) }
  if sh.failed > 0 then
    if sh.noMemory then raise EOutOfMemory.Create(sh.failure) else raise Exception.Create(sh.failure);
end;

procedure ParallelFor(n: SizeInt; threads: Integer; run: TItemProc);
begin
  RunPool(n, threads, High(Integer), run, False);
end;

procedure ParallelForGrow(n: SizeInt; threads, maxThreads: Integer; run: TItemProc);
begin
  RunPool(n, threads, maxThreads, run, Assigned(GrowTake) and Assigned(GrowGive));
end;

end.
