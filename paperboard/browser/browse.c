// browse - a reader web browser for the PaperS3 (Linux side; full screen 540x960 upright, 1 bit per pixel).
//   browse [URL|FILE]             read pages on the panel
//   browse --text URL|FILE        print the extracted content (debugging, works anywhere)
//   browse --dump N URL|FILE OUT  write page N (from 1) as a PGM image (debugging, works anywhere)
// Pages stream through libcurl into a small HTML reader: scripts, styles, menus, footers and other
// page furniture are dropped; headings, paragraphs, lists, quotes, code and links are kept, laid out
// in pages (no scrolling: one refresh per page turn suits e-paper). Inside <main>/<article> only that
// part is shown. No JavaScript, no CSS. Links get small numbers; type the number and Enter to follow.
// Touch (full screen, ESC]pbgfx=3 + pbtouch=1): tap a link to follow it; tap the right two thirds of
// the page, or swipe up or left, for the next page; the left third, or swipe down or right, for the previous one.
// Top bar: back, the page's title (tap: type an address; browse's own keyboard shows only then),
// and the close button (../common/closebtn.h: back to the start page, or the shell). Bottom bar: previous page, bookmark, page number, pictures on/off,
// next page.
//   browse --go                   open with the address prompt (the start page's bar)
//   browse (no address)           the start page, web, if it is installed
//   chat                          IRC on Libera.Chat (chat.h; /usr/bin/chat is a link to browse)
//   home                          the home screen: apps as icons (home.h; /usr/bin/home is a link to browse)
// Keys: space n j (down/right arrow) next page; b p k (up/left) previous; 0-9 + Enter follow link;
//       g or / type a URL or search words + Enter (words go to DuckDuckGo lite); h or Backspace back (from the start page's first page: back to it); a bookmark this page
//       (../common/bookmarks.h); i pictures off/on; c clean refresh; r reload; q or Ctrl-C quit.
// Testing: BROWSE_EPD=FILE (panel stream to FILE), BROWSE_DUMP=FILE (last screen as PGM on quit).
// Environment: BROWSE_CA (CA bundle, default /usr/share/browse/roots.pem: mkroots.py), BROWSE_INSECURE=1 (no TLS checks).
#define _GNU_SOURCE
#include "../common/bookmarks.h"
#include "../common/closebtn.h"
#include "../common/kblayout.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <curl/curl.h>
#include "fonts.h"

// ---- document: blocks of text with inline style codes --------------------------------------------
// Block: [type][depth][flags][0][u32 len] then len bytes of UTF-8 text. In the text:
//   0x01 S [id id]  style becomes S & 15 (S = 0x10 | bits); with ST_LINK two id bytes follow
//   0x02 id id      end of link id: its number is drawn here
//   '\n'            line break
// Link ids are two bytes 0x80|(id>>7), 0x80|(id&127): no NULs or control bytes inside the text.
enum { B_P, B_H1, B_H2, B_H3, B_LI, B_PRE, B_QUOTE, B_HR, B_DT, B_IMG };
enum { ST_B = 1, ST_I = 2, ST_M = 4, ST_LINK = 8 };
#define BF_MAIN 1
#define MAXDOC (3u << 20)
#define MAXLINKS 16000

struct doc {
    char* b; size_t n, cap;           // blocks
    char* lk; size_t ln, lcap;        // raw hrefs, NUL-separated
    uint32_t* loff; int nl, nlcap;
    char* im; size_t imn, imcap;      // picture sources, NUL-separated
    uint32_t* ioff; int ni, nicap;
    char title[200];
    char base[1024];                  // <base href>, else the final URL
    int has_main, truncated, plain;
};

static void* xrealloc(void* p, size_t n) {
    void* q = realloc(p, n);
    if (!q) { fprintf(stderr, "browse: out of memory (%zu bytes)\n", n); exit(1); }
    return q;
}
static void grow(char** b, size_t* cap, size_t need) {
    if (need <= *cap) return;
    size_t c = *cap ? *cap : 4096;
    while (c < need) c *= 2;
    *b = xrealloc(*b, c);
    *cap = c;
}
static int add_link(struct doc* d, const char* href) {
    if (d->nl >= MAXLINKS) return -1;
    size_t n = strlen(href) + 1;
    grow(&d->lk, &d->lcap, d->ln + n);
    memcpy(d->lk + d->ln, href, n);
    if (d->nl == d->nlcap) { d->nlcap = d->nlcap ? d->nlcap * 2 : 64; d->loff = xrealloc(d->loff, d->nlcap * sizeof(uint32_t)); }
    d->loff[d->nl] = (uint32_t)d->ln;
    d->ln += n;
    return d->nl++;
}
static void doc_free(struct doc* d) { free(d->b); free(d->lk); free(d->loff); free(d->im); free(d->ioff); memset(d, 0, sizeof(*d)); }
#define MAXIMGS 1000
static int add_img(struct doc* d, const char* src) {
    if (d->ni >= MAXIMGS) return -1;
    size_t n = strlen(src) + 1;
    grow(&d->im, &d->imcap, d->imn + n);
    memcpy(d->im + d->imn, src, n);
    if (d->ni == d->nicap) { d->nicap = d->nicap ? d->nicap * 2 : 32; d->ioff = xrealloc(d->ioff, d->nicap * sizeof(uint32_t)); }
    d->ioff[d->ni] = (uint32_t)d->imn;
    d->imn += n;
    return d->ni++;
}

// ---- streaming HTML reader -----------------------------------------------------------------------
enum { S_TEXT, S_TAG, S_COMMENT, S_RAW, S_ENT };
struct parser {
    struct doc* d;
    int st;
    char tag[2048]; int tl, q;
    char ent[12]; int el;
    char raw[12]; int rawn, rawm;      // S_RAW: skip until "</raw"
    char* t; size_t tn, tcap;          // current block's text
    int type, depth, style, emitted, link, linkvis, linkpic, space, pre, quote, intitle, titlen;
    int lists, ol[8], olc[8];
    int cell;                          // inside a table cell: block tags become spaces
    char prefix[24];
    int main_depth;
    char skipname[16]; int skip;       // skipping an element (and same-name nesting)
    int latin1;
    char score[12]; int scoring;       // a thread's comment score, moved onto its author line
};

