/****************************************************************************
 *  This file is part of PPMd project                                       *
 *  Written and distributed to public domain by Dmitry Shkarin 1997,        *
 *  1999-2001                                                               *
 *  Contents: PPMII model description and encoding/decoding routines        *
 ****************************************************************************/
#include <string.h>
#include "PPMd.h"
#pragma hdrstop
#if defined(__GNUC__)
#pragma GCC optimize ("no-strict-aliasing")
#endif
#include "Coder.hpp"
#include "SubAlloc.hpp"

enum { UP_FREQ=5, INT_BITS=7, PERIOD_BITS=7, TOT_BITS=INT_BITS+PERIOD_BITS,
    INTERVAL=1 << INT_BITS, BIN_SCALE=1 << TOT_BITS, MAX_FREQ=124, O_BOUND=9 };

#pragma pack(1)
struct SEE2_CONTEXT { // SEE-contexts for PPM-contexts with masked symbols
    WORD Summ;
    BYTE Shift, Count;
    void init(UINT InitVal) { Summ=InitVal << (Shift=PERIOD_BITS-4); Count=7; }
    UINT getMean() {
        UINT RetVal=(Summ >> Shift);        Summ -= RetVal;
        return RetVal+(RetVal == 0);
    }
    void update() {
        if (Shift < PERIOD_BITS && --Count == 0) {
            Summ += Summ;                   Count=3 << Shift++;
        }
    }
} _PACK_ATTR;
struct PPM_CONTEXT {                 // Notes:
    BYTE NumStats, Flags;                   // 1. NumStats & NumMasked contain
    WORD SummFreq;                          //  number of symbols minus 1
    struct STATE {                          // 2. sizeof(WORD) > sizeof(BYTE)
        BYTE Symbol, Freq;                  // 3. contexts example:
        P32<PPM_CONTEXT> Successor;         // MaxOrder:
    } _PACK_ATTR;                           //  ABCD    context
    P32<STATE> Stats;                       //   BCD    suffix
    P32<PPM_CONTEXT> Suffix;
    STATE& oneState() const { return (STATE&) SummFreq; }
} _PACK_ATTR;
#pragma pack()
typedef char ppmd_state_size_check[sizeof(PPM_CONTEXT::STATE)==6 ? 1 : -1];
typedef char ppmd_ctx_size_check[sizeof(PPM_CONTEXT)==12 ? 1 : -1];

static BYTE NS2BSIndx[256], QTable[260];    // constants

inline void SWAP(PPM_CONTEXT::STATE& s1,PPM_CONTEXT::STATE& s2)
{
    WORD t1=(WORD&) s1;                     P32<PPM_CONTEXT> t2=s1.Successor;
    (WORD&) s1 = (WORD&) s2;                s1.Successor=s2.Successor;
    (WORD&) s2 = t1;                        s2.Successor=t2;
}
inline void StateCpy(PPM_CONTEXT::STATE& s1,const PPM_CONTEXT::STATE& s2)
{
    (WORD&) s1=(WORD&) s2;                  s1.Successor=s2.Successor;
}
struct PPMD_STARTUP { inline PPMD_STARTUP(); } PPMd_StartUp;
inline PPMD_STARTUP::PPMD_STARTUP()         // constants initialization
{
    UINT i, k, m, Step;
    for (i=0,k=1;i < N1     ;i++,k += 1)    Indx2Units[i]=k;
    for (k++;i < N1+N2      ;i++,k += 2)    Indx2Units[i]=k;
    for (k++;i < N1+N2+N3   ;i++,k += 3)    Indx2Units[i]=k;
    for (k++;i < N1+N2+N3+N4;i++,k += 4)    Indx2Units[i]=k;
    for (k=i=0;k < 128;k++) {
        i += (Indx2Units[i] < k+1);         Units2Indx[k]=i;
    }
    NS2BSIndx[0]=2*0;                       NS2BSIndx[1]=2*1;
    memset(NS2BSIndx+2,2*2,9);              memset(NS2BSIndx+11,2*3,256-11);
    for (i=0;i < UP_FREQ;i++)               QTable[i]=i;
    for (m=i=UP_FREQ, k=Step=1;i < 260;i++) {
        QTable[i]=m;
        if ( !--k ) { k = ++Step;           m++; }
    }
}

// Tabulated escapes for exponential symbol distribution
static const BYTE ExpEscape[16]={ 25,14, 9, 7, 5, 5, 4, 4, 4, 3, 3, 3, 2, 2, 2, 2 };
#define GET_MEAN(SUMM,SHIFT,ROUND) ((SUMM+(1 << (SHIFT-ROUND))) >> (SHIFT))

struct PpmdEngine : PpmdCoder, PpmdSubAlloc {
    SEE2_CONTEXT SEE2Cont[24][32], DummySEE2Cont;
    PPM_CONTEXT* MaxContext;
    PPM_CONTEXT::STATE* FoundState;      // found next state transition
    int  InitEsc, OrderFall, RunLength, InitRL, MaxOrder;
    BYTE CharMask[256], NumMasked, PrevSuccess, EscCount, PrintCount;
    WORD BinSumm[25][64];                // binary SEE-contexts
    UINT EscBlk[32];                     // prefix sums for ctx_decodeSymbol2
    MR_METHOD MRMethod;

    inline void MaskStates(PPM_CONTEXT::STATE* p, PPM_CONTEXT::STATE* pe, BYTE esc)
    {
        while (p+3 <= pe) {
            CharMask[p[0].Symbol]=esc;      CharMask[p[1].Symbol]=esc;
            CharMask[p[2].Symbol]=esc;      CharMask[p[3].Symbol]=esc;
            p += 4;
        }
        while (p <= pe) { CharMask[p->Symbol]=esc; p++; }
    }

