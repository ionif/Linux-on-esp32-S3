// web - the start page of browse, full screen on the PaperS3 panel (held upright, 540x960, USB at the
// bottom), laid out like the games menu.
//
// At the top, a bar: tap it to type an address or search words (browse opens with its prompt, over
// the touch keyboard). Below it the bookmarks as cards, 8 to a page (2 x 4): a big mark made from the
// name, the name and the site. Tap a card to read that page in browse; when browse quits (q), this
// page comes back. In browse, a bookmarks the page being read. The arrows at the bottom turn pages.
// QUIT (top right), q from a keyboard, or Ctrl-C returns to the shell.
// Bookmarks: see ../common/bookmarks.h (CARD/bookmarks.txt, or ~/.bookmarks; one per line).
// Touch: ESC]pbtouch=1 ("ESC G T n x y..." on stdin, upright coordinates); a tap acts on lift.
// Env: WEB_EPD=FILE writes the panel stream to FILE (testing on a host), WEB_DUMP=FILE writes the
// page as a PGM and quits, WEB_PAGE=N starts on page N, WEB_BOOKMARKS=FILE (see bookmarks.h).
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#define PB_FONT_STORAGE
#include "../common/font8x8_basic.h"
#include "../common/bookmarks.h"

#define W 960                   // panel buffer, landscape rows as in Doom's flush (see px)
#define H 540
#define PW 540                  // drawn upright: PW x PH, touch coordinates as they come
#define PH 960
#define WORDS (W/32)
#define LBYTES (4*WORDS)
#define MAXPKT 512
#define HDR 10

static int epd=-1, raw;
static struct termios saved;
static uint32_t (*fb)[WORDS], (*shown)[WORDS];   // H rows, bit set = black; only while the page is up
#define BUFS (2*H*LBYTES)

static void put(const void* p,size_t n) {
    while(n){ssize_t r=write(epd,p,n);if(r<0&&errno==EINTR)continue;if(r<=0)return;p=(const char*)p+r;n-=(size_t)r;}
}
static void ctl(const char* s){put(s,strlen(s));}

// ---- drawing (as games.c) --------------------------------------------------------------------------
static void px(int x,int y,int black) {   // upright x, y
    if(x<0||x>=PW||y<0||y>=PH)return;
    int lx=y, ly=H-1-x;
    if(black)fb[ly][lx>>5]|=1u<<(lx&31);else fb[ly][lx>>5]&=~(1u<<(lx&31));
}
static void rect(int x0,int y0,int x1,int y1,int black){for(int y=y0;y<y1;++y)for(int x=x0;x<x1;++x)px(x,y,black);}
static void box(int x0,int y0,int x1,int y1,int t) {
    rect(x0,y0,x1,y0+t,1);rect(x0,y1-t,x1,y1,1);rect(x0,y0,x0+t,y1,1);rect(x1-t,y0,x1,y1,1);
}
static int text(int x,int y,int sc,const char* s,int black,int max_chars) {   // returns end x
    for(int n=0;*s && n<max_chars;++s,++n,x+=8*sc) {
        unsigned char c=(unsigned char)*s;
        if(c>=128)c='?';
        for(int r=0;r<8;++r)for(int b=0;b<8;++b)
            if(font8x8_basic[c][r]>>b&1)rect(x+b*sc,y+r*sc,x+(b+1)*sc,y+(r+1)*sc,black);
    }
    return x;
}
static void flush(void) {   // changed rows to the panel as column packets, as Doom does
    unsigned char pkt[MAXPKT];
    int y=0;
    while(y<H) {
        if(!memcmp(fb[y],shown[y],LBYTES)){++y;continue;}
        int lo=LBYTES,hi=-1,y1=y;
        while(y1<H && memcmp(fb[y1],shown[y1],LBYTES)) {
            const unsigned char *f=(const unsigned char*)fb[y1],*o=(const unsigned char*)shown[y1];
            int l=0,h=LBYTES-1;
            while(f[l]==o[l])++l;
            while(f[h]==o[h])--h;
            int nlo=l<lo?l:lo,nhi=h>hi?h:hi;
            if((y1-y+1)*(nhi-nlo+1)>MAXPKT-HDR)break;
            lo=nlo;hi=nhi;++y1;
        }
        int nb=hi-lo+1,nc=y1-y,x0=H-y1;
        pkt[0]=0x1b;pkt[1]='_';pkt[2]='p';pkt[3]='x';
        pkt[4]=(unsigned char)x0;pkt[5]=(unsigned char)(x0>>8);pkt[6]=(unsigned char)lo;pkt[7]=(unsigned char)nb;
        pkt[8]=(unsigned char)nc;pkt[9]=(unsigned char)(nc>>8);
        unsigned char* p=pkt+HDR;
        for(int r=y1-1;r>=y;--r){memcpy(p,(const unsigned char*)fb[r]+lo,(size_t)nb);p+=nb;memcpy(shown[r],fb[r],LBYTES);}
        put(pkt,(size_t)(p-pkt));
        y=y1;
    }
    ctl("\033]pbsync\007");
}
static void dump(const char* path) {
    FILE* f=fopen(path,"wb");
    if(!f){perror(path);return;}
    fprintf(f,"P5\n%d %d\n255\n",PW,PH);
    for(int y=0;y<PH;++y)for(int x=0;x<PW;++x){int lx=y,ly=H-1-x;fputc(fb[ly][lx>>5]>>(lx&31)&1?0:255,f);}
    fclose(f);
}