static void put_bytes(struct parser* p, const void* s, size_t n) {
    grow(&p->t, &p->tcap, p->tn + n + 8);
    memcpy(p->t + p->tn, s, n);
    p->tn += n;
}
static void put_id(struct parser* p, int code, int id) {
    char c[3] = { (char)code, (char)(0x80 | (id >> 7)), (char)(0x80 | (id & 127)) };
    put_bytes(p, c, 3);
}
static void flush_block(struct parser* p) {
    while (p->tn && p->t[p->tn - 1] == ' ') p->tn--;
    if (p->tn) {
        struct doc* d = p->d;
        if (d->n + 8 + p->tn > MAXDOC) d->truncated = 1;
        else {
            grow(&d->b, &d->cap, d->n + 8 + p->tn);
            unsigned char* h = (unsigned char*)d->b + d->n;
            h[0] = (unsigned char)(p->pre ? B_PRE : p->type == B_P && p->quote ? B_QUOTE : p->type);
            h[1] = (unsigned char)(p->quote && !p->pre && p->type == B_P ? (p->lists + p->quote - 1 < 5 ? p->lists + p->quote - 1 : 5) : p->depth);
            h[2] = p->main_depth > 0 ? BF_MAIN : 0;
            h[3] = 0;
            uint32_t n = (uint32_t)p->tn;
            memcpy(h + 4, &n, 4);
            memcpy(h + 8, p->t, p->tn);
            d->n += 8 + p->tn;
            if (p->main_depth > 0) d->has_main = 1;
        }
    }
    p->tn = 0;
    p->emitted = 0;
    p->space = 0;
    p->prefix[0] = 0;
}
static void emit_block(struct parser* p, int type) {   // flush, then the next text starts a new block
    flush_block(p);
    p->type = type;
}
static void title_bytes(struct parser* p, const char* u, int n) {
    if (p->titlen + n < (int)sizeof(p->d->title)) { memcpy(p->d->title + p->titlen, u, n); p->titlen += n; p->d->title[p->titlen] = 0; }
}
// Before a visible character: list prefix, pending space, style code.
static void visible(struct parser* p) {
    if (!p->tn && p->prefix[0]) { put_bytes(p, p->prefix, strlen(p->prefix)); p->prefix[0] = 0; }
    if (p->space) { put_bytes(p, " ", 1); p->space = 0; }
    int want = (p->style | 0x10) + (p->style & ST_LINK ? (p->link + 1) * 32 : 0);
    if (p->emitted != want) {
        char c[2] = { 1, (char)(0x10 | p->style) };
        put_bytes(p, c, 2);
        if (p->style & ST_LINK) { char id[2] = { (char)(0x80 | (p->link >> 7)), (char)(0x80 | (p->link & 127)) }; put_bytes(p, id, 2); }
        p->emitted = want;
    }
    if (p->style & ST_LINK) p->linkvis = 1;
}
static void put_cp(struct parser* p, unsigned cp) {    // one character from the page
    char u[4]; int n = 0;
    if (cp < 0x80) u[n++] = (char)cp;
    else if (cp < 0x800) { u[n++] = (char)(0xc0 | cp >> 6); u[n++] = (char)(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { u[n++] = (char)(0xe0 | cp >> 12); u[n++] = (char)(0x80 | (cp >> 6 & 63)); u[n++] = (char)(0x80 | (cp & 63)); }
    else u[n++] = '?';
    int ws = cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f';
    if (p->intitle) {
        if (ws) { if (p->titlen && p->d->title[p->titlen - 1] != ' ') title_bytes(p, " ", 1); return; }
        title_bytes(p, u, n);
        return;
    }
    if (p->skip) return;
    if (!p->pre && ws) { if (p->tn) p->space = 1; return; }
    if (cp == '\r') return;
    if (cp == '\t') { cp = ' '; u[0] = ' '; }
    if (cp == '\n') { if (p->tn) { put_bytes(p, "\n", 1); p->space = 0; } return; }
    visible(p);
    put_bytes(p, u, n);
}
static void put_raw(struct parser* p, unsigned char c) {   // a byte of a UTF-8 sequence from the page
    if (p->intitle) { title_bytes(p, (char*)&c, 1); return; }
    if (p->skip) return;
    if (c >= 0xc0) visible(p);
    put_bytes(p, &c, 1);
}

static const struct { const char* n; unsigned cp; } entities[] = {
    {"amp",'&'},{"lt",'<'},{"gt",'>'},{"quot",'"'},{"apos",'\''},{"nbsp",' '},{"ensp",' '},{"emsp",' '},
    {"thinsp",' '},{"mdash",0x2014},{"ndash",0x2013},{"hellip",0x2026},{"lsquo",0x2018},{"rsquo",0x2019},
    {"ldquo",0x201c},{"rdquo",0x201d},{"sbquo",0x201a},{"bdquo",0x201e},{"bull",0x2022},{"middot",0xb7},
    {"copy",0xa9},{"reg",0xae},{"trade",0x2122},{"laquo",0xab},{"raquo",0xbb},{"euro",0x20ac},{"pound",0xa3},
    {"yen",0xa5},{"cent",0xa2},{"sect",0xa7},{"para",0xb6},{"deg",0xb0},{"plusmn",0xb1},{"times",0xd7},
    {"divide",0xf7},{"frac12",0xbd},{"frac14",0xbc},{"frac34",0xbe},{"larr",0x2190},{"rarr",0x2192},
    {"eacute",0xe9},{"egrave",0xe8},{"aacute",0xe1},{"agrave",0xe0},{"ouml",0xf6},{"uuml",0xfc},{"auml",0xe4},
    {"szlig",0xdf},{"ccedil",0xe7},{"ntilde",0xf1},{"iacute",0xed},{"oacute",0xf3},{"uacute",0xfa},
    {"shy",0},{"zwj",0},{"zwnj",0},{"lrm",0},{"rlm",0},
};
static void end_entity(struct parser* p, int terminated) {
    p->ent[p->el] = 0;
    unsigned cp = 0; int ok = 0;
    if (p->ent[0] == '#') {
        char* e;
        cp = (unsigned)(p->ent[1] == 'x' || p->ent[1] == 'X' ? strtoul(p->ent + 2, &e, 16) : strtoul(p->ent + 1, &e, 10));
        ok = p->el > 1 && !*e;
        if (cp == 0xa0) cp = ' ';
    } else {
        for (size_t i = 0; i < sizeof(entities) / sizeof(entities[0]); ++i)
            if (!strcmp(p->ent, entities[i].n)) { cp = entities[i].cp; ok = 1; break; }
    }
    p->st = S_TEXT;
    if (ok) { if (cp) put_cp(p, cp); return; }
    put_cp(p, '&');
    for (int i = 0; i < p->el; ++i) put_cp(p, (unsigned char)p->ent[i]);
    if (terminated) put_cp(p, ';');
}

static void decode_attr(char* v) {   // &amp; &lt; &gt; &quot; &apos; &#NN; &#xHH; in attribute values
    char* o = v;
    for (char* s = v; *s; ) {
        if (*s == '&') {
            char* e = strchr(s, ';');
            if (e && e - s < 10) {
                unsigned cp = 0; int ok = 1;
                if (s[1] == '#') cp = (unsigned)(s[2] == 'x' || s[2] == 'X' ? strtoul(s + 3, NULL, 16) : strtoul(s + 2, NULL, 10));
                else if (!strncmp(s, "&amp;", 5)) cp = '&';
                else if (!strncmp(s, "&lt;", 4)) cp = '<';
                else if (!strncmp(s, "&gt;", 4)) cp = '>';
                else if (!strncmp(s, "&quot;", 6)) cp = '"';
                else if (!strncmp(s, "&apos;", 6)) cp = '\'';
                else ok = 0;
                if (ok && cp && cp < 0x80) { *o++ = (char)cp; s = e + 1; continue; }
                if (ok && cp >= 0x80 && cp < 0x800) { *o++ = (char)(0xc0 | cp >> 6); *o++ = (char)(0x80 | (cp & 63)); s = e + 1; continue; }
            }
        }
        *o++ = *s++;
    }
    *o = 0;
}
static int attr(const char* tag, const char* name, char* out, size_t outsz) {   // 1 if present
    size_t nl = strlen(name);
    const char* s = tag;
    while (*s && !isspace((unsigned char)*s)) ++s;        // skip the tag name
    while (*s) {
        while (isspace((unsigned char)*s) || *s == '/') ++s;
        const char* a = s;
        while (*s && !isspace((unsigned char)*s) && *s != '=' && *s != '/') ++s;
        size_t an = (size_t)(s - a);
        while (isspace((unsigned char)*s)) ++s;
        const char* v = ""; size_t vn = 0;
        if (*s == '=') {
            ++s;
            while (isspace((unsigned char)*s)) ++s;
            if (*s == '"' || *s == '\'') { char qc = *s++; v = s; while (*s && *s != qc) ++s; vn = (size_t)(s - v); if (*s) ++s; }
            else { v = s; while (*s && !isspace((unsigned char)*s)) ++s; vn = (size_t)(s - v); }
        }
        if (an == nl && !strncasecmp(a, name, nl)) {
            if (out) { if (vn >= outsz) vn = outsz - 1; memcpy(out, v, vn); out[vn] = 0; decode_attr(out); }
            return 1;
        }
        if (!an) break;
    }
    return 0;
}

static int is(const char* n, const char* list) {   // n in a space-separated list
    size_t l = strlen(n);
    for (const char* s = list; *s; ) {
        const char* e = strchr(s, ' ');
        size_t k = e ? (size_t)(e - s) : strlen(s);
        if (k == l && !strncmp(s, n, l)) return 1;
        if (!e) break;
        s = e + 1;
    }
    return 0;
}
static const char* furniture[] = {   // class/id words of page furniture (reader view drops them)
    "nav", "menu", "footer", "sidebar", "share", "social", "related", "advert", "cookie", "banner", "promo",
    "newsletter", "subscribe", "comment", "breadcrumb", "skip", "editsection", "noprint", "navbox",
    "catlinks", "mw-jump", "dropdown", "sr-only", "visually-hidden", "screen-reader", "popup", "modal", "toolbar",
};
static int keep_comments;   // on a discussion thread (/comments/ in the address) comments are the page
static int is_furniture(const char* tag) {
    char v[512], low[512];
    for (int k = 0; k < 2; ++k) {
        if (!attr(tag, k ? "id" : "class", v, sizeof(v))) continue;
        size_t i = 0;
        for (; v[i]; ++i) low[i] = (char)tolower((unsigned char)v[i]);
        low[i] = 0;
        for (size_t j = 0; j < sizeof(furniture) / sizeof(furniture[0]); ++j)
            if (strstr(low, furniture[j]) && !(keep_comments && !strcmp(furniture[j], "comment"))) return 1;
    }
    return 0;
}

static void handle_tag(struct parser* p) {
    char v2[64];
    char* tg = p->tag;
    tg[p->tl] = 0;
    int close = tg[0] == '/';
    char name[16]; int nn = 0;
    for (char* s = tg + close; *s && (isalnum((unsigned char)*s) || *s == '-') && nn < 15; ++s) name[nn++] = (char)tolower((unsigned char)*s);
    name[nn] = 0;
    if (!nn) return;
    if (p->skip) {                     // only the skipped element's own name counts
        if (!strcmp(name, p->skipname)) { if (close) { if (!--p->skip) p->space = p->tn > 0; } else if (tg[p->tl - 1] != '/') ++p->skip; }
        if (!close && (!strcmp(name, "script") || !strcmp(name, "style"))) { strcpy(p->raw, name); p->rawn = (int)strlen(name); p->rawm = 0; p->st = S_RAW; }
        return;
    }
    if (!close) {
        if (is(name, "script style")) { strcpy(p->raw, name); p->rawn = (int)strlen(name); p->rawm = 0; p->st = S_RAW; return; }
        if (!strcmp(name, "title") && !p->d->title[0]) { p->intitle = 1; p->titlen = 0; return; }
        int hidden = attr(tg, "hidden", NULL, 0);
        char v[128];
        if (attr(tg, "aria-hidden", v, sizeof(v)) && !strcmp(v, "true")) hidden = 1;
        if (attr(tg, "style", v, sizeof(v))) { char* s = v; char* o = v; for (; *s; ++s) if (!isspace((unsigned char)*s)) *o++ = (char)tolower((unsigned char)*s); *o = 0; if (strstr(v, "display:none")) hidden = 1; }
        int skippable = is(name, "nav footer aside noscript svg form button select template iframe object canvas math dialog");
        if (!skippable && is(name, "div section ul ol table span sup header figure dl"))
            skippable = hidden || is_furniture(tg) || (!strcmp(name, "sup") && attr(tg, "class", v, sizeof(v)) && strstr(v, "reference"));
        else if (!skippable) skippable = hidden && is(name, "p li a h1 h2 h3 h4 h5 h6 article main");
        if (skippable && tg[p->tl - 1] != '/') { strcpy(p->skipname, name); p->skip = 1; return; }
    } else if (!strcmp(name, "title")) { p->intitle = 0; return; }

    if (is(name, "main article")) { emit_block(p, B_P); p->main_depth += close ? -1 : 1; if (p->main_depth < 0) p->main_depth = 0; return; }
    if (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2]) {
        emit_block(p, close ? B_P : name[1] == '1' ? B_H1 : name[1] == '2' ? B_H2 : B_H3);
        return;
    }
    if (is(name, "table tr")) { p->cell = 0; emit_block(p, B_P); p->depth = p->lists; return; }
    if (keep_comments && !strcmp(name, "p") && !close && attr(tg, "class", v2, sizeof(v2)) && strstr(v2, "comment_score")) {
        emit_block(p, B_P); p->scoring = 1; return;                      // Redlib: the score sits apart...
    }
    if (p->scoring && close && !strcmp(name, "p")) {
        size_t a = 0, n = 0;
        while (a < p->tn && p->t[a] == ' ') a++;
        while (a < p->tn && n < sizeof(p->score) - 1 && p->t[a] != ' ') p->score[n++] = p->t[a++];
        p->score[n] = 0; p->tn = 0; p->space = 0; p->scoring = 0; return;
    }
    if (keep_comments && !strcmp(name, "summary") && !close && p->score[0]) {   // ...put it before the author
        emit_block(p, B_P); p->depth = p->lists;
        snprintf(p->prefix, sizeof(p->prefix), "%s \xe2\x80\xa2 ", p->score); p->score[0] = 0; return;
    }
    if (is(name, "p div section header figure figcaption dl address details summary center fieldset caption")) {
        if (p->cell) { if (p->tn) p->space = 1; return; }   // a table row reads as one line
        emit_block(p, B_P); p->depth = p->lists; return;
    }
    if (is(name, "ul ol menu")) {
        emit_block(p, B_P);
        if (!close) { if (p->lists < 8) { p->ol[p->lists] = name[0] == 'o'; p->olc[p->lists] = 0; } p->lists++; }
        else if (p->lists) p->lists--;
        p->depth = p->lists;
        return;
    }
    if (!strcmp(name, "li")) {
        emit_block(p, close ? B_P : B_LI);
        if (!close) {
            int l = p->lists ? p->lists - 1 : 0;
            p->depth = p->lists ? p->lists : 1;
            if (l < 8 && p->ol[l]) snprintf(p->prefix, sizeof(p->prefix), "%d. ", ++p->olc[l]);
            else snprintf(p->prefix, sizeof(p->prefix), "\xe2\x80\xa2 ");
        }
        return;
    }
    if (!strcmp(name, "pre")) { emit_block(p, B_P); p->pre = !close; return; }
    if (!strcmp(name, "blockquote")) { emit_block(p, B_P); p->quote += close ? -1 : 1; if (p->quote < 0) p->quote = 0; return; }
    if (!strcmp(name, "dt")) { emit_block(p, close ? B_P : B_DT); return; }
    if (!strcmp(name, "dd")) { emit_block(p, B_P); p->quote += close ? -1 : 1; if (p->quote < 0) p->quote = 0; return; }
    if (!strcmp(name, "br")) { if (p->tn) put_cp(p, '\n'); return; }
    if (!strcmp(name, "hr")) { emit_block(p, B_P); p->type = B_HR; put_bytes(p, "-", 1); emit_block(p, B_P); return; }
    if (is(name, "td th")) { p->cell = !close; if (p->tn) p->space = 1; return; }
    if (is(name, "b strong")) { p->style = close ? p->style & ~ST_B : p->style | ST_B; return; }
    if (is(name, "i em cite var dfn")) { p->style = close ? p->style & ~ST_I : p->style | ST_I; return; }
    if (is(name, "code kbd samp tt")) { p->style = close ? p->style & ~ST_M : p->style | ST_M; return; }
    if (!strcmp(name, "a")) {
        if (p->style & ST_LINK) {     // end the open link (also on a new <a>: HTML allows no nesting)
            if (p->linkvis) put_id(p, 2, p->link);
            else if (p->linkpic) {}   // a linked picture: the picture shows the number
            else if (p->link == p->d->nl - 1) { p->d->nl--; p->d->ln = p->d->loff[p->d->nl]; }   // no text: no number
            p->style &= ~ST_LINK; p->link = -1; p->linkvis = 0; p->linkpic = 0;
        }
        char href[1024];
        if (!close && attr(tg, "href", href, sizeof(href)) && href[0] && href[0] != '#' && strncasecmp(href, "javascript:", 11) && strncasecmp(href, "mailto:", 7)) {
            int id = add_link(p->d, href);
            if (id >= 0) { p->style |= ST_LINK; p->link = id; p->linkvis = 0; p->linkpic = 0; }
        }
        return;
    }
    if (!strcmp(name, "img") && !close) {
        char alt[160] = "", src[1024] = "", v[16];
        int aw = attr(tg, "width", v, sizeof(v)) ? atoi(v) : 0, ah = attr(tg, "height", v, sizeof(v)) ? atoi(v) : 0;
        if (!attr(tg, "alt", alt, sizeof(alt))) alt[0] = 0;
        if (!attr(tg, "src", src, sizeof(src)) || !strncmp(src, "data:", 5)) { if (!attr(tg, "data-src", src, sizeof(src))) src[0] = 0; }
        if ((aw > 0 && aw <= 2) || (ah > 0 && ah <= 2)) return;   // a tracking pixel
        int icon = aw > 0 && ah > 0 && aw <= 40 && ah <= 40;
        if (src[0] && !icon && !p->pre && !p->d->plain) {   // a picture: a block of its own (in a table too: it breaks the row)
            int id = add_img(p->d, src);
            if (id >= 0) {
                int lk = p->style & ST_LINK ? p->link : -1;
                if (lk >= 0) p->linkpic = 1;
                int type = p->type, st = p->style;
                emit_block(p, B_IMG);
                unsigned char h[9];
                int lk1 = lk + 1;
                aw = aw < 0 ? 0 : aw > 16000 ? 16000 : aw;
                ah = ah < 0 ? 0 : ah > 16000 ? 16000 : ah;
                h[0] = (unsigned char)(0x80 | (id >> 7)); h[1] = (unsigned char)(0x80 | (id & 127));
                h[2] = (unsigned char)(0x80 | (lk1 >> 7)); h[3] = (unsigned char)(0x80 | (lk1 & 127));
                h[4] = (unsigned char)(0x80 | (aw >> 7)); h[5] = (unsigned char)(0x80 | (aw & 127));
                h[6] = (unsigned char)(0x80 | (ah >> 7)); h[7] = (unsigned char)(0x80 | (ah & 127));
                h[8] = (unsigned char)(0x80 | (p->quote < 6 ? p->quote : 6));
                put_bytes(p, h, 9);
                for (char* c = alt; *c; ++c) if ((unsigned char)*c >= ' ') put_bytes(p, c, 1);
                emit_block(p, type);
                p->style = st;
                return;
            }
        }
        if (alt[0]) {
            int st = p->style; p->style |= ST_I;
            put_cp(p, '[');
            for (char* c = alt; *c; ++c) put_cp(p, (unsigned char)*c);
            put_cp(p, ']');
            p->style = st;
        }
        return;
    }
    if (!strcmp(name, "base") && !close) { char b[1024]; if (attr(tg, "href", b, sizeof(b))) snprintf(p->d->base, sizeof(p->d->base), "%s", b); return; }
}

static void feed(struct parser* p, const char* buf, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)buf[i];
        switch (p->st) {
        case S_TEXT:
            if (p->d->plain) { put_cp(p, c); break; }
            if (c == '<') { p->st = S_TAG; p->tl = 0; p->q = 0; }
            else if (c == '&') { p->st = S_ENT; p->el = 0; }
            else if (c < 0x80) put_cp(p, c);
            else if (p->latin1) put_cp(p, c);   // Latin-1 / Windows-1252 page
            else put_raw(p, c);                 // UTF-8: copied through (no byte of it is a control code)
            break;
        case S_ENT:
            if (c == ';') end_entity(p, 1);
            else if ((isalnum(c) || c == '#') && p->el < (int)sizeof(p->ent) - 1) p->ent[p->el++] = (char)c;
            else { end_entity(p, 0); --i; }
            break;
        case S_TAG:
            if (p->tl == 3 && !memcmp(p->tag, "!--", 3)) { p->st = S_COMMENT; p->tl = 0; --i; break; }
            if (p->q) { if (c == p->q) p->q = 0; }
            else if (c == '"' || c == '\'') { if (p->tl && p->tag[p->tl - 1] == '=') p->q = c; }
            else if (c == '>') { p->st = S_TEXT; handle_tag(p); break; }
            if (p->tl < (int)sizeof(p->tag) - 1) p->tag[p->tl++] = (char)c;
            break;
        case S_COMMENT:   // tl counts trailing '-'
            if (c == '>' && p->tl >= 2) p->st = S_TEXT;
            p->tl = c == '-' ? p->tl + 1 : 0;
            break;
        case S_RAW:       // skip until "</name"
            if (p->rawm == 0) { if (c == '<') p->rawm = 1; }
            else if (p->rawm == 1) p->rawm = c == '/' ? 2 : c == '<';
            else if (tolower(c) == p->raw[p->rawm - 2]) { if (++p->rawm - 2 == p->rawn) { p->st = S_TAG; p->tl = 0; p->q = 0; memcpy(p->tag, "/", 1); p->tl = 1; memcpy(p->tag + 1, p->raw, p->rawn); p->tl += p->rawn; } }
            else p->rawm = c == '<';
            break;
        }
    }
}

