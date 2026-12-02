// mpibench - time mbedTLS bignum work and print a checksum of each result (same seed every run),
// so builds can be compared for speed and correctness.
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <unistd.h>
#include <mbedtls/bignum.h>
static unsigned long seed = 12345;
static int rnd(void *p, unsigned char *b, size_t n) { (void)p; for (size_t i = 0; i < n; ++i) { seed = seed * 1103515245 + 12345; b[i] = seed >> 16; } return 0; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static unsigned sum(const mbedtls_mpi *x) { unsigned char b[1024]; size_t n = mbedtls_mpi_size(x); unsigned h = 2166136261u; mbedtls_mpi_write_binary(x, b, n); for (size_t i = 0; i < n; ++i) h = (h ^ b[i]) * 16777619u; return h; }
static void on_alarm(int s) { (void)s; puts("TIMEOUT (hang)"); fflush(stdout); _exit(3); }
int main(void) {
    static const int bits[] = {1024, 2048, 4096};
    signal(SIGALRM, on_alarm);
    for (int k = 0; k < 3; ++k) {
        int nb = bits[k];
        mbedtls_mpi n, a, e, y; mbedtls_mpi_init(&n); mbedtls_mpi_init(&a); mbedtls_mpi_init(&e); mbedtls_mpi_init(&y);
        mbedtls_mpi_fill_random(&n, nb / 8, rnd, NULL); mbedtls_mpi_set_bit(&n, 0, 1); mbedtls_mpi_set_bit(&n, nb - 1, 1);
        mbedtls_mpi_fill_random(&a, nb / 8 - 1, rnd, NULL);
        mbedtls_mpi_lset(&e, 65537);
        alarm(60);
        double t0 = now(); int reps = 0, r = 0;
        do { r |= mbedtls_mpi_exp_mod(&y, &a, &e, &n, NULL); ++reps; } while (now() - t0 < 1.0);
        double pub = (now() - t0) / reps; unsigned hp = sum(&y);
        if (nb <= 2048) {   // private-key size exponent: the TLS server/sign cost
            mbedtls_mpi_fill_random(&e, nb / 8, rnd, NULL);
            t0 = now(); r |= mbedtls_mpi_exp_mod(&y, &a, &e, &n, NULL);
            printf("%4d bits: public %8.2f ms  private %8.1f ms  sums %08x %08x  rc=%d\n", nb, pub * 1e3, (now() - t0) * 1e3, hp, sum(&y), r);
        } else
            printf("%4d bits: public %8.2f ms  private        -  sums %08x        -  rc=%d\n", nb, pub * 1e3, hp, r);
        fflush(stdout);
    }
    return 0;
}
