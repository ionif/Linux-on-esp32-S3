// blocks: a falling-block puzzle for the PaperS3, held upright (540 x 960). The game itself is
// jserv/tetris (MIT, game.c and tetris.h here, see LICENSE); this file is its screen and controls in
// place of the upstream ncurses ui.c: 1-bit drawing on the panel and touch buttons.
//
//   blocks          LEFT / TURN / RIGHT / DROP along the bottom (hold LEFT or RIGHT to keep moving),
//                   a tap on the well turns the piece too; the close button (top right) pauses, with
//                   RESUME and QUIT. Keys as upstream: arrows or h j k l, space drops, q pauses.
//
// Environment: BLOCKS_EPD (default /dev/epd), BLOCKS_DEMO=1 (plays random moves), BLOCKS_SECONDS
// (quit after that many), BLOCKS_DUMP=FILE (the last screen as a PGM, at exit). The best score is
// kept in ~/.blocks-best.
//
// Input from the firmware (pbtouch=1), each value two characters of 6 bits from '0':
//   ESC G T n  then n times: x y     fingers now on the panel (portrait coordinates), n = 0..2
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "tetris.h"
#define PB_FONT_STORAGE
#include "../common/font8x8_basic.h"
#include "../common/closebtn.h"

// The panel takes landscape rows (960 wide); this program draws upright: upright x, y is landscape
// x = y, y = 539 - x, and landscape row y goes out as panel column 539 - y (as in sand).
#define W 960
#define H 540
#define WORDS (W / 32)
#define LBYTES (W / 8)
#define HDR 10
#define MAXPKT 512
#define UW 540   // upright
#define UH 960

// Layout (upright)
#define CELL 34                    // the well: 12 x 20 cells
#define BX0 14
#define BY0 100
#define BX1 (BX0 + GAME_BOARD_WIDTH * CELL)
#define BY1 (BY0 + GAME_BOARD_HEIGHT * CELL)
#define SX 436                     // the side column: next piece and the numbers
#define NCELL 22
#define NY0 128
#define BTN_Y0 800                 // the buttons
#define BTN_Y1 956
#define NBTN 4

int ui_input_wait_ms;              // set by game.c: how long get_user_input may wait

static uint32_t fb[H][WORDS], shown[H][WORDS];   // bit x of a row = pixel x, 1 = black
static int epd = -1, raw, demo, quit_asked;
static struct termios saved;
static unsigned long long t_start, seconds;
static int best, score_now, lines_now, level_now;
static char best_path[300];

static unsigned long long now_us(void) {
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000000ull + (unsigned long long)t.tv_nsec / 1000u;
}
static void put(const void* p, size_t n) {
    while (n) { ssize_t r = write(epd, p, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) return; p = (const char*)p + r; n -= (size_t)r; }
}
static void ctl(const char* s) { put(s, strlen(s)); }