// ---- fetching (libcurl) --------------------------------------------------------------------------
struct fetch { struct parser* p; size_t got; int ctype_checked; char err[160]; };
static size_t on_data(char* b, size_t s, size_t n, void* u) {
    struct fetch* f = u;
    size_t len = s * n;
    f->got += len;
    if (f->got > 8u << 20) { snprintf(f->err, sizeof(f->err), "page larger than 8 MB"); return 0; }
    feed(f->p, b, len);
    return len;
}
static size_t on_header(char* b, size_t s, size_t n, void* u) {
    struct fetch* f = u;
    size_t len = s * n;
    if (len > 13 && !strncasecmp(b, "content-type:", 13)) {
        char v[128]; size_t k = len - 13 < sizeof(v) - 1 ? len - 13 : sizeof(v) - 1;
        memcpy(v, b + 13, k); v[k] = 0;
        for (char* c = v; *c; ++c) *c = (char)tolower((unsigned char)*c);
        f->p->d->plain = strstr(v, "text/plain") != NULL;
        f->p->latin1 = strstr(v, "iso-8859-1") || strstr(v, "windows-1252") || strstr(v, "latin1");
        if (f->p->d->plain) f->p->pre = 1;
    }
    return len;
}

// True for duckduckgo.com and its subdomains (lite., html.).
static int is_ddg(const char* url) {
    const char* h = strstr(url, "://");
    h = h ? h + 3 : url;
    size_t n = strcspn(h, "/:?#");
    static const char dom[] = "duckduckgo.com";
    size_t dn = sizeof(dom) - 1;
    if (n < dn || strncasecmp(h + n - dn, dom, dn)) return 0;
    return n == dn || h[n - dn - 1] == '.';
}

static int load(struct doc* d, const char* url, char* final_url, size_t fsz, char* err, size_t esz) {
    static struct parser p;
    memset(&p, 0, sizeof(p));
    keep_comments = strstr(url, "/comments/") != NULL;
    doc_free(d);
    p.d = d; p.link = -1;
    struct fetch f = { .p = &p };
    CURL* c = curl_easy_init();
    if (!c) { snprintf(err, esz, "curl init failed"); return -1; }
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    // Says what it is, including the libcurl it is built on: text.npr.org answers 403 to a
    // "Mozilla/5.0 ..." agent that isn't a browser, and to one without the libcurl part.
    // DuckDuckGo is the other way round: it serves an empty page to that agent, so search gets
    // the Mozilla-prefixed one browse used before.
    curl_easy_setopt(c, CURLOPT_USERAGENT, is_ddg(url) ? "Mozilla/5.0 (Linux; PaperS3 e-paper) browse/0.1"
                                                       : "browse/0.1 (PaperS3 e-paper) libcurl/" LIBCURL_VERSION);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 90L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &f);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, &f);
    curl_easy_setopt(c, CURLOPT_BUFFERSIZE, 16384L);
    const char* ca = getenv("BROWSE_CA");
    if (!ca && !access("/usr/share/browse/roots.pem", R_OK)) ca = "/usr/share/browse/roots.pem";
    if (ca) curl_easy_setopt(c, CURLOPT_CAINFO, ca);
    if (getenv("BROWSE_INSECURE")) { curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L); }
    CURLcode r = curl_easy_perform(c);
    char* eff = NULL;
    curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &eff);
    snprintf(final_url, fsz, "%s", eff ? eff : url);
    long code = 0;
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    if (p.st == S_ENT) end_entity(&p, 0);
    if (p.style & ST_LINK && p.linkvis) put_id(&p, 2, p.link);
    flush_block(&p);
    free(p.t);
    curl_easy_cleanup(c);
    if (!d->base[0]) snprintf(d->base, sizeof(d->base), "%s", final_url);
    if (r != CURLE_OK && !(r == CURLE_WRITE_ERROR && f.err[0])) { snprintf(err, esz, "%s", curl_easy_strerror(r)); return -1; }
    if (f.err[0]) d->truncated = 1;
    if (code >= 400) snprintf(err, esz, "HTTP %ld", code);
    else err[0] = 0;
    return 0;
}

// Resolve href against base (absolute http(s) URL) into out.
static void resolve(const char* base, const char* href, char* out, size_t osz) {
    while (isspace((unsigned char)*href)) ++href;
    const char* colon = strchr(href, ':');
    const char* slash = strchr(href, '/');
    if (colon && (!slash || colon < slash)) { snprintf(out, osz, "%s", href); goto strip; }
    const char* sch = strstr(base, "://");
    size_t schl = sch ? (size_t)(sch - base) : 0;
    if (href[0] == '/' && href[1] == '/') { snprintf(out, osz, "%.*s:%s", (int)schl, base, href); goto strip; }
    const char* host = sch ? sch + 3 : base;
    const char* path = strchr(host, '/');
    size_t origin = path ? (size_t)(path - base) : strlen(base);
    if (href[0] == '/') { snprintf(out, osz, "%.*s%s", (int)origin, base, href); goto strip; }
    if (href[0] == '?') {
        const char* qm = strpbrk(base + origin, "?#");
        snprintf(out, osz, "%.*s%s", (int)(qm ? (size_t)(qm - base) : strlen(base)), base, href);
        goto strip;
    }
    {   // relative path: base directory + href, then ./ and ../ removed
        const char* end = strpbrk(base + origin, "?#");
        size_t bl = end ? (size_t)(end - base) : strlen(base);
        size_t dir = bl;
        while (dir > origin && base[dir - 1] != '/') --dir;
        char tmp[2048];
        if (dir == origin) snprintf(tmp, sizeof(tmp), "%.*s/%s", (int)origin, base, href);
        else snprintf(tmp, sizeof(tmp), "%.*s%s", (int)dir, base, href);
        char* o = out; size_t ol = 0;
        const char* s = tmp;
        size_t keep = origin + 1;   // never remove the "scheme://host/" part
        while (*s && ol + 1 < osz) {
            if ((size_t)(s - tmp) >= keep && s[-1] == '/' && s[0] == '.' && (s[1] == '/' || !s[1])) { s += s[1] ? 2 : 1; continue; }
            if ((size_t)(s - tmp) >= keep && s[-1] == '/' && s[0] == '.' && s[1] == '.' && (s[2] == '/' || !s[2])) {
                s += s[2] ? 3 : 2;
                if (ol > keep) { --ol; while (ol > keep && o[ol - 1] != '/') --ol; }
                continue;
            }
            o[ol++] = *s++;
        }
        o[ol] = 0;
    }
strip: {
        char* h = strchr(out, '#');
        if (h) *h = 0;
    }
}

