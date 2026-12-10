// doomgeneric platform for the M5Stack PaperS3 panel window (Linux side, GPL-2.0 like doomgeneric).
//
// Video: doomgeneric renders 320x200 palette indices (CMAP256). Each shown frame goes through the
// method that won the comparison in dithering/README.md (row 6): palette -> luma, levels stretched
// so the frame's 2nd-98th percentile spans black..white (smoothed across frames), gamma, a 3x3
// unsharp mask at source resolution, bilinear 1.5x to 480x300, Atkinson error diffusion, every
// pixel doubled to 2x2 and the top 60 rows cropped: 960x540, the whole screen held sideways. Sent to
// the core-0 engine in pixel mode: "ESC _ p x" column packets for the columns that changed, then
// ESC]pbsync (the engine shows the newest finished frame once the previous one has settled, about
// 6 frames/s at the default 6 pushes). Pacing (ESC]pbgfxack=1): core 0 reports each frame it starts
// driving (ESC G !, or ESC G . if nothing changed), and Doom converts the next frame so that it
// arrives as that drive ends (DOOM_DRIVE_MS, default 125, minus the measured conversion and send
// time): one frame per drive, from the newest game state, instead of frames waiting in the queue.
// When the reports say the panel takes frames at once (ESC G ., per-pixel drive) every rendered
// frame is converted. Without reports (older firmware) frames are converted every DOOM_FRAME_MS (default 120), and at
// once after a key or pad event.
// Touch buttons are drawn over it: a row at the top and an arrow cross at the bottom left.
//
// Input: stdin (the epd-shell PTY when started from the panel, or the USB console). Doom turns the
// top row into a game pad (ESC]pbpad=1): held buttons, press and release reported by core 0
// as ESC G <'a'+id> / ESC G <'A'+id>, several at once. Plain keys (USB console, or the keyboard if
// the pad is off) are still accepted; each is held for DOOM_HOLD_MS (default 180) and released.
//   arrows move/turn  f fire  space use/open  , . strafe  Enter menu select  Esc menu  Tab map
//   1-7 weapons  y n menu answers; any other printable key goes through as itself.
//
// Environment: DOOM_GAMMA (default 0.8, after the levels stretch; lower = brighter), DOOM_FRAME_MS,
// DOOM_DRIVE_MS, DOOM_HOLD_MS, DOOM_PROFILE (1: per-stage conversion times at exit). At exit Doom prints frame and timing counts to stderr and /tmp/doom.stats.
// Defaults: without -iwad Doom runs in /home/doom (DOOMWADDIR) and finds the IWAD there; the zone is
// 2048 KiB in all unless -kb or -mb is given (no MMU: -kb takes it in chunks of up to 1 MB; see
// doomgeneric-papers3.patch).
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "doomgeneric.h"
#include "doomkeys.h"
#include "i_video.h"
#include "m_controls.h"

#define W 480                // conversion width and height (1.5x Doom's 320x200)
#define PIC_H 300
#define CROP 30              // converted rows dropped at the top: 270 left, doubled to 540
#define LH (PIC_H-CROP)      // picture rows, half resolution
#define LWORDS (2*W/32)      // a screen row: 960 pixels
#define LBYTES (4*LWORDS)
#define MAXPKT 512
#define HDR 10

