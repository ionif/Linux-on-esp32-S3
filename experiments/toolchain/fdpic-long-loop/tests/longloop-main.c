// longloop - run a zero-overhead loop whose body is too long for `loop` (assembler-relaxed) N times.
#include <stdio.h>
extern int count_long(int n);
int main(void) {
    int bad = 0;
    for (int n = 1; n <= 5; ++n) { int r = count_long(n); printf("count_long(%d) = %d%s\n", n, r, r == n ? "" : "  <-- WRONG"); bad |= r != n; }
    printf("%s\n", bad ? "longloop: FAIL" : "longloop: ok");
    return bad;
}