static int hexv(int c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; }
// DuckDuckGo wraps result links in its own redirect (duckduckgo.com/l/?uddg=TARGET): go to the
// target directly, which saves a TLS handshake per click.
static void unwrap(char* url, size_t sz) {
    char* q = strstr(url, "duckduckgo.com/l/?");
    char* u = q ? strstr(q, "uddg=") : NULL;
    if (!u) return;
    char out[2048]; size_t n = 0;
    for (u += 5; *u && *u != '&' && n + 1 < sizeof(out); ++u) {
        if (*u == '%' && hexv(u[1]) >= 0 && hexv(u[2]) >= 0) { out[n++] = (char)(hexv(u[1]) * 16 + hexv(u[2])); u += 2; }
        else out[n++] = *u == '+' ? ' ' : *u;
    }
    out[n] = 0;
    if (!strncmp(out, "http", 4)) snprintf(url, sz, "%s", out);
}
static void search_url(const char* q, char* out, size_t sz) {
    size_t n = (size_t)snprintf(out, sz, "https://lite.duckduckgo.com/lite/?q=");
    for (; *q && n + 4 < sz; ++q) {
        unsigned char c = (unsigned char)*q;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[n++] = (char)c;
        else if (c == ' ') out[n++] = '+';
        else n += (size_t)snprintf(out + n, sz - n, "%%%02X", c);
    }
    out[n] = 0;
}

// ---- rendering: 1-bit, the whole panel upright (540x960), column-major (like gfxdemo) -----------
#define W 540
#define H 960
#define NB (H / 8)
#define MAXPKT 512
#define HDR 10
#define MARGIN 22
#define BAR 72                  // top bar: back, the page's title (tap to type an address), home
#define FOOT 64                 // bottom bar: previous page, bookmark, page number, pictures, next page
#define TOP (BAR + 14)
#define FBSZ ((size_t)W * NB)
static unsigned char (*fb)[NB], (*shown)[NB];   // W columns of H bits, 1 = black (allocated, 2 x 64,800 B)
static int dither;   // drawing light: only every other pixel (placeholder text)
static int ink_white;   // drawing white on black (home's dark icons, its status bar)
static void px(int x, int y) {
    if ((unsigned)x < W && (unsigned)y < H && !(dither && (x + y) & 1)) {
        if (ink_white) fb[x][y >> 3] &= (unsigned char)~(1u << (y & 7)); else fb[x][y >> 3] |= (unsigned char)(1u << (y & 7));
    }
}
static void unpx(int x, int y) { if ((unsigned)x < W && (unsigned)y < H) fb[x][y >> 3] &= (unsigned char)~(1u << (y & 7)); }
static void hline(int x0, int x1, int y) { for (int x = x0; x < x1; ++x) px(x, y); }
static void vline(int x, int y0, int y1) { for (int y = y0; y < y1; ++y) px(x, y); }
static void clear_area(int x0, int y0, int x1, int y1) { for (int x = x0; x < x1; ++x) for (int y = y0; y < y1; ++y) unpx(x, y); }
static void line(int x0, int y0, int x1, int y1, int t) {   // t pixels thick
    int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1, dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1, err = dx + dy;
    for (;;) {
        for (int a = 0; a < t; ++a) for (int b2 = 0; b2 < t; ++b2) px(x0 + a - t / 2, y0 + b2 - t / 2);
        if (x0 == x1 && y0 == y1) break;
        int e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}
static int in_round(int x, int y, int x0, int y0, int x1, int y1, int r) {
    if (x < x0 || x >= x1 || y < y0 || y >= y1) return 0;
    int dx = x < x0 + r ? x0 + r - x : x >= x1 - r ? x - (x1 - 1 - r) : 0, dy = y < y0 + r ? y0 + r - y : y >= y1 - r ? y - (y1 - 1 - r) : 0;
    return dx * dx + dy * dy <= r * r;
}
static void round_box(int x0, int y0, int x1, int y1, int r, int t) {   // a rounded outline, t thick
    for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x)
        if (in_round(x, y, x0, y0, x1, y1, r) && !in_round(x, y, x0 + t, y0 + t, x1 - t, y1 - t, r > t ? r - t : 0)) px(x, y);
}

static const struct glyph* glyph(const struct face* f, unsigned cp) {
    int lo = 0, hi = f->n - 1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (f->g[m].cp == cp) return &f->g[m]; if (f->g[m].cp < cp) lo = m + 1; else hi = m - 1; }
    return cp == '?' ? NULL : glyph(f, '?');
}
static unsigned next_cp(const char** s, const char* e) {
    const unsigned char* u = (const unsigned char*)*s;
    unsigned c = *u++;
    if (c >= 0xc0 && c < 0xe0 && (const char*)u < e) c = (c & 31) << 6 | (*u++ & 63);
    else if (c >= 0xe0 && c < 0xf0 && (const char*)u + 1 < e) { c = (c & 15) << 12 | (u[0] & 63) << 6 | (u[1] & 63); u += 2; }
    else if (c >= 0xf0) { while ((const char*)u < e && (*u & 0xc0) == 0x80) ++u; c = 0; }   // emoji etc.: dropped
    else if (c >= 0x80) c = '?';
    *s = (const char*)u;
    if (c == 0xa0 || c == 0x200b) c = c == 0xa0 ? ' ' : 0;
    return c;
}
static int text_w(const struct face* f, const char* s, const char* e) {
    int w = 0;
    while (s < e) { unsigned c = next_cp(&s, e); if (!c) continue; const struct glyph* g = glyph(f, c); if (g) w += g->adv; }
    return w;
}
static int draw_text(const struct face* f, int x, int base, const char* s, const char* e) {
    while (s < e) {
        unsigned c = next_cp(&s, e);
        if (!c) continue;
        const struct glyph* g = glyph(f, c);
        if (!g) continue;
        const uint8_t* b = f->bits + g->off;
        int rb = (g->w + 1) / 2;
        for (int y = 0; y < g->h; ++y)
            for (int xx = 0; xx < g->w; ++xx) {
                int v = b[y * rb + xx / 2] >> (xx & 1 ? 0 : 4) & 15;
                if (v >= 7) px(x + g->x0 + xx, base + g->y0 + y);
            }
        x += g->adv;
    }
    return x;
}

// ---- layout ---------------------------------------------------------------------------------------
// A position: block offset, byte offset in its text, style and link at that point. Laying out from
// a page's start position is deterministic, so pages are just their start positions.
struct pos { uint32_t blk, at; int style, link; };
struct unit { const struct face* f; const char* s; const char* e; int w, x, link, marker, space; };
#define MAXUNITS 160
static const struct face* face_for(int type, int style) {
    if (type == B_H1) return &f_h1;
    if (type == B_H2) return &f_h2;
    if (type == B_H3 || type == B_DT) return &f_bold;
    if (type == B_PRE || style & ST_M) return &f_mono;
    if (style & ST_B) return &f_bold;
    if (style & ST_I) return &f_italic;
    return &f_body;
}
static int blk_visible(const struct doc* d, uint32_t b) { return !d->has_main || ((unsigned char)d->b[b + 2] & BF_MAIN); }
static uint32_t blk_len(const struct doc* d, uint32_t b) { uint32_t n; memcpy(&n, d->b + b + 4, 4); return n; }
static int link_id(const char* s) { return ((unsigned char)s[0] & 127) << 7 | ((unsigned char)s[1] & 127); }

// ---- pictures --------------------------------------------------------------------------------------
// A picture's place is laid out from its size: the decoded one, else the page's width/height, else a
// 16:9 guess. Drawing a page lists the pictures it shows that are not loaded yet (want); show_page
// then fetches and decodes them and lays the pages out again from that page on.
#include "picture.h"
enum { PIC_NEW, PIC_SHOWN, PIC_FAILED, PIC_FREED };   // FREED: dropped for memory, its size kept
struct pstate { int st, w, h, order; uint8_t* bits; };
static struct pstate* pics; static int npics, pic_order;
static int pictures_on = 1;
#define MAXWANT 12
static int want[MAXWANT], want_avail[MAXWANT], want_aw[MAXWANT], nwant;
#define PICS_KEPT 24
static void pics_reset(int n) {
    for (int i = 0; i < npics; ++i) free(pics[i].bits);
    free(pics); pics = n ? calloc((size_t)n, sizeof(*pics)) : NULL; npics = pics ? n : 0;
}
static int img_box(int id, int aw, int ah, int avail, int maxh, int* w) {   // its height, or -1: one line of text
    if (!pictures_on || id < 0 || id >= npics || pics[id].st == PIC_FAILED) return -1;
    if (pics[id].st == PIC_SHOWN || pics[id].st == PIC_FREED) { *w = pics[id].w; return pics[id].h; }
    int tw, th;
    if (aw > 0 && ah > 0) sc_fit(aw, ah, avail, maxh, 0, &tw, &th);
    else { tw = avail; th = avail * 9 / 16; }
    *w = tw; return th;
}