static int epd=-1;
static struct termios saved;
static int raw;
// The screen held sideways, at half the rows: fb[y] is screen rows 2y and 2y+1, bit x = pixel x of
// 960, 1 = black. A screen row is one portrait column of the panel with its bits in the same order,
// so packets need no bit transposing.
static uint32_t fb[LH][LWORDS], shown[LH][LWORDS];
static unsigned char luma[256];          // palette index -> gray 0..255 (255 = white)
static unsigned char tone[256];          // palette index -> gray after levels + gamma, this frame
static int luma_valid, lv_lo=-1, lv_hi;  // levels, smoothed (x16)
static double gam=0.8;
#define GAMMA_STEPS 1024
static unsigned char gamma_lut[GAMMA_STEPS+1];   // t in 0..1 (x GAMMA_STEPS) -> pow(t,gam)*255
static unsigned frame_ms=120, hold_ms=180, last_frame;
static struct timespec t_start;
static int prof;                         // DOOM_PROFILE: per-stage conversion times
static int kick;                         // an input event arrived: convert the next frame at once
// Pacing by the panel's reports: paced once one arrives; in_flight = a frame sent and not yet
// reported; ready_at = when the panel should be ready for the next one; lead_ms = conversion +
// send time (smoothed), so conversion starts that long before ready_at.
static int paced, in_flight;
static int free_run;   // the panel takes frames at once (ESC G .: per-pixel drive): convert every frame
static uint32_t ready_at, sent_at, lead_ms=80, drive_ms=125;
// Stats (printed at exit): converted frames, conversion and flush time, bytes sent, and the time
// from an input event to the end of the next frame's flush.
static unsigned st_frames, st_kicked, st_events, st_lag_n, st_sb_reused;
static unsigned long long st_conv_us, st_flush_us, st_bytes, st_lag_us, st_lag_max;
static unsigned long long ev_at;         // time of the oldest input event not yet in a sent frame
static unsigned long long now_us(void) {
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    return (unsigned long long)t.tv_sec*1000000ull+(unsigned long long)t.tv_nsec/1000u;
}
static void print_stats(FILE* f) {
    double secs=(now_us()-((unsigned long long)t_start.tv_sec*1000000ull+(unsigned long long)t_start.tv_nsec/1000u))/1e6;
    unsigned n=st_frames?st_frames:1;
    fprintf(f,"doom: %u frames converted in %.1f s (%.1f/s), %u right after input\n",st_frames,secs,st_frames/secs,st_kicked);
    fprintf(f,"doom: convert %.1f ms, send %.1f ms, %.1f KB per frame (averages); status bar reused in %u\n",
            st_conv_us/1000.0/n,st_flush_us/1000.0/n,st_bytes/1024.0/n,st_sb_reused);
    if(st_lag_n)fprintf(f,"doom: input event -> frame sent: %.0f ms average, %.0f ms worst (%u events)\n",
            st_lag_us/1000.0/st_lag_n,st_lag_max/1000.0,st_events);
}


static void put(const void* p,size_t n) {
    while(n){ssize_t r=write(epd,p,n);if(r<0&&errno==EINTR)continue;if(r<=0)return;p=(const char*)p+r;n-=(size_t)r;}
}
static void ctl(const char* s){put(s,strlen(s));}
static void prof_bench(void);
static void restore(void) {
    int was=epd>=0;
    if(epd>=0){ctl("\033]pbgfx=0\007");close(epd);epd=-1;}
    if(raw){tcsetattr(STDIN_FILENO,TCSANOW,&saved);raw=0;}
    if(was) {
        print_stats(stderr);
        FILE* f=fopen("/tmp/doom.stats","w");
        if(f){print_stats(f);fclose(f);}
        prof_bench();
    }
}
static void on_signal(int s){(void)s;restore();_exit(1);}

void DG_Init(void) {
    const char* e;
    if((e=getenv("DOOM_GAMMA")))gam=atof(e);
    if((e=getenv("DOOM_FRAME_MS")))frame_ms=(unsigned)atoi(e);
    if((e=getenv("DOOM_HOLD_MS")))hold_ms=(unsigned)atoi(e);
    if((e=getenv("DOOM_DRIVE_MS")))drive_ms=(unsigned)atoi(e);
    if((e=getenv("DOOM_PROFILE")))prof=atoi(e)!=0;
    clock_gettime(CLOCK_MONOTONIC,&t_start);
    for(int i=0;i<=GAMMA_STEPS;++i)gamma_lut[i]=(unsigned char)(pow((double)i/GAMMA_STEPS,gam)*255.0+0.5);
    epd=open("/dev/epd",O_WRONLY);
    if(epd<0){perror("doom: /dev/epd");exit(1);}
    if(isatty(STDIN_FILENO)&&!tcgetattr(STDIN_FILENO,&saved)) {
        struct termios t=saved;
        t.c_lflag&=~(ICANON|ECHO|ISIG);t.c_iflag&=~(ICRNL|IXON);t.c_cc[VMIN]=0;t.c_cc[VTIME]=0;
        raw=!tcsetattr(STDIN_FILENO,TCSANOW,&t);
    }
    atexit(restore);
    signal(SIGINT,on_signal);signal(SIGTERM,on_signal);signal(SIGHUP,on_signal);
    ctl("\033]pbgfx=3\007");   // full screen, starts white; shown[] matches
    ctl("\033]pbpad=1\007");
    ctl("\033]pbgfxack=1\007");   // frame reports for pacing (ignored by older firmware)   // game pad along the top (pbgfx=0 at exit restores the keyboard)
}

static void build_luma(void) {
    for(int i=0;i<256;++i) {
        double y=(0.299*colors[i].r+0.587*colors[i].g+0.114*colors[i].b)/255.0;
        luma[i]=(unsigned char)(y*255.0+0.5);
    }
    luma_valid=1;
}