// ---- Drawing -----------------------------------------------------------------------------------
static void dot(int x, int y, int ink) {
    if (x < 0 || y < 0 || x >= UW || y >= UH) return;
    int lx = y, ly = H - 1 - x;
    if (ink) fb[ly][lx >> 5] |= 1u << (lx & 31); else fb[ly][lx >> 5] &= ~(1u << (lx & 31));
}
static void box(int x0, int y0, int w, int h, int ink) { for (int y = y0; y < y0 + h; ++y) for (int x = x0; x < x0 + w; ++x) dot(x, y, ink); }
static void frame(int x0, int y0, int w, int h, int t) { box(x0, y0, w, t, 1); box(x0, y0 + h - t, w, t, 1); box(x0, y0, t, h, 1); box(x0 + w - t, y0, t, h, 1); }
static int text(int x, int y, int s, int ink, const char* str) {   // font8x8 at scale s; returns the width
    int x0 = x;
    for (; *str; ++str, x += 7 * s)
        for (int r = 0; r < 8; ++r) for (int c = 0; c < 7; ++c)
            if (font8x8_basic[(unsigned char)*str & 127][r] >> c & 1) box(x + s * c, y + s * r, s, s, ink);
    return x - x0;
}
static int text_w(int s, const char* str) { return (int)strlen(str) * 7 * s; }
static void text_mid(int cx, int y, int s, int ink, const char* str) { text(cx - text_w(s, str) / 2, y, s, ink, str); }
static void tri(int ax, int ay, int bx, int by, int cx, int cy, int ink) {   // filled
    int x0 = ax < bx ? (ax < cx ? ax : cx) : (bx < cx ? bx : cx), x1 = ax > bx ? (ax > cx ? ax : cx) : (bx > cx ? bx : cx);
    int y0 = ay < by ? (ay < cy ? ay : cy) : (by < cy ? by : cy), y1 = ay > by ? (ay > cy ? ay : cy) : (by > cy ? by : cy);
    for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
        long d1 = (long)(x - bx) * (ay - by) - (long)(ax - bx) * (y - by), d2 = (long)(x - cx) * (by - cy) - (long)(bx - cx) * (y - cy), d3 = (long)(x - ax) * (cy - ay) - (long)(cx - ax) * (y - ay);
        if (!((d1 < 0 || d2 < 0 || d3 < 0) && (d1 > 0 || d2 > 0 || d3 > 0))) dot(x, y, ink);
    }
}
// Each kind of piece has its own pattern (1-bit: no colours); t = 1 + block_t, 0 = empty.
static int pattern(int t, int x, int y) {   // x, y inside the cell's 2-px border
    switch (t) {
    case 1: return 1;                                  // square: solid
    case 2: return y % 4 < 2;                          // line: across
    case 3: return ((x >> 1) + (y >> 1)) & 1;          // tee: checks
    case 4: return (x + y) % 6 < 3;                    // zee: slants
    case 5: return (x - y + 60) % 6 < 3;               //   the other way
    case 6: return x % 4 < 2;                          // ell: down
    default: return x >= 6 && x < 20 && y >= 6 && y < 20;   // the other ell: a square inside
    }
}
static void cell(int x0, int y0, int size, int t) {
    if (!t) {   // empty: white, a dot in the middle to show the grid
        box(x0, y0, size, size, 0);
        box(x0 + size / 2 - 1, y0 + size / 2 - 1, 2, 2, 1);
        return;
    }
    box(x0, y0, size, size, 0);   // a 1-px gap around each block
    frame(x0 + 1, y0 + 1, size - 2, size - 2, 2);
    int n = size - 6;
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) dot(x0 + 3 + x, y0 + 3 + y, pattern(t, x * 26 / n, y * 26 / n));
}

// ---- Output ------------------------------------------------------------------------------------
// Changed rows go out as panel columns; neighbouring rows share a packet while it fits (as in sand).
static void flush(void) {
    unsigned char pkt[MAXPKT];
    int y = 0, sent = 0;
    while (y < H) {
        if (!memcmp(fb[y], shown[y], LBYTES)) { ++y; continue; }
        int lo = LBYTES, hi = -1, y1 = y;
        while (y1 < H && memcmp(fb[y1], shown[y1], LBYTES)) {
            const unsigned char *f = (const unsigned char*)fb[y1], *o = (const unsigned char*)shown[y1];
            int l = 0, h = LBYTES - 1;
            while (f[l] == o[l]) ++l;
            while (f[h] == o[h]) --h;
            int nlo = l < lo ? l : lo, nhi = h > hi ? h : hi;
            if ((y1 - y + 1) * (nhi - nlo + 1) > MAXPKT - HDR) break;
            lo = nlo; hi = nhi; ++y1;
        }
        int nb = hi - lo + 1, nc = y1 - y, x0 = H - y1;
        pkt[0] = 0x1b; pkt[1] = '_'; pkt[2] = 'p'; pkt[3] = 'x';
        pkt[4] = (unsigned char)x0; pkt[5] = (unsigned char)(x0 >> 8); pkt[6] = (unsigned char)lo; pkt[7] = (unsigned char)nb;
        pkt[8] = (unsigned char)nc; pkt[9] = (unsigned char)(nc >> 8);
        unsigned char* p = pkt + HDR;
        for (int r = y1 - 1; r >= y; --r) {   // ascending columns = descending rows
            memcpy(p, (const unsigned char*)fb[r] + lo, (size_t)nb); p += nb;
            memcpy(shown[r], fb[r], LBYTES);
        }
        put(pkt, HDR + (size_t)nc * nb);
        sent = 1; y = y1;
    }
    if (sent) ctl("\033]pbsync\007");
}

