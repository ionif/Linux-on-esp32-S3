// poolstress - stress tests for NOMMU program memory from the ESP32-S3 MMU page pool
// (esp32-pagepool.c + mm/nommu.c hook + core 0's linux_mmu.c).
//   poolstress parallel [workers] [iterations]   forked workers map/fill/verify/unmap with jitter
//   poolstress trim                              partial munmap: head, tail, middle, sub-64 KB
//   poolstress mremap                            shrink and grow in place; growth past the region
//   poolstress fork [rounds]                     parent and child verify, then rewrite, concurrently
//   poolstress mem                               /proc/self/mem, process_vm_readv, vmsplice, O_DIRECT
//   poolstress checksums                         file checksums before/after churn + memory pressure
//   poolstress inject                            core-0 failures via the driver's fail_after/fail_page
//   poolstress perf                              mmap+touch+munmap latency by size
//   poolstress all                               everything except perf
// Mappings are plain anonymous mmap(), like any program's; each is checked to really be in the pool
// window. Fill pattern: every word is a hash of (pid, address, iteration, offset), and every 1 KB
// starts with a tag word (pid << 16 | iteration) so a mismatch shows whose data leaked in.
// Prints PASS/FAIL per test; exit status 1 on any failure.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

pid_t fork(void);   // libfork (the NOMMU fork backend); uClibc's NOMMU headers omit it

#define PAGE 0x10000u
#define WIN_LO 0x3d100000u   // pool window (core 0: entries 0x110-0x17f)
#define WIN_HI 0x3d800000u
#define TAGSTEP 256u         // words: a tag every 1 KB

static int failures;
static unsigned long long now_us(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000u + (unsigned long long)t.tv_nsec / 1000u;
}
static int in_window(const void* p) { uintptr_t a = (uintptr_t)p; return a >= WIN_LO && a < WIN_HI; }
static uint32_t mix(uint32_t x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; x ^= x >> 16; return x; }
static uint32_t word(uint32_t pid, uintptr_t base, uint32_t iter, uint32_t i) {
    if (i % TAGSTEP == 0) return (pid << 16) | (iter & 0xffff);
    return mix(pid * 0x9e3779b9u ^ (uint32_t)base ^ mix(iter) ^ (i * 0x85ebca6bu));
}
static void fill(uint32_t* p, size_t len, uint32_t pid, uint32_t iter) {
    for (size_t i = 0; i < len / 4; ++i) p[i] = word(pid, (uintptr_t)p, iter, i);
}
// Verify [p, p+len) against the pattern written at base. Returns 0 if OK.
static int verify(const char* what, uint32_t* base, uint32_t* p, size_t len, uint32_t pid, uint32_t iter) {
    size_t first = (size_t)(p - base);
    for (size_t i = first; i < first + len / 4; ++i) {
        uint32_t want = word(pid, (uintptr_t)base, iter, (uint32_t)i), got = base[i];
        if (got == want) continue;
        uint32_t tag = base[i - i % TAGSTEP];
        printf("  %s: MISMATCH at %p word %zu: 0x%08x != 0x%08x; this 1 KB's tag says pid %u iter %u"
               " (expected pid %u iter %u)\n", what, (void*)(base + i), i, got, want,
               tag >> 16, tag & 0xffff, pid, iter & 0xffff);
        return 1;
    }
    return 0;
}
static void* amap(size_t len) {
    void* p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}
static void result(const char* test, int bad) {
    printf("%s: %s\n", test, bad ? "FAIL" : "PASS");
    failures += bad != 0;
}
static int write_param(const char* name, long v) {
    char path[128]; snprintf(path, sizeof(path), "/sys/module/esp32_pagepool/parameters/%s", name);
    FILE* f = fopen(path, "w");
    if (!f) return -1;
    fprintf(f, "%ld\n", v); fclose(f);
    return 0;
}
static void pool_status(const char* when) {
    char s[512]; int fd = open("/dev/pagepool", O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, s, sizeof(s) - 1); close(fd);
    if (n <= 0) return;
    s[n] = 0;
    char* nl = strchr(s, '\n'); if (nl) nl = strchr(nl + 1, '\n'); if (nl) *nl = 0;
    printf("  [%s] %s\n", when, s);
}

