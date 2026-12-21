{
  tvct.kernels.pas - bindings for the C decode kernels (src/c/tvct_kernels.c).

  The inverse BWT lives in C so it can be tuned and given assembly where it
  pays; the Pascal implementation in tvct.bwt stays as the reference used by
  the tests.
}
unit tvct.kernels;

{$mode objfpc}{$H+}
{$LINKLIB tvctkern}
{$IFDEF WINDOWS}{$LINKLIB msvcrt}{$ENDIF}

interface

{ Lf is the caller's LF table, N + 1 entries of four bytes, and nothing is
  written without it. }
procedure kernel_bwt_inverse(const Bwt: PByte; N, Primary: Int32;
  const Samples: PInt32; NSamples, SampleRate: Int32; Lf: PByte;
  Outp: PByte); cdecl;
  external name 'tvct_bwt_inverse';

{ Same, with the output written over the input: Buf is the BWT on entry and
  the inverted block on exit. }
procedure kernel_bwt_inverse_inplace(Buf: PByte; N, Primary: Int32;
  const Samples: PInt32; NSamples, SampleRate: Int32; Lf: PByte); cdecl;
  external name 'tvct_bwt_inverse_inplace';

implementation

end.