// ---- Buttons -----------------------------------------------------------------------------------
enum { R_LEFT, R_TURN, R_RIGHT, R_DROP, R_CLOSE, R_WELL, R_SIDE, R_NONE };
static const char* const btn_name[NBTN] = { "LEFT", "TURN", "RIGHT", "DROP" };
static int held[R_NONE];   // a finger is on it now

static void draw_button(int b) {
    int x0 = b * UW / NBTN, x1 = (b + 1) * UW / NBTN, w = x1 - x0, h = BTN_Y1 - BTN_Y0, p = held[b];
    int cx = x0 + w / 2, cy = BTN_Y0 + 62, ink = !p;
    box(x0 + 6, BTN_Y0, w - 12, h, p);
    frame(x0 + 6, BTN_Y0, w - 12, h, 3);
    switch (b) {
    case R_LEFT: tri(cx - 30, cy, cx + 22, cy - 30, cx + 22, cy + 30, ink); break;
    case R_RIGHT: tri(cx + 30, cy, cx - 22, cy - 30, cx - 22, cy + 30, ink); break;
    case R_TURN:   // a ring, open at the top right, with an arrowhead
        for (int y = -30; y <= 30; ++y) for (int x = -30; x <= 30; ++x) {
            int d = x * x + y * y;
            if (d <= 900 && d >= 22 * 22 && !(x > 0 && y < 0 && x > -y / 2)) dot(cx + x, cy + y, ink);
        }
        tri(cx + 4, cy - 40, cx + 4, cy - 12, cx + 26, cy - 26, ink);
        break;
    case R_DROP:
        box(cx - 8, cy - 32, 16, 26, ink);
        tri(cx - 28, cy - 8, cx + 28, cy - 8, cx, cy + 22, ink);
        box(cx - 30, cy + 26, 60, 6, ink);
        break;
    }
    text_mid(cx, BTN_Y0 + 112, 3, ink, btn_name[b]);
}

// ---- Input -------------------------------------------------------------------------------------
// Events: a region newly touched (with where), or a key.
struct event { int region, x, y, key; };
static struct event queue[16];
static int q_head, q_len;
static void push(struct event e) { if (q_len < 16) queue[(q_head + q_len++) % 16] = e; }
static int pop(struct event* e) { if (!q_len) return 0; *e = queue[q_head]; q_head = (q_head + 1) % 16; --q_len; return 1; }