    bool StartModelRare(int _MaxOrder,MR_METHOD _MRMethod)
    {
        UINT i, k, m;
        (DWORD&) DummySEE2Cont=PPMdSignature;
        memset(CharMask,0,sizeof(CharMask)); EscCount=PrintCount=1;
        if (_MaxOrder < 2) {                // we are in solid mode
            if ( !MaxContext ) return false;
            OrderFall=MaxOrder;
            for (PPM_CONTEXT* pc=MaxContext;pc->Suffix.o != 0;pc=pc->Suffix.get_nn(HeapStart))
                    OrderFall--;
            return true;
        }
        OrderFall=MaxOrder=_MaxOrder;       MRMethod=_MRMethod;
        InitSubAllocator();
        RunLength=InitRL=-((MaxOrder < 12)?MaxOrder:12)-1;
        MaxContext = (PPM_CONTEXT*) AllocContext();
        if ( !MaxContext ) return false;
        void* root_units = AllocUnits(256/2);
        if ( !root_units ) { MaxContext = NULL; return false; }
        MaxContext->Suffix.set(NULL, HeapStart);
        MaxContext->SummFreq=(MaxContext->NumStats=255)+2;
        MaxContext->Stats.set(root_units, HeapStart);
        PPM_CONTEXT::STATE *root_stats = MaxContext->Stats.get_nn(HeapStart);
        for (PrevSuccess=i=0;i < 256;i++) {
            root_stats[i].Symbol=i;         root_stats[i].Freq=1;
            root_stats[i].Successor.set(NULL, HeapStart);
        }
        static const WORD InitBinEsc[]={0x3CDD,0x1F3F,0x59BF,0x48F3,0x64A1,0x5ABC,0x6632,0x6051};
        for (i=m=0;m < 25;m++) {
            while (QTable[i] == m)          i++;
            for (k=0;k < 8;k++)
                    BinSumm[m][k]=BIN_SCALE-InitBinEsc[k]/(i+1);
            for (k=8;k < 64;k += 8)
                    memcpy(BinSumm[m]+k,BinSumm[m],8*sizeof(WORD));
        }
        for (i=m=0;m < 24;m++) {
            while (QTable[i+3] == m+3)      i++;
            SEE2Cont[m][0].init(2*i+5);
            for (k=1;k < 32;k++)            SEE2Cont[m][k]=SEE2Cont[m][0];
        }
        return true;
    }

    void ctx_refresh(PPM_CONTEXT* ctx, int OldNU, BOOL Scale)
    {
        int i=ctx->NumStats, EscFreq;
        PPM_CONTEXT::STATE* p = (PPM_CONTEXT::STATE*) ShrinkUnits(ctx->Stats.get_nn(HeapStart),OldNU,(i+2) >> 1);
        ctx->Stats.set(p, HeapStart);
        ctx->Flags=(ctx->Flags & (0x10+0x04*Scale))+0x08*(p->Symbol >= 0x40);
        EscFreq=ctx->SummFreq-p->Freq;
        ctx->SummFreq = (p->Freq=(p->Freq+Scale) >> Scale);
        do {
            EscFreq -= (++p)->Freq;
            ctx->SummFreq += (p->Freq=(p->Freq+Scale) >> Scale);
            ctx->Flags |= 0x08*(p->Symbol >= 0x40);
        } while ( --i );
        ctx->SummFreq += (EscFreq=(EscFreq+Scale) >> Scale);
    }

    PPM_CONTEXT* ctx_cutOff(PPM_CONTEXT* ctx, int Order)
    {
        int i, tmp;
        PPM_CONTEXT::STATE* p;
        if ( !ctx->NumStats ) {
            if ((BYTE*) (p=&ctx->oneState())->Successor.get_at(HeapStart) >= UnitsStart) {
                if (Order < MaxOrder) {
                    PrefetchData(p->Successor.get_at(HeapStart));
                    p->Successor.set(ctx_cutOff(p->Successor.get_nn(HeapStart), Order+1), HeapStart);
                } else {
                    p->Successor.set(NULL, HeapStart);
                }
                if (!p->Successor.o && Order > O_BOUND)
                        goto REMOVE;
                return ctx;
            } else {
    REMOVE:     SpecialFreeUnit(ctx);       return NULL;
            }
        }
        PPM_CONTEXT::STATE* st = ctx->Stats.get_nn(HeapStart);
        PrefetchData(st);
        st = (PPM_CONTEXT::STATE*) MoveUnitsUp(st, tmp=(ctx->NumStats+2) >> 1);
        ctx->Stats.set(st, HeapStart);
        for (p=st+(i=ctx->NumStats);p >= st;p--)
                if ((BYTE*) p->Successor.get_at(HeapStart) < UnitsStart) {
                    p->Successor.set(NULL, HeapStart); SWAP(*p,st[i--]);
                } else if (Order < MaxOrder) {
                    if (p > st) {
                        BYTE *nx = (BYTE*)p[-1].Successor.get_at(HeapStart);
                        if (nx >= UnitsStart) PrefetchData(nx);
                    }
                    p->Successor.set(ctx_cutOff(p->Successor.get_nn(HeapStart), Order+1), HeapStart);
                } else {
                    p->Successor.set(NULL, HeapStart);
                }
        if (i != ctx->NumStats && Order) {
            ctx->NumStats=i;                p=st;
            if (i < 0) { FreeUnits(p,tmp);  goto REMOVE; }
            else if (i == 0) {
                ctx->Flags=(ctx->Flags & 0x10)+0x08*(p->Symbol >= 0x40);
                StateCpy(ctx->oneState(),*p); FreeUnits(p,tmp);
                ctx->oneState().Freq=(ctx->oneState().Freq+11) >> 3;
            } else                          ctx_refresh(ctx,tmp,ctx->SummFreq > 16*i);
        }
        return ctx;
    }

