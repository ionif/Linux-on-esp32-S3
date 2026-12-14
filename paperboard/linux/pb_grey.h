// pb_grey.h - one 32-pixel word of the engine's 4-level grey drive (pb_console.c, ESC]pbgrey=N).
// Bit-sliced: every argument holds one bit for each of 32 pixels. Kept apart so the host tests
// (paperboard/tests/test_grey.c) run exactly this code.
//
// After the fast-grey mode of Caster (Wenting Zhang, github.com/Modos-Labs/Caster,
// rtl/pixel_processing.v), from its ideas, written afresh:
//  - t, gt: target. t = black side (1) or white side (0), gt = grey on that side
//    (black 1/0, dark grey 1/1, light grey 0/1, white 0/0).
//  - c, gc: what the pixel is driven toward / holds, the same way.
//  - a0, a1: push counter (2 bits); nonzero = being pushed this scan.
//  A pixel on the wrong side is pushed all the way to its target's side (count k), turning round at
//  once when its side flips (turn). Once there, if its target is grey, it gets a short push back
//  the other way (count g): dark grey from black, light grey from white. That push is not cut short
//  except by a side change. A grey pixel whose target is its side's full colour is pushed fully
//  again. all (pbrefresh): every idle pixel is pushed to its side again, then greyed again.
//  New pushes start on even scans only; count_down (odd scans, paced by pbgfxhold) counts down the
//  full pushes. The grey push counts single scans instead (measured on the panel: one pbgfxhold unit,
//  6 scans, nearly reached the other colour, and even 2 scans was too dark): it waits h scans first
//  (Caster's hold-off: a pixel reversed right after a full push swings much further), then drives
//  g scans. g+h is at most 3 (the 2-bit counter).
#ifndef PB_GREY_H
#define PB_GREY_H
#include <stdint.h>
#include <stdbool.h>
static inline void pb_grey_word(uint32_t t,uint32_t gt,uint32_t* c,uint32_t* gc,uint32_t* a0,uint32_t* a1,
                                bool even,bool turn,bool all,bool count_down,int k,int g,int h,
                                uint32_t* blk,uint32_t* wht) {
    uint32_t q0=*a0,q1=*a1,act=q0|q1,cw=*c,gcw=*gc;
    if(even) {
        uint32_t idle=~act, sd=t^cw;
        uint32_t mono=(turn?sd:(idle&sd))|(idle&gcw&~gt);   // to the side (or back to its full colour)
        if(all)mono|=idle;
        uint32_t grey=idle&~sd&~gcw&gt&~mono;               // at its side, target grey: short push
        uint32_t st=mono|grey;
        if(st) {
            cw=(cw&~mono)|(t&mono);
            gcw=(gcw&~mono)|grey;
            q0&=~st;q1&=~st;
            if(k&1)q0|=mono;
            if(k&2)q1|=mono;
            int gh=g+h>3?3:g+h;
            if(gh&1)q0|=grey;
            if(gh&2)q1|=grey;
            act=q0|q1;
        }
    }
    uint32_t dir=cw^gcw;   // 1 = push black (a grey push goes away from its side)
    uint32_t gp=act&gcw;   // grey push (or its wait): counts every scan, drives once count <= g
    uint32_t le=g>=3?~0u:g==2?~(q0&q1):~q1;
    uint32_t drv=(act&~gcw)|(gp&le);
    *blk=drv&dir;*wht=drv&~dir;
    uint32_t dm=(count_down?act:0)|gp;
    {uint32_t b1=dm&~q0;q0^=dm;q1^=b1;}   // count - 1 where counting
    *a0=q0;*a1=q1;*c=cw;*gc=gcw;
}
#endif