static int region_at(int x, int y) {
    if (close_hit(x, y)) return R_CLOSE;
    if (y >= BTN_Y0 - 12) { int b = x * NBTN / UW; return b < 0 ? 0 : b >= NBTN ? NBTN - 1 : b; }
    if (x >= BX0 - 10 && x < BX1 + 10 && y >= BY0 - 10 && y < BY1 + 10) return R_WELL;
    return R_SIDE;
}
static unsigned long long repeat_at[NBTN];
static void touches(int n, const int* px, const int* py) {
    int on[R_NONE] = { 0 }, at_x[R_NONE] = { 0 }, at_y[R_NONE] = { 0 };
    for (int f = 0; f < n && f < 2; ++f) { int r = region_at(px[f], py[f]); on[r] = 1; at_x[r] = px[f]; at_y[r] = py[f]; }
    for (int r = 0; r < R_NONE; ++r) {
        if (on[r] && !held[r]) {
            push((struct event){ r, at_x[r], at_y[r], 0 });
            if (r < NBTN) repeat_at[r] = now_us() + 260000;   // hold LEFT / RIGHT to keep going
        }
        if (on[r] != held[r]) { held[r] = on[r]; if (r < NBTN) draw_button(r); }
    }
}
static int two(const unsigned char* p) { return ((p[0] - '0') & 63) << 6 | ((p[1] - '0') & 63); }
static void read_input(int wait_ms) {
    static unsigned char buf[256]; static int len;
    if (wait_ms > 0) {
        fd_set s; FD_ZERO(&s); FD_SET(STDIN_FILENO, &s);
        struct timeval tv = { wait_ms / 1000, (wait_ms % 1000) * 1000 };
        select(STDIN_FILENO + 1, &s, NULL, NULL, &tv);
    }
    for (;;) {
        ssize_t r = read(STDIN_FILENO, buf + len, sizeof(buf) - (size_t)len);
        if (r > 0) len += (int)r;
        int i = 0;
        while (i < len) {
            if (buf[i] != 0x1b) { push((struct event){ R_NONE, 0, 0, buf[i++] }); continue; }
            int have = len - i;
            if (have < 3) break;
            if (buf[i + 1] == '[') {   // arrow keys, as upstream's
                int c = buf[i + 2];
                if (c >= 'A' && c <= 'D') push((struct event){ R_NONE, 0, 0, c == 'A' ? 'k' : c == 'B' ? 'j' : c == 'C' ? 'l' : 'h' });
                i += 3; continue;
            }
            if (buf[i + 1] != 'G') { ++i; continue; }
            if (buf[i + 2] == 'T') {
                if (have < 4) break;
                int n = buf[i + 3] - '0';
                if (n < 0 || n > 2) { i += 4; continue; }
                if (have < 4 + 4 * n) break;
                int px[2], py[2];
                for (int f = 0; f < n; ++f) { px[f] = two(buf + i + 4 + 4 * f); py[f] = two(buf + i + 6 + 4 * f); }
                touches(n, px, py);
                i += 4 + 4 * n; continue;
            }
            i += 3;   // other reports
        }
        static int stale;   // a lone Escape never gets its followers
        if (i < len && r <= 0) { if (++stale > 10) { i = len; stale = 0; } } else stale = 0;
        memmove(buf, buf + i, (size_t)(len - i)); len -= i;
        if (r <= 0) break;
    }
    unsigned long long t = now_us();   // held LEFT / RIGHT repeat
    for (int b = 0; b < NBTN; b += 2)
        if (held[b] && t >= repeat_at[b]) { push((struct event){ b, 0, 0, 0 }); repeat_at[b] = t + 110000; flush(); }
    flush();   // pressed buttons
}
static void demo_input(void) {   // random moves, a few a second
    static unsigned long long next;
    unsigned long long t = now_us();
    if (t < next) return;
    next = t + 150000 + (unsigned)(rand() % 250000);
    static const char k[] = "hhlljjkkkhl  ";
    push((struct event){ R_NONE, 0, 0, k[rand() % (int)(sizeof(k) - 1)] });
}
static int time_up(void) { return seconds && now_us() - t_start > seconds * 1000000ull; }
// Wait for the next event; 0 when time is up.
static int next_event(struct event* e, int wait_ms) {
    for (;;) {
        if (pop(e)) return 1;
        if (time_up()) return 0;
        if (demo) demo_input();
        read_input(wait_ms < 0 ? 40 : wait_ms);
        if (pop(e)) return 1;
        if (wait_ms >= 0) return 0;
    }
}

// ---- The game's UI (tetris.h) ------------------------------------------------------------------
int snooze(int ms) { usleep((useconds_t)ms * 1000); return 0; }

static void restore(void) {
    if (epd < 0) return;
    ctl("\033]pbtouch=0\007");
    ctl("\033]pbgfx=0\007"); close(epd); epd = -1;
    // Touch reports still on their way would otherwise be typed into the shell.
    if (raw) { usleep(150000); tcflush(STDIN_FILENO, TCIFLUSH); tcsetattr(STDIN_FILENO, TCSANOW, &saved); raw = 0; }
}
static void dump(void) {
    const char* f = getenv("BLOCKS_DUMP");
    FILE* o = f ? fopen(f, "wb") : NULL;
    if (!o) return;
    fprintf(o, "P5\n%d %d\n255\n", UW, UH);
    for (int y = 0; y < UH; ++y) for (int x = 0; x < UW; ++x) {
        int lx = y, ly = H - 1 - x;
        fputc(fb[ly][lx >> 5] >> (lx & 31) & 1 ? 0 : 255, o);
    }
    fclose(o);
}
static void on_signal(int s) { (void)s; restore(); _exit(1); }

