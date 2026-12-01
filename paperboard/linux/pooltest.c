// pooltest - proof-of-concept tests for /dev/pagepool (esp32-pagepool.c + core 0's linux_mmu.c).
//   pooltest [churn-ops]
// 1. patterns: map 1..N pages, fill every word with an address-derived pattern, verify, unmap.
// 2. churn: random map/unmap with several live blocks; after every operation all live blocks are
//    verified in full (catches stale cache lines, wrong slots, pages handed out twice).
// 3. fill: map MAXPAGES single pages (the pool's blocks come out of Linux's own memory, so the tests
//    never hold more than MAXPAGES x 64 KB), check them all, free them.
// Each mapping uses its own file-offset range (NOMMU merges overlapping shared mappings of one file).
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PAGE 0x10000u
#define MAXLIVE 64
#define MAXPAGES 8            // never hold more than this many 64 KB blocks (512 KB) at once
#define OFFSLOTS 400
#define OFFSTRIDE (4u << 20)   // > largest mapping, so offset ranges never overlap

struct blk { uint32_t* p; unsigned pages, seed, off; };
static int fd;
static unsigned char off_used[OFFSLOTS];
static unsigned long long map_us, unmap_us;
static unsigned maps, unmaps;

static unsigned long long now_us(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000u + (unsigned long long)t.tv_nsec / 1000u;
}
static void status(const char* when) {
    char s[256]; ssize_t n = pread(fd, s, sizeof(s) - 1, 0);
    if (n > 0) { s[n] = 0; printf("  [%s] %s", when, s); }
}
static int blk_map(struct blk* b, unsigned pages, unsigned seed) {
    unsigned o = 0;
    while (o < OFFSLOTS && off_used[o]) ++o;
    if (o == OFFSLOTS) { errno = EMFILE; return -1; }
    unsigned long long t = now_us();
    void* p = mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)o * OFFSTRIDE);
    if (p == MAP_FAILED) return -1;
    map_us += now_us() - t; ++maps;
    off_used[o] = 1;
    b->p = p; b->pages = pages; b->seed = seed; b->off = o;
    return 0;
}
static void blk_unmap(struct blk* b) {
    unsigned long long t = now_us();
    munmap(b->p, b->pages * PAGE);
    unmap_us += now_us() - t; ++unmaps;
    off_used[b->off] = 0;
    b->p = NULL;
}
static uint32_t pat(const struct blk* b, unsigned i) { return (b->seed * 2654435761u) ^ (i * 0x9e3779b9u) ^ i; }
static void fill(struct blk* b) {
    unsigned n = b->pages * PAGE / 4;
    for (unsigned i = 0; i < n; ++i) b->p[i] = pat(b, i);
}
static int check(const struct blk* b, int zero) {   // 0 = OK
    unsigned n = b->pages * PAGE / 4;
    for (unsigned i = 0; i < n; ++i) {
        uint32_t want = zero ? 0 : pat(b, i);
        if (b->p[i] != want) {
            printf("  MISMATCH block %p (seed %u, %u pages) word %u (page %u): 0x%08x != 0x%08x\n",
                   (void*)b->p, b->seed, b->pages, i, i * 4 / PAGE, b->p[i], want);
            return 1;
        }
    }
    return 0;
}

int main(int argc, char** argv) {
    int churn_ops = argc > 1 ? atoi(argv[1]) : 2000, bad = 0;
    fd = open("/dev/pagepool", O_RDWR);
    if (fd < 0) { perror("pooltest: /dev/pagepool"); return 1; }
    status("start");

    printf("1. patterns\n");
    for (unsigned pages = 1; pages <= 8 && !bad; ++pages) {
        struct blk b;
        if (blk_map(&b, pages, pages)) { printf("  map %u pages: %s\n", pages, strerror(errno)); break; }
        void* at = b.p;
        bad |= check(&b, 1);   // new memory is zeroed
        fill(&b);
        bad |= check(&b, 0);
        blk_unmap(&b);
        printf("  %u pages at %p: %s\n", pages, at, bad ? "FAIL" : "ok");
    }

    printf("2. churn, %d operations\n", churn_ops);
    struct blk live[MAXLIVE]; int nlive = 0, live_pages = 0;
    unsigned seed = 1000, fails = 0;
    srand(12345);
    for (int op = 0; op < churn_ops && !bad; ++op) {
        unsigned want = 1 + rand() % 3;
        if (nlive && (rand() % 2 || nlive == MAXLIVE || live_pages + want > MAXPAGES)) {
            int k = rand() % nlive;
            live_pages -= live[k].pages;
            blk_unmap(&live[k]);
            live[k] = live[--nlive];
        } else {
            struct blk b;
            if (blk_map(&b, want, ++seed) == 0) {
                bad |= check(&b, 1);
                fill(&b);
                live[nlive++] = b;
                live_pages += want;
            } else ++fails;   // no free 64 KB block or slot: possible, counted
        }
        for (int k = 0; k < nlive && !bad; ++k) bad |= check(&live[k], 0);
    }
    printf("  %s; %u maps refused (no 64 KB block)\n", bad ? "FAIL" : "ok", fails);
    while (nlive) blk_unmap(&live[--nlive]);
    status("after churn");

    printf("3. fill\n");
    struct blk all[64]; int n = 0;
    while (n < MAXPAGES && blk_map(&all[n], 1, 5000 + n) == 0) { fill(&all[n]); ++n; }
    for (int k = 0; k < n && !bad; ++k) bad |= check(&all[k], 0);
    printf("  %d of %d single pages mapped; contents %s\n", n, MAXPAGES, bad ? "FAIL" : "ok");
    status("full");
    while (n) blk_unmap(&all[--n]);
    status("end");

    if (maps) printf("map %.0f us avg (%u), unmap %.0f us avg (%u)\n",
                     (double)map_us / maps, maps, (double)unmap_us / (unmaps ? unmaps : 1), unmaps);
    printf("%s\n", bad ? "pooltest: FAIL" : "pooltest: PASS");
    return bad;
}
