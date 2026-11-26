// doomgeneric platform for the M5Stack PaperS3 panel window (Linux side, GPL-2.0 like doomgeneric).
//
// Video: doomgeneric renders 320x200 palette indices (CMAP256). Each shown frame is scaled 1.5x to
// 480x300, ordered-dithered to 1 bit with a brightened gray curve (e-ink, dark game), and sent to
// the core-0 engine in pixel mode: "ESC _ p x" column packets for the columns that changed, then
// ESC]pbsync (the engine shows the newest finished frame once the previous one has settled, about
// 6 frames/s at the default 6 pushes). Frames are only converted every DOOM_FRAME_MS (default 120).
// The picture sits at portrait y 64..363 of the 480x432 window.
//
// Input: stdin (the epd-shell PTY when started from the panel, or the USB console). The on-screen
// keyboard sends only presses, so each key is held for DOOM_HOLD_MS (default 180) and released.
//   arrows move/turn  f fire  space use/open  , . strafe  Enter menu select  Esc menu  Tab map
//   1-7 weapons  y n menu answers; any other printable key goes through as itself.
//
// Environment: DOOM_GAMMA (default 0.55; lower = brighter), DOOM_FRAME_MS, DOOM_HOLD_MS.
// Defaults: the IWAD is looked for in /home/doom (DOOMWADDIR), and the zone is 2048 KiB in all unless
// -kb or -mb is given (no MMU: -kb takes it in chunks of up to 1 MB; see doomgeneric-papers3.patch).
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

#define W 480                // window, portrait
#define H 432
#define NB (H/8)
#define PIC_Y0 64            // picture rows 64..363 (byte aligned)
#define PIC_H 300
#define YB0 (PIC_Y0/8)
#define YB1 ((PIC_Y0+PIC_H+7)/8)
#define MAXPKT 512
#define HDR 10

static int epd=-1;
static struct termios saved;
static int raw;
static unsigned char fb[W][NB], shown[W][NB];
static unsigned char luma[256];          // palette index -> dither threshold scale 0..255 (255 = white)
static int luma_valid;
static double gam=0.55;
static unsigned frame_ms=120, hold_ms=180, last_frame;
static struct timespec t_start;

static const unsigned char bayer8[8][8]={
    { 0,32, 8,40, 2,34,10,42},{48,16,56,24,50,18,58,26},{12,44, 4,36,14,46, 6,38},{60,28,52,20,62,30,54,22},
    { 3,35,11,43, 1,33, 9,41},{51,19,59,27,49,17,57,25},{15,47, 7,39,13,45, 5,37},{63,31,55,23,61,29,53,21}};

static void put(const void* p,size_t n) {
    while(n){ssize_t r=write(epd,p,n);if(r<0&&errno==EINTR)continue;if(r<=0)return;p=(const char*)p+r;n-=(size_t)r;}
}
static void ctl(const char* s){put(s,strlen(s));}
static void restore(void) {
    if(epd>=0){ctl("\033]pbgfx=0\007");close(epd);epd=-1;}
    if(raw){tcsetattr(STDIN_FILENO,TCSANOW,&saved);raw=0;}
}
static void on_signal(int s){(void)s;restore();_exit(1);}

void DG_Init(void) {
    const char* e;
    if((e=getenv("DOOM_GAMMA")))gam=atof(e);
    if((e=getenv("DOOM_FRAME_MS")))frame_ms=(unsigned)atoi(e);
    if((e=getenv("DOOM_HOLD_MS")))hold_ms=(unsigned)atoi(e);
    clock_gettime(CLOCK_MONOTONIC,&t_start);
    epd=open("/dev/epd",O_WRONLY);
    if(epd<0){perror("doom: /dev/epd");exit(1);}
    if(isatty(STDIN_FILENO)&&!tcgetattr(STDIN_FILENO,&saved)) {
        struct termios t=saved;
        t.c_lflag&=~(ICANON|ECHO|ISIG);t.c_iflag&=~(ICRNL|IXON);t.c_cc[VMIN]=0;t.c_cc[VTIME]=0;
        raw=!tcsetattr(STDIN_FILENO,TCSANOW,&t);
    }
    atexit(restore);
    signal(SIGINT,on_signal);signal(SIGTERM,on_signal);signal(SIGHUP,on_signal);
    ctl("\033]pbgfx=1\007");   // the window starts white; shown[] matches
}