    PPM_CONTEXT* ctx_removeBinConts(PPM_CONTEXT* ctx, int Order)
    {
        PPM_CONTEXT::STATE* p;
        if ( !ctx->NumStats ) {
            p=&ctx->oneState();
            if ((BYTE*) p->Successor.get_at(HeapStart) >= UnitsStart && Order < MaxOrder) {
                PrefetchData(p->Successor.get_at(HeapStart));
                p->Successor.set(ctx_removeBinConts(p->Successor.get_nn(HeapStart), Order+1), HeapStart);
            } else {
                p->Successor.set(NULL, HeapStart);
            }
            PPM_CONTEXT* sfx = ctx->Suffix.get_at(HeapStart);
            if (!p->Successor.o && (!sfx->NumStats || sfx->Flags == 0xFF)) {
                FreeUnits(ctx,1);           return NULL;
            } else                          return ctx;
        }
        PPM_CONTEXT::STATE* st = ctx->Stats.get_nn(HeapStart);
        PrefetchData(st);
        for (p=st+ctx->NumStats;p >= st;p--)
                if ((BYTE*) p->Successor.get_at(HeapStart) >= UnitsStart && Order < MaxOrder) {
                    PrefetchData(p->Successor.get_at(HeapStart));
                    p->Successor.set(ctx_removeBinConts(p->Successor.get_nn(HeapStart), Order+1), HeapStart);
                } else {
                    p->Successor.set(NULL, HeapStart);
                }
        return ctx;
    }

    void RestoreModelRare(PPM_CONTEXT* pc1,PPM_CONTEXT* MinContext,
            PPM_CONTEXT* FSuccessor)
    {
        PPM_CONTEXT* pc;
        PPM_CONTEXT::STATE* p;
        ppmd_note_ptext();
        pText=HeapStart;
        for (pc=MaxContext;pc != pc1;pc=pc->Suffix.get_at(HeapStart))
                if (--(pc->NumStats) == 0) {
                    PPM_CONTEXT::STATE* st = pc->Stats.get_nn(HeapStart);
                    pc->Flags=(pc->Flags & 0x10)+0x08*(st->Symbol >= 0x40);
                    p=st;                   StateCpy(pc->oneState(),*p);
                    SpecialFreeUnit(p);
                    pc->oneState().Freq=(pc->oneState().Freq+11) >> 3;
                } else
                        ctx_refresh(pc,(pc->NumStats+3) >> 1,FALSE);
        for ( ;pc != MinContext;pc=pc->Suffix.get_at(HeapStart))
                if ( !pc->NumStats )
                        pc->oneState().Freq -= pc->oneState().Freq >> 1;
                else if ((pc->SummFreq += 4) > 128+4*pc->NumStats)
                        ctx_refresh(pc,(pc->NumStats+2) >> 1,TRUE);
        if (MRMethod > MRM_FREEZE) {
            MaxContext=FSuccessor;          GlueCount += !(BList[1].Stamp & 1);
        } else if (MRMethod == MRM_FREEZE) {
            while ( MaxContext->Suffix.o )  MaxContext=MaxContext->Suffix.get_nn(HeapStart);
            ctx_removeBinConts(MaxContext,0); MRMethod=MR_METHOD(MRMethod+1);
            GlueCount=0;                    OrderFall=MaxOrder;
        } else if (MRMethod == MRM_RESTART || GetUsedMemory() < (SubAllocatorSize >> 1)) {
            StartModelRare(MaxOrder,MRMethod);
            EscCount=0;                     PrintCount=0xFF;
        } else {
            while ( MaxContext->Suffix.o )  MaxContext=MaxContext->Suffix.get_nn(HeapStart);
            do {
                ctx_cutOff(MaxContext,0);   ExpandTextArea();
            } while (GetUsedMemory() > 3*(SubAllocatorSize >> 2));
            GlueCount=0;                    OrderFall=MaxOrder;
        }
    }

    PPM_CONTEXT* _FASTCALL ReduceOrder(PPM_CONTEXT::STATE* p,PPM_CONTEXT* pc,const BYTE *hs)
    {
        PPM_CONTEXT::STATE* p1, * ps[MAX_O], ** pps=ps;
        PPM_CONTEXT* pc1=pc, * UpBranch = (PPM_CONTEXT*) pText;
        BYTE tmp, sym=FoundState->Symbol;
        *pps++ = FoundState;                FoundState->Successor.set(UpBranch, hs);
        OrderFall++;
        if ( p ) { pc=pc->Suffix.get_at(hs); PrefetchData(pc); goto LOOP_ENTRY; }
        for ( ; ; ) {
            if ( !pc->Suffix.o ) {
                if (MRMethod > MRM_FREEZE) {
    FROZEN:         do { (*--pps)->Successor.set(pc, hs); } while (pps != ps);
                    ppmd_note_ptext();
                    pText=HeapStart+1;      OrderFall=1;
                }
                return pc;
            }
            pc=pc->Suffix.get_nn(hs);
            if (pc->Suffix.o) PrefetchData(pc->Suffix.get_nn(hs));
            if ( pc->NumStats ) {
                if ((p=pc->Stats.get_nn(hs))->Symbol != sym)
                        do { tmp=p[1].Symbol; p++; } while (tmp != sym);
                tmp=2*(p->Freq < MAX_FREQ-9);
                p->Freq += tmp;             pc->SummFreq += tmp;
            } else { p=&(pc->oneState());   p->Freq += (p->Freq < 32); }
    LOOP_ENTRY:
            if ( p->Successor.o )           break;
            *pps++ = p;                     p->Successor.set(UpBranch, hs);
            OrderFall++;
        }
        if (MRMethod > MRM_FREEZE) {
            pc = p->Successor.get_at(hs);   goto FROZEN;
        } else if (p->Successor.get_at(hs) <= UpBranch) {
            p1=FoundState;                  FoundState=p;
            p->Successor.set(CreateSuccessors(FALSE,NULL,pc,hs), hs);
            FoundState=p1;
        }
        if (OrderFall == 1 && pc1 == MaxContext) {
            FoundState->Successor=p->Successor; ppmd_note_ptext(); pText--;
        }
        return p->Successor.get_at(hs);
    }