// ---- parallel: forked workers, random sizes (some not 64 KB multiples), jitter between steps ----
static int worker(int iters, unsigned seed) {
    uint32_t pid = (uint32_t)getpid();
    struct { uint32_t* p; size_t len; uint32_t iter; } live[3] = {{0}};
    int nlive = 0, bad = 0, outside = 0, maps = 0;
    srand(seed);
    for (int it = 0; it < iters && !bad; ++it) {
        if (nlive == 3 || (nlive && rand() % 2)) {
            int k = rand() % nlive;
            usleep(rand() % 500);
            bad |= verify("parallel", live[k].p, live[k].p, live[k].len, pid, live[k].iter);
            munmap(live[k].p, live[k].len);
            live[k] = live[--nlive];
        } else {
            size_t len = (size_t)(1 + rand() % 2) * PAGE - (rand() % 4 ? 0 : (size_t)(rand() % 4096) * 8);
            uint32_t* p = amap(len);
            if (!p) continue;
            ++maps; outside += !in_window(p);
            usleep(rand() % 500);
            fill(p, len, pid, (uint32_t)it);
            usleep(rand() % 500);
            bad |= verify("parallel", p, p, len, pid, (uint32_t)it);
            live[nlive].p = p; live[nlive].len = len; live[nlive].iter = (uint32_t)it; ++nlive;
        }
        for (int k = 0; k < nlive && !bad; ++k)
            bad |= verify("parallel", live[k].p, live[k].p, live[k].len, pid, live[k].iter);
    }
    while (nlive) { --nlive; munmap(live[nlive].p, live[nlive].len); }
    if (outside) printf("  worker %u: %d of %d mappings outside the pool window\n", pid, outside, maps);
    return bad;
}
static void t_parallel(int workers, int iters) {
    pool_status("before");
    pid_t kids[16]; int n = 0, bad = 0;
    for (int w = 0; w < workers && w < 16; ++w) {
        pid_t k = fork();
        if (k == 0) _exit(worker(iters, 1000u + (unsigned)w));
        if (k > 0) kids[n++] = k; else printf("  worker %d not started: fork: %s (memory full; not a pool error)\n", w, strerror(errno));
    }
    for (int i = 0; i < n; ++i) { int st = 0; waitpid(kids[i], &st, 0); bad |= !WIFEXITED(st) || WEXITSTATUS(st); }
    pool_status("after");
    char t[64]; snprintf(t, sizeof(t), "parallel (%d workers x %d)", n, iters);
    result(t, bad);
}

// ---- trim: partial munmap of a 4-block pool mapping ----
static void t_trim(void) {
    uint32_t pid = (uint32_t)getpid(); int bad = 0;
    size_t len = 4 * PAGE;
    uint32_t* p = amap(len);
    if (!p || !in_window(p)) { printf("  trim: mapping %p not in the pool window\n", (void*)p); result("trim", 1); if (p) munmap(p, len); return; }
    fill(p, len, pid, 1);
    char* c = (char*)p;
    if (munmap(c, 4096)) printf("  trim: head 4 KB: %s\n", strerror(errno));
    else bad |= verify("trim head 4K", p, (uint32_t*)(c + 4096), len - 4096, pid, 1);
    if (munmap(c + len - PAGE, PAGE)) printf("  trim: tail 64 KB: %s\n", strerror(errno));
    else bad |= verify("trim tail", p, (uint32_t*)(c + 4096), len - PAGE - 4096, pid, 1);
    if (munmap(c + PAGE, PAGE)) printf("  trim: middle 64 KB: %s\n", strerror(errno));
    else {
        bad |= verify("trim middle (left)", p, (uint32_t*)(c + 4096), PAGE - 4096, pid, 1);
        bad |= verify("trim middle (right)", p, (uint32_t*)(c + 2 * PAGE), PAGE, pid, 1);
    }
    munmap(c, len);   // whatever is left
    pool_status("after trim");
    result("trim", bad);
}

