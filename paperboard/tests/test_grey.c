// Host tests for the engine's 4-level grey drive (linux/pb_grey.h). A crude panel model: each pixel
// has a darkness 0 (white) .. 6*U (black); a black push adds U, a white push takes U, clamped. With
// full push k=3 counts = 6 scans and a grey push of g=2 scans (after a 1-scan wait) the levels come
// out as black 6U, dark grey 4U, light grey 2U, white 0.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pb_grey.h"
enum { U=1, FULL=6*U };
static int fails;
#define CHECK(c,...) do{if(!(c)){printf("FAIL %s:%d: ",__FILE__,__LINE__);printf(__VA_ARGS__);puts("");++fails;}}while(0)
struct px { uint32_t t,gt,c,gc,a0,a1; int dark[32]; int scans; bool even; };
static void set_level(struct px* p,int i,int level) {   // 0 black, 1 dark grey, 2 light grey, 3 white
    uint32_t m=1u<<i;
    p->t=(p->t&~m)|(level<=1?m:0);p->gt=(p->gt&~m)|(level==1||level==2?m:0);
}
static int scan(struct px* p,bool turn,bool all,int k,int g) {   // one panel scan; returns pixels driven
    uint32_t blk,wht;
    bool down=!p->even;   // pbgfxhold=1: count down after every odd scan
    pb_grey_word(p->t,p->gt,&p->c,&p->gc,&p->a0,&p->a1,p->even,turn,all,down,k,g,1,&blk,&wht);
    CHECK(!(blk&wht),"a pixel pushed both ways");
    int n=0;
    for(int i=0;i<32;++i) {
        if(blk>>i&1){p->dark[i]+=U;if(p->dark[i]>FULL)p->dark[i]=FULL;++n;}
        if(wht>>i&1){p->dark[i]-=U;if(p->dark[i]<0)p->dark[i]=0;++n;}
    }
    p->even=!p->even;++p->scans;
    return n;
}
static int settle(struct px* p,bool turn,int k,int g) {   // scans until nothing moves or waits
    for(int s=0;s<200;++s) {
        scan(p,turn,false,k,g);
        if(!(p->a0|p->a1) && !(p->t^p->c) && !(p->gt^p->gc) && p->even)return s;
    }
    return -1;
}
static const int want_dark[4]={FULL,4*U,2*U,0};
static const char* name[4]={"black","dark grey","light grey","white"};
static void start_white(struct px* p){memset(p,0,sizeof(*p));p->even=true;}
int main(void) {
    struct px p;
    // 1. From white to every level.
    start_white(&p);
    for(int i=0;i<32;++i)set_level(&p,i,i&3);
    int s=settle(&p,true,3,2);
    CHECK(s>=0,"never settled");
    for(int i=0;i<32;++i)CHECK(p.dark[i]==want_dark[i&3],"white -> %s: darkness %d, want %d",name[i&3],p.dark[i],want_dark[i&3]);
    printf("ok   white to each level in %d scans\n",s);
    // 2. Every level to every level (both orders of turn).
    for(int turn=0;turn<2;++turn) {
        int bad=0;
        for(int from=0;from<4;++from)for(int to=0;to<4;++to) {
            start_white(&p);
            for(int i=0;i<32;++i)set_level(&p,i,from);
            settle(&p,turn,3,2);
            for(int i=0;i<32;++i)set_level(&p,i,to);
            if(settle(&p,turn,3,2)<0){++bad;continue;}
            for(int i=0;i<32;++i)if(p.dark[i]!=want_dark[to]){++bad;printf("     %s -> %s: darkness %d\n",name[from],name[to],p.dark[i]);break;}
        }
        CHECK(!bad,"level changes (turn=%d)",turn);
        if(!bad)printf("ok   every level to every level (turn round %s)\n",turn?"on":"off");
    }
    // 3. Target flips mid-push (and again mid grey push): ends at the latest target.
    for(int at=1;at<12;++at) {
        start_white(&p);
        for(int i=0;i<32;++i)set_level(&p,i,i&3);
        for(int n=0;n<at;++n)scan(&p,true,false,3,2);
        for(int i=0;i<32;++i)set_level(&p,i,3-(i&3));
        CHECK(settle(&p,true,3,2)>=0,"flip at %d never settled",at);
        for(int i=0;i<32;++i)CHECK(p.dark[i]==want_dark[3-(i&3)],"flip at scan %d, pixel %d: darkness %d, want %d",at,i,p.dark[i],want_dark[3-(i&3)]);
    }
    printf("ok   targets changed part-way through a push end where they should\n");
    // 4. Refresh (pbrefresh) of settled greys: same levels after, every pixel was driven.
    start_white(&p);
    for(int i=0;i<32;++i)set_level(&p,i,i&3);
    settle(&p,true,3,2);
    int driven=0;
    for(int n=0;n<2;++n)driven+=scan(&p,true,n==0,3,2);
    settle(&p,true,3,2);
    for(int i=0;i<32;++i)CHECK(p.dark[i]==want_dark[i&3],"after refresh %s: darkness %d",name[i&3],p.dark[i]);
    CHECK(driven>=32,"refresh drove only %d pixel-scans",driven);
    printf("ok   refresh keeps every level\n");
    // 5. Unchanged pixels are never driven once settled.
    int extra=0;for(int n=0;n<20;++n)extra+=scan(&p,true,false,3,2);
    CHECK(!extra,"settled pixels driven %d times",extra);
    printf("ok   settled pixels are left alone\n");
    // 6. Shorter grey push (g=1 scan) gives paler greys; binary targets still saturate.
    start_white(&p);
    for(int i=0;i<32;++i)set_level(&p,i,i&3);
    settle(&p,true,3,1);
    CHECK(p.dark[1]==5*U && p.dark[2]==1*U && p.dark[0]==FULL && p.dark[3]==0,"g=1 darkness %d %d %d %d",p.dark[0],p.dark[1],p.dark[2],p.dark[3]);
    printf("ok   shorter grey push\n");
    if(fails){printf("%d failure(s)\n",fails);return 1;}
    return 0;
}