static void build_luma(void) {
    for(int i=0;i<256;++i) {
        double y=(0.299*colors[i].r+0.587*colors[i].g+0.114*colors[i].b)/255.0;
        luma[i]=(unsigned char)(pow(y,gam)*255.0+0.5);
    }
    luma_valid=1;
}

static void flush(void) {
    unsigned char pkt[MAXPKT];
    int x=0;
    while(x<W) {
        if(!memcmp(fb[x]+YB0,shown[x]+YB0,YB1-YB0)){++x;continue;}
        int lo=NB,hi=-1,x1=x;
        while(x1<W && memcmp(fb[x1]+YB0,shown[x1]+YB0,YB1-YB0)) {
            int l=YB0,h=YB1-1;
            while(fb[x1][l]==shown[x1][l])++l;
            while(fb[x1][h]==shown[x1][h])--h;
            int nlo=l<lo?l:lo, nhi=h>hi?h:hi;
            if((x1-x+1)*(nhi-nlo+1)>MAXPKT-HDR)break;
            lo=nlo;hi=nhi;++x1;
        }
        int nb=hi-lo+1,nc=x1-x;
        pkt[0]=0x1b;pkt[1]='_';pkt[2]='p';pkt[3]='x';
        pkt[4]=(unsigned char)x;pkt[5]=(unsigned char)(x>>8);pkt[6]=(unsigned char)lo;pkt[7]=(unsigned char)nb;
        pkt[8]=(unsigned char)nc;pkt[9]=(unsigned char)(nc>>8);
        for(int i=0;i<nc;++i){memcpy(pkt+HDR+i*nb,fb[x+i]+lo,nb);memcpy(shown[x+i]+lo,fb[x+i]+lo,nb);}
        put(pkt,HDR+(size_t)nc*nb);
        x=x1;
    }
    ctl("\033]pbsync\007");
}

void DG_DrawFrame(void) {
    uint32_t now=DG_GetTicksMs();
    if(luma_valid && now-last_frame<frame_ms && !palette_changed)return;
    last_frame=now;
    if(palette_changed||!luma_valid){build_luma();palette_changed=false;}
    const uint8_t* src=(const uint8_t*)DG_ScreenBuffer;
    for(int x=0;x<W;++x) {
        int sx=x*2/3;
        unsigned char* col=fb[x];
        memset(col+YB0,0,YB1-YB0);
        for(int y=0;y<PIC_H;++y) {
            int sy=y*2/3, py=PIC_Y0+y;
            unsigned v=luma[src[sy*DOOMGENERIC_RESX+sx]];
            // black where the gray is below the Bayer threshold (64 levels spread over 0..255)
            if(v*64<(unsigned)(bayer8[y&7][x&7]*255+128))col[py>>3]|=(unsigned char)(1u<<(py&7));
        }
    }
    flush();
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
static void push(int pressed,unsigned char key){if(qw-qr<32){queue[qw%32][0]=(unsigned char)pressed;queue[qw%32][1]=key;++qw;}}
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
static void read_input(void) {
    unsigned char buf[64];
    ssize_t n;
    while((n=read(STDIN_FILENO,buf,sizeof(buf)))>0) {
        for(ssize_t i=0;i<n;++i) {
            if(buf[i]==0x1b) {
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
    int has_zone=0;
    for(int i=1;i<argc;++i)if(!strcmp(argv[i],"-kb")||!strcmp(argv[i],"-mb"))has_zone=1;
    static char* args[64];
    int n=0;
    for(int i=0;i<argc&&n<60;++i)args[n++]=argv[i];
    if(!has_zone){args[n++]="-kb";args[n++]="2048";}
    args[n]=NULL;
    doomgeneric_Create(n,args);
    for(;;)doomgeneric_Tick();
}