// Changed rows go out as panel columns: row y is portrait columns 538-2y and 539-2y. Neighbouring
// rows share a packet while it fits.
static void flush(void) {
    unsigned char pkt[MAXPKT];
    int y=0;
    while(y<LH) {
        if(!memcmp(fb[y],shown[y],LBYTES)){++y;continue;}
        int lo=LBYTES,hi=-1,y1=y;
        while(y1<LH && memcmp(fb[y1],shown[y1],LBYTES)) {
            const unsigned char *f=(const unsigned char*)fb[y1], *o=(const unsigned char*)shown[y1];
            int l=0,h=LBYTES-1;
            while(f[l]==o[l])++l;
            while(f[h]==o[h])--h;
            int nlo=l<lo?l:lo, nhi=h>hi?h:hi;
            if(2*(y1-y+1)*(nhi-nlo+1)>MAXPKT-HDR)break;
            lo=nlo;hi=nhi;++y1;
        }
        int nb=hi-lo+1,nr=y1-y,nc=2*nr,x0=540-2*y1;
        pkt[0]=0x1b;pkt[1]='_';pkt[2]='p';pkt[3]='x';
        pkt[4]=(unsigned char)x0;pkt[5]=(unsigned char)(x0>>8);pkt[6]=(unsigned char)lo;pkt[7]=(unsigned char)nb;
        pkt[8]=(unsigned char)nc;pkt[9]=(unsigned char)(nc>>8);
        unsigned char* p=pkt+HDR;
        for(int r=y1-1;r>=y;--r) {   // ascending columns = descending rows
            const unsigned char* f=(const unsigned char*)fb[r]+lo;
            memcpy(p,f,(size_t)nb);memcpy(p+nb,f,(size_t)nb);p+=2*nb;
            memcpy(shown[r],fb[r],LBYTES);
        }
        put(pkt,HDR+(size_t)nc*nb);
        st_bytes+=HDR+(size_t)nc*nb;
        y=y1;
    }
    ctl("\033]pbsync\007");
}