// ---- the page --------------------------------------------------------------------------------------
static struct bookmark bm[BM_MAX];
static int nbm;
#define PER_PAGE 8
#define CX0 13                  // cards: 2 x 4, as the games menu
#define CY0 104
#define CW 250
#define CH 190
#define CDX 264
#define CDY 198
#define MARK_H 120              // the mark's area at the top of a card
#define BAR_X0 14
#define BAR_Y0 14
#define BAR_X1 392
#define BAR_Y1 72
#define QUIT_X0 404
#define QUIT_X1 526
#define ARROW_Y0 904
#define ARROW_Y1 952
#define PREV_X0 13
#define PREV_X1 103
#define NEXT_X0 437
#define NEXT_X1 527
#define HIT_BAR -2
#define HIT_QUIT -3
#define HIT_PREV -5             // (-1 nothing, -4 no tap yet: see main)
#define HIT_NEXT -6
static int page;
static const char* note;
static int npages(void){return nbm?(nbm+PER_PAGE-1)/PER_PAGE:1;}
static void card_rect(int i,int* x0,int* y0,int* x1,int* y1) {
    *x0=CX0+(i%2)*CDX;*y0=CY0+(i/2)*CDY;*x1=*x0+CW;*y1=*y0+CH;
}
// The mark: a short all-capitals first word as it is (NPR, LWN, CNN), else the initials of the words
// (Hacker News: HN), or the first letter of a single word (Wikipedia: W).
static void mark_of(const char* name,char* m,size_t n) {
    size_t k=0,fw=strcspn(name," ");
    int caps=fw>=2&&fw<=4;
    for(size_t i=0;i<fw;++i)if(!isupper((unsigned char)name[i])&&!isdigit((unsigned char)name[i]))caps=0;
    if(caps){for(size_t i=0;i<fw&&k<n-1;++i)m[k++]=name[i];}
    else for(const char* s=name;*s&&k<3&&k<n-1;) {
        while(*s==' ')++s;
        if(!*s)break;
        m[k++]=(char)toupper((unsigned char)*s);
        while(*s&&*s!=' ')++s;
    }
    m[k]=0;
}
static void site_of(const char* url,char* out,size_t n) {   // the host, without www.
    const char* s=strstr(url,"://");s=s?s+3:url;
    if(!strncmp(s,"www.",4))s+=4;
    size_t l=strcspn(s,"/?#");
    if(l>=n)l=n-1;
    memcpy(out,s,l);out[l]=0;
}
static void arrow(int x0,int x1,int left,int on) {
    box(x0,ARROW_Y0,x1,ARROW_Y1,on?4:1);
    if(!on)return;
    int cx=(x0+x1)/2,cy=(ARROW_Y0+ARROW_Y1)/2;
    for(int d=0;d<=12;++d){int x=left?cx-12+d*2:cx+12-d*2;rect(left?x:x-1,cy-d,left?x+2:x+1,cy+d+1,1);}
}
static void draw_page(int pressed) {      // pressed: what is under the finger (a bookmark or HIT_*), or -1
    rect(0,0,PW,PH,0);
    // The bar
    if(pressed==HIT_BAR)rect(BAR_X0,BAR_Y0,BAR_X1,BAR_Y1,1);
    box(BAR_X0,BAR_Y0,BAR_X1,BAR_Y1,4);
    text(BAR_X0+16,BAR_Y0+21,2,"Search or type a URL",pressed!=HIT_BAR,21);
    if(pressed==HIT_QUIT)rect(QUIT_X0,BAR_Y0,QUIT_X1,BAR_Y1,1);
    box(QUIT_X0,BAR_Y0,QUIT_X1,BAR_Y1,4);
    text(QUIT_X0+17,BAR_Y0+17,3,"QUIT",pressed!=HIT_QUIT,4);
    text(18,82,2,note?note:"in browse, a bookmarks a page",1,31);
    if(page>=npages())page=npages()-1;
    if(page<0)page=0;
    for(int k=0;k<PER_PAGE;++k) {
        int g=page*PER_PAGE+k;
        if(g>=nbm)break;
        int x0,y0,x1,y1;card_rect(k,&x0,&y0,&x1,&y1);
        int inv=g==pressed;
        box(x0,y0,x1,y1,3);
        if(inv)rect(x0+3,y0+3,x1-3,y1-3,1);
        char m[8];mark_of(bm[g].name,m,sizeof(m));
        int ml=(int)strlen(m),sc=ml<=2?8:6;   // the mark, centred in its area
        text(x0+CW/2-ml*4*sc,y0+(MARK_H-8*sc)/2+6,sc,m,!inv,ml);
        rect(x0+12,y0+MARK_H,x1-12,y0+MARK_H+2,!inv);
        const char* name=bm[g].name;
        int len=(int)strlen(name),fit=(CW-18)/16;
        text(x0+10,y0+MARK_H+12,len<=9?3:2,name,!inv,len<=9?len:fit);
        char site[40];site_of(bm[g].url,site,sizeof(site));
        text(x0+10,y0+MARK_H+(len<=9?44:38),1,site,!inv,28);
    }
    int n=npages();
    if(n>1) {
        char line[16];
        arrow(PREV_X0,PREV_X1,1,page>0);
        arrow(NEXT_X0,NEXT_X1,0,page<n-1);
        snprintf(line,sizeof(line),"%d / %d",page+1,n);
        text(PW/2-(int)strlen(line)*12,ARROW_Y0+12,3,line,1,9);
    }
}
static int hit(int x,int y) {
    if(y<BAR_Y1+10) {
        if(x>=BAR_X0&&x<BAR_X1)return HIT_BAR;
        if(x>=QUIT_X0-4)return HIT_QUIT;
        return -1;
    }
    if(y>=ARROW_Y0-12) {
        if(x<PREV_X1+30 && page>0)return HIT_PREV;
        if(x>=NEXT_X0-30 && page<npages()-1)return HIT_NEXT;
        return -1;
    }
    for(int k=0;k<PER_PAGE;++k) {
        int g=page*PER_PAGE+k;if(g>=nbm)break;
        int x0,y0,x1,y1;card_rect(k,&x0,&y0,&x1,&y1);
        if(x>=x0&&x<x1&&y>=y0&&y<y1)return g;
    }
    return -1;
}