// ---- mremap: shrink and grow in place; NOMMU cannot move or grow past the region ----
static void t_mremap(void) {
    uint32_t pid = (uint32_t)getpid(); int bad = 0;
    size_t len = 2 * PAGE + 8192;   // pool region rounds up to 3 blocks
    uint32_t* p = amap(len);
    if (!p || !in_window(p)) { result("mremap", 1); if (p) munmap(p, len); return; }
    fill(p, len, pid, 2);
    void* q = mremap(p, len, PAGE, 0);
    if (q != p) { printf("  mremap shrink: %s\n", q == MAP_FAILED ? strerror(errno) : "moved"); bad = 1; }
    else bad |= verify("mremap shrink", p, p, PAGE, pid, 2);
    q = mremap(p, PAGE, 3 * PAGE - 4096, 0);   // within the region's 3 blocks
    printf("  mremap grow within region: %s\n", q == p ? "ok" : q == MAP_FAILED ? strerror(errno) : "moved");
    if (q == p) bad |= verify("mremap grow (old part)", p, p, PAGE, pid, 2);
    size_t cur = q == p ? 3 * PAGE - 4096 : PAGE;
    q = mremap(p, cur, 8 * PAGE, MREMAP_MAYMOVE);   // past the region: NOMMU must refuse cleanly
    printf("  mremap grow past region (MAYMOVE): %s\n", q == MAP_FAILED ? strerror(errno) : "succeeded");
    if (q != MAP_FAILED) { bad |= verify("mremap moved", (uint32_t*)q, (uint32_t*)q, PAGE, pid, 2); p = q; cur = 8 * PAGE; }
    else bad |= verify("mremap after refused grow", p, p, PAGE, pid, 2);
    munmap(p, cur);
    pool_status("after mremap");
    result("mremap", bad);
}

// ---- fork: both sides verify the original, yield, rewrite, verify ----
static void t_fork(int rounds) {
    int bad = 0;
    for (int r = 0; r < rounds && !bad; ++r) {
        size_t len = 2 * PAGE;
        uint32_t* p = amap(len);
        uint32_t ppid = (uint32_t)getpid();
        if (!p) { bad = 1; break; }
        if (!in_window(p)) printf("  fork round %d: mapping not in the pool window\n", r);
        fill(p, len, ppid, (uint32_t)r);
        pid_t k = fork();
        if (k == 0) {
            int b = verify("fork child (parent's data)", p, p, len, ppid, (uint32_t)r);
            sched_yield();
            fill(p, len, (uint32_t)getpid(), 1000u + (uint32_t)r);
            sched_yield();
            b |= verify("fork child (own data)", p, p, len, (uint32_t)getpid(), 1000u + (uint32_t)r);
            _exit(b);
        }
        if (k < 0) { perror("fork"); bad = 1; munmap(p, len); break; }
        bad |= verify("fork parent (before)", p, p, len, ppid, (uint32_t)r);
        sched_yield();
        fill(p, len, ppid, 2000u + (uint32_t)r);
        sched_yield();
        bad |= verify("fork parent (own data)", p, p, len, ppid, 2000u + (uint32_t)r);
        int st = 0; waitpid(k, &st, 0);
        bad |= !WIFEXITED(st) || WEXITSTATUS(st);
        bad |= verify("fork parent (after child)", p, p, len, ppid, 2000u + (uint32_t)r);
        munmap(p, len);
    }
    char t[48]; snprintf(t, sizeof(t), "fork (%d rounds)", rounds);
    result(t, bad);
}