#define SW DOOMGENERIC_RESX
#define SH DOOMGENERIC_RESY
// Levels: the frame's 2nd and 98th percentile gray, eased across frames so brightness does not
// pump; then the per-index tone table.
static void build_tone(const uint8_t* src) {
    static unsigned cnt[256], hist[256];
    memset(cnt,0,sizeof(cnt));memset(hist,0,sizeof(hist));
    for(int i=0;i<SW*SH;++i)++cnt[src[i]];
    for(int i=0;i<256;++i)hist[luma[i]]+=cnt[i];
    unsigned acc=0,lo=0,hi=255,n2=SW*SH*2/100,n98=SW*SH*98/100;
    int got_lo=0;
    for(int v=0;v<256;++v){acc+=hist[v];if(!got_lo&&acc>n2){lo=(unsigned)v;got_lo=1;}if(acc>=n98){hi=(unsigned)v;break;}}
    if(hi<lo+16)hi=lo+16;
    if(lv_lo<0){lv_lo=(int)lo*16;lv_hi=(int)hi*16;}
    else{lv_lo+=((int)lo*16-lv_lo)/4;lv_hi+=((int)hi*16-lv_hi)/4;}
    // Integer only: the S3 has no double-precision FPU, and pow() per entry per frame was slow.
    int l=lv_lo, span=lv_hi-lv_lo;   // x16
    if(span<16)span=16;
    for(int i=0;i<256;++i) {
        int t=((luma[i]*16-l)*GAMMA_STEPS)/span;
        tone[i]=gamma_lut[t<0?0:t>GAMMA_STEPS?GAMMA_STEPS:t];
    }
}
// On this chip Linux's memory is PSRAM behind a cache, and every load or store costs several cycles
// even on a hit (profiled: ~4 cycles per access), so the conversion is written to touch memory as
// little as possible: toned rows are cached, neighbours and error terms live in registers.
//
// Toned source rows (tone[] applied), a ring of 4 keyed by row; reset every frame (tone changes).
static uint8_t trows[4][SW];
// Doom's status bar (source rows 168-199 = output rows 252-299) is a separate area: sharpening doesn't
// look across its top edge and the dither error doesn't flow into it, so the same status bar always
// dithers the same way. When its source rows and the tone table are unchanged, last frame's bits are
// reused instead of converting it again (and its dots don't change on the panel).
#define SB_SRC 168
#define SB_OUT (SB_SRC*3/2)
static uint8_t sb_src[(SH-SB_SRC)*SW], sb_tone[256];
static uint32_t sb_bits[PIC_H-SB_OUT][W/32];
static int sb_valid;
static int trow_tag[4];
static const uint8_t* trow(const uint8_t* src,int r) {
    int i=r&3;
    if(trow_tag[i]!=r) {
        const uint8_t* s=src+r*SW;
        uint8_t* d=trows[i];
        for(int x=0;x<SW;++x)d[x]=tone[s[x]];
        trow_tag[i]=r;
    }
    return trows[i];
}
// Source row r after the unsharp mask, 2c - (4c + N + S + E + W)/8 (edges clamped), scaled 2 -> 3
// across: out[3i]=3s[2i], out[3i+1]=s[2i]+2s[2i+1], out[3i+2]=2s[2i+1]+s[2i+2] (values x3).
#define SHARP(x,L,C,R) ({int b_=(4*(C)+u[x]+d[x]+(L)+(R))>>3, v_=2*(C)-b_; v_<0?0:v_>255?255:v_;})
static void hz_row(const uint8_t* src,int r,int16_t* out) {
    int ru=r>0&&r!=SB_SRC?r-1:r, rd=r<SH-1&&r!=SB_SRC-1?r+1:r;   // edges clamped, incl. the status bar's
    const uint8_t *u=trow(src,ru), *m=trow(src,r), *d=trow(src,rd);
    int mL=m[0], mC=m[0], mR=m[1];   // neighbours of x=0 (left edge clamped)
    int s0=SHARP(0,mL,mC,mR);
    for(int i=0;i<W/3;++i) {
        int x1=2*i+1;
        mL=mC;mC=mR;mR=x1+1<SW?m[x1+1]:mC;
        int s1=SHARP(x1,mL,mC,mR), s2;
        if(x1+1<SW){mL=mC;mC=mR;mR=x1+2<SW?m[x1+2]:mC;s2=SHARP(x1+1,mL,mC,mR);}
        else s2=s1;   // right edge clamped
        out[3*i]=(int16_t)(3*s0);out[3*i+1]=(int16_t)(s0+2*s1);out[3*i+2]=(int16_t)(2*s1+s2);
        s0=s2;
    }
}
#undef SHARP
// One output row: value kp*P[x] + kq*Q[x] (the 2 -> 3 step down, x9), Atkinson with the error for
// the next two pixels in registers and each next-row error cell written once.
//   e0: this row's error from earlier rows; e1: next row (adds q from x-1, x, x+1); e2: row after
//   (zero on entry, gets q from x). Same sums as adding q into six cells per pixel.
// Branch-free inner loop (taken branches are expensive on this in-order core): black/white is a
// 0/-1 mask, and e1[-1] is a padding cell so the left edge needs no test. The row's bits collect in
// a register, 32 pixels per word (bit i = pixel 32c+i, 1 = black), for put_row().
static inline __attribute__((always_inline)) void atk_row(const int16_t* P,int kp,const int16_t* Q,
        int kq,const int16_t* e0,int16_t* e1,int16_t* e2,uint32_t* bits) {
    int r1=0,r2=0,qm1=0,qm2=0;
    for(int c=0;c<W/32;++c) {
        uint32_t acc=0;
        for(int i=0;i<32;++i) {
            int v=kp*P[i]+(kq?kq*Q[i]:0)+e0[i]+r1;
            int blk=(v-1152)>>31;                 // -1 if black (v < 128 x9), else 0
            int q=v-(~blk&2295);                  // error after black (0) or white (255 x9)
            acc=(acc>>1)|((uint32_t)blk&0x80000000u);
            q=(q+((q>>31)&7))>>3;                 // q/8, rounding toward zero like C division
            r1=r2+q;r2=q;
            e1[i-1]=(int16_t)(e1[i-1]+qm2+qm1+q);   // x=0 writes the padding cell
            qm2=qm1;qm1=q;
            e2[i]=(int16_t)q;
        }
        bits[c]=acc;
        P+=32;Q+=32;e0+=32;e1+=32;e2+=32;
    }
    e1[-1]=(int16_t)(e1[-1]+qm2+qm1);   // e1 now points one past the row: cell W-1
}
// 16 pixels -> 32, each doubled.
static inline uint32_t widen(uint32_t x) {
    x=(x|(x<<8))&0x00FF00FFu;x=(x|(x<<4))&0x0F0F0F0Fu;
    x=(x|(x<<2))&0x33333333u;x=(x|(x<<1))&0x55555555u;
    return x*3;
}
static void put_row(const uint32_t* bits,int y) {
    uint32_t* d=fb[y];
    for(int c=0;c<W/32;++c){d[2*c]=widen(bits[c]&0xFFFF);d[2*c+1]=widen(bits[c]>>16);}
}
// Buttons over the picture: a row along the top and an arrow cross at the bottom left, above the
// status bar. Screen pixels and pad ids as in pb_console.c fullpad_hit(); a held button is drawn
// inverted.
static const struct { short x0,y0,x1,y1; unsigned char id; const char* label; } buttons[]={
    {0,0,112,88,9,"ESC"},{112,0,224,88,10,"ENT"},{224,0,320,88,12,"Y"},{320,0,432,88,11,"MAP"},
    {432,0,544,88,13,"WPN"},{544,0,720,88,5,"USE"},{720,0,960,88,4,"FIRE"},
    {98,174,188,264,0,"^"},{8,264,98,354,2,"<"},{188,264,278,354,3,">"},{98,354,188,444,1,"v"}};