    void ctx_rescale(PPM_CONTEXT* ctx)
    {
        PPM_CONTEXT::STATE* st = ctx->Stats.get_nn(HeapStart);
        UINT OldNU, Adder, EscFreq, i=ctx->NumStats;
        PPM_CONTEXT::STATE tmp, * p1, * p;
        for (p=FoundState;p != st;p--)      SWAP(p[0],p[-1]);
        p->Freq += 4;                       ctx->SummFreq += 4;
        EscFreq=ctx->SummFreq-p->Freq;
        Adder=(OrderFall != 0 || MRMethod > MRM_FREEZE);
        ctx->SummFreq = (p->Freq=(p->Freq+Adder) >> 1);
        do {
            EscFreq -= (++p)->Freq;
            ctx->SummFreq += (p->Freq=(p->Freq+Adder) >> 1);
            if (p[0].Freq > p[-1].Freq) {
                StateCpy(tmp,*(p1=p));
                do StateCpy(p1[0],p1[-1]); while (tmp.Freq > (--p1)[-1].Freq);
                StateCpy(*p1,tmp);
            }
        } while ( --i );
        if (p->Freq == 0) {
            do { i++; } while ((--p)->Freq == 0);
            EscFreq += i;                   OldNU=(ctx->NumStats+2) >> 1;
            if ((ctx->NumStats -= i) == 0) {
                StateCpy(tmp,*st);
                tmp.Freq=(2*tmp.Freq+EscFreq-1)/EscFreq;
                if (tmp.Freq > MAX_FREQ/3)  tmp.Freq=MAX_FREQ/3;
                FreeUnits(st,OldNU);        StateCpy(ctx->oneState(),tmp);
                ctx->Flags=(ctx->Flags & 0x10)+0x08*(tmp.Symbol >= 0x40);
                FoundState=&ctx->oneState(); return;
            }
            st = (PPM_CONTEXT::STATE*) ShrinkUnits(st,OldNU,(ctx->NumStats+2) >> 1);
            ctx->Stats.set(st, HeapStart);
            ctx->Flags &= ~0x08;            i=ctx->NumStats;
            ctx->Flags |= 0x08*((p=st)->Symbol >= 0x40);
            do { ctx->Flags |= 0x08*((++p)->Symbol >= 0x40); } while ( --i );
        }
        ctx->SummFreq += (EscFreq -= (EscFreq >> 1));
        ctx->Flags |= 0x04;                 FoundState=st;
    }

    static inline PPM_CONTEXT::STATE* FindStateRest(PPM_CONTEXT::STATE* p0, UINT ns, BYTE sym)
    {
        if (ns <= 1) return p0 + 1;
        PPM_CONTEXT::STATE* pe = p0 + ns;
        PPM_CONTEXT::STATE* p = p0 + 1;
        while (p + 3 <= pe) {
            UINT m = ((p[0].Symbol == sym) ? 1u : 0u)
                   | ((p[1].Symbol == sym) ? 2u : 0u)
                   | ((p[2].Symbol == sym) ? 4u : 0u)
                   | ((p[3].Symbol == sym) ? 8u : 0u);
            if (m) {
                if (m & 1u) return p;
                if (m & 2u) return p + 1;
                if (m & 4u) return p + 2;
                return p + 3;
            }
            p += 4;
        }
        if (p < pe && p->Symbol != sym) {
            p++;
            if (p < pe && p->Symbol != sym) p++;
        }
        return p;
    }

    PPM_CONTEXT* _FASTCALL CreateSuccessors(BOOL Skip,PPM_CONTEXT::STATE* p,
            PPM_CONTEXT* pc,const BYTE *hs)
    {
        PPM_CONTEXT ct, * UpBranch=FoundState->Successor.get_at(hs);
        PrefetchData(UpBranch);
        PPM_CONTEXT::STATE* ps[MAX_O], ** pps=ps;
        UINT cf, s0;
        BYTE tmp, sym=FoundState->Symbol;
        if ( !Skip ) {
            *pps++ = FoundState;
            if ( !pc->Suffix.o )            goto NO_LOOP;
        }
        if ( p ) { pc=pc->Suffix.get_at(hs); PrefetchData(pc); goto LOOP_ENTRY; }
        do {
            pc=pc->Suffix.get_nn(hs);
            if (pc->Suffix.o) PrefetchData(pc->Suffix.get_nn(hs));
            if ( pc->NumStats ) {
                p=pc->Stats.get_nn(hs);
                PrefetchData(p);
                if (p->Symbol != sym)
                    p = FindStateRest(p, pc->NumStats, sym);
                tmp=(p->Freq < MAX_FREQ-9);
                p->Freq += tmp;             pc->SummFreq += tmp;
            } else {
                p=&(pc->oneState());
                p->Freq += (!pc->Suffix.get_nn(hs)->NumStats & (p->Freq < 24));
            }
    LOOP_ENTRY:
            if (p->Successor.get_at(hs) != UpBranch) {
                pc=p->Successor.get_at(hs);
                PrefetchData(pc);
                break;
            }
            *pps++ = p;
        } while ( pc->Suffix.o );
    NO_LOOP:
        if (pps == ps)                      return pc;
        if (pc->NumStats) PrefetchData(pc->Stats.get_nn(hs));
        ct.NumStats=0;                      ct.Flags=0x10*(sym >= 0x40);
        ct.oneState().Symbol=sym=*(BYTE*) UpBranch;
        ct.oneState().Successor.set(((BYTE*) UpBranch)+1, hs);
        ct.Flags |= 0x08*(sym >= 0x40);
        if ( pc->NumStats ) {
            p=pc->Stats.get_nn(hs);
            PrefetchData(p);
            if (p->Symbol != sym)
                p = FindStateRest(p, pc->NumStats, sym);
            s0=pc->SummFreq-pc->NumStats-(cf=p->Freq-1);
            ct.oneState().Freq=1+((2*cf <= s0)?(5*cf > s0):((cf+2*s0-3)/s0));
        } else
                ct.oneState().Freq=pc->oneState().Freq;
        do {
            PPM_CONTEXT* pc1 = (PPM_CONTEXT*) AllocContext();
            if ( !pc1 )                     return NULL;
            ((DWORD*) pc1)[0] = ((DWORD*) &ct)[0];
            ((DWORD*) pc1)[1] = ((DWORD*) &ct)[1];
            pc1->Suffix.set(pc, hs);        (*--pps)->Successor.set(pc=pc1, hs);
        } while (pps != ps);
        return pc;
    }

