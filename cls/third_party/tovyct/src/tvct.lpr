program tvct;

{ tovyCT command line.

    tvct c <input> [output] [options] compress
    tvct d <input> [output]           decompress
    tvct t <input>                    verify
    tvct i <input>                    show the stream header

  With no output file the result goes next to the input: "name" becomes
  "name.tvct" and "name.tvct" becomes "name".
}

{$mode objfpc}{$H+}
{$IFDEF TVCT_CHECKED}{$R+}{$Q+}{$ELSE}{$R-}{$Q-}{$ENDIF}

uses
  {$IFDEF UNIX}cthreads,{$ENDIF}
  Classes, SysUtils, DateUtils, tvct.codec, tvct.host, tvct.version,
  tvct.guard;

{$I tvct.wincrt.inc}

var
  Quiet: Boolean = False;
  Threads: Int32 = -1;   { -1: decide from the CPU count }
  Coder: Int32 = CODER_STATIC;
  NoSamples: Boolean = False;
  TextMode: Int32 = TEXT_AUTO;
  WithDigest: Boolean = False;
  Preset: string = '';
  BlockLogSet: Boolean = False;
  AutoBlock: Boolean = False;
  Segments: Int32 = 1;
  Target: Int64;
  Log: Int32;

procedure Usage;
begin
  WriteLn('usage:');
  WriteLn('  tvct c <input> [output] [-l fast|compact|max] [-b MB] [-T N] [-a] [-f]');
  WriteLn('                         [-s] [-x off|auto|best] [-H]');
  WriteLn('                                    compress (default: -l fast)');
  WriteLn('  tvct d <input> [output] [-T N]    decompress');
  WriteLn('  tvct t <input> [-T N]             verify');
  WriteLn('');
  WriteLn('  -T N: worker threads (default: one per CPU, at most 8; -T 1 for one)');
  WriteLn('  -a:   adaptive QLFC (smaller, slower; default is static)');
  WriteLn('  -f:   fast QLFC (about 0.35 points larger, decodes and compresses');
  WriteLn('        faster; writes format v6)');
  WriteLn('  -s:   no sample rows (smaller, slower decode; default keeps them)');
  WriteLn('  -H:   end the stream with a BLAKE3-128 digest of the whole input');
  WriteLn('  -x:   text transform: auto (default: when it removes a tenth of the');
  WriteLn('        block), off, or best (compress both ways, keep the smaller)');
  WriteLn('  -S K:       split every block into K independently coded streams (2..8)');
  WriteLn('              so the decoder can run them on K threads; costs about');
  WriteLn('              0.04 points of ratio with two streams');
  WriteLn('  -b MB:      block size in MiB: 1, 2, 4, 8, 16, 32 or 64 (default 8)');
  WriteLn('  -b auto:    size the blocks from the input and the threads, so that');
  WriteLn('              every worker gets one (trades ratio for speed on medium');
  WriteLn('              files; the preset sets the cap)');
  WriteLn('  -l fast:    static, 8 MiB blocks, sample rows (default)');
  WriteLn('  -l compact: static, 16 MiB blocks, sample rows');
  WriteLn('  -l max:     adaptive, no sample rows, 16 MiB blocks');
  WriteLn('              (32 MiB when the input fits in a single block)');
  WriteLn('  tvct i <input>                    show header');
  WriteLn('  tvct --version                    print the version');
  WriteLn('  tvct -h, --help                   show this help');
  WriteLn('  --no-guard                        do not use guard pages when decoding');
end;

function DefaultOutput(const Path: string; Compress: Boolean): string;
begin
  if Compress then
    Result := Path + '.tvct'
  else if Copy(Path, Length(Path) - 4, 5) = '.tvct' then
    Result := Copy(Path, 1, Length(Path) - 5)
  else
    Result := Path + '.out';
end;

function HumanBytes(N: Int64): string;
begin
  if N < 1024 then
    Result := Format('%d B', [N])
  else if N < 1024 * 1024 then
    Result := Format('%.1f KiB', [N / 1024])
  else
    Result := Format('%.2f MiB', [N / (1024 * 1024)]);
end;

{ Seconds since T0, never zero: Windows' clock ticks every ~15 ms, and FPC
  there raises on a floating-point division by zero. }
function Elapsed(T0: TDateTime): Double;
begin
  Result := (Now - T0) * SecsPerDay;
  if Result < 1e-3 then
    Result := 1e-3;
end;

procedure Report(const What: string; Stats: TCodecStats; Secs: Double;
  SpeedBytes: Int64);
