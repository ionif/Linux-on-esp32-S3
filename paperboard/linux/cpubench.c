// cpubench - what limits code speed on the Linux core (core 1) of the ESP32-S3.
//   cpubench
// Prints cycles (at 240 MHz) per unit of work for:
//   alu      16 dependent adds in a small loop: the core's real speed when code and data are cached
//   code N   N adds in a row (straight-line code, 3 bytes each), run repeatedly: once the block no
//            longer fits the instruction cache, every pass refetches it from flash (XIP)
//   load N   a sum over an N-byte array, 4-byte loads: data cache hits, then PSRAM misses
//   miss N   one load per 32 bytes over N bytes: the cost of a data cache line fill from PSRAM
// Run it idle, then with something keeping core 0 busy (e.g. `gfxdemo full` on the panel), to see
// how much core 0 slows core 1 down through the shared caches.
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void) {
    struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);
    return t.tv_sec+t.tv_nsec*1e-9;
}
static void report(const char* what,double secs,double units) {
    printf("%-14s %8.2f cycles per unit (%.0f units in %.2f s)\n",what,secs*240e6/units,units,secs);
}

#ifdef __XTENSA__
#define ADD1 "add %0, %0, %1\n"
#define ADDS(n,a,b) __asm__ volatile(".rept " #n "\n" ADD1 ".endr\n" : "+r"(a) : "r"(b))
#else   // host syntax check only: the numbers mean nothing off the board
#define ADDS(n,a,b) do{for(int k_=0;k_<(n);++k_)__asm__ volatile("" : "+r"(a));(a)+=(b)*(n);}while(0)
#endif
#define CODE(n) static __attribute__((noinline)) uint32_t code_##n(uint32_t a,uint32_t b) { \
        ADDS(n,a,b); return a; }
CODE(1024)
CODE(4096)
CODE(16384)

static uint32_t alu(long n,uint32_t a,uint32_t b) {
    for(long i=0;i<n;++i)
        ADDS(16,a,b);
    return a;
}
static uint32_t load(const uint32_t* p,size_t words,int passes) {
    uint32_t s=0;
    for(int k=0;k<passes;++k)
        for(size_t i=0;i<words;++i)s+=p[i];
    return s;
}
static uint32_t miss(const uint32_t* p,size_t words,int passes) {
    uint32_t s=0;
    for(int k=0;k<passes;++k)
        for(size_t i=0;i<words;i+=8)s+=p[i];   // 8 words = 32 bytes
    return s;
}

int main(void) {
    volatile uint32_t sink=0;
    double t;
    long n=2000000;
    t=now();sink+=alu(n,1,3);report("alu (16 adds)",now()-t,n*16.0);

    t=now();for(int i=0;i<4000;++i)sink+=code_1024(i,3);report("code 1024 (3K)",now()-t,4000*1024.0);
    t=now();for(int i=0;i<1000;++i)sink+=code_4096(i,3);report("code 4096 (12K)",now()-t,1000*4096.0);
    t=now();for(int i=0;i<250;++i)sink+=code_16384(i,3);report("code 16384 (48K)",now()-t,250*16384.0);

    static const size_t sizes[]={1024,16384,65536,262144};
    uint32_t* buf=malloc(262144);
    if(!buf){perror("cpubench: malloc");return 1;}
    for(size_t i=0;i<262144/4;++i)buf[i]=(uint32_t)i;
    for(unsigned k=0;k<sizeof(sizes)/sizeof(sizes[0]);++k) {
        size_t words=sizes[k]/4;int passes=(int)(4194304/sizes[k]);
        char name[32];
        snprintf(name,sizeof(name),"load %zuK",sizes[k]/1024);
        t=now();sink+=load(buf,words,passes);report(name,now()-t,(double)words*passes);
        snprintf(name,sizeof(name),"miss %zuK",sizes[k]/1024);
        t=now();sink+=miss(buf,words,passes);report(name,now()-t,(double)words/8*passes);
    }
    free(buf);
    return sink==12345?1:0;
}