static unsigned pad_down;                // held pad ids
static const struct { char c; unsigned char col[5]; } font[]={   // 5x7, bit 0 = top
    {'<',{0x08,0x14,0x22,0x41,0x00}},{'>',{0x00,0x41,0x22,0x14,0x08}},
    {'^',{0x04,0x02,0x7f,0x02,0x04}},{'v',{0x10,0x20,0x7f,0x20,0x10}},
    {'A',{0x7e,0x11,0x11,0x11,0x7e}},{'C',{0x3e,0x41,0x41,0x41,0x22}},{'E',{0x7f,0x49,0x49,0x49,0x41}},
    {'F',{0x7f,0x09,0x09,0x09,0x01}},{'I',{0x00,0x41,0x7f,0x41,0x00}},{'M',{0x7f,0x02,0x0c,0x02,0x7f}},
    {'N',{0x7f,0x04,0x08,0x10,0x7f}},{'P',{0x7f,0x09,0x09,0x09,0x06}},{'R',{0x7f,0x09,0x19,0x29,0x46}},
    {'S',{0x46,0x49,0x49,0x49,0x31}},{'T',{0x01,0x01,0x7f,0x01,0x01}},{'U',{0x3f,0x40,0x40,0x40,0x3f}},
    {'W',{0x3f,0x40,0x38,0x40,0x3f}},{'Y',{0x07,0x08,0x70,0x08,0x07}}};
// The buttons at half resolution: ovl = their pixels, ovl_mask = where they cover the picture.
static uint32_t ovl[LH][W/32], ovl_mask[LH][W/32];
static void ovl_px(int x,int y,int on) {
    if(x<0||x>=W||y<0||y>=LH)return;
    uint32_t m=1u<<(x&31);
    ovl_mask[y][x>>5]|=m;
    if(on)ovl[y][x>>5]|=m;else ovl[y][x>>5]&=~m;
}
static void update_overlay(void) {
    static unsigned drawn=~0u;
    if(drawn==pad_down)return;
    drawn=pad_down;
    for(unsigned i=0;i<sizeof(buttons)/sizeof(buttons[0]);++i) {
        int x0=buttons[i].x0/2,y0=buttons[i].y0/2,x1=buttons[i].x1/2,y1=buttons[i].y1/2;
        int held=(pad_down>>buttons[i].id)&1;
        for(int y=y0;y<y1;++y)for(int x=x0;x<x1;++x)
            ovl_px(x,y,y<y0+2||y>=y1-2||x<x0+1||x>=x1-1?1:held);
        int len=(int)strlen(buttons[i].label), sc=len>1?2:3;
        int tx=x0+(x1-x0-(6*len-1)*sc)/2, ty=y0+(y1-y0-7*sc)/2;
        for(int k=0;k<len;++k)for(unsigned f=0;f<sizeof(font)/sizeof(font[0]);++f) {
            if(font[f].c!=buttons[i].label[k])continue;
            for(int cx=0;cx<5;++cx)for(int cy=0;cy<7;++cy)if(font[f].col[cx]>>cy&1)
                for(int a=0;a<sc;++a)for(int b=0;b<sc;++b)ovl_px(tx+(6*k+cx)*sc+a,ty+cy*sc+b,!held);
        }
    }
}
// One picture row with the buttons over it, doubled into fb.
static void put_picture_row(const uint32_t* bits,int y) {
    uint32_t row[W/32];
    for(int c=0;c<W/32;++c)row[c]=(bits[c]&~ovl_mask[y][c])|ovl[y][c];
    put_row(row,y);
}

