// bookmarks.h - the bookmarks of browse and its start page (web), shared by both.
// A plain text file, one bookmark per line: the address, a space, then the name. Lines starting with #
// are notes. It lives on the microSD card (CARD/bookmarks.txt, so it can be edited on a computer) when
// a card is mounted on /mnt, else in ~/.bookmarks. WEB_BOOKMARKS=FILE uses FILE (testing). With no
// file yet, the built-in list below is used; the first bookmark added writes it out with the new one.
#ifndef PB_BOOKMARKS_H
#define PB_BOOKMARKS_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BM_MAX 64
struct bookmark { char url[300]; char name[48]; };

static const char* const bm_defaults[][2] = {
    { "text.npr.org", "NPR" },
    { "en.m.wikipedia.org", "Wikipedia" },
    { "redlib.utilibre.org", "Reddit" },
    { "news.ycombinator.com", "Hacker News" },
    { "lwn.net", "LWN" },
    { "lite.cnn.com", "CNN Lite" },
    { "www.gutenberg.org/ebooks/search/?sort_order=downloads", "Gutenberg" },
};

static int bm_card_mounted(void) {
    FILE* f = fopen("/proc/mounts", "r");
    char line[256]; int on = 0;
    if (!f) return 0;
    while (!on && fgets(line, sizeof(line), f)) { char* s = strchr(line, ' '); if (s && !strncmp(s + 1, "/mnt ", 5)) on = 1; }
    fclose(f);
    return on;
}
static const char* bm_path(void) {
    static char p[300];
    const char* e = getenv("WEB_BOOKMARKS");
    if (e) return e;
    if (bm_card_mounted()) return "/mnt/bookmarks.txt";
    snprintf(p, sizeof(p), "%s/.bookmarks", getenv("HOME") ? getenv("HOME") : "/root");
    return p;
}
static int bm_load(struct bookmark* b) {   // returns how many
    FILE* f = fopen(bm_path(), "r");
    int n = 0;
    if (!f) {
        for (unsigned i = 0; i < sizeof(bm_defaults) / sizeof(bm_defaults[0]) && n < BM_MAX; ++i, ++n) {
            snprintf(b[n].url, sizeof(b[n].url), "%s", bm_defaults[i][0]);
            snprintf(b[n].name, sizeof(b[n].name), "%s", bm_defaults[i][1]);
        }
        return n;
    }
    char line[512];
    while (n < BM_MAX && fgets(line, sizeof(line), f)) {
        char* s = line;
        while (*s == ' ' || *s == '\t') ++s;
        if (*s == '#' || *s == '\r' || *s == '\n' || !*s) continue;
        char* e = s;
        while (*e && *e != ' ' && *e != '\t' && *e != '\r' && *e != '\n') ++e;
        char* name = e;
        while (*name == ' ' || *name == '\t') ++name;
        size_t nl = strcspn(name, "\r\n");
        name[nl] = 0;
        *e = 0;
        snprintf(b[n].url, sizeof(b[n].url), "%s", s);
        snprintf(b[n].name, sizeof(b[n].name), "%s", nl ? name : s);
        ++n;
    }
    fclose(f);
    return n;
}
// Add a bookmark (the name: one line, at most 47 bytes). 0, 1 = already there, -1 = could not write.
__attribute__((unused)) static int bm_add(const char* url, const char* name) {
    static struct bookmark b[BM_MAX];
    int n = bm_load(b);
    for (int i = 0; i < n; ++i) if (!strcmp(b[i].url, url)) return 1;
    FILE* had = fopen(bm_path(), "r");
    if (had) fclose(had);
    FILE* f = fopen(bm_path(), "a");
    if (!f) return -1;
    if (!had) {   // first one: write the built-in list out too, so the file holds them all
        fprintf(f, "# Bookmarks for browse: the address, a space, then the name. One per line.\n");
        for (int i = 0; i < n; ++i) fprintf(f, "%s %s\n", b[i].url, b[i].name);
    }
    char nm[48]; int k = 0;
    for (const char* s = name && *name ? name : url; *s && k < (int)sizeof(nm) - 1; ++s) nm[k++] = *s == '\n' || *s == '\r' || *s == '\t' ? ' ' : *s;
    nm[k] = 0;
    fprintf(f, "%s %s\n", url, nm);
    return fclose(f) ? -1 : 0;
}
#endif
