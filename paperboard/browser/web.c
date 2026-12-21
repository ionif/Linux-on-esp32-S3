// web - the start page of browse, full screen on the PaperS3 panel (held upright, 540x960, USB at the
// bottom), laid out like the games menu. Linked into browse: /usr/bin/web is a link to browse, which
// runs web_main() when started as web (or as browse --home), so both use one copy of the fonts.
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
// browse's Noto Sans faces (4-bit coverage, fonts.h): web is linked into browse and uses its copy.
struct glyph { uint16_t cp; int8_t adv, x0, y0; uint8_t w, h; uint32_t off; };   // as in fonts.h
struct face { int asc, desc, line, n; const struct glyph* g; const uint8_t* bits; };
extern const struct face* const browse_faces[5];   // body, bold, small, h1, italic (browse.c)
#define f_body (*browse_faces[0])
#define f_bold (*browse_faces[1])
#define f_small (*browse_faces[2])
#define f_h1 (*browse_faces[3])
#define f_italic (*browse_faces[4])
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
// Rounded rectangles: filled, or an outline t thick. Corners are quarter circles of radius r.
static int in_round(int x,int y,int x0,int y0,int x1,int y1,int r) {
    if(x<x0||x>=x1||y<y0||y>=y1)return 0;
    int dx=x<x0+r?x0+r-x:x>=x1-r?x-(x1-1-r):0, dy=y<y0+r?y0+r-y:y>=y1-r?y-(y1-1-r):0;
    return dx*dx+dy*dy<=r*r;
}
static void round_fill(int x0,int y0,int x1,int y1,int r,int black) {
    for(int y=y0;y<y1;++y)for(int x=x0;x<x1;++x)if(in_round(x,y,x0,y0,x1,y1,r))px(x,y,black);
}
static void round_box(int x0,int y0,int x1,int y1,int r,int t) {
    for(int y=y0;y<y1;++y)for(int x=x0;x<x1;++x)
        if(in_round(x,y,x0,y0,x1,y1,r)&&!in_round(x,y,x0+t,y0+t,x1-t,y1-t,r-t))px(x,y,1);
}
// Text in browse's faces, UTF-8. scale 2 doubles a face, sampling its coverage smoothly (the marks).
static const struct glyph* glyph(const struct face* f,unsigned cp) {
    int lo=0,hi=f->n-1;
    while(lo<=hi){int m=(lo+hi)/2;if(f->g[m].cp==cp)return &f->g[m];if(f->g[m].cp<cp)lo=m+1;else hi=m-1;}
    return cp=='?'?NULL:glyph(f,'?');
}
static unsigned next_cp(const char** s) {
    const unsigned char* u=(const unsigned char*)*s;
    unsigned c=*u++;
    if(c>=0xc0&&c<0xe0&&*u)c=(c&31)<<6|(*u++&63);
    else if(c>=0xe0&&c<0xf0&&u[0]&&u[1]){c=(c&15)<<12|(u[0]&63)<<6|(u[1]&63);u+=2;}
    else if(c>=0x80){while((*u&0xc0)==0x80)++u;c='?';}
    *s=(const char*)u;
    return c;
}
static int cov(const struct face* f,const struct glyph* g,int x,int y) {   // 0..15, 0 outside
    if(x<0||y<0||x>=g->w||y>=g->h)return 0;
    return f->bits[g->off+y*((g->w+1)/2)+x/2]>>(x&1?0:4)&15;
}
static int text_w(const struct face* f,const char* s,int sc) {
    int w=0;
    while(*s){const struct glyph* g=glyph(f,next_cp(&s));if(g)w+=g->adv*sc;}
    return w;
}
static int ftext(const struct face* f,int x,int base,const char* s,int black,int sc) {   // returns end x
    while(*s) {
        const struct glyph* g=glyph(f,next_cp(&s));
        if(!g)continue;
        for(int y=0;y<g->h*sc;++y)for(int xx=0;xx<g->w*sc;++xx) {
            int v;
            if(sc==1)v=cov(f,g,xx,y);
            else {   // bilinear, in 1/sc steps
                int fx=(2*xx+1-sc)*8/sc, fy=(2*y+1-sc)*8/sc;   // 16ths of a source pixel, centre-aligned
                int ix=fx>>4,iy=fy>>4,ax=fx&15,ay=fy&15;
                if(fx<0){ix=-1;ax=16+fx;} if(fy<0){iy=-1;ay=16+fy;}
                v=(cov(f,g,ix,iy)*(16-ax)*(16-ay)+cov(f,g,ix+1,iy)*ax*(16-ay)+cov(f,g,ix,iy+1)*(16-ax)*ay+cov(f,g,ix+1,iy+1)*ax*ay)>>8;
            }
            if(v>=7)px(x+g->x0*sc+xx,base+g->y0*sc+y,black);
        }
        x+=g->adv*sc;
    }
    return x;
}
// Text cut to a width, with an ellipsis if it had to be cut.
static void ftext_fit(const struct face* f,int x,int base,const char* s,int black,int maxw) {
    char b[160];
    snprintf(b,sizeof(b),"%s",s);
    if(text_w(f,b,1)<=maxw){ftext(f,x,base,b,black,1);return;}
    int ew=text_w(f,"\xe2\x80\xa6",1);
    size_t n=strlen(b);
    while(n>0){--n;while(n>0&&((unsigned char)b[n]&0xc0)==0x80)--n;b[n]=0;if(text_w(f,b,1)+ew<=maxw)break;}
    while(n>0&&b[n-1]==' ')b[--n]=0;
    strcat(b,"\xe2\x80\xa6");
    ftext(f,x,base,b,black,1);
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
#define CX0 14                  // cards: 2 x 4
#define CY0 116
#define CW 250
#define CH 176
#define CDX 262
#define CDY 188
#define BAR_X0 14
#define BAR_Y0 22
#define BAR_X1 414
#define BAR_Y1 86
#define QUIT_X0 426
#define QUIT_X1 526
#define ARROW_Y0 884
#define ARROW_Y1 944
#define PREV_X0 14
#define PREV_X1 124
#define NEXT_X0 416
#define NEXT_X1 526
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
// (Hacker News: HN), or the first letter of a single word (Wikipedia: W). A long name (a saved page's
// title, more than 3 words) gets its site's first letter instead.
static void site_of(const char* url,char* out,size_t n);
static void mark_of(const char* name,const char* url,char* m,size_t n) {
    int words=0;
    for(const char* s=name;*s;){while(*s==' ')++s;if(*s)++words;while(*s&&*s!=' ')++s;}
    if(words>3){char site[60];site_of(url,site,sizeof(site));m[0]=(char)toupper((unsigned char)site[0]);m[1]=0;return;}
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
static void arrow(int x0,int x1,int left,int on,int pressed) {
    if(!on)return;
    if(pressed)round_fill(x0,ARROW_Y0,x1,ARROW_Y1,14,1);else round_box(x0,ARROW_Y0,x1,ARROW_Y1,14,2);
    int cx=(x0+x1)/2,cy=(ARROW_Y0+ARROW_Y1)/2;
    for(int d=0;d<=11;++d){int x=left?cx-9+d*2:cx+9-d*2;rect(left?x:x-1,cy-d,left?x+2:x+1,cy+d+1,!pressed);}
}
static void magnifier(int cx,int cy,int black) {
    for(int y=-11;y<=11;++y)for(int x=-11;x<=11;++x){int d=x*x+y*y;if(d<=100&&d>=58)px(cx+x,cy+y,black);}
    for(int k=0;k<9;++k)rect(cx+7+k,cy+7+k,cx+10+k,cy+10+k,black);
}
static void draw_page(int pressed) {      // pressed: what is under the finger (a bookmark or HIT_*), or -1
    rect(0,0,PW,PH,0);
    int pb=pressed==HIT_BAR, pq=pressed==HIT_QUIT;
    if(pb)round_fill(BAR_X0,BAR_Y0,BAR_X1,BAR_Y1,16,1);else round_box(BAR_X0,BAR_Y0,BAR_X1,BAR_Y1,16,2);
    magnifier(BAR_X0+32,BAR_Y0+29,!pb);
    ftext(&f_body,BAR_X0+60,BAR_Y0+39,"Search or type a URL",!pb,1);
    if(pq)round_fill(QUIT_X0,BAR_Y0,QUIT_X1,BAR_Y1,16,1);else round_box(QUIT_X0,BAR_Y0,QUIT_X1,BAR_Y1,16,2);
    ftext(&f_bold,(QUIT_X0+QUIT_X1-text_w(&f_bold,"Quit",1))/2,BAR_Y0+39,"Quit",!pq,1);
    if(page>=npages())page=npages()-1;
    if(page<0)page=0;
    for(int k=0;k<PER_PAGE;++k) {
        int g=page*PER_PAGE+k;
        if(g>=nbm)break;
        int x0,y0,x1,y1;card_rect(k,&x0,&y0,&x1,&y1);
        int inv=g==pressed;
        if(inv)round_fill(x0,y0,x1,y1,18,1);else round_box(x0,y0,x1,y1,18,2);
        char m[8];mark_of(bm[g].name,bm[g].url,m,sizeof(m));
        ftext(&f_h1,x0+(CW-text_w(&f_h1,m,2))/2,y0+82,m,!inv,2);
        ftext_fit(&f_bold,x0+18,y0+130,bm[g].name,!inv,CW-36);
        char site[60];site_of(bm[g].url,site,sizeof(site));
        ftext_fit(&f_small,x0+18,y0+154,site,!inv,CW-36);
    }
    int n=npages();
    if(n>1) {
        char line[24];
        arrow(PREV_X0,PREV_X1,1,page>0,pressed==HIT_PREV);
        arrow(NEXT_X0,NEXT_X1,0,page<n-1,pressed==HIT_NEXT);
        snprintf(line,sizeof(line),"%d of %d",page+1,n);
        ftext(&f_bold,(PW-text_w(&f_bold,line,1))/2,ARROW_Y0+38,line,1,1);
    } else {
        const char* h=note?note:"Press a while reading to bookmark a page";
        ftext(&f_small,(PW-text_w(&f_small,h,1))/2,ARROW_Y0+36,h,1,1);
    }
    if(n>1&&note)ftext(&f_small,(PW-text_w(&f_small,note,1))/2,ARROW_Y0-12,note,1,1);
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

int web_main(void);
int web_main(void) {   // browse runs this when started as web (or browse --home)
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
