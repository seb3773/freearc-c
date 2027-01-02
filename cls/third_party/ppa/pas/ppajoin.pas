{ Threads the main thread can wait for without a nap.

  FreePascal's TThread.WaitFor, on Unix and called from the main thread,
  polls: CheckSynchronize(100) until the thread is finished, and nothing
  wakes that wait when a thread merely ends. So it returned up to 100 ms
  after the thread did. The command codes on the main thread (one file, or
  the last of several) and waits there for its bands' threads: `pja a -th 2` (PJA)
  on a 15 KB one-band photo took 110 ms instead of 33 (the live check's two
  threads), and every RunBands, head and worker pool paid the same.

  TJoinThread sets an event once the thread is done (DoTerminate, which
  the RTL calls after setting Finished), and Join waits for it before
  WaitFor, which then joins at once. Only the waiting changes: no value.

  In the libraries (pjareserve installed) a thread is created only when
  there is memory for it, as PJA's pjathread does: its room held before it
  exists, its stack committed at once on Windows, and its threadvars' room
  given to it when it starts. In the command nothing of this acts. }
unit ppajoin;

{$I ppa.inc}
{$ifopt R-}{$fatal ppajoin: range checks ($R+) are mandatory}{$endif}
{$ifopt Q-}{$fatal ppajoin: overflow checks ($Q+) are mandatory}{$endif}

interface

uses Classes;

type
  TJoinThread = class(TThread)
  private
    doneEvent: PRTLEvent;
    waits: Boolean;          { created suspended }
    room: Pointer;           { for the thread to start (pjareserve: Windows) }
  protected
    procedure DoTerminate; override;
  public
    { EThread when there is no memory for a thread (pjareserve): here, before
      there is an object, since FreePascal 3.2.2's TThread.Destroy breaks
      every later thread if TThread.Create did not run }
    class function NewInstance: TObject; override;
    constructor Create(CreateSuspended: Boolean);
    procedure AfterConstruction; override;
    destructor Destroy; override;
    { TThread's, with memory for the thread to start; it hides that one, so
      only through a TJoinThread or a class of it }
    procedure Start;
    { WaitFor without its 100 ms naps; only for a thread that was started }
    procedure Join;
  end;

implementation

uses pjareserve;

class function TJoinThread.NewInstance: TObject;
var held: Pointer; event: PRTLEvent;
begin
  if not HoldRoom(held) then raise EThread.Create('no memory for a thread');
  event := nil;
  try
    { before the thread exists: started at once, it may end before the
      inherited constructor returns. Here, not in Create: nothing may raise
      there before the inherited one (pja, PJA 0.9.26) }
    event := RTLEventCreate;
    Result := inherited NewInstance;
  except
    if event <> nil then RTLEventDestroy(event);
    if held <> nil then ThreadStarting(held);
    raise;
  end;
  TJoinThread(Result).room := held;
  TJoinThread(Result).doneEvent := event;
end;

constructor TJoinThread.Create(CreateSuspended: Boolean);
begin
  OurThread(True);
  try
    inherited Create(CreateSuspended);
  finally
    OurThread(False);
  end;
  ThreadBegun;
  waits := CreateSuspended;
end;

{ TThread starts it here when it was not to be created suspended }
procedure TJoinThread.AfterConstruction;
begin
  if waits then begin inherited AfterConstruction; Exit; end;
  ThreadStarting(room);
  inherited AfterConstruction;
  ThreadStarted;
end;

procedure TJoinThread.Start;
begin
  ThreadStarting(room);
  inherited Start;
  ThreadStarted;
end;

destructor TJoinThread.Destroy;
begin
  { one never started, or not created }
  if room <> nil then ThreadStarting(room);
  inherited Destroy;
  if doneEvent <> nil then RTLEventDestroy(doneEvent);
  doneEvent := nil;
end;

procedure TJoinThread.DoTerminate;
begin
  inherited DoTerminate;
  RTLEventSetEvent(doneEvent);
end;

procedure TJoinThread.Join;
begin
  { waiting clears the event: set again, so that a second Join (a cleanup
    after an exception between the first and the Free) does not wait }
  if GetCurrentThreadID = MainThreadID then begin
    RTLEventWaitFor(doneEvent);
    RTLEventSetEvent(doneEvent);
  end;
  WaitFor;
end;

end.