// Where the links on the drawn page are, for taps.
#define MAXLB 600
struct lbox { short x0, y0, x1, y1; int id; };
static struct lbox lb[MAXLB]; static int nlb;
static void add_lbox(int id, int x0, int y0, int x1, int y1) {
    if (id < 0) return;
    if (nlb && lb[nlb - 1].id == id && lb[nlb - 1].y0 == y0 && x0 - lb[nlb - 1].x1 < 16) { if (x1 > lb[nlb - 1].x1) lb[nlb - 1].x1 = (short)x1; return; }
    if (nlb < MAXLB) { struct lbox l = { (short)x0, (short)y0, (short)x1, (short)y1, id }; lb[nlb++] = l; }
}
static int link_at(int x, int y) {   // the link nearest the tap, within a finger's reach
    int best = -1, bd = 20 * 20 + 1;
    for (int i = 0; i < nlb; ++i) {
        int dx = x < lb[i].x0 ? lb[i].x0 - x : x > lb[i].x1 ? x - lb[i].x1 : 0;
        int dy = y < lb[i].y0 ? lb[i].y0 - y : y > lb[i].y1 ? y - lb[i].y1 : 0;
        if (dx * dx + dy * dy < bd) { bd = dx * dx + dy * dy; best = lb[i].id; }
    }
    return best;
}
static char marker_txt[MAXUNITS][8];
// Lay out one page from *ps; draw it if draw. Returns 1 if more content follows (next start in *ps).
static int layout_page(const struct doc* d, struct pos* ps, int draw) {
    int y = TOP, bottom = H - FOOT - 8;
    uint32_t b = ps->blk, at = ps->at;
    int style = ps->style, link = ps->link, first = 1;
    while (b < d->n) {
        if (!blk_visible(d, b)) { b += 8 + blk_len(d, b); at = 0; style = 0; link = -1; continue; }
        int type = (unsigned char)d->b[b], depth = (unsigned char)d->b[b + 1];
        uint32_t len = blk_len(d, b);
        const char* t = d->b + b + 8;
        const char* e = t + len;
        int indent = MARGIN + (type == B_LI ? 4 + 16 * (depth > 0 ? depth - 1 : 0) : 0) + (type == B_QUOTE ? 18 * (depth + 1) : 0);
        int hang = 0;
        if (type == B_LI) { const char* sp = memchr(t, ' ', len); if (sp && sp - t < 6) hang = text_w(&f_body, t, sp + 1); }
        const struct face* bf = face_for(type, 0);
        int gap = !first && at == 0 ? (type == B_H1 || type == B_H2 ? bf->line * 3 / 4 : type == B_LI || type == B_DT ? 3 : bf->line / 3) : 0;
        if (type == B_HR) {
            if (y + 14 > bottom) { ps->blk = b; ps->at = 0; ps->style = 0; ps->link = -1; return 1; }
            if (draw) hline(MARGIN + 40, W - MARGIN - 40, y + 7);
            y += 14; first = 0; b += 8 + len; at = 0; continue;
        }
        if (type == B_IMG) {
            int id = link_id(t), lk = link_id(t + 2) - 1, aw = link_id(t + 4), ah = link_id(t + 6), q = (unsigned char)t[8] & 127;
            const char* alt = t + 9;
            int ind = MARGIN + 18 * q, avail = W - MARGIN - ind, pw = 0;
            int ph = img_box(id, aw, ah, avail, bottom - TOP - 10, &pw);
            int g = first ? 0 : 10, need = ph >= 0 ? ph : f_italic.line;
            if (y + g + need > bottom && !first) { ps->blk = b; ps->at = 0; ps->style = 0; ps->link = -1; return 1; }
            y += g;
            if (draw) {
                char num[8] = "";
                if (lk >= 0) snprintf(num, sizeof(num), "%d", lk + 1);
                if (ph >= 0) {
                    int x0 = ind + (avail - pw) / 2;
                    if (pics[id].st == PIC_SHOWN) {
                        int rb = (pw + 7) / 8;
                        for (int yy = 0; yy < ph; ++yy) for (int xx = 0; xx < pw; ++xx) if (pics[id].bits[yy * rb + xx / 8] & (0x80 >> (xx & 7))) px(x0 + xx, y + yy);
                        add_lbox(lk, x0, y, x0 + pw, y + ph);
                    } else {   // not here yet: a dotted frame, and fetch it
                        for (int xx = 0; xx < pw; xx += 4) { px(x0 + xx, y); px(x0 + xx, y + ph - 1); }
                        for (int yy = 0; yy < ph; yy += 4) { px(x0, y + yy); px(x0 + pw - 1, y + yy); }
                        if (nwant < MAXWANT) { want[nwant] = id; want_avail[nwant] = avail; want_aw[nwant] = aw; nwant++; }
                        add_lbox(lk, x0, y, x0 + pw, y + ph);
                    }
                    if (num[0]) draw_text(&f_small, x0 + pw + 3, y + ph - 2, num, num + strlen(num));
                } else {   // off, or failed: its description
                    char a[220]; int n = snprintf(a, sizeof(a), "[%s]", *alt ? alt : "picture");
                    const char* e2 = a + (n < (int)sizeof(a) ? n : (int)sizeof(a) - 1);
                    while (e2 > a && text_w(&f_italic, a, e2) > avail - 24) { --e2; while (e2 > a && ((unsigned char)*e2 & 0xc0) == 0x80) --e2; }
                    int xe = draw_text(&f_italic, ind, y + f_italic.asc, a, e2);
                    if (num[0]) { hline(ind, xe, y + f_italic.asc + 2); draw_text(&f_small, xe + 1, y + f_italic.asc - 7, num, num + strlen(num)); add_lbox(lk, ind, y, xe + 20, y + need); }
                }
            }
            y += need; first = 0; b += 8 + len; at = 0; continue;
        }
        y += gap;
        const char* s = t + at;
        int line_first = at == 0;
        while (s < e) {
            // Build one line of units.
            struct unit u[MAXUNITS]; int nu = 0;
            int x0 = indent + (line_first ? 0 : hang), maxw = W - MARGIN - x0, lw = 0, lh = 0, asc = 0;
            int lstyle = style, llink = link;
            const char* ls = s;
            int brk = 0, pending_space = 0;
            int g_nu = 0, g_lw = 0, g_style = style, g_link = link; const char* g_s = s;   // glued group: pieces with no space between
            while (s < e && nu < MAXUNITS - 2) {
                unsigned char c = (unsigned char)*s;
                if (c == 1) { int st = s[1] & 15; s += 2; if (st & ST_LINK) { link = link_id(s); s += 2; } else link = -1; style = st; continue; }
                if (c == 2) {
                    int id = link_id(s + 1);
                    struct unit m = { &f_small, NULL, NULL, 0, 0, -1, 1, 0 };
                    snprintf(marker_txt[nu], sizeof(marker_txt[nu]), "%d", id + 1);
                    m.s = marker_txt[nu]; m.e = m.s + strlen(m.s);
                    m.w = text_w(&f_small, m.s, m.e) + 2;
                    if (lw + m.w > maxw + MARGIN - 4 && nu) {   // a number may run into the margin; else it wraps with its word
                        if (g_nu > 0) { nu = g_nu; lw = g_lw; s = g_s; style = g_style; link = g_link; }
                        break;
                    }
                    u[nu++] = m; lw += m.w; s += 3; continue;
                }
                if (c == '\n') { s++; brk = 1; break; }
                if (c == ' ' && type != B_PRE) { s++; pending_space = 1; continue; }
                // a word: bytes up to a space, newline or control code
                const char* ws = s;
                while (s < e && (unsigned char)*s >= ' ' && !(*s == ' ' && type != B_PRE)) { if (type == B_PRE && *s == ' ') { ++s; break; } ++s; }
                const struct face* f = face_for(type, style);
                int sw = pending_space && nu ? text_w(f, " ", &" "[1]) : 0;
                int w = text_w(f, ws, s);
                if (pending_space || !nu) { g_nu = nu; g_lw = lw; g_s = ws; g_style = style; g_link = link; }
                if (lw + sw + w > maxw && !(!sw && nu && w <= MARGIN - 4 && lw + w <= maxw + MARGIN - 4)) {   // unspaced punctuation may run into the margin
                    if (nu && !(type == B_PRE)) {   // wrap before this word, with what it is glued to: "(link"
                        if (!sw && g_nu > 0) { nu = g_nu; lw = g_lw; s = g_s; style = g_style; link = g_link; }
                        else s = ws;
                        break;
                    }
                    // a word wider than the line (or preformatted text): break it by characters
                    const char* cut = ws; int cw = 0;
                    while (cut < s) { const char* nx = cut; next_cp(&nx, s); int gw = text_w(f, cut, nx); if (lw + sw + cw + gw > maxw && cut > ws) break; cw += gw; cut = nx; }
                    if (cut == ws && nu) { s = ws; break; }
                    struct unit un = { f, ws, cut, cw, 0, style & ST_LINK ? link : -1, 0, sw };
                    u[nu++] = un; lw += sw + cw; s = cut; pending_space = 0;
                    break;
                }
                struct unit un = { f, ws, s, w, 0, style & ST_LINK ? link : -1, 0, sw };
                u[nu++] = un; lw += sw + w; pending_space = 0;
                if (f->asc > asc) asc = f->asc;
                if (f->line > lh) lh = f->line;
            }
            if (!lh) { lh = bf->line; asc = bf->asc; }
            if (y + lh > bottom) {   // page full: this line starts the next page
                ps->blk = b; ps->at = (uint32_t)(ls - t); ps->style = lstyle; ps->link = llink;
                return 1;
            }
            if (draw) {
                int x = x0, base = y + asc;
                for (int i = 0; i < nu; ++i) {
                    x += u[i].space;
                    if (u[i].marker) { draw_text(u[i].f, x + 1, base - 7, u[i].s, u[i].e); if (i > 0) add_lbox(u[i - 1].link, x, y, x + u[i].w, y + lh); x += u[i].w; continue; }
                    int xe = draw_text(u[i].f, x, base, u[i].s, u[i].e);
                    add_lbox(u[i].link, x - (i > 0 && u[i - 1].link == u[i].link ? u[i].space : 0), y, xe, y + lh);
                    if (u[i].link >= 0) { hline(x, xe, base + 2); if (i + 1 < nu && u[i + 1].link == u[i].link && !u[i + 1].marker) hline(xe, xe + u[i + 1].space, base + 2); }
                    x = xe;
                }
                if (type == B_QUOTE) for (int k = 0; k <= depth; ++k) vline(MARGIN + 18 * (k + 1) - 10, y, y + lh);   // a bar per level
                if (type == B_H1 && s >= e) hline(MARGIN, W - MARGIN, y + lh - 3);
            }
            (void)brk;
            y += lh;
            line_first = 0;
            first = 0;
        }
        b += 8 + len; at = 0;
    }
    ps->blk = b; ps->at = 0;
    return 0;
}