var
  Ratio: Double;
begin
  if Stats.InBytes > 0 then
    Ratio := 100.0 * Stats.OutBytes / Stats.InBytes
  else
    Ratio := 0;
  WriteLn(Format('%s: %s -> %s (%.2f%%), %d blocks (%d raw, %d text), %.1f MB/s',
    [What, HumanBytes(Stats.InBytes), HumanBytes(Stats.OutBytes), Ratio,
     Stats.Blocks, Stats.RawBlocks, Stats.TextBlocks,
     (SpeedBytes / 1e6) / Secs]));
end;

function DoCompress(const InPath, OutPath: string;
  const Opts: TCodecOptions): Boolean;
var
  Src, Dst: TFileStream;
  Stats: TCodecStats;
  T0: TDateTime;
begin
  Result := False;
  Src := TFileStream.Create(InPath, fmOpenRead or fmShareDenyWrite);
  try
    Dst := TFileStream.Create(OutPath, fmCreate);
    try
      T0 := Now;
      try
        Result := CompressStream(Src, Dst, Opts, Threads, Stats);
      except
        on E: Exception do
        begin
          WriteLn(StdErr, 'error: ', E.Message);
          Exit(False);
        end;
      end;
      if Result and not Quiet then
        Report('compressed', Stats, Elapsed(T0), Stats.InBytes);
    finally
      Dst.Free;
    end;
  finally
    Src.Free;
  end;
end;

{ True when the stream starts with the magic; the position is restored. }
function LooksLikeStream(Src: TStream): Boolean;
var
  Magic: array[0..3] of Byte;
begin
  Result := (Src.Size >= 4) and (Src.Read(Magic, 4) = 4) and
            (Magic[0] = Ord('T')) and (Magic[1] = Ord('V')) and
            (Magic[2] = Ord('C')) and (Magic[3] = Ord('T'));
  Src.Position := 0;
end;

function DoDecompress(const InPath, OutPath: string): Boolean;
var
  Src, Dst: TFileStream;
  Stats: TCodecStats;
  T0: TDateTime;
  IsStream, Raised: Boolean;
begin
  Result := False;
  Raised := False;
  Src := TFileStream.Create(InPath, fmOpenRead or fmShareDenyWrite);
  try
    IsStream := LooksLikeStream(Src);
    Dst := TFileStream.Create(OutPath, fmCreate);
    try
      T0 := Now;
      try
        Result := DecompressStream(Src, Dst, Threads, Stats);
      except
        on E: Exception do
        begin
          WriteLn(StdErr, 'error: ', E.Message);
          Result := False;
          Raised := True;
        end;
      end;
      { A decode that fails without an exception says why: silence would
        leave a script with an exit code and no explanation. }
      if Result then
      begin
        if not Quiet then
          Report('decompressed', Stats, Elapsed(T0), Stats.OutBytes);
      end
      else if not Raised then
      begin
        if IsStream then
          WriteLn(StdErr, 'corrupt stream')
        else
          WriteLn(StdErr, 'not a tovyCT stream');
      end;
    finally
      Dst.Free;
    end;
    { A failed decode leaves a prefix of the data, which is worse than no file:
      the caller cannot tell it from a valid shorter stream. }
    if not Result then
      DeleteFile(OutPath);
  finally
    Src.Free;
  end;
end;

type
  { The destination of "tvct t": decoding writes every block here and nothing
    is kept, so verifying a large stream does not hold its output in memory. }
  TNullStream = class(TStream)
  private
    FPos: Int64;
  protected
    function Read(var Buffer; Count: LongInt): LongInt; override;
    function Write(const Buffer; Count: LongInt): LongInt; override;
    function Seek(const Offset: Int64; Origin: TSeekOrigin): Int64; override;
  end;

function TNullStream.Read(var Buffer; Count: LongInt): LongInt;
begin
  Result := 0;
end;

function TNullStream.Write(const Buffer; Count: LongInt): LongInt;
begin
  Inc(FPos, Count);
  Result := Count;
end;

function TNullStream.Seek(const Offset: Int64; Origin: TSeekOrigin): Int64;
begin
  case Origin of
    soBeginning: FPos := Offset;
    soCurrent: Inc(FPos, Offset);
    soEnd: Inc(FPos, Offset);
  end;
  Result := FPos;
end;

function DoTest(const InPath: string): Boolean;
var
  Src: TFileStream;
  Null: TNullStream;
  Stats: TCodecStats;
  T0: TDateTime;
  IsStream: Boolean;
