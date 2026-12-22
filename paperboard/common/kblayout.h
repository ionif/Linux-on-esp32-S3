// kblayout.h - the one on-screen keyboard, shared by core 0's terminal keyboard (pb_console.c) and
// browse and chat (browser/browse.c). Design C of ui-mockups/keyboard (the user's pick, 2026-12-21):
// four rows of big keys, numbers and symbols on two more layers, the 123 layer's arrows for the shell.
//
//   abc   q w e r t y u i o p     123   1 2 3 4 5 6 7 8 9 0     #+=   [ ] { } # % ^ * + =
//          a s d f g h j k l             - / : ; ( ) $ & @             _ \ | ~ < > @ & $
//         Sh z x c v b n m Bk         #+= . , ? <- v ^ -> Bk         123 ! ` ' " . , ? Bk
//         123 Ctrl Esc space Tab Ent  abc Ctrl Esc space Tab Ent     abc Ctrl Esc space Tab Ent
//
// Every layer has the same keys in the same places (only labels and actions change), so a layer
// switch never moves a key. Geometry is on a 480-px grid: scale x and w by the keyboard's width/480
// (540/480 on the panel, which keeps every edge on a whole pixel). Row heights are the caller's.
// Shift is one-shot (the next letter, then back to abc). Every printable ASCII character is on a
// layer. Header-only, plain C: no allocation, no I/O.
#ifndef KBLAYOUT_H
#define KBLAYOUT_H

enum { KBL_ABC, KBL_UPPER, KBL_123, KBL_SYM, KBL_LAYERS };
enum {
    KBK_CHAR,     // kbl_char(): a character, or an arrow (KBA_*) on the 123 layer
    KBK_SHIFT,    // row 2, first key: Shift on abc, #+= on 123, 123 on #+=
    KBK_BKSP,
    KBK_LAYER,    // bottom row, first key: 123 on abc, abc on the others
    KBK_CTRL, KBK_ESC, KBK_SPACE, KBK_TAB, KBK_ENTER
};
#define KBA_LEFT 1    // the 123 layer's arrows, as characters 1..4 in kbl_chars
#define KBA_DOWN 2
#define KBA_UP 3
#define KBA_RIGHT 4

typedef struct { short x, w; unsigned char row, col, kind; } KblKey;   // x, w on the 480 grid
#define KBL_NKEYS 34
static const KblKey kbl_keys[KBL_NKEYS] = {
    {0,48,0,0,0},{48,48,0,1,0},{96,48,0,2,0},{144,48,0,3,0},{192,48,0,4,0},
    {240,48,0,5,0},{288,48,0,6,0},{336,48,0,7,0},{384,48,0,8,0},{432,48,0,9,0},
    {24,48,1,0,0},{72,48,1,1,0},{120,48,1,2,0},{168,48,1,3,0},{216,48,1,4,0},
    {264,48,1,5,0},{312,48,1,6,0},{360,48,1,7,0},{408,48,1,8,0},
    {0,72,2,0,KBK_SHIFT},
    {72,48,2,0,0},{120,48,2,1,0},{168,48,2,2,0},{216,48,2,3,0},{264,48,2,4,0},{312,48,2,5,0},{360,48,2,6,0},
    {408,72,2,8,KBK_BKSP},
    {0,72,3,0,KBK_LAYER},{72,58,3,1,KBK_CTRL},{130,58,3,2,KBK_ESC},
    {188,172,3,3,KBK_SPACE},{360,48,3,4,KBK_TAB},{408,72,3,5,KBK_ENTER},
};

static const char* const kbl_chars[KBL_LAYERS][3] = {
    {"qwertyuiop", "asdfghjkl", "zxcvbnm"},
    {"QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM"},
    {"1234567890", "-/:;()$&@", ".,?\1\2\3\4"},
    {"[]{}#%^*+=", "_\\|~<>@&$", "!`'\".,?"},
};
static inline char kbl_char(int layer, const KblKey* k) { return kbl_chars[layer][k->row][k->col]; }

// What a key does to the layer: the new layer, or -1 when it isn't a layer key.
static inline int kbl_next_layer(int layer, const KblKey* k) {
    if (k->kind == KBK_SHIFT) return layer == KBL_ABC ? KBL_UPPER : layer == KBL_UPPER ? KBL_ABC : layer == KBL_123 ? KBL_SYM : KBL_123;
    if (k->kind == KBK_LAYER) return layer <= KBL_UPPER ? KBL_123 : KBL_ABC;
    return -1;
}
// A key's label as text, or NULL for keys drawn as pictures: Shift (an up arrow), Backspace (a tag
// with a cross), Enter (the caller's word or a return arrow) and the arrows (KBA_*).
static inline const char* kbl_label(int layer, const KblKey* k, char buf[2]) {
    switch (k->kind) {
    case KBK_CHAR: buf[0] = kbl_char(layer, k); buf[1] = 0; return (unsigned char)buf[0] < ' ' ? NULL : buf;
    case KBK_SHIFT: return layer == KBL_123 ? "#+=" : layer == KBL_SYM ? "123" : NULL;
    case KBK_LAYER: return layer <= KBL_UPPER ? "123" : "abc";
    case KBK_CTRL: return "Ctrl";
    case KBK_ESC: return "Esc";
    case KBK_SPACE: return "space";
    case KBK_TAB: return "Tab";
    default: return NULL;
    }
}
// Latched keys are drawn inverted: Shift while the next letter is upper case, Ctrl while held for
// the next key.
static inline int kbl_latched(int layer, int ctrl, const KblKey* k) {
    return (k->kind == KBK_SHIFT && layer == KBL_UPPER) || (k->kind == KBK_CTRL && ctrl);
}
#endif