// Profiling (DOOM_PROFILE=1): time per conversion stage, in game and, at exit, for the last frame
// converted 20 more times in a row (warm caches): if that is much faster, Doom's own rendering
// evicts the conversion's data; if not, the code itself is slow on this core.
enum {P_TONE,P_HZ,P_VERT,P_ATK,P_PACK,P_N};
static const char* const prof_names[P_N]={"tone table","sharpen+scale across","(in Atkinson)","scale down+Atkinson","double pixels"};
static unsigned long long prof_us[P_N], prof_last, prof_cpu_us, prof_frames;
#define PROF_START() do{if(prof)prof_last=now_us();}while(0)
#define PROF(i) do{if(prof){unsigned long long t_=now_us();prof_us[i]+=t_-prof_last;prof_last=t_;}}while(0)
static unsigned long long cpu_us(void) {
    struct timespec t;clock_gettime(CLOCK_PROCESS_CPUTIME_ID,&t);
    return (unsigned long long)t.tv_sec*1000000ull+(unsigned long long)t.tv_nsec/1000u;
}
static void convert(void) {
    unsigned long long c0=prof?cpu_us():0;
    if(palette_changed||!luma_valid){build_luma();palette_changed=false;}
    const uint8_t* src=(const uint8_t*)DG_ScreenBuffer;
    PROF_START();
    build_tone(src);
    PROF(P_TONE);
    // The 1.5x bilinear step has a fixed pattern: every 2 source pixels give 3 output pixels with
    // weights (3,0) (1,2) (2,1), in both directions. Each sharpened source row is scaled across once
    // (hz_row, x3); output rows mix two of those (x3 again, inside atk_row), so values are 0..2295
    // (x9) and the Atkinson threshold and error work in the same units - no division per pixel.
    // Each output row of bits gets the buttons laid over it and is doubled into fb; the cropped rows
    // are converted (the dither error flows through them) but not shown.
    update_overlay();
    static int16_t hz[3][W];
    static int16_t err_buf[3][W+1];   // [0] of each row: padding for e1[-1]
    static uint32_t bits[W/32];      // bits of the current output row
    memset(err_buf,0,sizeof(err_buf));
    for(int i=0;i<4;++i)trow_tag[i]=-1;
    int sb_same=sb_valid && !memcmp(src+SB_SRC*SW,sb_src,sizeof(sb_src)) && !memcmp(tone,sb_tone,sizeof(sb_tone));
    if(sb_same)++st_sb_reused;
    hz_row(src,0,hz[0]);
    PROF(P_HZ);
    int have=0;        // hz[0] holds source row 2k
    for(int oy=0;oy<PIC_H;++oy) {
        int k=oy/3, ph=oy%3;
        if(oy>=SB_OUT && sb_same) {   // status bar unchanged: last frame's bits
            memcpy(bits,sb_bits[oy-SB_OUT],sizeof(sb_bits[0]));
            goto packed;
        }
        if(oy==SB_OUT){memset(err_buf[oy%3],0,sizeof(err_buf[0]));memset(err_buf[(oy+1)%3],0,sizeof(err_buf[0]));}
        if(ph==0) {
            if(have!=2*k){memcpy(hz[0],hz[2],sizeof(hz[0]));have=2*k;}   // row 2k = last row 2k+2
            hz_row(src,2*k+1<SH?2*k+1:SH-1,hz[1]);
            hz_row(src,2*k+2<SH?2*k+2:SH-1,hz[2]);
            PROF(P_HZ);
        }
        int16_t *e0=err_buf[oy%3]+1,*e1=err_buf[(oy+1)%3]+1,*e2=err_buf[(oy+2)%3]+1;
        if(ph==0)atk_row(hz[0],3,hz[0],0,e0,e1,e2,bits);
        else if(ph==1)atk_row(hz[0],1,hz[1],2,e0,e1,e2,bits);
        else atk_row(hz[1],2,hz[2],1,e0,e1,e2,bits);
        memset(e0-1,0,sizeof(err_buf[0]));   // becomes the row two ahead
        if(oy>=SB_OUT)memcpy(sb_bits[oy-SB_OUT],bits,sizeof(sb_bits[0]));
        PROF(P_ATK);
    packed:
        if(oy>=CROP){put_picture_row(bits,oy-CROP);PROF(P_PACK);}
    }
    if(!sb_same){memcpy(sb_src,src+SB_SRC*SW,sizeof(sb_src));memcpy(sb_tone,tone,sizeof(sb_tone));sb_valid=1;}
    if(prof){prof_cpu_us+=cpu_us()-c0;++prof_frames;}
}
static void print_prof(FILE* f,const char* what) {
    if(!prof_frames)return;
    unsigned long long all=0;
    for(int i=0;i<P_N;++i)all+=prof_us[i];
    fprintf(f,"doom: %s, %llu frames: %.1f ms per frame (%.1f ms CPU time)\n",what,prof_frames,
            all/1000.0/prof_frames,prof_cpu_us/1000.0/prof_frames);
    for(int i=0;i<P_N;++i)fprintf(f,"doom:   %-22s %5.1f ms\n",prof_names[i],prof_us[i]/1000.0/prof_frames);
}
static void prof_bench(void) {   // at exit: the last frame again, 20 times in a row
    if(!prof||!prof_frames||!luma_valid)return;
    static unsigned long long game_us[P_N],game_cpu,game_frames;
    memcpy(game_us,prof_us,sizeof(prof_us));game_cpu=prof_cpu_us;game_frames=prof_frames;
    memset(prof_us,0,sizeof(prof_us));prof_cpu_us=0;prof_frames=0;
    for(int i=0;i<20;++i)convert();
    static unsigned long long b_us[P_N],b_cpu,b_frames;
    memcpy(b_us,prof_us,sizeof(prof_us));b_cpu=prof_cpu_us;b_frames=prof_frames;
    FILE* outs[2]={stderr,fopen("/tmp/doom.stats","a")};
    for(int o=0;o<2;++o) {
        if(!outs[o])continue;
        memcpy(prof_us,game_us,sizeof(prof_us));prof_cpu_us=game_cpu;prof_frames=game_frames;
        print_prof(outs[o],"conversion in game");
        memcpy(prof_us,b_us,sizeof(prof_us));prof_cpu_us=b_cpu;prof_frames=b_frames;
        print_prof(outs[o],"same frame again, 20 times in a row");
    }
    if(outs[1])fclose(outs[1]);
}