begin
  Src := TFileStream.Create(InPath, fmOpenRead or fmShareDenyWrite);
  try
    IsStream := LooksLikeStream(Src);
    Null := TNullStream.Create;
    try
      T0 := Now;
      Result := DecompressStream(Src, Null, Threads, Stats);
      if Result then
        WriteLn(Format('ok: %d blocks, %s, %.1f MB/s', [Stats.Blocks,
          HumanBytes(Stats.OutBytes), (Stats.OutBytes / 1e6) / Elapsed(T0)]))
      else if IsStream then
        WriteLn(StdErr, 'corrupt stream')
      else
        WriteLn(StdErr, 'not a tovyCT stream');
    except
      on E: Exception do
      begin
        WriteLn(StdErr, 'error: ', E.Message);
        Result := False;
      end;
    end;
    Null.Free;
  finally
    Src.Free;
  end;
end;

function DoInfo(const InPath: string): Boolean;
var
  F: TFileStream;
  BlockLog, Version: Int32;
  Total: Int64;
  Known, Digest, Ok: Boolean;
begin
  F := TFileStream.Create(InPath, fmOpenRead or fmShareDenyWrite);
  try
    try
      Ok := ReadStreamHeader(F, BlockLog, Total, Version, Known, Digest);
    except
      Ok := False;
    end;
    if not Ok then
    begin
      WriteLn(StdErr, 'not a tovyCT stream');
      Exit(False);
    end;
    Result := True;
    WriteLn('format:    tovyCT v', Version);
    WriteLn('block:     ', HumanBytes(Int64(1) shl BlockLog));
    if Known then
      WriteLn('original:  ', HumanBytes(Total))
    else
      WriteLn('original:  unknown');
    if Digest then
      WriteLn('digest:    BLAKE3-128');
    WriteLn('file size: ', HumanBytes(F.Size));
  finally
    F.Free;
  end;
end;

var
  Cmd, InPath, OutPath: string;
  i, BlockLog, MB: Int32;
  Opts: TCodecOptions;
function DefaultThreads: Int32;
begin
  Result := CpuCount;
  if Result > 8 then
    Result := 8;
  if Result < 1 then
    Result := 1;
end;

