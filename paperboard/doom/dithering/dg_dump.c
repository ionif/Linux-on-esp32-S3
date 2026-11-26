// Mac-only frame dumper for dithering previews: saves raw 320x200 palette-index frames + palette.
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include "doomgeneric.h"
#include "i_video.h"
static struct timespec t0; static int n;
void DG_Init(void){clock_gettime(CLOCK_MONOTONIC,&t0);}
void DG_DrawFrame(void){
  ++n;
  if(n%60==0){char p[64];snprintf(p,64,"frame%03d.raw",n/60);FILE*f=fopen(p,"wb");
    fwrite(DG_ScreenBuffer,1,320*200,f);for(int i=0;i<256;++i){fputc(colors[i].r,f);fputc(colors[i].g,f);fputc(colors[i].b,f);}fclose(f);}
  if(n>=60*12)exit(0);
}
void DG_SleepMs(uint32_t ms){usleep(ms*1000);}
uint32_t DG_GetTicksMs(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (t.tv_sec-t0.tv_sec)*1000+(t.tv_nsec-t0.tv_nsec)/1000000;}
int DG_GetKey(int*p,unsigned char*k){(void)p;(void)k;return 0;}
void DG_SetWindowTitle(const char*t){(void)t;}
int main(int c,char**v){doomgeneric_Create(c,v);for(;;)doomgeneric_Tick();}