    inline void UpdateModel(PPM_CONTEXT* MinContext, const BYTE *hs)
    {
        PPM_CONTEXT::STATE* p=NULL;
        PPM_CONTEXT* Successor, * FSuccessor, * pc, * pc1=MaxContext;
        UINT ns1, ns, cf, sf, s0, FFreq=FoundState->Freq;
        BYTE Flag, sym, FSymbol=FoundState->Symbol;
        FSuccessor=FoundState->Successor.get_at(hs); pc=MinContext->Suffix.get_at(hs);
        if (FFreq < MAX_FREQ/4 && pc) {
            if ( pc->NumStats ) {
                p=pc->Stats.get_nn(hs);
                PrefetchData(p);
                if (p->Symbol != FSymbol) {
                    p = FindStateRest(p, pc->NumStats, FSymbol);
                    if (p[0].Freq >= p[-1].Freq) {
                        SWAP(p[0],p[-1]);   p--;
                    }
                }
                cf=2*(p->Freq < MAX_FREQ-9);
                p->Freq += cf;              pc->SummFreq += cf;
            } else { p=&(pc->oneState());   p->Freq += (p->Freq < 32); }
        }
        if (!OrderFall && FSuccessor) {
            FoundState->Successor.set(CreateSuccessors(TRUE,p,MinContext,hs), hs);
            if ( !FoundState->Successor.o ) goto RESTART_MODEL;
            MaxContext=FoundState->Successor.get_nn(hs); return;
        }
        *pText++ = FSymbol;                 Successor = (PPM_CONTEXT*) pText;
        ppmd_note_ptext();
        if (pText >= UnitsStart)            goto RESTART_MODEL;
        if ( FSuccessor ) {
            if ((BYTE*) FSuccessor < UnitsStart)
                    FSuccessor=CreateSuccessors(FALSE,p,MinContext,hs);
        } else
                    FSuccessor=ReduceOrder(p,MinContext,hs);
        if ( !FSuccessor )                  goto RESTART_MODEL;
        PrefetchData(FSuccessor);
        if ( !--OrderFall ) {
            Successor=FSuccessor;           ppmd_note_ptext(); pText -= (MaxContext != MinContext);
        } else if (MRMethod > MRM_FREEZE) {
            Successor=FSuccessor;           ppmd_note_ptext(); pText=HeapStart;
            OrderFall=0;
        }
        s0=MinContext->SummFreq-(ns=MinContext->NumStats)-FFreq;
        for (Flag=0x08*(FSymbol >= 0x40);pc1 != MinContext;pc1=pc1->Suffix.get_at(hs)) {
            if ((ns1=pc1->NumStats) != 0) {
                if ((ns1 & 1) != 0) {
                    p=(PPM_CONTEXT::STATE*) ExpandUnits(pc1->Stats.get_nn(hs),(ns1+1) >> 1);
                    if ( !p )               goto RESTART_MODEL;
                    pc1->Stats.set(p, hs);
                }
                pc1->SummFreq += (3*ns1+1 < ns);
            } else {
                p=(PPM_CONTEXT::STATE*) AllocUnits(1);
                if ( !p )                   goto RESTART_MODEL;
                StateCpy(*p,pc1->oneState()); pc1->Stats.set(p, hs);
                if (p->Freq < MAX_FREQ/4-1) p->Freq += p->Freq;
                else                        p->Freq  = MAX_FREQ-4;
                pc1->SummFreq=p->Freq+InitEsc+(ns > 2);
            }
            cf=2*FFreq*(pc1->SummFreq+6);   sf=s0+pc1->SummFreq;
            if (cf < 6*sf) {
                cf=1+(cf > sf)+(cf >= 4*sf);
                pc1->SummFreq += 4;
            } else {
                cf=4+(cf > 9*sf)+(cf > 12*sf)+(cf > 15*sf);
                pc1->SummFreq += cf;
            }
            p=pc1->Stats.get_nn(hs)+(++pc1->NumStats); p->Successor.set(Successor, hs);
            p->Symbol = FSymbol;            p->Freq = cf;
            pc1->Flags |= Flag;
        }
        MaxContext=FSuccessor;
        if (FSuccessor->NumStats) PrefetchData(FSuccessor->Stats.get_nn(hs));
        return;
    RESTART_MODEL:
        RestoreModelRare(pc1,MinContext,FSuccessor);
    }

#ifndef FREEARC_DECOMPRESS_ONLY
    inline void ctx_encodeBinSymbol(PPM_CONTEXT* ctx, int symbol)
    {
        BYTE indx=NS2BSIndx[ctx->Suffix.get_nn(HeapStart)->NumStats]+PrevSuccess+ctx->Flags;
        PPM_CONTEXT::STATE& rs=ctx->oneState();
        WORD& bs=BinSumm[QTable[rs.Freq-1]][indx+((RunLength >> 26) & 0x20)];
        if (rs.Symbol == symbol) {
            FoundState=&rs;                 rs.Freq += (rs.Freq < 196);
            SubRange.LowCount=0;            SubRange.HighCount=bs;
            bs += INTERVAL-GET_MEAN(bs,PERIOD_BITS,2);
            PrevSuccess=1;                  RunLength++;
        } else {
            SubRange.LowCount=bs;           bs -= GET_MEAN(bs,PERIOD_BITS,2);
            SubRange.HighCount=BIN_SCALE;   InitEsc=ExpEscape[bs >> 10];
            CharMask[rs.Symbol]=EscCount;
            NumMasked=PrevSuccess=0;        FoundState=NULL;
        }
    }
#endif