// ---- mem: kernel paths that may assume struct pages: must work or fail cleanly, never crash ----
static void t_mem(void) {
    uint32_t pid = (uint32_t)getpid(); int bad = 0;
    size_t len = PAGE;
    uint32_t* p = amap(len); uint32_t* q = amap(len);
    if (!p || !q || !in_window(p)) { result("mem", 1); return; }
    fill(p, len, pid, 3);
    // /proc/self/mem
    int fd = open("/proc/self/mem", O_RDONLY);
    if (fd >= 0) {
        memset(q, 0, len);
        ssize_t n = pread(fd, q, len, (off_t)(uintptr_t)p);
        printf("  /proc/self/mem read: %zd%s\n", n, n < 0 ? strerror(errno) : "");
        if (n == (ssize_t)len) bad |= memcmp(p, q, len) != 0;
        close(fd);
    }
#ifdef SYS_process_vm_readv
    struct iovec l = { q, len }, rm = { p, len };
    memset(q, 0, len);
    long n2 = syscall(SYS_process_vm_readv, getpid(), &l, 1, &rm, 1, 0);
    printf("  process_vm_readv: %ld %s\n", n2, n2 < 0 ? strerror(errno) : "");
    if (n2 == (long)len) bad |= memcmp(p, q, len) != 0;
#else
    printf("  process_vm_readv: not in this libc\n");
#endif
    int pp[2];
    if (pipe(pp) == 0) {
        struct iovec v = { p, 4096 };
#ifdef SYS_vmsplice
        ssize_t n3 = syscall(SYS_vmsplice, pp[1], &v, 1, 0);
#else
        ssize_t n3 = -1; errno = ENOSYS;
#endif
        printf("  vmsplice: %zd %s\n", n3, n3 < 0 ? strerror(errno) : "");
        if (n3 > 0) { char b[4096]; ssize_t r = read(pp[0], b, (size_t)n3); bad |= r != n3 || memcmp(b, p, (size_t)n3); }
        close(pp[0]); close(pp[1]);
    }
#ifdef O_DIRECT
    int od = open("/tmp/poolstress.odirect", O_RDWR | O_CREAT | O_TRUNC | O_DIRECT, 0600);
#else
    int od = -1; errno = ENOSYS;
#endif
    if (od < 0) printf("  O_DIRECT open: %s\n", strerror(errno));
    else {
        ssize_t w = write(od, p, len), r;
        memset(q, 0, len);
        r = pread(od, q, len, 0);
        printf("  O_DIRECT write %zd read %zd %s\n", w, r, (w < 0 || r < 0) ? strerror(errno) : "");
        if (w == (ssize_t)len && r == (ssize_t)len) bad |= memcmp(p, q, len) != 0;
        close(od);
    }
    unlink("/tmp/poolstress.odirect");
    bad |= verify("mem (source intact)", p, p, len, pid, 3);
    munmap(p, len); munmap(q, len);
    result("mem", bad);
}

// ---- checksums: freed pool blocks get reused by Linux (page cache) without stale lines ----
static uint64_t fnv_file(const char* path, int* ok) {
    uint64_t h = 1469598103934665603ull; char b[4096]; ssize_t n;
    int fd = open(path, O_RDONLY);
    *ok = fd >= 0;
    if (fd < 0) return 0;
    while ((n = read(fd, b, sizeof(b))) > 0)
        for (ssize_t i = 0; i < n; ++i) h = (h ^ (unsigned char)b[i]) * 1099511628211ull;
    close(fd);
    return h;
}
static long mem_available_kb(void) {
    char line[128]; long kb = -1; FILE* f = fopen("/proc/meminfo", "r");
    if (!f) return -1;
    while (fgets(line, sizeof(line), f)) if (sscanf(line, "MemAvailable: %ld", &kb) == 1) break;
    fclose(f);
    return kb;
}
static void drop_caches(void) { int fd = open("/proc/sys/vm/drop_caches", O_WRONLY); if (fd >= 0) { if (write(fd, "3\n", 2) < 0) {} close(fd); } sync(); }
static void t_checksums(void) {
    const char* files[] = { "/home/doom/doom1.wad", "/bin/bash", "/usr/lib/doom/doom", "/bin/busybox" };
    uint64_t before[4], after[4]; int ok[4], bad = 0;
    for (int i = 0; i < 4; ++i) before[i] = fnv_file(files[i], &ok[i]);
    for (int round = 0; round < 3; ++round) {
        worker(150, 77u + (unsigned)round);   // churn pool blocks
        drop_caches();
        long avail = mem_available_kb();
        size_t chunk = 32 * 1024, want = avail > 0 ? (size_t)avail * 1024 / 10 * 8 : 0, got = 0;
        void* list[256]; int n = 0;
        while (got < want && n < 256) {   // ~80% of available RAM, in 32 KB pieces (normal path)
            char* c = amap(chunk);
            if (!c) break;
            memset(c, 0x5a, chunk); list[n++] = c; got += chunk;
        }
        for (int i = 0; i < n; ++i) munmap(list[i], chunk);
        drop_caches();
        printf("  round %d: pressure %zu KB of %ld KB available\n", round, got / 1024, avail);
        for (int i = 0; i < 4; ++i) {
            if (!ok[i]) continue;
            int o2; after[i] = fnv_file(files[i], &o2);
            if (after[i] != before[i]) { printf("  %s: checksum changed\n", files[i]); bad = 1; }
        }
    }
    result("checksums", bad);
}