// ---- pages, footer, panel --------------------------------------------------------------------------
static struct pos* pages; static int npages, pcap;
static void paginate(const struct doc* d) {
    npages = 0;
    struct pos p = { 0, 0, 0, -1 };
    for (;;) {
        if (npages == pcap) { pcap = pcap ? pcap * 2 : 32; pages = xrealloc(pages, pcap * sizeof(*pages)); }
        pages[npages++] = p;
        if (!layout_page(d, &p, 0) || npages > 5000) break;
    }
}
static int text_fit(const struct face* f, int x, int base, const char* s, int maxw) {   // cut with "…"
    const char* e = s + strlen(s);
    if (text_w(f, s, e) <= maxw) return draw_text(f, x, base, s, e);
    int ew = text_w(f, "\xe2\x80\xa6", "\xe2\x80\xa6" + 3);
    while (e > s && text_w(f, s, e) + ew > maxw) { --e; while (e > s && ((unsigned char)*e & 0xc0) == 0x80) --e; }
    x = draw_text(f, x, base, s, e);
    return draw_text(f, x, base, "\xe2\x80\xa6", "\xe2\x80\xa6" + 3);
}
static void text_mid(const struct face* f, int cx, int base, const char* s, int maxw) {
    int w = text_w(f, s, s + strlen(s));
    text_fit(f, cx - (w < maxw ? w : maxw) / 2, base, s, maxw);
}
static int can_back, browse_home;   // the top bar's back button; closing goes to the start page
static void bdot(int x, int y, int ink) { if (ink) px(x, y); else unpx(x, y); }
static void top_bar(const char* title) {
    clear_area(0, 0, W, BAR); hline(0, W, BAR - 1);
    int cy = CLOSE_CY;
    if (can_back) { line(48, cy - 13, 35, cy, 3); line(35, cy, 48, cy + 13, 3); }
    round_box(84, cy - 24, 448, cy + 24, 24, 2);
    text_fit(&f_bold, 104, cy + 7, title, 324);
    close_draw(bdot, 0);   // ../common/closebtn.h: back to the start page (or the shell)
}
static int bar_page, bar_pages;
static void bottom_bar(const char* status) {
    clear_area(0, H - FOOT, W, H); hline(0, W, H - FOOT);
    int cy = H - FOOT / 2;
    if (bar_pages) {
        if (bar_page > 0) { line(52, cy - 13, 39, cy, 3); line(39, cy, 52, cy + 13, 3); }
        if (bar_page < bar_pages - 1) { line(W - 52, cy - 13, W - 39, cy, 3); line(W - 39, cy, W - 52, cy + 13, 3); }
        int bx = 132;   // bookmark: a ribbon
        line(bx - 10, cy - 14, bx + 10, cy - 14, 2); line(bx - 10, cy - 14, bx - 10, cy + 14, 2); line(bx + 10, cy - 14, bx + 10, cy + 14, 2);
        line(bx - 10, cy + 14, bx, cy + 5, 2); line(bx, cy + 5, bx + 10, cy + 14, 2);
        int ix = 408;   // pictures: a framed hill and sun, struck through when off
        line(ix - 16, cy - 12, ix + 16, cy - 12, 2); line(ix - 16, cy + 12, ix + 16, cy + 12, 2);
        line(ix - 16, cy - 12, ix - 16, cy + 12, 2); line(ix + 16, cy - 12, ix + 16, cy + 12, 2);
        line(ix - 12, cy + 9, ix - 3, cy - 2, 2); line(ix - 3, cy - 2, ix + 4, cy + 5, 2); line(ix + 4, cy + 5, ix + 7, cy + 2, 2); line(ix + 7, cy + 2, ix + 12, cy + 9, 2);
        for (int a = -2; a <= 2; ++a) for (int b2 = -2; b2 <= 2; ++b2) if (a * a + b2 * b2 <= 5) px(ix + 8 + a, cy - 6 + b2);
        if (!pictures_on) { line(ix - 20, cy + 17, ix + 20, cy - 17, 3); }
    }
    char t[48]; const char* m = status && *status ? status : NULL;
    if (!m && bar_pages) { snprintf(t, sizeof(t), "%d of %d", bar_page + 1, bar_pages); m = t; }
    if (m) text_mid(&f_small, W / 2, cy + 5, m, 200);
}
// The scroll bar: a dotted track down the right edge, a thumb for the page shown. Drag it (or tap
// it) to go to another page; while dragging only the thumb and the page number change.
#define SB_X (W - 8)
#define SB_Y0 TOP
#define SB_Y1 (H - FOOT - 10)
#define SB_ZONE (W - 36)        // touches from here right start on the bar
static int sb_thumb_h(int n) { int h = (SB_Y1 - SB_Y0) / (n > 0 ? n : 1); return h < 36 ? 36 : h; }
static void scroll_bar(int page, int n) {
    clear_area(SB_X - 5, SB_Y0, W, SB_Y1);
    if (n < 2) return;
    for (int y = SB_Y0; y < SB_Y1; y += 3) px(SB_X, y);
    int h = sb_thumb_h(n), y0 = SB_Y0 + (SB_Y1 - SB_Y0 - h) * page / (n - 1);
    for (int y = y0; y < y0 + h; ++y) for (int x = SB_X - 3; x <= SB_X + 3; ++x) if (in_round(x, y, SB_X - 3, y0, SB_X + 4, y0 + h, 3)) px(x, y);
}
static int sb_page(int y, int n) {   // the page a finger at y points to
    int h = sb_thumb_h(n), span = SB_Y1 - SB_Y0 - h;
    int p = span > 0 ? ((y - SB_Y0 - h / 2) * (n - 1) + span / 2) / span : 0;
    return p < 0 ? 0 : p >= n ? n - 1 : p;
}
static void draw_wrapped(const struct face* f, int x, int y, const char* s, int maxw, int maxlines) {   // by characters
    const char* e = s + strlen(s);
    for (int n = 0; s < e && n < maxlines; ++n, y += f->line) {
        const char* c = s; int w = 0;
        while (c < e) { const char* nx = c; next_cp(&nx, e); int gw = text_w(f, c, nx); if (w + gw > maxw && c > s) break; w += gw; c = nx; }
        draw_text(f, x, y, s, c); s = c;
    }
}
static void render(const struct doc* d, int page, const char* status) {
    memset(fb, 0, FBSZ); nlb = 0;
    struct pos p = pages[page];
    layout_page(d, &p, 1);
    top_bar(d->title[0] ? d->title : d->base);
    bar_page = page; bar_pages = npages;
    bottom_bar(status);
    scroll_bar(page, npages);
}

static int fd = -1;
static struct termios saved; static int raw;
static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }
static int put(const void* p, size_t n) {
    for (;;) { ssize_t r = write(fd, p, n); if (r == (ssize_t)n) return 0; if (r < 0 && errno == EINTR) continue; return -1; }
}
static void ctl(const char* s) { put(s, strlen(s)); }
static void flush_panel(void) {   // send the changed columns (gfxdemo's packets), then end the frame
    unsigned char pkt[MAXPKT];
    int x = 0;
    while (x < W) {
        if (!memcmp(fb[x], shown[x], NB)) { ++x; continue; }
        int lo = NB, hi = -1, x1 = x;
        while (x1 < W && memcmp(fb[x1], shown[x1], NB)) {
            int l = 0, h = NB - 1;
            while (fb[x1][l] == shown[x1][l]) ++l;
            while (fb[x1][h] == shown[x1][h]) --h;
            int nlo = l < lo ? l : lo, nhi = h > hi ? h : hi;
            if ((x1 - x + 1) * (nhi - nlo + 1) > MAXPKT - HDR) break;
            lo = nlo; hi = nhi; ++x1;
        }
        int nb = hi - lo + 1, nc = x1 - x;
        pkt[0] = 0x1b; pkt[1] = '_'; pkt[2] = 'p'; pkt[3] = 'x';
        pkt[4] = (unsigned char)x; pkt[5] = (unsigned char)(x >> 8); pkt[6] = (unsigned char)lo; pkt[7] = (unsigned char)nb;
        pkt[8] = (unsigned char)nc; pkt[9] = (unsigned char)(nc >> 8);
        for (int i = 0; i < nc; ++i) { memcpy(pkt + HDR + i * nb, fb[x + i] + lo, nb); memcpy(shown[x + i] + lo, fb[x + i] + lo, nb); }
        if (put(pkt, HDR + (size_t)nc * nb)) return;
        x = x1;
    }
    ctl("\033]pbsync\007");
}
static void message(const char* m) {   // a page with a few lines of text (loading, errors)
    memset(fb, 0, FBSZ); nlb = 0;
    top_bar("");
    bar_pages = 0; bottom_bar("");
    draw_wrapped(&f_body, MARGIN, TOP + 30, m, W - 2 * MARGIN, 8);
    flush_panel();
}

// ---- browse's keyboard: full screen has no other; it shows only while typing ------------------------
// The on-screen keyboard: ../common/kblayout.h, the same keys as the terminal's (core 0). Four rows of
// big keys; Shift is one-shot; Ctrl applies to the next key (Ctrl-C quits); Esc cancels; Tab and the
// 123 layer's arrows do nothing in a one-line field.
#define KH 82
#define KY (H - 4 * KH - 10)
enum { K_GO = '\r', K_DEL = 127 };
static int kb_layer, kb_ctrl;
static const char* kb_go_label = "Go";   // chat: Send
static void kb_rect(const KblKey* k, int* x0, int* y0, int* x1, int* y1) {
    *x0 = k->x * W / 480; *x1 = (k->x + k->w) * W / 480; *y0 = KY + k->row * KH; *y1 = *y0 + KH;
}
static void kb_reset(int layer) { kb_layer = layer; kb_ctrl = 0; }
// A tap at x, y: the character it types (Ctrl applied), K_GO, K_DEL, 27 (Esc), '\t', 0 for nothing,
// or -1 when only the keyboard changed (a layer or Ctrl: redraw it).
static int kb_tap(int x, int y) {
    for (int i = 0; i < KBL_NKEYS; ++i) {
        const KblKey* k = &kbl_keys[i]; int x0, y0, x1, y1; kb_rect(k, &x0, &y0, &x1, &y1);
        if (x < x0 || x >= x1 || y < y0 || y >= y1) continue;
        int nl = kbl_next_layer(kb_layer, k);
        if (nl >= 0) { kb_layer = nl; return -1; }
        int c;
        switch (k->kind) {
        case KBK_CTRL: kb_ctrl = !kb_ctrl; return -1;
        case KBK_ESC: return 27;
        case KBK_TAB: return '\t';
        case KBK_BKSP: return K_DEL;
        case KBK_ENTER: return K_GO;
        case KBK_SPACE: c = ' '; break;
        default: c = (unsigned char)kbl_char(kb_layer, k); if (c < ' ') return 0;   // an arrow
        }
        if (kb_layer == KBL_UPPER) kb_layer = KBL_ABC;
        if (kb_ctrl) { kb_ctrl = 0; c &= 0x1f; }
        return c;
    }
    return 0;
}
static void draw_keyboard(void) {
    clear_area(0, KY - 8, W, H); hline(0, W, KY - 8);
    for (int i = 0; i < KBL_NKEYS; ++i) {
        const KblKey* k = &kbl_keys[i]; int x0, y0, x1, y1; kb_rect(k, &x0, &y0, &x1, &y1);
        x0 += 3; y0 += 3; x1 -= 3; y1 -= 3;
        int cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        int dark = kbl_latched(kb_layer, kb_ctrl, k) || k->kind == KBK_ENTER;   // filled, drawn in white
        round_box(x0, y0, x1, y1, 10, dark ? KH : 2);
        ink_white = dark;
        char b[2]; const char* l = kbl_label(kb_layer, k, b);
        if (l) text_mid(strlen(l) > 1 ? &f_bold : &f_body, cx, cy + 8, l, x1 - x0 - 6);
        else if (k->kind == KBK_SHIFT) {   // an up arrow
            line(cx - 13, cy + 1, cx, cy - 13, 2); line(cx, cy - 13, cx + 13, cy + 1, 2);
            line(cx - 13, cy + 1, cx - 6, cy + 1, 2); line(cx + 6, cy + 1, cx + 13, cy + 1, 2);
            line(cx - 6, cy + 1, cx - 6, cy + 13, 2); line(cx + 6, cy + 1, cx + 6, cy + 13, 2); line(cx - 6, cy + 13, cx + 6, cy + 13, 2);
        } else if (k->kind == KBK_BKSP) {   // a tag with a cross
            line(cx - 18, cy, cx - 8, cy - 12, 2); line(cx - 18, cy, cx - 8, cy + 12, 2);
            line(cx - 8, cy - 12, cx + 17, cy - 12, 2); line(cx - 8, cy + 12, cx + 17, cy + 12, 2); line(cx + 17, cy - 12, cx + 17, cy + 12, 2);
            line(cx - 2, cy - 6, cx + 10, cy + 6, 2); line(cx - 2, cy + 6, cx + 10, cy - 6, 2);
        } else if (k->kind == KBK_ENTER) text_mid(&f_bold, cx, cy + 8, kb_go_label, x1 - x0 - 6);
        else {   // the 123 layer's arrows
            int a = kbl_char(kb_layer, k), dx = a == KBA_LEFT ? -1 : a == KBA_RIGHT ? 1 : 0, dy = a == KBA_UP ? -1 : a == KBA_DOWN ? 1 : 0;
            line(cx - 12 * dx, cy - 12 * dy, cx + 12 * dx, cy + 12 * dy, 3);
            line(cx + 12 * dx, cy + 12 * dy, cx + 12 * dx - 8 * dx + 8 * dy, cy + 12 * dy - 8 * dy + 8 * dx, 3);
            line(cx + 12 * dx, cy + 12 * dy, cx + 12 * dx - 8 * dx - 8 * dy, cy + 12 * dy - 8 * dy - 8 * dx, 3);
        }
        ink_white = 0;
    }
}
static void typing_bar(const char* typed) {   // the top bar while typing: the field, Cancel, the close button
    clear_area(0, 0, W, BAR); hline(0, W, BAR - 1);
    round_box(12, 12, 370, 60, 24, 2);
    int x = 32, maxw = 318;
    if (*typed) {
        const char* s = typed, * e = typed + strlen(typed);   // the end of what is typed, if it is long
        while (text_w(&f_body, s, e) > maxw - 6) { next_cp(&s, e); }
        x = draw_text(&f_body, x, 43, s, e);
    } else { dither = 1; draw_text(&f_body, x + 4, 43, "Search or type a URL", "Search or type a URL" + 20); dither = 0; }
    line(x + 1, 22, x + 1, 50, 2);   // the cursor
    text_mid(&f_bold, 421, 43, "Cancel", 96);
    close_draw(bdot, 0);   // always shown (the user): quits from the keyboard too
}