static void read_input(void);
void DG_DrawFrame(void) {
    read_input();   // pick up the panel's latest report
    uint32_t now=DG_GetTicksMs();
    if(free_run) {
        // Per-pixel drive takes every frame at once: no waiting for reports. A report that says the
        // panel is busy again (row mode, ESC G !) switches pacing back on.
    } else if(paced) {
        if(in_flight && now-sent_at<500)return;                 // not reported yet (500 ms: lost)
        if(luma_valid && (int32_t)(now+lead_ms-ready_at)<0)return;   // too early: it would wait
    } else if(luma_valid && now-last_frame<frame_ms && !palette_changed && !kick)return;
    last_frame=now;
    if(kick)++st_kicked;
    kick=0;
    unsigned long long ev=ev_at, t0=now_us();
    ev_at=0;
    convert();
    unsigned long long t1=now_us();
    flush();
    unsigned long long t2=now_us();
    ++st_frames;st_conv_us+=t1-t0;st_flush_us+=t2-t1;
    in_flight=1;sent_at=DG_GetTicksMs();
    lead_ms=(lead_ms*3+(unsigned)((t2-t0)/1000))/4;
    if(ev){unsigned long long l=t2-ev;st_lag_us+=l;++st_lag_n;if(l>st_lag_max)st_lag_max=l;}
}

void DG_SleepMs(uint32_t ms){usleep(ms*1000u);}
uint32_t DG_GetTicksMs(void) {
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint32_t)((t.tv_sec-t_start.tv_sec)*1000+(t.tv_nsec-t_start.tv_nsec)/1000000);
}

// ---- keys: presses from stdin, each released hold_ms later ----
#define MAXHELD 8
static struct { unsigned char key; uint32_t until; } held[MAXHELD];
static unsigned char queue[32][2];          // pressed, key
static unsigned qr,qw;
static void push(int pressed,unsigned char key) {
    if(qw-qr<32){queue[qw%32][0]=(unsigned char)pressed;queue[qw%32][1]=key;++qw;}
    kick=1;++st_events;if(!ev_at)ev_at=now_us();
}
static void press(unsigned char key) {
    uint32_t until=DG_GetTicksMs()+hold_ms;
    for(int i=0;i<MAXHELD;++i)if(held[i].key==key){held[i].until=until;return;}   // still down: extend
    for(int i=0;i<MAXHELD;++i)if(!held[i].key){held[i].key=key;held[i].until=until;push(1,key);return;}
    push(1,key);push(0,key);
}
static unsigned char map_char(unsigned char c) {
    switch(c) {
    case 'f': case 'F': return KEY_FIRE;
    case ' ': return KEY_USE;
    case ',': return KEY_STRAFE_L;
    case '.': return KEY_STRAFE_R;
    case '\r': case '\n': return KEY_ENTER;
    case '\t': return KEY_TAB;
    case 0x7f: case 8: return KEY_BACKSPACE;
    default: return (c>='A'&&c<='Z')?(unsigned char)(c-'A'+'a'):c;
    }
}
// Game-pad button ids (pb_console.c pad_names) -> Doom keys.
static const unsigned char pad_keys[14]={KEY_UPARROW,KEY_DOWNARROW,KEY_LEFTARROW,KEY_RIGHTARROW,KEY_FIRE,
    KEY_USE,KEY_STRAFE_L,KEY_STRAFE_R,KEY_RSHIFT,KEY_ESCAPE,KEY_ENTER,KEY_TAB,'y',']'};