bool init_ui(void) {
    const char* e;
    demo = (e = getenv("BLOCKS_DEMO")) && atoi(e);
    seconds = (e = getenv("BLOCKS_SECONDS")) ? (unsigned long long)atoi(e) : 0;
    snprintf(best_path, sizeof(best_path), "%s/.blocks-best", (e = getenv("HOME")) ? e : "/root");
    FILE* f = fopen(best_path, "r");
    if (f) { if (fscanf(f, "%d", &best) != 1) best = 0; fclose(f); }
    const char* dev = (e = getenv("BLOCKS_EPD")) ? e : "/dev/epd";
    epd = open(dev, O_WRONLY);
    if (epd < 0) { perror(dev); return false; }
    if (isatty(STDIN_FILENO) && !tcgetattr(STDIN_FILENO, &saved)) {
        struct termios t = saved;
        t.c_lflag &= ~(ICANON | ECHO | ISIG); t.c_iflag &= ~(ICRNL | IXON); t.c_cc[VMIN] = 0; t.c_cc[VTIME] = 0;
        raw = !tcsetattr(STDIN_FILENO, TCSANOW, &t);
    } else fcntl(STDIN_FILENO, F_SETFL, fcntl(STDIN_FILENO, F_GETFL) | O_NONBLOCK);
    signal(SIGINT, on_signal); signal(SIGTERM, on_signal); signal(SIGHUP, on_signal);
    ctl("\033]pbgfx=3\007");     // full screen, starts white; shown[] matches
    ctl("\033]pbtouch=1\007");   // finger positions
    t_start = now_us();
    srand((unsigned)t_start);
    return true;
}
void deinit_ui(void) { dump(); restore(); }