    inline void ctx_decodeBinSymbol(PPM_CONTEXT* ctx, const BYTE *hs, DWORD &l_low, DWORD &l_code, DWORD &l_range, SUBRANGE &sr)
    {
        BYTE indx=NS2BSIndx[ctx->Suffix.get_nn(hs)->NumStats]+PrevSuccess+ctx->Flags;
        PPM_CONTEXT::STATE& rs=ctx->oneState();
        WORD& bs=BinSumm[QTable[rs.Freq-1]][indx+((RunLength >> 26) & 0x20)];
        l_range >>= TOT_BITS;
        if (__builtin_expect((uint64_t)(l_code - l_low) < (uint64_t)bs * (uint64_t)l_range, 1)) {
            PrefetchData(rs.Successor.get_at(hs));
            FoundState=&rs;                 rs.Freq += (rs.Freq < 196);
            sr.LowCount=0;                  sr.HighCount=bs;
            bs += INTERVAL-GET_MEAN(bs,PERIOD_BITS,2);
            PrevSuccess=1;                  RunLength++;
        } else {
            sr.LowCount=bs;                 bs -= GET_MEAN(bs,PERIOD_BITS,2);
            sr.HighCount=BIN_SCALE;         InitEsc=ExpEscape[bs >> 10];
            CharMask[rs.Symbol]=EscCount;
            NumMasked=PrevSuccess=0;        FoundState=NULL;
        }
    }

    inline void ctx_update1(PPM_CONTEXT* ctx, PPM_CONTEXT::STATE* p)
    {
        (FoundState=p)->Freq += 4;          ctx->SummFreq += 4;
        if (p[0].Freq > p[-1].Freq) {
            SWAP(p[0],p[-1]);               FoundState=--p;
            if (p->Freq > MAX_FREQ)         ctx_rescale(ctx);
        }
    }

#ifndef FREEARC_DECOMPRESS_ONLY
    inline void ctx_encodeSymbol1(PPM_CONTEXT* ctx, int symbol)
    {
        PPM_CONTEXT::STATE* p=ctx->Stats.get_nn(HeapStart);
        UINT LoCnt, i=p->Symbol;            SubRange.scale=ctx->SummFreq;
        if (i == symbol) {
            PrevSuccess=(2*(SubRange.HighCount=p->Freq) >= SubRange.scale);
            (FoundState=p)->Freq += 4;      ctx->SummFreq += 4;
            RunLength += PrevSuccess;
            if (p->Freq > MAX_FREQ)         ctx_rescale(ctx);
            SubRange.LowCount=0;            return;
        }
        LoCnt=p->Freq;
        i=ctx->NumStats;                    PrevSuccess=0;
        while ((++p)->Symbol != symbol) {
            LoCnt += p->Freq;
            if (--i == 0) {
                if ( ctx->Suffix.o )        PrefetchData(ctx->Suffix.get_nn(HeapStart));
                SubRange.LowCount=LoCnt;    CharMask[p->Symbol]=EscCount;
                i=NumMasked=ctx->NumStats;  FoundState=NULL;
                do { CharMask[(--p)->Symbol]=EscCount; } while ( --i );
                SubRange.HighCount=SubRange.scale;
                return;
            }
        }
        SubRange.HighCount=(SubRange.LowCount=LoCnt)+p->Freq;
        ctx_update1(ctx, p);
    }
#endif

    inline void ctx_decodeSymbol1(PPM_CONTEXT* ctx, const BYTE *hs, DWORD &l_low, DWORD &l_code, DWORD &l_range, SUBRANGE &sr)
    {
        PPM_CONTEXT::STATE* const ps=ctx->Stats.get_nn(hs);
        PPM_CONTEXT::STATE* p=ps;
        PrefetchData(ctx->Suffix.get_at(hs));
        sr.scale=ctx->SummFreq;
        l_range /= sr.scale;
        UINT i, count, HiCnt=p->Freq;
        UINT n = l_code - l_low;
        if (__builtin_expect((uint64_t)n < (uint64_t)HiCnt * (uint64_t)l_range, 1)) {
            PrefetchData(p->Successor.get_at(hs));
            PrevSuccess=(2*(sr.HighCount=HiCnt) >= sr.scale);
            (FoundState=p)->Freq=(HiCnt += 4); ctx->SummFreq += 4;
            RunLength += PrevSuccess;
            if (__builtin_expect(HiCnt > MAX_FREQ, 0)) ctx_rescale(ctx);
            sr.LowCount=0;                  return;
        }
        count = n / l_range;
        i=ctx->NumStats;                    PrevSuccess=0;
        while ((HiCnt += (++p)->Freq) <= count)
            if (__builtin_expect(--i == 0, 0)) {
                sr.LowCount=HiCnt;          NumMasked=ctx->NumStats;
                FoundState=NULL;
                MaskStates(ps, ps+ctx->NumStats, EscCount);
                sr.HighCount=sr.scale;
                return;
            }
        PrefetchData(p->Successor.get_at(hs));
        sr.LowCount=(sr.HighCount=HiCnt)-p->Freq;
        ctx_update1(ctx, p);
    }