begin
  if (ParamCount >= 1) and
     ((ParamStr(1) = '--version') or (ParamStr(1) = '-V')) then
  begin
    WriteLn(TVCT_VERSION_DETAIL);
    Halt(0);
  end;

  if (ParamCount >= 1) and (ParamStr(1) = '--guard-check') then
  begin
    if not GuardAvailable then
    begin
      WriteLn('guard pages: not available on this platform');
      Halt(0);
    end;
    if GuardSelfTest then
    begin
      WriteLn('guard pages: fault caught and reported');
      Halt(0);
    end;
    WriteLn('guard pages: the fault was not caught');
    Halt(1);
  end;

  { Asking for the help is not an error. }
  if (ParamCount >= 1) and
     ((ParamStr(1) = '--help') or (ParamStr(1) = '-h')) then
  begin
    Usage;
    Halt(0);
  end;

  { Decoding runs untrusted streams in this process, so the sandbox is on
    unless the caller turns it off. A library leaves that choice to its host. }
  GuardEnable(1);

  if ParamCount < 2 then
  begin
    Usage;
    Halt(1);
  end;

  Cmd := LowerCase(ParamStr(1));
  InPath := ParamStr(2);
  OutPath := '';
  BlockLog := DEFAULT_BLOCK_LOG;

  i := 3;
  while i <= ParamCount do
  begin
    if ParamStr(i) = '-T' then
    begin
      Inc(i);
      Threads := StrToIntDef(ParamStr(i), -1);
      if Threads < 0 then
        Threads := -1;
      if Threads > 64 then
        Threads := 64;
    end
    else if ParamStr(i) = '-a' then
      Coder := CODER_ADAPTIVE
    else if ParamStr(i) = '-f' then
      Coder := CODER_FAST
    else if ParamStr(i) = '-s' then
      NoSamples := True
    else if ParamStr(i) = '--no-guard' then
      GuardEnable(0)
    else if ParamStr(i) = '-H' then
      WithDigest := True
    else if ParamStr(i) = '-x' then
    begin
      Inc(i);
      case LowerCase(ParamStr(i)) of
        'off': TextMode := TEXT_OFF;
        'auto': TextMode := TEXT_AUTO;
        'best': TextMode := TEXT_BEST;
      else
        begin
          Usage;
          Halt(1);
        end;
      end;
    end
    else if ParamStr(i) = '-l' then
    begin
      Inc(i);
      Preset := LowerCase(ParamStr(i));
      if Preset = 'fast' then
      begin
        BlockLog := 23; Coder := CODER_STATIC; NoSamples := False;
        TextMode := TEXT_AUTO;
      end
      else if Preset = 'compact' then
      begin
        BlockLog := 24; Coder := CODER_STATIC; NoSamples := False;
        TextMode := TEXT_AUTO;
      end
      else if Preset = 'max' then
      begin
        BlockLog := 24; Coder := CODER_ADAPTIVE; NoSamples := True;
        TextMode := TEXT_AUTO;
      end
      else
      begin
        Usage;
        Halt(1);
      end;
      BlockLogSet := False;
    end
    else if ParamStr(i) = '-S' then
    begin
      Inc(i);
      Segments := StrToIntDef(ParamStr(i), 1);
      if Segments < 1 then
        Segments := 1;
      if Segments > MAX_SEGMENTS then
        Segments := MAX_SEGMENTS;
      if Segments = 1 then
        Segments := 0;
    end
    else if ParamStr(i) = '-b' then
    begin
      Inc(i);
      if LowerCase(ParamStr(i)) = 'auto' then
      begin
        AutoBlock := True;
        BlockLogSet := False;
        Inc(i);
        Continue;
      end;
      { The block size is a power of two from 1 to 64 MiB. Anything else is
        an error: a silent fallback to 8 MiB would compress a file with a
        block size the caller did not ask for. }
      MB := StrToIntDef(ParamStr(i), 0);
      if not (MB in [1, 2, 4, 8, 16, 32, 64]) then
      begin
        WriteLn(StdErr,
          'error: -b takes 1, 2, 4, 8, 16, 32 or 64 (MiB), or auto');
        Halt(1);
      end;
      BlockLog := 20;
      while (1 shl BlockLog) < MB * 1024 * 1024 do
        Inc(BlockLog);
      BlockLogSet := True;
    end
    else if OutPath = '' then
      OutPath := ParamStr(i)
    else
    begin
      Usage;
      Halt(1);
    end;
    Inc(i);
  end;

  { -l max with no explicit -b: one 32 MiB block when the input fits in one,
    otherwise 16 MiB so the blocks stay independent and parallel. }
  if (Preset = 'max') and (not BlockLogSet) and (Cmd = 'c') then
  begin
    try
      with TFileStream.Create(InPath, fmOpenRead or fmShareDenyWrite) do
      try
        if Size <= Int64(32) * 1024 * 1024 then
          BlockLog := 25
        else
          BlockLog := 24;
      finally
        Free;
      end;
    except
      BlockLog := 24;
    end;
  end;

  if Threads < 0 then
    Threads := DefaultThreads;
  if Threads = 0 then
    Threads := CpuCount;

  { -b auto: one block per worker, never larger than the preset's block and
    never smaller than 1 MiB. A 16 MiB input on eight threads goes from two
    8 MiB blocks (two workers busy) to eight 2 MiB blocks (all of them). }
  if AutoBlock and (Cmd = 'c') then
  begin
    try
      with TFileStream.Create(InPath, fmOpenRead or fmShareDenyWrite) do
      try
        Target := Size div Threads;
      finally
        Free;
      end;
      if Target > 0 then
      begin
        Log := 20;
        while (Log < BlockLog) and ((Int64(1) shl Log) < Target) do
          Inc(Log);
        BlockLog := Log;
      end;
    except
      { Unreadable input: the preset block size stands and the error surfaces
        when the file is opened for real. }
    end;
  end;

  case Cmd of
    'c':
      begin
        if OutPath = '' then
          OutPath := DefaultOutput(InPath, True);
        Opts := DefaultOptions;
        Opts.BlockLog := BlockLog;
        Opts.Coder := Coder;
        Opts.UseSamples := not NoSamples;
        Opts.Text := TextMode;
        Opts.Digest := WithDigest;
        Opts.Segments := Segments;
        Halt(Ord(not DoCompress(InPath, OutPath, Opts)));
      end;
    'd':
      begin
        if OutPath = '' then
          OutPath := DefaultOutput(InPath, False);
        Halt(Ord(not DoDecompress(InPath, OutPath)));
      end;
    't':
      Halt(Ord(not DoTest(InPath)));
    'i':
      Halt(Ord(not DoInfo(InPath)));
    else
      begin
        Usage;
        Halt(1);
      end;
  end;
end.