// ---- debugging outputs -------------------------------------------------------------------------------
static void print_text(const struct doc* d) {
    printf("title: %s\nbase: %s\nmain: %d  blocks: %zu bytes  links: %d%s\n", d->title, d->base, d->has_main, d->n, d->nl, d->truncated ? "  (truncated)" : "");
    static const char* tn[] = { "P", "H1", "H2", "H3", "LI", "PRE", "QUOTE", "HR", "DT", "IMG" };
    for (uint32_t b = 0; b < d->n; b += 8 + blk_len(d, b)) {
        if (!blk_visible(d, b)) continue;
        printf("[%s%d] ", tn[(unsigned char)d->b[b]], (unsigned char)d->b[b + 1]);
        const char* s = d->b + b + 8, * e = s + blk_len(d, b);
        if (d->b[b] == B_IMG) {
            int id = link_id(s), lk = link_id(s + 2) - 1;
            printf("picture %d (%dx%d): %s", id + 1, link_id(s + 4), link_id(s + 6), d->im + d->ioff[id]);
            if (lk >= 0) printf(" [%d]", lk + 1);
            printf("  \"%.*s\"\n", (int)(e - s - 9), s + 9);
            continue;
        }
        while (s < e) {
            if (*s == 1) { int st = s[1] & 15; s += 2; if (st & ST_LINK) s += 2; continue; }
            if (*s == 2) { printf("[%d]", link_id(s + 1) + 1); s += 3; continue; }
            putchar(*s++);
        }
        putchar('\n');
    }
}
static int dump_pgm(const struct doc* d, int page, const char* out) {
    if (page < 0 || page >= npages) { fprintf(stderr, "browse: no page %d (%d pages)\n", page + 1, npages); return 1; }
    render(d, page, NULL);
    const char* kb = getenv("BROWSE_KB");   // testing: the page with the keyboard up and this typed
    if (kb) { const char* l = getenv("BROWSE_KB_LAYER"); kb_reset(l ? atoi(l) : 0); kb_ctrl = getenv("BROWSE_KB_CTRL") != NULL; typing_bar(kb); draw_keyboard(); }
    FILE* f = fopen(out, "wb");
    if (!f) { perror(out); return 1; }
    fprintf(f, "P5\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) fputc(fb[x][y >> 3] >> (y & 7) & 1 ? 0 : 255, f);
    fclose(f);
    return 0;
}

static void normalize(const char* in, char* out, size_t osz) {   // "example.com" -> https://..., files -> file://
    struct stat st;
    if (strstr(in, "://")) snprintf(out, osz, "%s", in);
    else if (!stat(in, &st)) { char rp[1024]; if (realpath(in, rp)) snprintf(out, osz, "file://%s", rp); else snprintf(out, osz, "file://%s", in); }
    else snprintf(out, osz, "https://%s", in);
}

// ---- interactive -------------------------------------------------------------------------------------
#define HIST 32
static char hist[HIST][1024]; static int hpage[HIST], nhist;
static struct doc doc;
static char cur[1024];

// ---- fetching pictures ---------------------------------------------------------------------------
#define PIC_FILE "/tmp/browse-picture"
#define PIC_MAX (4L << 20)
static size_t pic_data(char* d, size_t sz, size_t n, void* u) { return fwrite(d, sz, n, (FILE*)u); }
static int fetch_pic(const char* url, const char* referer, char* err, size_t esz) {
    FILE* f = fopen(PIC_FILE, "wb");
    if (!f) { snprintf(err, esz, "no room in /tmp"); return -1; }
    CURL* c = curl_easy_init();
    if (!c) { fclose(f); snprintf(err, esz, "curl init failed"); return -1; }
    struct curl_slist* hd = curl_slist_append(NULL, "Accept: image/jpeg,image/png,image/gif;q=0.9,*/*;q=0.1");
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_HTTPHEADER, hd);
    curl_easy_setopt(c, CURLOPT_REFERER, referer);
    curl_easy_setopt(c, CURLOPT_USERAGENT, "browse/0.1 (PaperS3 e-paper) libcurl/" LIBCURL_VERSION);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_MAXREDIRS, 8L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)PIC_MAX);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, pic_data);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
    const char* ca = getenv("BROWSE_CA");
    if (!ca && !access("/usr/share/browse/roots.pem", R_OK)) ca = "/usr/share/browse/roots.pem";
    if (ca) curl_easy_setopt(c, CURLOPT_CAINFO, ca);
    if (getenv("BROWSE_INSECURE")) { curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L); curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L); }
    CURLcode r = curl_easy_perform(c);
    curl_easy_cleanup(c); curl_slist_free_all(hd);
    if (fclose(f) || r != CURLE_OK) { snprintf(err, esz, "%s", r != CURLE_OK ? curl_easy_strerror(r) : "write failed"); unlink(PIC_FILE); return -1; }
    return 0;
}
static void pic_keep_few(void) {   // drop the longest-loaded pictures past PICS_KEPT (their sizes stay)
    for (;;) {
        int n = 0, old = -1;
        for (int i = 0; i < npics; ++i) if (pics[i].st == PIC_SHOWN) { ++n; if (old < 0 || pics[i].order < pics[old].order) old = i; }
        if (n <= PICS_KEPT || old < 0) return;
        free(pics[old].bits); pics[old].bits = NULL; pics[old].st = PIC_FREED;
    }
}
static int find_page(struct pos p0) {   // the page that starts at or before p0
    int k = 0;
    for (int i = 0; i < npages; ++i) if (pages[i].blk < p0.blk || (pages[i].blk == p0.blk && pages[i].at <= p0.at)) k = i;
    return k;
}
static int dbg_pics;   // BROWSE_DEBUG: report each picture on stderr
// Draw the page; fetch the pictures it shows that are not here yet, then lay out and draw it again.
// Pages before it do not change, so it keeps its number. Returns the page.
static int show_page(int page, const char* status) {
    for (int round = 0; round < 4; ++round) {
        nwant = 0;
        render(&doc, page, status);
        if (!nwant) break;
        if (round == 0 && fd >= 0) flush_panel();   // the text first, with frames where pictures go
        struct pos p0 = pages[page];
        for (int i = 0; i < nwant; ++i) {
            int id = want[i];
            if (pics[id].st == PIC_SHOWN || pics[id].st == PIC_FAILED) continue;
            char url[2048], err[120] = "", msg[64];
            snprintf(msg, sizeof(msg), "Loading picture %d of %d", i + 1, nwant);
            bottom_bar(msg); if (fd >= 0) flush_panel();
            resolve(doc.base, doc.im + doc.ioff[id], url, sizeof(url));
            struct picture pc = { 0, 0, NULL };
            int ok = !fetch_pic(url, doc.base, err, sizeof(err)) && !pic_decode(PIC_FILE, want_avail[i], H - FOOT - TOP - 10, want_aw[i], &pc, err, sizeof(err));
            unlink(PIC_FILE);
            if (dbg_pics) fprintf(stderr, "browse: picture %d %s: %s %dx%d\n", id + 1, url, ok ? "ok" : err, pc.w, pc.h);
            if (ok) { pics[id].st = PIC_SHOWN; pics[id].w = pc.w; pics[id].h = pc.h; pics[id].bits = pc.bits; pics[id].order = ++pic_order; }
            else pics[id].st = PIC_FAILED;
        }
        pic_keep_few();
        paginate(&doc);
        page = find_page(p0);
    }
    if (fd >= 0) flush_panel();
    return page;
}

static void go(const char* url, int page) {
    char msg[1100], err[200], final[1024];
    can_back = nhist > 1 || browse_home;
    snprintf(msg, sizeof(msg), "Loading %s", url);
    message(msg);
    if (load(&doc, url, final, sizeof(final), err, sizeof(err)) < 0) {
        snprintf(msg, sizeof(msg), "Failed: %s", err);
        message(msg);
        snprintf(cur, sizeof(cur), "%s", url);
        npages = 0;
        return;
    }
    snprintf(cur, sizeof(cur), "%s", final);
    pics_reset(doc.ni);
    paginate(&doc);
    if (page >= npages) page = npages - 1;
    hpage[nhist ? nhist - 1 : 0] = page;
    show_page(page, err[0] ? err : NULL);
}