static void close_dot(int x, int y, int ink) { dot(x, y, ink); }
static void draw_numbers(void) {
    char s[16];
    static const char* const label[4] = { "SCORE", "LINES", "LEVEL", "BEST" };
    int v[4] = { score_now, lines_now, level_now, best };
    for (int i = 0; i < 4; ++i) {
        int y = 250 + i * 80;
        box(SX, y, UW - SX, 50, 0);
        text(SX, y, 2, 1, label[i]);
        snprintf(s, sizeof(s), "%d", v[i]);
        text(SX, y + 24, (int)strlen(s) <= 4 ? 3 : 2, 1, s);
    }
}
void init_game_screen(void) {
    memset(fb, 0, sizeof(fb));
    text(BX0, 34, 4, 1, "BLOCKS");
    close_draw(close_dot, 0);
    frame(BX0 - 5, BY0 - 5, BX1 - BX0 + 10, BY1 - BY0 + 10, 3);
    for (int y = 0; y < GAME_BOARD_HEIGHT; ++y) for (int x = 0; x < GAME_BOARD_WIDTH; ++x) cell(BX0 + x * CELL, BY0 + y * CELL, CELL, 0);
    text(SX, NY0 - 26, 2, 1, "NEXT");
    for (int b = 0; b < NBTN; ++b) { held[b] = 0; draw_button(b); }
    score_now = lines_now = 0; level_now = 1;
    draw_numbers();
    flush();
}
void draw_next_block(block_t type, degree_t orientation) {
    box(SX, NY0, 4 * NCELL, 4 * NCELL, 0);
    const struct position* p = &positions[type][orientation];
    for (int i = 0; i < 4; ++i) cell(SX + p->pos[i].x * NCELL, NY0 + p->pos[i].y * NCELL, NCELL, 1 + (int)type);
    flush();
}
void draw_game_board(struct block* current) {
    int show[GAME_BOARD_HEIGHT][GAME_BOARD_WIDTH];
    for (int y = 0; y < GAME_BOARD_HEIGHT; ++y) for (int x = 0; x < GAME_BOARD_WIDTH; ++x) show[y][x] = board[y + 1][x + 1];
    if (current)
        for (int i = 0; i < 4; ++i) {
            int x = current->origin.x + current->position->pos[i].x, y = current->origin.y + current->position->pos[i].y;
            if (x >= 0 && x < GAME_BOARD_WIDTH && y >= 0 && y < GAME_BOARD_HEIGHT) show[y][x] = 1 + (int)current->type;
        }
    for (int y = 0; y < GAME_BOARD_HEIGHT; ++y) for (int x = 0; x < GAME_BOARD_WIDTH; ++x) cell(BX0 + x * CELL, BY0 + y * CELL, CELL, show[y][x]);
    flush();
}
void draw_score_board(struct game_score* score) {
    score_now = score->score; lines_now = score->total_rows; level_now = score->level;
    if (score_now > best) best = score_now;
    draw_numbers(); flush();
}
void draw_level_info(int level) { level_now = level; draw_numbers(); flush(); }
void draw_cleared_rows_animation(int* rows, int count) {   // the cleared rows flash once
    for (int i = 0; i < count; ++i) box(BX0, BY0 + rows[i] * CELL, BX1 - BX0, CELL, 1);
    flush(); snooze(140);
}
// A box in the middle of the well (the next draw_game_board covers it again).
static void dialog(const char* title, const char* line, const char* a, const char* b) {
    int x0 = BX0 + 24, x1 = BX1 - 24, y0 = BY0 + 200, y1 = BY0 + 470;
    box(x0, y0, x1 - x0, y1 - y0, 0); frame(x0, y0, x1 - x0, y1 - y0, 4);
    int cx = (x0 + x1) / 2;
    text_mid(cx, y0 + 30, 4, 1, title);
    if (line) text_mid(cx, y0 + 90, 3, 1, line);
    int bw = (x1 - x0 - 60) / 2, by = y1 - 110;
    frame(x0 + 20, by, bw, 80, 3); text_mid(x0 + 20 + bw / 2, by + 28, 3, 1, a);
    frame(x1 - 20 - bw, by, bw, 80, 3); text_mid(x1 - 20 - bw / 2, by + 28, 3, 1, b);
    flush();
}
static int dialog_choice(void) {   // 1 = the left button (or a key but q), 0 = the right one (or q, or the close button)
    int cx = (BX0 + BX1) / 2;
    struct event e;
    for (;;) {
        if (!next_event(&e, -1)) return 0;
        if (demo) return 1;
        if (e.region == R_NONE) return !(e.key == 'q' || e.key == 'Q' || e.key == 3);
        if (e.region == R_CLOSE) return 0;
        if (e.region == R_WELL && e.y >= BY0 + 330 && e.y < BY0 + 480) return e.x < cx;
    }
}
bool show_quit_dialog(void) {
    dialog("PAUSED", NULL, "RESUME", "QUIT");
    int go_on = dialog_choice();
    if (!go_on) quit_asked = 1;
    return go_on;
}
input_t get_user_input(void) {
    struct event e;
    if (!next_event(&e, ui_input_wait_ms > 1000 ? 1000 : ui_input_wait_ms)) {
        if (time_up()) { quit_asked = 1; return INPUT_PAUSE_QUIT; }
        return INPUT_TIMEOUT;
    }
    if (e.region == R_NONE)
        switch (e.key) {
        case 'h': return INPUT_MOVE_LEFT;
        case 'l': return INPUT_MOVE_RIGHT;
        case 'j': case ' ': return INPUT_DROP;
        case 'k': return INPUT_ROTATE_LEFT;
        case 'q': case 'Q': case 3: return INPUT_PAUSE_QUIT;
        default: return INPUT_INVALID;
        }
    switch (e.region) {
    case R_LEFT: return INPUT_MOVE_LEFT;
    case R_RIGHT: return INPUT_MOVE_RIGHT;
    case R_DROP: return INPUT_DROP;
    case R_TURN: case R_WELL: return INPUT_ROTATE_LEFT;
    case R_CLOSE: return INPUT_PAUSE_QUIT;
    default: return INPUT_INVALID;
    }
}

// The time-up quit: show_quit_dialog must not wait then.
static void save_best(void) {
    FILE* f = fopen(best_path, "w");
    if (f) { fprintf(f, "%d\n", best); fclose(f); }
}
int main(void) {
    if (atexit(deinit_ui)) return 1;
    if (!init_ui()) return 1;
    for (;;) {
        quit_asked = 0;
        if (!start_new_game()) return 1;
        save_best();
        if (quit_asked || time_up()) break;
        char s[32]; snprintf(s, sizeof(s), "SCORE %d", score_now);
        dialog("GAME OVER", s, "AGAIN", "QUIT");
        if (!dialog_choice()) break;
    }
    return 0;
}