// ---- panel, terminal, browse ------------------------------------------------------------------------
static void close_panel(void) {
    if(epd>=0){ctl("\033]pbtouch=0\007");ctl("\033]pbgfx=0\007");close(epd);epd=-1;}
    if(fb){munmap(fb,BUFS);fb=shown=NULL;}
    if(raw){tcsetattr(STDIN_FILENO,TCSANOW,&saved);raw=0;}
}
static int open_panel(void) {
    const char* e=getenv("WEB_EPD");
    epd=open(e?e:"/dev/epd",O_WRONLY|O_CREAT|(e?O_TRUNC:0),0644);
    if(epd<0){perror(e?e:"/dev/epd");return -1;}
    if(isatty(STDIN_FILENO)&&!tcgetattr(STDIN_FILENO,&saved)) {
        struct termios t=saved;
        t.c_lflag&=~(ICANON|ECHO|ISIG);t.c_iflag&=~(ICRNL|IXON);t.c_cc[VMIN]=0;t.c_cc[VTIME]=1;
        raw=!tcsetattr(STDIN_FILENO,TCSANOW,&t);
    }
    // Mapped only while the page is up, so browse has the memory (zero = white, as the panel starts).
    void* m=mmap(NULL,BUFS,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if(m==MAP_FAILED){perror("web: screen memory");close_panel();return -1;}
    fb=m;shown=fb+H;
    ctl("\033]pbgfx=3\007");                  // full screen, starts white
    ctl("\033]pbtouch=1\007");
    return 0;
}
static volatile sig_atomic_t quit;
static void on_signal(int s){(void)s;quit=1;}

static void run_browse(const char* arg) {   // a bookmark's address, or --go for the prompt
    close_panel();
    tcflush(STDIN_FILENO,TCIFLUSH);
    pid_t pid=vfork();
    if(pid==0){execlp("browse","browse",arg,(char*)NULL);_exit(127);}
    note=NULL;
    if(pid<0){perror("web: vfork");note="could not start browse";return;}
    signal(SIGINT,SIG_IGN);                   // Ctrl-C goes to browse
    int st=0;
    while(waitpid(pid,&st,0)<0 && errno==EINTR){}
    signal(SIGINT,on_signal);
    if(WIFEXITED(st)&&WEXITSTATUS(st)==127)note="could not start browse";
}

static int two(const unsigned char* p){return ((p[0]-'0')<<6)|(p[1]-'0');}

int main(void) {
    signal(SIGINT,on_signal);signal(SIGTERM,on_signal);signal(SIGHUP,on_signal);
    setenv("BROWSE_HOME","1",1);              // browse: h on its first page comes back here
    nbm=bm_load(bm);
    if(getenv("WEB_PAGE"))page=atoi(getenv("WEB_PAGE"))-1;
    if(page<0)page=0;
    if(open_panel())return 1;
    draw_page(-1);flush();
    const char* dump_path=getenv("WEB_DUMP");
    if(dump_path){dump(dump_path);close_panel();return 0;}
    unsigned char buf[256];int len=0;
    int down=-1;
    while(!quit) {
        ssize_t r=read(STDIN_FILENO,buf+len,sizeof(buf)-(size_t)len);
        if(r==0 && !isatty(STDIN_FILENO))break;
        if(r>0)len+=(int)r;
        int i=0,act=-4;
        while(i<len) {
            if(buf[i]!=0x1b) {
                if(buf[i]=='q'||buf[i]==3)quit=1;
                else if(buf[i]=='g'||buf[i]=='/')act=HIT_BAR;
                ++i;continue;
            }
            int have=len-i;
            if(have<3)break;
            if(buf[i+1]=='G' && buf[i+2]=='T') {
                if(have<4)break;
                int n=buf[i+3]-'0';
                if(n<0||n>2){i+=4;continue;}
                if(have<4+4*n)break;
                if(n>0) {
                    int h=hit(two(buf+i+4),two(buf+i+6));
                    if(h!=down){down=h;draw_page(h);flush();}
                } else if(down!=-1){act=down;down=-1;}
                i+=4+4*n;continue;
            }
            i+=3;
        }
        if(i>=len)len=0;else if(i>0){memmove(buf,buf+i,(size_t)(len-i));len-=i;}
        if(len && r<=0)len=0;
        if(act==HIT_QUIT)break;
        if(act==HIT_PREV||act==HIT_NEXT){page+=act==HIT_NEXT?1:-1;draw_page(-1);flush();continue;}
        if(act==HIT_BAR||act>=0) {
            run_browse(act==HIT_BAR?"--go":bm[act].url);
            nbm=bm_load(bm);                  // browse may have added one
            if(open_panel())return 1;
            draw_page(-1);flush();
            len=0;down=-1;
        } else if(act==-1){draw_page(-1);flush();}   // lifted off nothing: drop the pressed look
    }
    close_panel();
    return 0;
}