#include "chat.h"   // IRC (chat_main), sharing the drawing, keyboard and panel code above
#include "home.h"   // the home screen (home_main), the same way
const struct face* const browse_faces[5] = { &f_body, &f_bold, &f_small, &f_h1, &f_italic };   // for web.c
int web_main(void);
int main(int argc, char** argv) {
    const char* me = strrchr(argv[0], '/');
    me = me ? me + 1 : argv[0];
    if (!strcmp(me, "web") || (argc > 1 && !strcmp(argv[1], "--home"))) return web_main();   // the start page (web.c)
    if (!strcmp(me, "chat") || (argc > 1 && !strcmp(argv[1], "--chat"))) return chat_main();   // IRC (chat.h)
    if (!strcmp(me, "home") || (argc > 1 && !strcmp(argv[1], "--homescreen"))) return home_main();   // home screen (home.h)
    curl_global_init(CURL_GLOBAL_DEFAULT);
    char url[1024], final[1024], err[200];
    if (argc > 2 && !strcmp(argv[1], "--text")) {
        normalize(argv[2], url, sizeof(url));
        if (load(&doc, url, final, sizeof(final), err, sizeof(err)) < 0) { fprintf(stderr, "browse: %s\n", err); return 1; }
        if (err[0]) fprintf(stderr, "browse: %s\n", err);
        print_text(&doc);
        for (int i = 0; i < doc.nl; ++i) { char a[2048]; resolve(doc.base, doc.lk + doc.loff[i], a, sizeof(a)); unwrap(a, sizeof(a)); printf("  %d: %s\n", i + 1, a); }
        return 0;
    }
    fb = calloc(W, NB); shown = calloc(W, NB);
    if (!fb || !shown) { fprintf(stderr, "browse: no memory for the screen\n"); return 1; }
    browse_home = getenv("BROWSE_HOME") != NULL;
    if (argc > 4 && !strcmp(argv[1], "--dump")) {
        normalize(argv[3], url, sizeof(url));
        if (load(&doc, url, final, sizeof(final), err, sizeof(err)) < 0) { fprintf(stderr, "browse: %s\n", err); return 1; }
        pics_reset(doc.ni);
        if (getenv("BROWSE_NOPICS")) pictures_on = 0;
        dbg_pics = getenv("BROWSE_DEBUG") != NULL;
        paginate(&doc);
        int pg = atoi(argv[2]) - 1;
        for (int k = 0; k <= pg && k < npages; ++k) k = show_page(k, NULL);   // read up to it, as on the panel
        fprintf(stderr, "browse: %d pages\n", npages);
        return dump_pgm(&doc, pg, argv[4]);
    }
    if (argc < 2 && !getenv("BROWSE_HOME")) execlp("web", "web", (char*)NULL);   // the start page (if there is none, NPR)
    int prompt = argc > 1 && !strcmp(argv[1], "--go"), home = browse_home;
    const char* epd = getenv("BROWSE_EPD");   // testing on a host: the panel stream to a file
    fd = epd ? open(epd, O_WRONLY | O_CREAT | O_TRUNC, 0644) : open("/dev/epd", O_WRONLY);
    if (fd < 0) { perror(epd ? epd : "browse: /dev/epd"); return 1; }
    if (isatty(STDIN_FILENO) && !tcgetattr(STDIN_FILENO, &saved)) {
        struct termios t = saved; t.c_lflag &= ~(ICANON | ECHO | ISIG); t.c_iflag &= ~(ICRNL | IXON); t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
        raw = !tcsetattr(STDIN_FILENO, TCSANOW, &t);
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGHUP, on_sig);
    ctl("\033]pbgfx=3\007");   // full screen, white
    ctl("\033]pbtouch=1\007");
    int page = 0, turns = 0;
    char num[8] = ""; int nn = 0;
    char typed[512] = ""; int typing = 0, tl = 0;
    int tdown = 0, tsx = 0, tsy = 0, tlx = 0, tly = 0;   // the finger: where it went down, where it is
    int sb_drag = 0, sb_to = 0;   // dragging the scroll bar, to that page
#define SHOW_TYPING() do { typed[tl] = 0; if (npages) render(&doc, page, NULL); else { memset(fb, 0, FBSZ); nlb = 0; bar_pages = 0; bottom_bar(""); } \
        typing_bar(typed); draw_keyboard(); flush_panel(); } while (0)
    if (prompt) {   // nothing loaded yet: the keyboard on a blank page; Cancel goes back
        nhist = 0; typing = 1; kb_reset(KBL_ABC);
        SHOW_TYPING();
    } else {
        normalize(argc > 1 ? argv[1] : "text.npr.org", url, sizeof(url));
        snprintf(hist[0], sizeof(hist[0]), "%s", url); nhist = 1;
        go(url, 0);
    }
    while (!stop) {
        unsigned char c;
        ssize_t r = read(STDIN_FILENO, &c, 1);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; break; }
        int follow = -1, tapx = -1, tapy = -1;
        if (c == 27) {   // touch (ESC G T n xy..), an arrow key (ESC [ X) or Esc on its own
            struct pollfd pf = { STDIN_FILENO, POLLIN, 0 };
            unsigned char b1 = 0;
            if (poll(&pf, 1, 60) == 1 && read(STDIN_FILENO, &b1, 1) != 1) break;
            if (b1 == 'G') {
                unsigned char h[2], xy[8];
                if (read(STDIN_FILENO, h, 2) != 2) break;
                int n = h[1] - '0';
                if (h[0] != 'T' || n < 0 || n > 2) continue;
                for (int got = 0; got < 4 * n;) { ssize_t k = read(STDIN_FILENO, xy + got, (size_t)(4 * n - got)); if (k <= 0) { stop = 1; break; } got += (int)k; }
                if (stop) break;
                if (n) {
                    int x = (xy[0] - '0') << 6 | (xy[1] - '0'), y = (xy[2] - '0') << 6 | (xy[3] - '0');
                    if (!tdown) { tdown = 1; tsx = x; tsy = y; sb_drag = !typing && npages > 1 && x >= SB_ZONE && y >= SB_Y0 - 10 && y < SB_Y1 + 10; sb_to = page; }
                    tlx = x; tly = y;
                    if (sb_drag) {   // follow the finger: thumb and page number only
                        int to = sb_page(y, npages);
                        if (to != sb_to) {
                            sb_to = to; scroll_bar(to, npages);
                            char m[40]; snprintf(m, sizeof(m), "Page %d of %d", to + 1, npages);
                            bottom_bar(m); flush_panel();
                        }
                    }
                    continue;
                }
                if (!tdown) continue;
                tdown = 0;
                if (sb_drag && abs(tly - tsy) < 12 && tsx < W - 18 && sb_to == page) sb_drag = 0;   // a tap beside the bar: a tap
                if (sb_drag) {   // let go: that page
                    sb_drag = 0;
                    int to = sb_page(tly, npages);
                    if (to == page) { render(&doc, page, NULL); flush_panel(); continue; }
                    page = show_page(to, NULL);
                    continue;
                }
                int dx = tlx - tsx, dy = tly - tsy;
                if (!typing && (abs(dx) > 40 || abs(dy) > 40))   // a swipe turns the page, as scrolling would:
                    c = abs(dy) >= abs(dx) ? (dy < 0 ? 'n' : 'p') : (dx < 0 ? 'n' : 'p');   // up or left: on; down or right: back
                else if (abs(dx) > 25 || abs(dy) > 25) continue;   // a finger that moved is not a tap
                else { tapx = tsx; tapy = tsy; c = 0; }
            } else if (b1 == '[') {
                unsigned char b2;
                if (read(STDIN_FILENO, &b2, 1) != 1) break;
                if (typing) continue;
                c = b2 == 'B' || b2 == 'C' ? 'n' : b2 == 'A' || b2 == 'D' ? 'p' : 0;
                if (!c) continue;
            } else if (b1) continue;
        }
        if (tapx >= 0) {   // a tap: what is under it
            if (typing) {
                if (close_hit(tapx, tapy)) c = 3;   // the close button: quit, as q does
                else if (tapy < BAR) c = tapx >= 374 ? 27 : 0;
                else if (tapy >= KY - 8) {
                    int k = kb_tap(tapx, tapy);
                    if (k < 0) { draw_keyboard(); flush_panel(); continue; }
                    if (k == '\t') k = 0;
                    c = (unsigned char)k;
                } else c = 0;
                if (!c) continue;
            } else {
                if (close_hit(tapx, tapy)) c = 'q';
                else if (tapy < BAR) c = tapx < 82 ? 'h' : 'g';
                else if (tapy >= H - FOOT) c = tapx < 90 ? 'p' : tapx < 180 ? 'a' : tapx < 360 ? 0 : tapx < 450 ? 'i' : 'n';
                else if ((follow = link_at(tapx, tapy)) < 0) c = tapx < W / 3 ? 'p' : 'n';
                if (!c && follow < 0) continue;
            }
        }
        int newpage = page, redraw = 0;
        if (c == 3) break;
        if (typing) {
            if (c == '\r' || c == '\n') { typing = 0; typed[tl] = 0; if (tl) { if (strchr(typed, ' ') || (!strchr(typed, '.') && !strstr(typed, "://"))) search_url(typed, url, sizeof(url)); else normalize(typed, url, sizeof(url)); if (nhist) hpage[nhist - 1] = page; if (nhist < HIST) nhist++; else memmove(hist, hist + 1, sizeof(hist[0]) * (HIST - 1)); snprintf(hist[nhist - 1], sizeof(hist[0]), "%s", url); go(url, 0); page = 0; continue; } else if (!nhist) break; else redraw = 1; }
            else if (c == 27) { typing = 0; if (!nhist) break; if (!npages) { message(cur); continue; } redraw = 1; }
            else if (c == 127 || c == 8) { if (tl) { --tl; while (tl && ((unsigned char)typed[tl] & 0xc0) == 0x80) --tl; } }
            else if (c >= ' ' && tl < (int)sizeof(typed) - 1) typed[tl++] = (char)c;
            if (typing) { SHOW_TYPING(); continue; }
        } else if (follow >= 0 || ((c == '\r' || c == '\n') && nn)) {
            int id = follow >= 0 ? follow : atoi(num) - 1; nn = 0; num[0] = 0;
            if (id >= 0 && id < doc.nl) {
                resolve(doc.base, doc.lk + doc.loff[id], url, sizeof(url));
                unwrap(url, sizeof(url));
                hpage[nhist - 1] = page;
                if (nhist < HIST) nhist++; else memmove(hist, hist + 1, sizeof(hist[0]) * (HIST - 1));
                snprintf(hist[nhist - 1], sizeof(hist[0]), "%s", url);
                go(url, 0); page = 0; continue;
            }
            redraw = 1;
        } else if (c >= '0' && c <= '9') {
            if (nn < 6) num[nn++] = (char)c;
            num[nn] = 0;
            char s[64]; snprintf(s, sizeof(s), "Link %s_  (Enter)", num);
            if (npages) { render(&doc, page, s); flush_panel(); }
            continue;
        } else if (c == 27) { if (nn) { nn = 0; num[0] = 0; redraw = 1; } }
        else if (c == ' ' || c == 'n' || c == 'j') newpage++;
        else if (c == 'b' || c == 'p' || c == 'k') newpage--;
        else if (c == 'g' || c == '/') { typing = 1; tl = 0; kb_reset(KBL_ABC); SHOW_TYPING(); continue; }
        else if (c == 'h' || c == 127 || c == 8) {
            if (nn) { nn = 0; num[0] = 0; redraw = 1; }
            else if (nhist > 1) { nhist--; go(hist[nhist - 1], hpage[nhist - 1]); page = npages ? hpage[nhist - 1] : 0; if (page >= npages) page = npages - 1; continue; }
            else if (home) break;   // back past the first page: the start page
        }
        else if (c == 'a' && cur[0]) {
            int r2 = bm_add(cur, doc.title[0] ? doc.title : cur);
            const char* s = r2 < 0 ? "Could not save the bookmark" : r2 ? "Already bookmarked" : "Bookmarked";
            if (npages) { render(&doc, page, s); flush_panel(); }
            continue;
        }
        else if (c == 'r') { go(cur, page); if (page >= npages) page = npages ? npages - 1 : 0; continue; }
        else if (c == 'c') { ctl("\033]pbclear\007"); redraw = 1; }
        else if (c == 'i' && npages) {   // pictures off / on
            pictures_on = !pictures_on;
            struct pos p0 = pages[page];
            paginate(&doc); page = find_page(p0);
            page = show_page(page, pictures_on ? "Pictures on" : "Pictures off");
            continue;
        }
        else if (c == 'q') break;
        if (!npages) continue;
        if (newpage < 0) newpage = 0;
        if (newpage >= npages) newpage = npages - 1;
        if (newpage != page || redraw) {
            page = newpage;
            if (++turns % 8 == 0) ctl("\033]pbclear\007");   // every few turns, a clean refresh against ghosting
            page = show_page(page, NULL);
        }
    }
    ctl("\033]pbtouch=0\007");
    if (getenv("BROWSE_DUMP")) {   // testing: the last screen as a PGM
        FILE* f = fopen(getenv("BROWSE_DUMP"), "wb");
        if (f) { fprintf(f, "P5\n%d %d\n255\n", W, H); for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) fputc(fb[x][y >> 3] >> (y & 7) & 1 ? 0 : 255, f); fclose(f); }
    }
    ctl("\033]pbgfx=0\007");
    if (raw) tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    curl_global_cleanup();
    return 0;
}