    inline void ctx_update2(PPM_CONTEXT* ctx, PPM_CONTEXT::STATE* p)
    {
        (FoundState=p)->Freq += 4;          ctx->SummFreq += 4;
        if (p->Freq > MAX_FREQ)             ctx_rescale(ctx);
        EscCount++;                         RunLength=InitRL;
    }

    inline SEE2_CONTEXT* ctx_makeEscFreq2(PPM_CONTEXT* ctx, const BYTE *hs, SUBRANGE &sr)
    {
        BYTE* pb=(BYTE*) ctx->Stats.get_nn(hs); UINT t=2*ctx->NumStats;
        PrefetchData(pb);                   PrefetchData(pb+t);
        PrefetchData(pb += 2*t);            PrefetchData(pb+t);
        SEE2_CONTEXT* psee2c;
        if (ctx->NumStats != 0xFF) {
            t=ctx->Suffix.get_nn(hs)->NumStats;
            psee2c=SEE2Cont[QTable[ctx->NumStats+2]-3]+(ctx->SummFreq > 11*(ctx->NumStats+1));
            psee2c += 2*(2*ctx->NumStats < t+NumMasked)+ctx->Flags;
            sr.scale=psee2c->getMean();
        } else {
            psee2c=&DummySEE2Cont;          sr.scale=1;
        }
        return psee2c;
    }

#ifndef FREEARC_DECOMPRESS_ONLY
    inline void ctx_encodeSymbol2(PPM_CONTEXT* ctx, int symbol)
    {
        SEE2_CONTEXT* psee2c=ctx_makeEscFreq2(ctx, HeapStart, SubRange);
        PPM_CONTEXT::STATE* p=ctx->Stats.get_nn(HeapStart), * pe=p+ctx->NumStats, * found=NULL;
        UINT LoCnt=0, Tot=0;
        const BYTE Esc=EscCount;
        /* "Freq * (masked ? 0 : 1)" instead of "Freq & -(masked ? 0 : 1)":
           one instruction less per state in the hottest encoder loop, and no
           branch. A conditional move here (the branch GCC builds from it)
           costs 26% more cycles, so keep this expression branchless. */
        do {
            UINT Sym=p->Symbol;
            UINT f=p->Freq * (UINT)(CharMask[Sym] != Esc);
            if (Sym == (UINT)symbol) { found=p; LoCnt=Tot; }
            Tot += f;
            CharMask[Sym]=Esc;
        } while (++p <= pe);
        if ( !found ) {
            SubRange.HighCount=(SubRange.scale += (SubRange.LowCount=Tot));
            psee2c->Summ += SubRange.scale; NumMasked = ctx->NumStats;
            return;
        }
        SubRange.LowCount=LoCnt;            SubRange.HighCount=LoCnt+found->Freq;
        SubRange.scale += Tot;
        psee2c->update();                   ctx_update2(ctx, found);
    }
#endif

    inline __attribute__((always_inline)) uint64_t ctx_decodeSymbol2(PPM_CONTEXT* ctx, const BYTE *hs, DWORD l_diff, DWORD l_range)
    {
        SUBRANGE sr;
        PrefetchData(ctx->Suffix.get_at(hs));
        SEE2_CONTEXT* psee2c=ctx_makeEscFreq2(ctx, hs, sr);
        PPM_CONTEXT::STATE* const ps=ctx->Stats.get_nn(hs), * pe=ps+ctx->NumStats;
        const BYTE Esc=EscCount;
        UINT *blk=EscBlk, * bp=blk;
        UINT Tot=0;
        PPM_CONTEXT::STATE* p=ps;
        #define PPMD_MASKED_FREQ(q) ((UINT)(q)->Freq * (UINT)(CharMask[(q)->Symbol] != Esc))
        #define PPMD_MASKED_SUM8(q) \
            (((PPMD_MASKED_FREQ(q)     +PPMD_MASKED_FREQ((q)+1)) + (PPMD_MASKED_FREQ((q)+2)+PPMD_MASKED_FREQ((q)+3))) + \
             ((PPMD_MASKED_FREQ((q)+4)+PPMD_MASKED_FREQ((q)+5)) + (PPMD_MASKED_FREQ((q)+6)+PPMD_MASKED_FREQ((q)+7))))
        for (; p+15 <= pe; p += 16) {
            Tot += PPMD_MASKED_SUM8(p);     *bp++ = Tot;
            Tot += PPMD_MASKED_SUM8(p+8);   *bp++ = Tot;
        }
        for (; p <= pe; p++)  Tot += PPMD_MASKED_FREQ(p);
        sr.scale += Tot;
        l_range /= sr.scale;
        DWORD low_add, new_range;
        UINT count = l_diff / l_range;
        if (count < Tot) {
            UINT nb=(UINT)(bp-blk), bi=0;
            while (bi < nb && blk[bi] <= count) bi++;
            p = ps + (bi << 3);
            UINT HiCnt = bi ? blk[bi-1] : 0;
            for (;;) {
                HiCnt += PPMD_MASKED_FREQ(p);
                if (HiCnt > count) break;
                p++;
            }
            PrefetchData(p->Successor.get_at(hs));
            DWORD freq = p->Freq;
            low_add = l_range * (HiCnt - freq);
            new_range = l_range * freq;
            psee2c->update();               ctx_update2(ctx, p);
        } else {
            low_add = l_range * Tot;
            new_range = l_range * (sr.scale - Tot);
            NumMasked = ctx->NumStats;
            MaskStates(ps, pe, Esc);
            psee2c->Summ += sr.scale;
        }
        #undef PPMD_MASKED_SUM8
        #undef PPMD_MASKED_FREQ
        return ((uint64_t)new_range << 32) | (uint64_t)low_add;
    }

#ifndef FREEARC_DECOMPRESS_ONLY
    /* Same bytes as ARI_ENC_NORMALIZE (Coder.hpp): the fast path in
       PRIME_STREAM::encNormalize first, then the macro for the flush case.
       If the macro ever changes, encNormalize must change with it. */
    inline void encNormalizeLocal(_PPMD_FILE *stream)
    {
        if ( !stream->encNormalize(low, range, (DWORD)TOP, (DWORD)BOT) )
            ARI_ENC_NORMALIZE(stream);
    }
#endif

