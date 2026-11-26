// gfxdemo - pixel-mode test for the PaperS3 panel window (480x432 portrait, 1 bit per pixel).
//   gfxdemo [box|full] [seconds] [fps]
//     box   (default) a 64x64 box bouncing over a border: only the columns that change are sent
//     full  invert the whole window every frame: worst case, every column every frame (it flashes)
//     fps   frame-rate cap; 0 = as fast as /dev/epd takes them. Default 20 for box, 0 for full.
//   q (or Ctrl-C) quits early; the terminal comes back either way. Prints frames per second.
// Protocol (see pb_console.c): ESC]pbgfx=1 BEL enters pixel mode; each write of
// "ESC _ p x" + u16 x0, u8 yb, u8 nb, u16 ncols + ncols*nb bytes draws portrait columns
// x0.. (byte j bit k = pixel y=(yb+j)*8+k, 1 = black); ESC]pbsync BEL ends a frame (core 0 shows
// the newest finished frame once the previous one has settled); ESC]pbgfx=0 BEL returns to the terminal.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#define W 480
#define H 432
#define NB (H/8)          // bytes per portrait column
#define MAXPKT 512        // /dev/epd write limit
#define HDR 10
static unsigned char fb[W][NB], shown[W][NB];
static int fd=-1;
static struct termios saved;
static int raw;
static volatile sig_atomic_t stop;
static void on_sig(int s){(void)s;stop=1;}
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static int put(const void* p,size_t n) {
    for(;;){ssize_t r=write(fd,p,n);if(r==(ssize_t)n)return 0;if(r<0&&errno==EINTR&&!stop)continue;return -1;}
}
static void ctl(const char* s){put(s,strlen(s));}
static void px(int x,int y,int on) {
    if(x<0||x>=W||y<0||y>=H)return;
    unsigned char m=(unsigned char)(1u<<(y&7));
    if(on)fb[x][y>>3]|=m;else fb[x][y>>3]&=(unsigned char)~m;
}
static void rect(int x0,int y0,int w,int h,int on){for(int x=x0;x<x0+w;++x)for(int y=y0;y<y0+h;++y)px(x,y,on);}
// Send the columns that differ from what was last sent, in runs, trimmed to the changed bytes.
static unsigned long sent_bytes, packets;
static int flush(void) {
    unsigned char pkt[MAXPKT];
    int x=0;
    while(x<W) {
        if(!memcmp(fb[x],shown[x],NB)){++x;continue;}
        // A run of changed columns: find the changed byte range over it as it grows.
        int lo=NB,hi=-1,x1=x;
        while(x1<W && memcmp(fb[x1],shown[x1],NB)) {
            int l=0,h=NB-1;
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
        if(put(pkt,HDR+(size_t)nc*nb))return -1;
        sent_bytes+=HDR+(size_t)nc*nb;++packets;
        x=x1;
    }
    return 0;
}
static int key_quit(void) {
    struct pollfd p={.fd=STDIN_FILENO,.events=POLLIN};
    char c;
    while(poll(&p,1,0)>0 && read(STDIN_FILENO,&c,1)==1)if(c=='q'||c==3)return 1;
    return 0;
}
int main(int argc,char** argv) {
    int full=argc>1&&!strcmp(argv[1],"full");
    if(argc>1&&strcmp(argv[1],"full")&&strcmp(argv[1],"box")){fprintf(stderr,"usage: gfxdemo [box|full] [seconds] [fps]\n");return 2;}
    double secs=argc>2?atof(argv[2]):10, fps=argc>3?atof(argv[3]):(full?0:20);
    fd=open("/dev/epd",O_WRONLY);
    if(fd<0){perror("/dev/epd");return 1;}
    if(isatty(STDIN_FILENO)&&!tcgetattr(STDIN_FILENO,&saved)) {
        struct termios t=saved;t.c_lflag&=~(ICANON|ECHO|ISIG);t.c_cc[VMIN]=0;t.c_cc[VTIME]=0;
        raw=!tcsetattr(STDIN_FILENO,TCSANOW,&t);
    }
    signal(SIGINT,on_sig);signal(SIGTERM,on_sig);signal(SIGHUP,on_sig);
    ctl("\033]pbgfx=1\007");   // window starts white; shown[] matches that
    int bx=40,by=40,dx=6,dy=4,frames=0;
    double t0=now();
    while(!stop && now()-t0<secs) {
        if(full) memset(fb,(frames&1)?0xff:0x00,sizeof(fb));
        else {
            rect(bx,by,64,64,0);
            bx+=dx;by+=dy;
            if(bx<8||bx+64>W-8){dx=-dx;bx+=2*dx;}
            if(by<8||by+64>H-8){dy=-dy;by+=2*dy;}
            rect(0,0,W,4,1);rect(0,H-4,W,4,1);rect(0,0,4,H,1);rect(W-4,0,4,H,1);
            rect(bx,by,64,64,1);
        }
        if(flush()){perror("write /dev/epd");break;}
        ctl("\033]pbsync\007");   // end of frame: core 0 shows it once the previous one has settled
        ++frames;
        if(key_quit())break;
        if(fps>0){double wait=t0+frames/fps-now();if(wait>0){struct timespec ts={(time_t)wait,(long)((wait-(time_t)wait)*1e9)};nanosleep(&ts,NULL);}}
    }
    double dt=now()-t0;
    ctl("\033]pbgfx=0\007");
    if(raw)tcsetattr(STDIN_FILENO,TCSANOW,&saved);
    printf("gfxdemo %s: %d frames in %.2f s = %.1f fps, %lu packets, %.1f KB/s\n",full?"full":"box",
           frames,dt,frames/dt,packets,sent_bytes/1024.0/dt);
    return 0;
}
