// The close button: one look and one place in every full-screen program (drawn upright, 540x960):
// a circled x in the top-right corner. It takes you back to where you came from (a page -> the start
// page, a menu -> the shell). Programs draw it with their own pixel function through close_draw's
// dot(x, y, ink) callback (ink 1 = black, 0 = white) and test taps with close_hit.
//   close_draw(dot, pressed)        pressed: filled black with a white x, while the finger is on it
//   close_draw_at(dot, cx, cy, p)   the same button elsewhere (pbgb: the game screen fills the top)
//   close_hit(x, y)                 1 if a tap at upright x, y is on it (a finger's width around it)
#ifndef PB_CLOSEBTN_H
#define PB_CLOSEBTN_H

#define CLOSE_CX 498
#define CLOSE_CY 38
#define CLOSE_R 24
#define CLOSE_HIT_X0 (CLOSE_CX - CLOSE_R - 22)   // 452..540 x 0..84
#define CLOSE_HIT_Y1 (CLOSE_CY + CLOSE_R + 22)

__attribute__((unused)) static void close_draw_at(void (*dot)(int x, int y, int ink), int cx, int cy, int pressed) {
    int r = CLOSE_R, ro = r * r, ri = (r - 3) * (r - 3);
    for (int y = -r; y <= r; ++y)
        for (int x = -r; x <= r; ++x) {
            int d = x * x + y * y;
            if (d > ro) continue;
            int ink = pressed ? 1 : d >= ri;   // a ring, or a filled disc while pressed
            int ax = x < 0 ? -x : x, ay = y < 0 ? -y : y;
            int on_x = ax <= 9 && ay <= 9 && (ax - ay <= 2 && ay - ax <= 2);   // the x: two strokes 3 px wide
            if (on_x) ink = !pressed;
            dot(cx + x, cy + y, ink);
        }
}
__attribute__((unused)) static void close_draw(void (*dot)(int x, int y, int ink), int pressed) { close_draw_at(dot, CLOSE_CX, CLOSE_CY, pressed); }
__attribute__((unused)) static int close_hit(int x, int y) { return x >= CLOSE_HIT_X0 && y >= 0 && y < CLOSE_HIT_Y1; }

#endif