    inline void ClearMask(_PPMD_FILE* EncodedFile,_PPMD_FILE* DecodedFile)
    {
        EscCount=1;                         memset(CharMask,0,sizeof(CharMask));
        if (++PrintCount == 0)              PrintInfo(DecodedFile,EncodedFile);
    }

#ifndef FREEARC_DECOMPRESS_ONLY
    void EncodeFile(_PPMD_FILE* EncodedFile,_PPMD_FILE* DecodedFile,
                    int _MaxOrder,MR_METHOD _MRMethod)
    {
        ariInitEncoder();
        if (!StartModelRare(_MaxOrder,_MRMethod)) {
            EncodedFile->setErr(FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
            return;
        }
        const BYTE * const hs = HeapStart;
        for (PPM_CONTEXT* MinContext; ; ) {
            BYTE ns=(MinContext=MaxContext)->NumStats;
            int c = _PPMD_E_GETC(DecodedFile);
            if ( ns ) {
                ctx_encodeSymbol1(MinContext, c); ariEncodeSymbol();
            } else {
                ctx_encodeBinSymbol(MinContext, c); ariShiftEncodeSymbol(TOT_BITS);
            }
            while ( !FoundState ) {
                encNormalizeLocal(EncodedFile);
                do {
                    OrderFall++;            MinContext=MinContext->Suffix.get_at(hs);
                    PrefetchData(MinContext);
                    if ( !MinContext )      goto STOP_ENCODING;
                } while (MinContext->NumStats == NumMasked);
                ctx_encodeSymbol2(MinContext, c); ariEncodeSymbol();
            }
            {
                PPM_CONTEXT *succ = FoundState->Successor.get_at(hs);
                PrefetchData(succ);
                if (!OrderFall && (BYTE*) succ >= UnitsStart) {
                    MaxContext=FoundState->Successor.get_nn(hs);
                    if (MaxContext->NumStats) PrefetchData(MaxContext->Stats.get_nn(hs));
                } else {
                    if (MinContext->Suffix.o) PrefetchData(MinContext->Suffix.get_nn(hs));
                    UpdateModel(MinContext, hs); PrefetchData(MaxContext);
                    if (MaxContext && MaxContext->NumStats) PrefetchData(MaxContext->Stats.get_nn(hs));
                    if (EscCount == 0)          ClearMask(EncodedFile,DecodedFile);
                }
            }
            encNormalizeLocal(EncodedFile);
            if( _PPMD_ERROR_CODE(DecodedFile)<0 || _PPMD_ERROR_CODE(EncodedFile)<0 ) return;
        }
    STOP_ENCODING:
        ARI_FLUSH_ENCODER(EncodedFile);     PrintInfo(DecodedFile,EncodedFile);
    }
#endif

    void DecodeFile(_PPMD_FILE* DecodedFile,_PPMD_FILE* EncodedFile,
                    int _MaxOrder,MR_METHOD _MRMethod)
    {
        DWORD l_low = 0, l_code = 0, l_range = (DWORD)-1;
        for (UINT i = 0; i < 4; i++)
            l_code = (l_code << 8) | _PPMD_D_GETC(EncodedFile);
        SUBRANGE sr;
        if (!StartModelRare(_MaxOrder,_MRMethod)) {
            DecodedFile->setErr(FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
            return;
        }
        const BYTE * const hs = HeapStart;
        PPM_CONTEXT* MinContext=MaxContext;
        for (BYTE ns=MinContext->NumStats; ; ) {
            if ( ns )
                ctx_decodeSymbol1(MinContext, hs, l_low, l_code, l_range, sr);
            else
                ctx_decodeBinSymbol(MinContext, hs, l_low, l_code, l_range, sr);
            ariRemoveSubrangeLocal(l_low, l_range, sr);
            while ( !FoundState ) {
                ariDecNormalizeLocal(l_low, l_code, l_range, EncodedFile);
                do {
                    OrderFall++;
                    MinContext=MinContext->Suffix.get_at(hs);
                    PrefetchData(MinContext);
                    if ( !MinContext )      goto STOP_DECODING;
                } while (MinContext->NumStats == NumMasked);
                uint64_t r2 = ctx_decodeSymbol2(MinContext, hs, l_code - l_low, l_range);
                l_low += (DWORD)r2;
                l_range = (DWORD)(r2 >> 32);
            }
            BYTE sym_out = FoundState->Symbol;
            PPM_CONTEXT *succ = FoundState->Successor.get_at(hs);
            if (!OrderFall && (BYTE*) succ >= UnitsStart) {
                PrefetchData(succ);
                _PPMD_D_PUTC(sym_out, DecodedFile);
                ariDecNormalizeLocal(l_low, l_code, l_range, EncodedFile);
                MaxContext = succ;
                if (MaxContext->NumStats) PrefetchData(MaxContext->Stats.get_nn(hs));
            } else {
                if (MinContext->Suffix.o) PrefetchData(MinContext->Suffix.get_nn(hs));
                PrefetchData(succ);
                _PPMD_D_PUTC(sym_out, DecodedFile);
                ariDecNormalizeLocal(l_low, l_code, l_range, EncodedFile);
                UpdateModel(MinContext, hs);
                PrefetchData(MaxContext);
                if (EscCount == 0) ClearMask(EncodedFile, DecodedFile);
            }
            ns=(MinContext=MaxContext)->NumStats;
            if( _PPMD_ERROR_CODE(DecodedFile)<0 || _PPMD_ERROR_CODE(EncodedFile)<0 ) return;
        }
    STOP_DECODING:
        PrintInfo(DecodedFile,EncodedFile);
    }
};