// ---- inject: core-0 failures at every step of a 4-block map, and a failed unmap ----
static void t_inject(void) {
    int bad = 0;
    if (write_param("fail_after", 0)) { printf("  no driver parameters (run as root?)\n"); result("inject", 1); return; }
    pool_status("before");
    for (int k = 0; k <= 4 && !bad; ++k) {   // fail the map after k of 4 pages
        write_param("fail_page", k);
        write_param("fail_after", 1);
        uint32_t* p = amap(4 * PAGE);   // pool map fails -> NOMMU falls back to normal memory
        write_param("fail_after", 0);
        if (!p) { printf("  fail at page %d: mmap failed outright (%s)\n", k, strerror(errno)); continue; }
        if (in_window(p)) printf("  fail at page %d: mapping unexpectedly in the pool\n", k);
        fill(p, 4 * PAGE, (uint32_t)getpid(), 10u + (uint32_t)k);
        bad |= verify("inject (fallback memory)", p, p, 4 * PAGE, (uint32_t)getpid(), 10u + (uint32_t)k);
        munmap(p, 4 * PAGE);
    }
    pool_status("after map failures");
    // A failed unmap must leave the slots and blocks unusable (leak), never reuse them.
    uint32_t* p = amap(PAGE);
    if (p && in_window(p)) {
        write_param("fail_after", 1);
        munmap(p, PAGE);
        write_param("fail_after", 0);
        uint32_t* q = amap(PAGE);
        if (q == p) { printf("  failed unmap: slot handed out again\n"); bad = 1; }
        if (q) munmap(q, PAGE);
        printf("  failed unmap: 1 slot deliberately leaked (expected)\n");
    }
    pool_status("after unmap failure");
    result("inject", bad);
}

// ---- perf: mmap + touch + munmap latency ----
static void t_perf(void) {
    size_t sizes[] = { 16384, 32768, PAGE, 4 * PAGE };
    for (int s = 0; s < 4; ++s) {
        int n = 40, in = 0; unsigned long long t0 = now_us(), tmap = 0, ttouch = 0, tunmap = 0;
        for (int i = 0; i < n; ++i) {
            unsigned long long a = now_us();
            char* p = amap(sizes[s]);
            unsigned long long b = now_us();
            if (!p) continue;
            in += in_window(p);
            memset(p, 1, sizes[s]);
            unsigned long long c = now_us();
            munmap(p, sizes[s]);
            unsigned long long d = now_us();
            tmap += b - a; ttouch += c - b; tunmap += d - c;
        }
        printf("perf %6zu B: mmap %5llu us, touch %5llu us, munmap %4llu us (avg of %d; %d in pool) total %llu ms\n",
               sizes[s], tmap / n, ttouch / n, tunmap / n, n, in, (now_us() - t0) / 1000);
    }
    // Program start: fork + exec + exit + wait (exec maps data/bss/stack: the pool when big enough).
    const char* progs[][3] = { { "/usr/bin/dash", "-c", "true" }, { "/bin/bash", "-c", "true" } };
    for (int k = 0; k < 2; ++k) {
        int n = 20; unsigned long long t0 = now_us();
        for (int i = 0; i < n; ++i) {
            pid_t c = fork();
            if (c == 0) { execl(progs[k][0], progs[k][0], progs[k][1], progs[k][2], (char*)NULL); _exit(127); }
            int st; if (c > 0) waitpid(c, &st, 0);
        }
        printf("exec %s -c true: %llu us avg (%d runs)\n", progs[k][0], (now_us() - t0) / n, n);
    }
}

int main(int argc, char** argv) {
    const char* m = argc > 1 ? argv[1] : "all";
    int a2 = argc > 2 ? atoi(argv[2]) : 0, a3 = argc > 3 ? atoi(argv[3]) : 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    int all = !strcmp(m, "all");
    if (all || !strcmp(m, "parallel")) t_parallel(a2 ? a2 : 4, a3 ? a3 : 300);
    if (all || !strcmp(m, "trim")) t_trim();
    if (all || !strcmp(m, "mremap")) t_mremap();
    if (all || !strcmp(m, "fork")) t_fork(a2 ? a2 : 20);
    if (all || !strcmp(m, "mem")) t_mem();
    if (all || !strcmp(m, "checksums")) t_checksums();
    if (all || !strcmp(m, "inject")) t_inject();
    if (!strcmp(m, "perf")) t_perf();
    printf("poolstress: %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
