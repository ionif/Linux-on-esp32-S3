// pbfilm - play a PBF film (paperboard/film/make-film.sh) in the PaperS3's pixel mode.
//   pbfilm [-r FPS] [-b KB] [-c S] [-f] [-v] [FILE]   FILE or "-" (default): stdin, e.g. streamed from another machine:
//   wget -q -O - http://HOST:8000/film.pbf | pbfilm
//   -b KB: read-ahead buffer (default 1024, about 8 s of a full-screen film; half is filled before
//   playing). Wi-Fi delivers in bursts with pauses; without it every pause froze the picture.
//   -c S: at most one refresh every S seconds at the film's scene cuts (default 3; 0 = never): every
//   pixel is pushed toward its colour once, which clears most ghosts fast partial updates leave,
//   without a flash. -f: a flashing white/black/white clean there instead (cleaner, interrupts).
//   -v: every 5 s, how long playback waited for data and how long the panel writes took (stderr).
//   PBFILM_DEV=path writes the panel packets to a file (host tests).
//   Keys (from /dev/tty): q or Ctrl-C quits, space pauses. Full screen shows the close button (top
//   right); a tap anywhere there quits. Prints shown/skipped frames at the end.
// Frames are XOR deltas in column order (see pbf-encode.c). Each one is applied to fb, and the
// columns that differ from what the panel was last sent go out as "ESC _ p x" packets (as gfxdemo),
// then ESC]pbsync. Paced by the clock: when behind (slow network, busy CPU), frames are applied
// without being sent, at most 3 in a row, so the picture catches up instead of drifting late.
// Films wider than 480 px use the whole-width window (ESC]pbgfx=2), taller than 432 full screen
// (ESC]pbgfx=3, 540x960, no keyboard: a tap on the panel types q), centered either way.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "../common/closebtn.h"
#define WW 540            // widest window (pbgfx=2, 3)
#define WH 960            // tallest (pbgfx=3); 432 otherwise
#define MAXPKT 512        // /dev/epd write limit
#define HDR 10
static int WNB;           // bytes per window column: 54, or 120 full screen
static unsigned char *fbm, *shownm;   // [x*WNB + byte]
#define fb(x) (fbm+(size_t)(x)*WNB)
#define shown(x) (shownm+(size_t)(x)*WNB)
static int epd=-1, tty=-1, raw;
static struct termios saved;
static volatile sig_atomic_t stop;
static void on_sig(int s){(void)s;stop=1;}
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static void nap(double s){if(s<=0)return;struct timespec t={(time_t)s,(long)((s-(time_t)s)*1e9)};nanosleep(&t,NULL);}
static int put(const void* p,size_t n) {
    for(;;){ssize_t r=write(epd,p,n);if(r==(ssize_t)n)return 0;if(r<0&&errno==EINTR&&!stop)continue;return -1;}
}
static void ctl(const char* s){put(s,strlen(s));}
static int readn(int fd,void* p,size_t n) {   // 1 = got n bytes, 0 = end of file, -1 = error
    size_t got=0;
    while(got<n){ssize_t r=read(fd,(char*)p+got,n-got);if(r>0){got+=(size_t)r;continue;}
        if(r<0&&errno==EINTR&&!stop)continue;return r==0&&got==0?0:-1;}
    return 1;
}
static unsigned long sent_bytes;
// Send the columns x0..x1-1 that differ from shown, in runs trimmed to the changed bytes.
// The close button over full-screen films (the user: every program shows an X). The frames are XOR
// deltas applied to fb, so the x is stamped on just before a frame is sent and taken off after: the
// panel keeps it, fb stays the film. In full screen a tap anywhere quits (the firmware types q).
#define XB_X0 (CLOSE_CX-CLOSE_R-1)
#define XB_W (2*CLOSE_R+3)
#define XB_B0 ((CLOSE_CY-CLOSE_R-1)/8)
#define XB_NB ((CLOSE_CY+CLOSE_R+1)/8-XB_B0+1)
static unsigned char xb_saved[XB_W][XB_NB];
static void xb_dot(int x,int y,int ink) {
    unsigned char* b=&fb(x)[y>>3];unsigned char m=(unsigned char)(1u<<(y&7));
    if(ink)*b|=m;else *b&=(unsigned char)~m;
}
static void xb_stamp(int on) {
    for(int i=0;i<XB_W;++i){unsigned char* c=fb(XB_X0+i)+XB_B0;if(on)memcpy(xb_saved[i],c,XB_NB);else memcpy(c,xb_saved[i],XB_NB);}
    if(on)close_draw(xb_dot,0);
}
static int flush(int x0,int x1) {
    unsigned char pkt[MAXPKT];
    int x=x0;
    while(x<x1) {
        if(!memcmp(fb(x),shown(x),WNB)){++x;continue;}
        int lo=WNB,hi=-1,xe=x;
        while(xe<x1 && memcmp(fb(xe),shown(xe),WNB)) {
            int l=0,h=WNB-1;
            while(fb(xe)[l]==shown(xe)[l])++l;
            while(fb(xe)[h]==shown(xe)[h])--h;
            int nlo=l<lo?l:lo, nhi=h>hi?h:hi;
            if((xe-x+1)*(nhi-nlo+1)>MAXPKT-HDR)break;
            lo=nlo;hi=nhi;++xe;
        }
        int nb=hi-lo+1,nc=xe-x;
        pkt[0]=0x1b;pkt[1]='_';pkt[2]='p';pkt[3]='x';
        pkt[4]=(unsigned char)x;pkt[5]=(unsigned char)(x>>8);pkt[6]=(unsigned char)lo;pkt[7]=(unsigned char)nb;
        pkt[8]=(unsigned char)nc;pkt[9]=(unsigned char)(nc>>8);
        for(int i=0;i<nc;++i){memcpy(pkt+HDR+i*nb,fb(x+i)+lo,nb);memcpy(shown(x+i)+lo,fb(x+i)+lo,nb);}
        if(put(pkt,HDR+(size_t)nc*nb))return -1;
        sent_bytes+=HDR+(size_t)nc*nb;
        x=xe;
    }
    return 0;
}
static int key(void) {   // next key from the terminal, -1 if none
    if(tty<0)return -1;
    struct pollfd p={.fd=tty,.events=POLLIN};char c;
    return poll(&p,1,0)>0 && read(tty,&c,1)==1 ? (unsigned char)c : -1;
}
// Read-ahead FIFO in 64 KB chunks (one large block may not exist on this NOMMU system).
#define CH 65536
static uint8_t** fq;static size_t fqn,fq_head,fq_tail;static int fq_eof,in_fd;
static double wait_s;static unsigned stalls;
static size_t fq_len(void){return fq_tail-fq_head;}
static int fq_fill(void) {   // take what the input has now, without blocking; -1 on error
    while(fq_len()<fqn*CH && !fq_eof) {
        size_t off=fq_tail%CH, room=CH-off, space=fqn*CH-fq_len();
        if(room>space)room=space;
        ssize_t r=read(in_fd,fq[(fq_tail/CH)%fqn]+off,room);
        if(r>0){fq_tail+=(size_t)r;continue;}
        if(r==0){fq_eof=1;break;}
        if(errno==EAGAIN||errno==EWOULDBLOCK)break;
        if(errno==EINTR&&!stop)continue;
        return -1;
    }
    return 0;
}
static int fq_get(void* dst,size_t n) {   // 1 = got n bytes, 0 = clean end, -1 = error or cut short
    double t=0;
    while(fq_len()<n) {
        if(fq_fill())return -1;
        if(fq_len()>=n)break;
        if(fq_eof)return fq_len()==0?0:-1;
        if(stop)return -1;
        if(!t)t=now();
        struct pollfd p={.fd=in_fd,.events=POLLIN};poll(&p,1,100);
    }
    if(t){double d=now()-t;wait_s+=d;if(d>0.05)++stalls;}
    for(size_t got=0;got<n;) {
        size_t off=fq_head%CH, k=CH-off;if(k>n-got)k=n-got;
        memcpy((uint8_t*)dst+got,fq[(fq_head/CH)%fqn]+off,k);got+=k;fq_head+=k;
    }
    return 1;
}
static void idle_until(double t) {   // sleep until t, reading ahead meanwhile
    for(;;) {
        fq_fill();
        double d=t-now();
        if(d<=0)return;
        if(fq_eof||fq_len()>=fqn*CH){nap(d);return;}
        struct pollfd p={.fd=in_fd,.events=POLLIN};poll(&p,1,(int)(d*1000)+1);
    }
}
static size_t varint(const uint8_t* b,size_t n,size_t* i,int* bad) {
    size_t v=0;unsigned s=0;
    for(;;){if(*i>=n||s>28){*bad=1;return 0;}uint8_t c=b[(*i)++];v|=(size_t)(c&0x7f)<<s;s+=7;if(!(c&0x80))return v;}
}
int main(int argc,char** argv) {
    double fps=0,clean_gap=3;int a=1,verbose=0,flash=0;long bufkb=1024;
    for(;a<argc;++a) {
        if(a+1<argc && !strcmp(argv[a],"-r"))fps=atof(argv[++a]);
        else if(a+1<argc && !strcmp(argv[a],"-b"))bufkb=atol(argv[++a]);
        else if(a+1<argc && !strcmp(argv[a],"-c"))clean_gap=atof(argv[++a]);
        else if(!strcmp(argv[a],"-v"))verbose=1;
        else if(!strcmp(argv[a],"-f"))flash=1;
        else break;
    }
    if(a+1<argc || (a<argc && argv[a][0]=='-' && argv[a][1]) || bufkb<64){fprintf(stderr,"usage: pbfilm [-r FPS] [-b KB] [-c S] [-f] [-v] [FILE|-]\n");return 2;}
    int in=a<argc && strcmp(argv[a],"-") ? open(argv[a],O_RDONLY) : STDIN_FILENO;
    if(in<0){perror(argv[a]);return 1;}
    uint8_t hdr[16];
    if(readn(in,hdr,16)!=1 || memcmp(hdr,"PBF1",4)){fprintf(stderr,"pbfilm: not a PBF film\n");return 1;}
    int w=hdr[4]|hdr[5]<<8, h=hdr[6]|hdr[7]<<8;
    if(fps<=0)fps=(hdr[8]|hdr[9]<<8)/100.0;
    if(w<1||w>WW||h<8||h>WH||h%8||fps<=0){fprintf(stderr,"pbfilm: bad film size %dx%d or rate\n",w,h);return 1;}
    int full=h>432;
    WNB=full?WH/8:432/8;
    int nb=h/8, gw=full||w>480?WW:480, ox=(gw-w)/2, oyb=(WNB-nb)/2;
    size_t fsz=(size_t)w*nb, cap=fsz*2+64;
    uint8_t* buf=malloc(cap);
    fbm=calloc((size_t)WW*WNB,1);shownm=calloc((size_t)WW*WNB,1);
    if(!buf||!fbm||!shownm){fprintf(stderr,"pbfilm: out of memory\n");return 1;}
    fqn=(size_t)(bufkb+63)/64;fq=calloc(fqn,sizeof(*fq));
    for(size_t c=0;fq&&c<fqn;++c)if(!(fq[c]=malloc(CH))){fqn=c;break;}   // as much as there is
    if(!fq||fqn<1){fprintf(stderr,"pbfilm: out of memory\n");return 1;}
    in_fd=in;fcntl(in,F_SETFL,fcntl(in,F_GETFL)|O_NONBLOCK);
    signal(SIGINT,on_sig);
    while(!stop && !fq_eof && fq_len()<fqn*CH/2){   // fill half the buffer first
        if(fq_fill()){perror("pbfilm: read");return 1;}
        struct pollfd p={.fd=in,.events=POLLIN};poll(&p,1,100);
    }
    const char* dev=getenv("PBFILM_DEV");   // testing: write the packets to a file instead
    if(!dev)dev="/dev/epd";
    epd=open(dev,O_WRONLY|O_CREAT|O_TRUNC,0644);
    if(epd<0){perror(dev);return 1;}
    tty=open("/dev/tty",O_RDONLY|O_NONBLOCK);
    if(tty>=0 && !tcgetattr(tty,&saved)) {
        struct termios t=saved;t.c_lflag&=~(ICANON|ECHO);t.c_cc[VMIN]=0;t.c_cc[VTIME]=0;
        raw=!tcsetattr(tty,TCSANOW,&t);
    }
    signal(SIGINT,on_sig);signal(SIGTERM,on_sig);signal(SIGHUP,on_sig);signal(SIGPIPE,SIG_IGN);
    ctl(full?"\033]pbgfx=3\007":gw>480?"\033]pbgfx=2\007":"\033]pbgfx=1\007");   // starts white; shown matches
    unsigned frames=0,sent=0,skipped=0,run=0;int err=0,pending_cut=0;
    double t0=now(),paused_at=0,next_report=t0+5,flush_s=0,last_clean=t0;unsigned rep_skip=0,cleans=0;
    while(!stop) {
        int k=key();
        if(k=='q'||k==3)break;
        if(k==' '){paused_at=now();while(!stop){k=key();if(k==' '||k=='q'||k==3)break;idle_until(now()+0.05);}
            if(k=='q'||k==3)break;t0+=now()-paused_at;}
        uint8_t n4[4];
        int r=fq_get(n4,4);
        if(r==0)break;
        size_t n=(size_t)n4[0]|(size_t)n4[1]<<8|(size_t)n4[2]<<16|(size_t)(n4[3]&0x7f)<<24;
        pending_cut|=n4[3]>>7;   // kept until a frame is sent (skipped frames don't lose it)
        if(r<0||n>cap||fq_get(buf,n)!=1){if(!stop)fprintf(stderr,"pbfilm: film cut short at frame %u\n",frames);err=1;break;}
        size_t i=0,pos=0;int bad=0;
        while(i<n && !bad) {
            pos+=varint(buf,n,&i,&bad);size_t c=varint(buf,n,&i,&bad);
            if(bad||c>n-i||pos+c>fsz){bad=1;break;}
            for(size_t m=0;m<c;++m,++pos)fb(ox+(int)(pos/(size_t)nb))[oyb+(int)(pos%(size_t)nb)]^=buf[i+m];
            i+=c;
        }
        if(bad){fprintf(stderr,"pbfilm: bad frame %u\n",frames);err=1;break;}
        ++frames;
        double due=t0+frames/fps, late=now()-due;
        if(late>0 && run<3){++skipped;++run;continue;}   // behind: catch up before sending
        run=0;
        if(pending_cut && clean_gap>0 && now()-last_clean>=clean_gap){ctl(flash?"\033]pbclear=3\007":"\033]pbrefresh\007");last_clean=now();++cleans;}
        pending_cut=0;
        double tf=now();
        if(full)xb_stamp(1);
        int fe=full?flush(0,WW):flush(ox,ox+w);   // full screen: the x may lie outside the film
        if(full)xb_stamp(0);
        if(fe){perror("write /dev/epd");err=1;break;}
        ctl("\033]pbsync\007");
        flush_s+=now()-tf;
        ++sent;
        if(verbose && now()>=next_report) {
            fprintf(stderr,"pbfilm: %4.0f s  buffer %4zu KB  waited %5.0f ms (%u stalls)  panel writes %5.0f ms  skipped %u\n",
                    now()-t0,fq_len()/1024,wait_s*1000,stalls,flush_s*1000,skipped-rep_skip);
            wait_s=0;stalls=0;flush_s=0;rep_skip=skipped;next_report+=5;
        }
        idle_until(due);
    }
    if(run && !stop && !err) {   // frames skipped at the end
        if(full)xb_stamp(1);
        int fe=full?flush(0,WW):flush(ox,ox+w);
        if(full)xb_stamp(0);
        if(!fe){ctl("\033]pbsync\007");++sent;}
    }
    double dt=now()-t0;
    if(!stop && !err)nap(1.0);   // let the last frame settle
    ctl("\033]pbgfx=0\007");
    if(raw)tcsetattr(tty,TCSANOW,&saved);
    printf("pbfilm: %u frames in %.1f s (%.1f/s), %u sent, %u skipped, %u cleans, %.1f KB/s to the panel\n",
           frames,dt,dt>0?frames/dt:0,sent,skipped,cleans,dt>0?sent_bytes/1024.0/dt:0);
    return err;
}
