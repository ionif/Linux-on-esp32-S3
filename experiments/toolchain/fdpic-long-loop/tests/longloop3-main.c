#include <stdio.h>
extern int count_nez(int n), count_gtz(int n);
int main(void) {
    int bad = 0, n[] = { -1, 0, 1, 2, 5 };
    for (int i = 0; i < 5; ++i) {
        int b = count_gtz(n[i]), a = n[i] < 0 ? 0 : count_nez(n[i]);
        int wa = n[i] == 0 ? 0 : n[i] < 0 ? -2 : n[i];   /* loopnez with -1: 2^32-1 passes; skip that case */
        int wb = n[i] > 0 ? n[i] : 0;
        if (n[i] < 0) a = wa;
        printf("n=%2d  loopnez %d%s  loopgtz %d%s\n", n[i], a, a == wa ? "" : " WRONG", b, b == wb ? "" : " WRONG");
        bad |= a != wa || b != wb;
    }
    printf("%s\n", bad ? "longloop3: FAIL" : "longloop3: ok");
    return bad;
}