static void pad_event(unsigned char c) {
    int down=c>='a'&&c<'a'+14, id=down?c-'a':c-'A';
    if(id<0||id>=14)return;
    if(down)pad_down|=1u<<id;else pad_down&=~(1u<<id);
    if(id==13)key_nextweapon=']';   // vanilla leaves next-weapon unbound; bind it on first use
    push(down,pad_keys[id]);
}
static void read_input(void) {
    unsigned char buf[64];
    ssize_t n;
    while((n=read(STDIN_FILENO,buf,sizeof(buf)))>0) {
        for(ssize_t i=0;i<n;++i) {
            if(buf[i]==0x1b) {
                if(i+2<n && buf[i+1]=='G') {
                    unsigned char c=buf[i+2];
                    if(c=='!'||c=='.') {   // the panel started driving our frame (or had nothing to do)
                        paced=1;in_flight=0;free_run=c=='.';
                        ready_at=DG_GetTicksMs()+(c=='!'?drive_ms:0);
                    } else pad_event(c);
                    i+=2;continue;
                }
                if(i+2<n && (buf[i+1]=='[' || buf[i+1]=='O')) {
                    unsigned char k=0;
                    switch(buf[i+2]){case 'A':k=KEY_UPARROW;break;case 'B':k=KEY_DOWNARROW;break;
                                     case 'C':k=KEY_RIGHTARROW;break;case 'D':k=KEY_LEFTARROW;break;}
                    if(k){press(k);i+=2;continue;}
                }
                press(KEY_ESCAPE);continue;
            }
            if(buf[i]==3){restore();exit(0);}   // Ctrl-C (ISIG is off)
            press(map_char(buf[i]));
        }
    }
}
int DG_GetKey(int* pressed,unsigned char* key) {
    read_input();
    uint32_t now=DG_GetTicksMs();
    for(int i=0;i<MAXHELD;++i)if(held[i].key && (int32_t)(now-held[i].until)>=0){push(0,held[i].key);held[i].key=0;}
    if(qr==qw)return 0;
    *pressed=queue[qr%32][0];*key=queue[qr%32][1];++qr;
    return 1;
}
void DG_SetWindowTitle(const char* title){(void)title;}

int main(int argc,char** argv) {
    // Non-blocking reads: VMIN=0 covers a tty. Only set O_NONBLOCK on a pipe or file - on a tty it
    // is shared with the shell, which would inherit it after Doom exits.
    if(!isatty(STDIN_FILENO))fcntl(STDIN_FILENO,F_SETFL,fcntl(STDIN_FILENO,F_GETFL)|O_NONBLOCK);
    setenv("DOOMWADDIR","/home/doom",0);
    // Page cache (e.g. a recently read WAD) holds RAM the zone needs: drop it (root only; harmless
    // otherwise). The zone is taken in chunks, but bigger free blocks mean fewer of them.
    sync();
    int dc=open("/proc/sys/vm/drop_caches",O_WRONLY);
    if(dc>=0){if(write(dc,"3\n",2)<0){}close(dc);}
    int has_zone=0,has_iwad=0;
    for(int i=1;i<argc;++i) {
        if(!strcmp(argv[i],"-kb")||!strcmp(argv[i],"-mb"))has_zone=1;
        if(!strcmp(argv[i],"-iwad"))has_iwad=1;
    }
    // doomgeneric only searches the current directory for an IWAD (DOOMWADDIR is compiled out), so
    // without -iwad run from DOOMWADDIR; its config and saves land there too.
    if(!has_iwad) {
        const char* dir=getenv("DOOMWADDIR");
        if(dir && chdir(dir)!=0)fprintf(stderr,"doom: cannot enter %s\n",dir);
    }
    static char* args[64];
    int n=0;
    for(int i=0;i<argc&&n<60;++i)args[n++]=argv[i];
    if(!has_zone){args[n++]="-kb";args[n++]="2048";}
    args[n]=NULL;
    doomgeneric_Create(n,args);
    for(;;)doomgeneric_Tick();
}
