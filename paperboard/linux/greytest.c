// greytest - try the engine's 4-level grey (ESC]pbgrey=N, full screen) on the PaperS3.
// Draws four bars (black, dark grey, light grey, white), a gradient dithered to the four levels and
// a black square sliding over a light-grey band, for SECONDS (default 20) or until q / a tap.
//   greytest [SECONDS] [N]   N = grey push length in scans 1..3 (default 1); 0 = black and white only
//   GREY_HOLD=H: scans to wait before each grey push (pbgreyhold, 0..2; N+H <= 3)
//                            (the same picture dithered to two levels, for comparison)
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#define PW 540                 // portrait width: packet columns
#define PH 960                 // portrait height: bits in a column
#define CB (PH/8)
#define MAXPKT 512
#define HDR 10
static int epd;
static unsigned char T[PW][CB], G[PW][CB], sT[PW][CB], sG[PW][CB];
static int grey_n=1;
static unsigned long st_pkts, st_bytes;
static void put(const void* p,size_t n){if(write(epd,p,n)!=(ssize_t)n){perror("greytest: write");exit(1);}}
static void ctl(const char* s){put(s,strlen(s));}
static int64_t now_us(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (int64_t)t.tv_sec*1000000+t.tv_nsec/1000;}
// level 0 black .. 3 white at portrait (x,y)
static void px(int x,int y,int level) {
    unsigned char m=(unsigned char)(1u<<(y&7));
    int b=level<=1, g=level==1||level==2;
    if(!grey_n){b=level<=1;g=0;}
    if(b)T[x][y>>3]|=m;else T[x][y>>3]&=(unsigned char)~m;
    if(g)G[x][y>>3]|=m;else G[x][y>>3]&=(unsigned char)~m;
}
static const unsigned char bayer4[4][4]={{0,8,2,10},{12,4,14,6},{3,11,1,9},{15,7,13,5}};
// v 0 (black) .. 255 (white), ordered dither to 4 levels (or 2 without grey)
static int dither(int v,int x,int y) {
    int t=bayer4[y&3][x&3];
    if(!grey_n)return v*16>t*255+128?3:0;
    int s=v*3;                    // 0..765: three steps of 255
    int lv=s/255, f=s%255;
    if(f*16>t*255+128)++lv;
    return lv>3?3:lv;
}
static void background(void) {
    for(int x=0;x<PW;++x)for(int y=0;y<PH;++y) {
        int lv;
        if(y<240)lv=x*4/PW;                     // four bars across the top
        else if(y<480)lv=dither(x*255/(PW-1),x,y);   // gradient
        else lv=2;                              // light-grey band for the moving square
        if(y>=480 && (x==0||x==PW-1||y==480||y==PH-1))lv=0;   // frame
        px(x,y,lv);
    }
}
static void square(int y0,int level) {
    for(int x=200;x<340;++x)for(int y=y0;y<y0+100 && y<PH-1;++y)if(y>480)px(x,y,level);
}
// Send changed columns; neighbouring columns share a packet while it fits.
static void flush(void) {
    unsigned char pkt[MAXPKT];
    int x=0;
    while(x<PW) {
        if(!memcmp(T[x],sT[x],CB) && !memcmp(G[x],sG[x],CB)){++x;continue;}
        int lo=CB,hi=-1,x1=x;
        while(x1<PW && (memcmp(T[x1],sT[x1],CB)||memcmp(G[x1],sG[x1],CB))) {
            int l=0,h=CB-1;
            while(T[x1][l]==sT[x1][l] && G[x1][l]==sG[x1][l])++l;
            while(T[x1][h]==sT[x1][h] && G[x1][h]==sG[x1][h])--h;
            int nlo=l<lo?l:lo, nhi=h>hi?h:hi;
            if((x1-x+1)*(nhi-nlo+1)*(grey_n?2:1)>MAXPKT-HDR)break;
            lo=nlo;hi=nhi;++x1;
        }
        int nb=hi-lo+1,nc=x1-x;
        pkt[0]=0x1b;pkt[1]='_';pkt[2]='p';pkt[3]=grey_n?'g':'x';
        pkt[4]=(unsigned char)x;pkt[5]=(unsigned char)(x>>8);pkt[6]=(unsigned char)lo;pkt[7]=(unsigned char)nb;
        pkt[8]=(unsigned char)nc;pkt[9]=(unsigned char)(nc>>8);
        unsigned char* p=pkt+HDR;
        for(int c=x;c<x1;++c) {
            memcpy(p,T[c]+lo,(size_t)nb);p+=nb;
            if(grey_n){memcpy(p,G[c]+lo,(size_t)nb);p+=nb;}
            memcpy(sT[c],T[c],CB);memcpy(sG[c],G[c],CB);
        }
        put(pkt,(size_t)(p-pkt));++st_pkts;st_bytes+=(unsigned long)(p-pkt);
        x=x1;
    }
    ctl("\033]pbsync\007");
}
int main(int argc,char** argv) {
    int seconds=argc>1?atoi(argv[1]):20;
    grey_n=argc>2?atoi(argv[2]):1;
    if(grey_n<0||grey_n>3)grey_n=1;
    epd=open(getenv("GREY_EPD")?getenv("GREY_EPD"):"/dev/epd",O_WRONLY);
    if(epd<0){perror("greytest: /dev/epd");return 1;}
    struct termios old,raw;int tty=tcgetattr(0,&old)==0;
    if(tty){raw=old;raw.c_lflag&=~(tcflag_t)(ICANON|ECHO);raw.c_cc[VMIN]=0;raw.c_cc[VTIME]=0;tcsetattr(0,TCSANOW,&raw);}
    ctl("\033]pbgfx=3\007");
    if(grey_n && getenv("GREY_SIDE")){char b[32];snprintf(b,sizeof(b),"\033]pbgreyside=%d\007",atoi(getenv("GREY_SIDE")));ctl(b);}
    if(grey_n && getenv("GREY_HOLD")){char b[32];snprintf(b,sizeof(b),"\033]pbgreyhold=%d\007",atoi(getenv("GREY_HOLD")));ctl(b);}
    if(grey_n){char b[32];snprintf(b,sizeof(b),"\033]pbgrey=%d\007",grey_n);ctl(b);}
    memset(sT,0,sizeof(sT));memset(sG,0,sizeof(sG));   // full screen starts white
    background();flush();
    int64_t t0=now_us(), next=t0;
    int y=490,dy=12,frames=0,quit=0,stdin_ok=1;
    const int still=getenv("GREY_STILL")!=NULL;   // GREY_STILL=1: no moving square (pushes should all end)
    while(!quit && now_us()-t0<(int64_t)seconds*1000000) {
        if(still){usleep(40000);++frames;continue;}
        square(y,2);
        y+=dy;if(y<490||y>PH-110){dy=-dy;y+=2*dy;}
        square(y,0);
        flush();++frames;
        next+=40000;
        int64_t w=next-now_us();
        struct pollfd pf={.fd=0,.events=POLLIN};
        if(poll(stdin_ok?&pf:NULL,stdin_ok?1:0,w>0?(int)(w/1000):0)>0) {
            char c;ssize_t r;
            while((r=read(0,&c,1))==1)if(c=='q'||c==3)quit=1;
            if(r==0)stdin_ok=0;   // end of input: just pace frames from now on
        }
        if(w<0)next=now_us();
    }
    int64_t el=now_us()-t0;
    if(grey_n)ctl("\033]pbgrey=0\007");
    ctl("\033]pbgfx=0\007");
    if(tty){usleep(150000);tcflush(0,TCIFLUSH);tcsetattr(0,TCSANOW,&old);}
    printf("greytest: grey=%d, %d frames in %lld.%01lld s, %lu packets, %lu KB\n",grey_n,frames,
           (long long)(el/1000000),(long long)(el/100000%10),st_pkts,st_bytes/1024);
    return 0;
}
