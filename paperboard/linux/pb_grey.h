// pb_grey.h - one 32-pixel word of the engine's 4-level grey drive (pb_console.c, ESC]pbgrey=N).
// Bit-sliced: every argument holds one bit for each of 32 pixels. Kept apart so the host tests
// (paperboard/tests/test_grey.c) run exactly this code.
//
// After the fast-grey mode of Caster (Wenting Zhang, github.com/Modos-Labs/Caster,
// rtl/pixel_processing.v), from its ideas, written afresh:
//  - t, gt: target: black 1/0, dark grey 1/1, light grey 0/1, white 0/0.
//  - c: the side the pixel is driven toward / holds (1 black); gc: it has had its grey push. For a
//    grey pixel (gc=1) the side is always white, so c records which grey instead (1 dark).
//    Both greys sit on the white side: measured on the PaperS3, a short white push straight after
//    black swung back to almost white even after a 2-scan wait, while short black pushes from white
//    gave usable greys (1 scan light grey, 2 scans dark grey). Caster pushes dark grey from black;
//    this panel/drive did not allow that.
//  - a0, a1: push counter (2 bits); nonzero = being pushed this scan.
//  A pixel on the wrong side is pushed all the way to its target's side (count k), turning round at
//  once when its side flips (turn). Once there, if its target is grey, it gets a short black push:
//  g scans for light grey, 2g for dark grey. That push is not cut short
//  except by a side change. A grey pixel whose target is its side's full colour is pushed fully
//  again. all (pbrefresh): every idle pixel is pushed to its side again, then greyed again.
//  New pushes start on even scans only; count_down (odd scans, paced by pbgfxhold) counts down the
//  full pushes. The grey push counts single scans instead (measured on the panel: one pbgfxhold unit,
//  6 scans, nearly reached the other colour, and even 2 scans was too dark): it waits h scans first
//  (Caster's hold-off: a pixel reversed right after a full push swings much further), then drives.
//  Push plus wait is at most 3 scans (the 2-bit counter); the wait is cut first.
#ifndef PB_GREY_H
#define PB_GREY_H
#include <stdint.h>
#include <stdbool.h>
static inline void pb_grey_word(uint32_t t,uint32_t gt,uint32_t* c,uint32_t* gc,uint32_t* a0,uint32_t* a1,
                                bool even,bool turn,bool all,bool count_down,int k,int kg,bool kg_tick,int g,int h,
                                uint32_t* blk,uint32_t* wht) {
    uint32_t q0=*a0,q1=*a1,act=q0|q1,cw=*c,gcw=*gc;
    if(even) {
        uint32_t side=t&~gt;                                // greys live on the white side
        uint32_t idle=~act;
        uint32_t sd=~gcw&(side^cw);                         // on the wrong side
        uint32_t gw=gcw&(~gt|(t^cw));                       // grey, but not (this) grey any more
        uint32_t mono=(turn?sd:(idle&sd))|(idle&gw);        // to the side (white again for a grey change)
        if(all)mono|=idle;
        uint32_t grey=idle&~gcw&~(side^cw)&gt&~mono;        // white, target grey: short black push
        uint32_t st=mono|grey;
        if(st) {
            cw=(cw&~mono)|(side&mono);
            gcw=(gcw&~mono)|grey;
            cw|=grey&t;                                     // which grey
            q0&=~st;q1&=~st;
            // Pixels heading for a grey get a short push to white of kg counts, ticked by kg_tick (every
            // scan, or every odd scan for 4 or 6 scans): measured on the panel, a black pixel pushed to white for 18 scans, or
            // even 6, then took a grey push much less than white that had been resting.
            uint32_t mb=mono&~gt, mg=mono&gt;
            if(k&1)q0|=mb;
            if(k&2)q1|=mb;
            if(kg&1)q0|=mg;
            if(kg&2)q1|=mg;
            int gl=g>3?3:g, gd=2*g>3?3:2*g;
            int hl=gl+h>3?3-gl:h, hd=gd+h>3?3-gd:h;
            uint32_t lg=grey&~t, dg=grey&t;                  // light grey, dark grey
            if((gl+hl)&1)q0|=lg;
            if((gl+hl)&2)q1|=lg;
            if((gd+hd)&1)q0|=dg;
            if((gd+hd)&2)q1|=dg;
            act=q0|q1;
        }
    }
    uint32_t dir=cw|gcw;   // 1 = push black (every grey push is a black push from white)
    uint32_t gp=act&gcw;   // grey push (or its wait): counts every scan, drives once count <= its length
    int gl=g>3?3:g, gd=2*g>3?3:2*g;
    uint32_t lel=gl>=3?~0u:gl==2?~(q0&q1):~q1, led=gd>=3?~0u:gd==2?~(q0&q1):~q1;
    uint32_t le=(cw&led)|(~cw&lel);
    uint32_t drv=(act&~gcw)|(gp&le);
    *blk=drv&dir;*wht=drv&~dir;
    // The wait before a grey push counts in the slow units of the full push (pbgfxhold pairs, ~40 ms):
    // on the panel, a pixel just pushed black-to-white hardly moved with a 1-scan black push after a
    // 1-scan wait, while white that had rested gave light grey. The push itself counts single scans.
    uint32_t mw=kg_tick?act&~gcw&gt:0;   // push to white before a grey: counts when kg_tick (each scan, or each pair)
    uint32_t dm=(count_down?act:0)|(gp&le)|mw;
    {uint32_t b1=dm&~q0;q0^=dm;q1^=b1;}   // count - 1 where counting
    *a0=q0;*a1=q1;*c=cw;*gc=gcw;
}
#endif
