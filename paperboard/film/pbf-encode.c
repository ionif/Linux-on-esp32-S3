// pbf-encode - turn 8-bit grey frames (ffmpeg -f rawvideo -pix_fmt gray) into a PBF film for pbfilm.
// Runs on the host (macOS/Linux): cc -O2 -o pbf-encode pbf-encode.c
//   ffmpeg ... -f rawvideo -pix_fmt gray - | pbf-encode W H FPS [HYST] > film.pbf
// HYST (grey levels, default 0): a pixel only changes when its grey crosses its dither threshold by
// more than this. Film grain near a threshold otherwise flips pixels every frame; on e-paper each flip
// costs drive time and stream bandwidth, while real motion moves well past the threshold.
// W <= 540 (portrait columns), H a multiple of 8, <= 960 (over 432 plays full screen, pbgfx=3).
// make-film.sh does the ffmpeg part.
//
// Dithering is ordered (8x8 Bayer): a still area gives the same pattern frame after frame, so only
// what moves changes. Error diffusion (as Doom uses) makes the whole picture shimmer, and on
// e-paper every changed pixel costs drive time and ghosting.
//
// PBF format (little endian):
//   header 16 bytes: "PBF1", u16 w, u16 h, u16 fps*100, u16 0, u32 frames (0 = unknown)
//   frame:           u32 n, then n bytes of ops on the frame's bytes in column order (column x =
//                    portrait x, h/8 bytes, byte j bit k = pixel y=8j+k, 1 = black), each op:
//                    varint skip, varint count, count bytes XORed into the bytes after the skip.
//   The first frame is relative to all white (all zero).
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static const uint8_t bayer[8][8]={
    { 0,32, 8,40, 2,34,10,42},{48,16,56,24,50,18,58,26},{12,44, 4,36,14,46, 6,38},{60,28,52,20,62,30,54,22},
    { 3,35,11,43, 1,33, 9,41},{51,19,59,27,49,17,57,25},{15,47, 7,39,13,45, 5,37},{63,31,55,23,61,29,53,21}};
static void u16(uint8_t* p,unsigned v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static void u32(uint8_t* p,uint32_t v){for(int i=0;i<4;++i)p[i]=(uint8_t)(v>>(8*i));}
static size_t varint(uint8_t* p,size_t v){size_t n=0;do{uint8_t b=v&0x7f;v>>=7;p[n++]=b|(v?0x80:0);}while(v);return n;}
int main(int argc,char** argv) {
    if(argc!=4 && argc!=5){fprintf(stderr,"usage: pbf-encode W H FPS [HYST] < gray frames > film.pbf\n");return 2;}
    int w=atoi(argv[1]),h=atoi(argv[2]);double fps=atof(argv[3]);int hy=argc>4?atoi(argv[4]):0;
    if(w<1||w>540||h<8||h>960||h%8||fps<=0||fps>60){fprintf(stderr,"pbf-encode: bad size or fps\n");return 2;}
    size_t nb=(size_t)h/8, fsz=(size_t)w*nb;
    uint8_t *grey=malloc((size_t)w*h),*cur=calloc(fsz,1),*prev=calloc(fsz,1),*out=malloc(fsz*3+16);
    if(!grey||!cur||!prev||!out)return 1;
    uint8_t hdr[16]="PBF1";u16(hdr+4,w);u16(hdr+6,h);u16(hdr+8,(unsigned)(fps*100+0.5));u16(hdr+10,0);u32(hdr+12,0);
    fwrite(hdr,1,16,stdout);
    uint32_t frames=0;uint64_t total=0;size_t biggest=0;
    while(fread(grey,1,(size_t)w*h,stdin)==(size_t)w*h) {
        memset(cur,0,fsz);
        for(int y=0;y<h;++y)for(int x=0;x<w;++x) {
            int t=bayer[y&7][x&7]*4+2, v=grey[(size_t)y*w+x];   // black if v < t (v/256 < (b+0.5)/64)
            size_t i=(size_t)x*nb+(size_t)(y>>3);uint8_t m=(uint8_t)(1u<<(y&7));
            if(frames && hy)t+=(prev[i]&m)?hy:-hy;   // was black: stays black until clearly lighter
            if(v<t)cur[i]|=m;
        }
        // Ops: runs of changed bytes; gaps of 3 or fewer unchanged bytes are taken into the run.
        size_t n=4,i=0,last=0;
        while(i<fsz) {
            if(cur[i]==prev[i]){++i;continue;}
            size_t j=i+1,k=i+1;
            while(j<fsz){if(cur[j]!=prev[j]){k=++j;continue;}if(j-k>=3)break;++j;}
            n+=varint(out+n,i-last);n+=varint(out+n,k-i);
            for(size_t m=i;m<k;++m)out[n++]=cur[m]^prev[m];
            last=i=k;
        }
        u32(out,(uint32_t)(n-4));fwrite(out,1,n,stdout);
        memcpy(prev,cur,fsz);++frames;total+=n;if(n>biggest)biggest=n;
    }
    if(!fseek(stdout,12,SEEK_SET)){u32(hdr+12,frames);fwrite(hdr+12,1,4,stdout);}   // when not a pipe
    fprintf(stderr,"pbf-encode: %u frames %dx%d at %.2f fps, %.1f KB/frame avg, %.1f KB max, %.2f MB\n",
            frames,w,h,fps,frames?total/1024.0/frames:0,biggest/1024.0,(total+16)/1048576.0);
    return 0;
}
