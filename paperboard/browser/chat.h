// chat - IRC on Libera.Chat, full screen on the PaperS3 panel. Part of browse (included by browse.c,
// like picture.h): /usr/bin/chat is a link to browse, which runs chat_main() when started as chat, so
// the client shares browse's fonts, drawing, keyboard and panel code.
//
// One connection (TLS through libcurl: CONNECT_ONLY, then curl_easy_send/recv), several windows: the
// server's messages, each channel joined, each private conversation. The screen: a top bar (the window's
// name; tap it for the list of windows, the close button quits), the window's messages (newest at the
// bottom; swipe down for older, up for newer), and a field at the bottom: tap it to type, Send (the
// keyboard's last key) sends, a tap on the messages puts the keyboard away. Lines starting with / are
// commands: /join #channel, /part, /msg nick text, /me text, /nick name, /quote RAW LINE, /quit.
// Joins and quits of others are not shown (a busy channel would be nothing else).
//
// Settings: ~/.chat, lines "nick NAME" and "join #channel" (the channels are saved as they are joined
// and left). Without a nick: papers3_ and four digits.
// Env (testing): CHAT_SERVER=host:port (irc.libera.chat:6697), CHAT_PLAIN=1 (no TLS), CHAT_NICK,
// CHAT_EPD=FILE (the panel stream to a file), CHAT_DUMP=FILE (the last screen as a PGM),
// CHAT_SECONDS=N (quit after N seconds).

#include <stdarg.h>
#define CH_WIN 8             // windows: 0 is the server
#define CH_LINES 80          // kept a window (at most ~275 KB in all; ~100 bytes a line is usual)
#define CH_LINE 400
#define IN_H 64              // the field at the bottom
struct ch_line { char who[32]; char kind; char text[]; };   // kind: 'm' message, 'a' /me, 'n' notice/info
struct ch_win { char name[64]; struct ch_line* l[CH_LINES]; int n, first, unread, back; };
static struct ch_win* chw[CH_WIN];
static int ch_nw, ch_cur, ch_list;   // ch_list: showing the list of windows
static char ch_nick[32], ch_server[128] = "irc.libera.chat:6697";
static CURL* ch_c;
static curl_socket_t ch_sock = CURL_SOCKET_BAD;
static int ch_up, ch_registered;
static char ch_in[4096]; static size_t ch_inlen;
static char ch_typed[400]; static int ch_tl, ch_typing;
static int ch_dirty;   // 1: redraw soon (incoming), 2: redraw now (the user did something)

static int ch_find(const char* name) {
    for (int i = 0; i < ch_nw; ++i) if (!strcasecmp(chw[i]->name, name)) return i;
    return -1;
}
static int ch_open(const char* name) {
    int i = ch_find(name);
    if (i >= 0) return i;
    if (ch_nw >= CH_WIN) return 0;   // full: the server window
    struct ch_win* w = calloc(1, sizeof(*w));
    if (!w) return 0;
    snprintf(w->name, sizeof(w->name), "%s", name);
    chw[ch_nw] = w;
    return ch_nw++;
}
static void ch_close(int i) {
    if (i <= 0 || i >= ch_nw) return;
    struct ch_win* w = chw[i];
    for (int k = 0; k < w->n; ++k) free(w->l[(w->first + k) % CH_LINES]);
    free(w);
    memmove(chw + i, chw + i + 1, sizeof(chw[0]) * (size_t)(ch_nw - i - 1));
    --ch_nw;
    if (ch_cur >= i) ch_cur = ch_cur > 0 ? ch_cur - 1 : 0;
}
static void ch_add(int wi, char kind, const char* who, const char* text) {
    struct ch_win* w = chw[wi];
    size_t n = strlen(text); if (n > CH_LINE) n = CH_LINE;
    struct ch_line* l = malloc(sizeof(*l) + n + 1);
    if (!l) return;
    l->kind = kind; snprintf(l->who, sizeof(l->who), "%s", who ? who : "");
    // IRC formatting (bold, colours, italics, ...) is dropped
    char* o = l->text;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c == 3) { int d = 0; while (d < 2 && i + 1 < n && isdigit((unsigned char)text[i + 1])) { ++i; ++d; }
                      if (d && i + 2 < n && text[i + 1] == ',' && isdigit((unsigned char)text[i + 2])) { i += 2; if (i + 1 < n && isdigit((unsigned char)text[i + 1])) ++i; } continue; }
        if (c < 32) continue;
        *o++ = (char)c;
    }
    *o = 0;
    if (w->n == CH_LINES) { free(w->l[w->first]); w->first = (w->first + 1) % CH_LINES; --w->n; }
    w->l[(w->first + w->n) % CH_LINES] = l; ++w->n;
    if (w->back) ++w->back;   // reading older messages: they stay where they are
    if (wi != ch_cur || ch_list) { if (kind != 'n' || wi) ++w->unread; }
    if (!ch_dirty) ch_dirty = 1;
}
static void ch_info(int wi, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
static void ch_info(int wi, const char* fmt, ...) {
    char s[CH_LINE]; va_list a; va_start(a, fmt); vsnprintf(s, sizeof(s), fmt, a); va_end(a);
    ch_add(wi, 'n', "", s);
}

// ---- settings ---------------------------------------------------------------------------------------
static void ch_conf_path(char* p, size_t n) { const char* h = getenv("HOME"); snprintf(p, n, "%s/.chat", h ? h : "/home/root"); }
static char ch_joins[8][64]; static int ch_njoins;
static void ch_conf_load(void) {
    char p[300]; ch_conf_path(p, sizeof(p));
    FILE* f = fopen(p, "r");
    if (!f) return;
    char l[200];
    while (fgets(l, sizeof(l), f)) {
        l[strcspn(l, "\r\n")] = 0;
        if (!strncmp(l, "nick ", 5) && l[5]) snprintf(ch_nick, sizeof(ch_nick), "%s", l + 5);
        else if (!strncmp(l, "join ", 5) && l[5] == '#' && ch_njoins < 8) snprintf(ch_joins[ch_njoins++], sizeof(ch_joins[0]), "%s", l + 5);
    }
    fclose(f);
}
static void ch_conf_save(void) {   // the nick and the channels open now
    char p[300], t[310]; ch_conf_path(p, sizeof(p)); snprintf(t, sizeof(t), "%s.new", p);
    FILE* f = fopen(t, "w");
    if (!f) return;
    fprintf(f, "nick %s\n", ch_nick);
    for (int i = 1; i < ch_nw; ++i) if (chw[i]->name[0] == '#') fprintf(f, "join %s\n", chw[i]->name);
    if (fclose(f) == 0) rename(t, p);
}

// ---- the connection --------------------------------------------------------------------------------
static void ch_send(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
static void ch_send(const char* fmt, ...) {
    if (!ch_up) return;
    char s[600]; va_list a; va_start(a, fmt); int n = vsnprintf(s, sizeof(s) - 2, fmt, a); va_end(a);
    if (n < 0) return;
    if (n > (int)sizeof(s) - 3) n = (int)sizeof(s) - 3;
    s[n++] = '\r'; s[n++] = '\n';
    size_t off = 0;
    for (int tries = 0; off < (size_t)n && tries < 200; ++tries) {
        size_t k = 0;
        CURLcode r = curl_easy_send(ch_c, s + off, (size_t)n - off, &k);
        if (r == CURLE_OK) off += k;
        else if (r == CURLE_AGAIN) { struct pollfd pf = { ch_sock, POLLOUT, 0 }; poll(&pf, 1, 100); }
        else { ch_up = 0; return; }
    }
}
static void ch_disconnect(void) {
    if (ch_c) curl_easy_cleanup(ch_c);
    ch_c = NULL; ch_sock = CURL_SOCKET_BAD; ch_up = ch_registered = 0; ch_inlen = 0;
}
static void ch_status_screen(const char* m);
static int ch_connect(void) {
    ch_disconnect();
    char url[200];
    snprintf(url, sizeof(url), "%s://%s", getenv("CHAT_PLAIN") ? "http" : "https", ch_server);
    ch_info(0, "Connecting to %s...", ch_server);
    ch_status_screen("Connecting...");
    ch_c = curl_easy_init();
    if (!ch_c) return -1;
    curl_easy_setopt(ch_c, CURLOPT_URL, url);
    curl_easy_setopt(ch_c, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(ch_c, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(ch_c, CURLOPT_NOSIGNAL, 1L);
    const char* ca = getenv("BROWSE_CA");
    if (!ca && !access("/usr/share/browse/roots.pem", R_OK)) ca = "/usr/share/browse/roots.pem";
    if (ca) curl_easy_setopt(ch_c, CURLOPT_CAINFO, ca);
    CURLcode r = curl_easy_perform(ch_c);
    if (r != CURLE_OK) { ch_info(0, "Could not connect: %s", curl_easy_strerror(r)); ch_disconnect(); return -1; }
    curl_easy_getinfo(ch_c, CURLINFO_ACTIVESOCKET, &ch_sock);
    ch_up = 1;
    ch_send("NICK %s", ch_nick);
    ch_send("USER papers3 0 * :PaperS3 e-ink");
    return 0;
}
static const char* ch_word(char** s) {   // the next space-separated word of *s
    char* p = *s; while (*p == ' ') ++p;
    char* w = p; while (*p && *p != ' ') ++p;
    if (*p) *p++ = 0;
    *s = p; return w;
}
static void ch_line_in(char* l) {   // one line from the server
    char nick[64] = "", * p = l;
    if (*p == '@') { ch_word(&p); }   // message tags
    if (*p == ':') { const char* src = ch_word(&p) + 1; snprintf(nick, sizeof(nick), "%.*s", (int)strcspn(src, "!"), src); }
    const char* cmd = ch_word(&p);
    char* args[16]; int na = 0;
    while (*p && na < 16) {
        while (*p == ' ') ++p;
        if (*p == ':') { args[na++] = p + 1; break; }
        if (*p) args[na++] = (char*)ch_word(&p);
    }
    const char* last = na ? args[na - 1] : "";
    if (!strcmp(cmd, "PING")) { ch_send("PONG :%s", last); return; }
    if (!strcmp(cmd, "PRIVMSG") || !strcmp(cmd, "NOTICE")) {
        if (na < 2) return;
        const char* to = args[0]; int notice = cmd[0] == 'N';
        int wi;
        if (to[0] == '#' || to[0] == '&') wi = ch_open(to);
        else if (notice || !nick[0] || strchr(nick, '.')) wi = ch_find(nick) >= 0 ? ch_find(nick) : 0;   // services, the server
        else wi = ch_open(nick);   // a private message
        const char* t = args[1];
        if (t[0] == 1) {   // CTCP: ACTION is /me; VERSION and the like get a short answer
            if (!strncmp(t + 1, "ACTION ", 7)) { char m[CH_LINE]; snprintf(m, sizeof(m), "%.*s", (int)strcspn(t + 8, "\001"), t + 8); ch_add(wi, 'a', nick, m); }
            else if (!notice && !strncmp(t + 1, "VERSION", 7)) ch_send("NOTICE %s :\001VERSION chat on a PaperS3 (e-ink)\001", nick);
            return;
        }
        ch_add(wi, notice ? 'n' : 'm', nick, t);
        return;
    }
    if (!strcmp(cmd, "JOIN")) {
        if (na && !strcasecmp(nick, ch_nick)) { int wi = ch_open(args[0]); ch_cur = wi; ch_list = 0; ch_info(wi, "You joined %s", args[0]); ch_conf_save(); ch_dirty = 2; }
        return;
    }
    if (!strcmp(cmd, "PART") || !strcmp(cmd, "KICK")) {
        int self = cmd[0] == 'P' ? !strcasecmp(nick, ch_nick) : na > 1 && !strcasecmp(args[1], ch_nick);
        if (self && na) { int wi = ch_find(args[0]); if (wi > 0) { ch_close(wi); ch_conf_save(); ch_dirty = 2; } if (cmd[0] == 'K') ch_info(0, "Kicked from %s by %s", args[0], nick); }
        return;
    }
    if (!strcmp(cmd, "NICK")) {
        if (na && !strcasecmp(nick, ch_nick)) { snprintf(ch_nick, sizeof(ch_nick), "%s", args[0]); ch_info(ch_cur, "You are now %s", ch_nick); ch_conf_save(); }
        return;
    }
    if (!strcmp(cmd, "QUIT") || !strcmp(cmd, "MODE") || !strcmp(cmd, "CAP")) return;
    if (!strcmp(cmd, "ERROR")) { ch_info(0, "Server: %s", last); return; }
    if (isdigit((unsigned char)cmd[0])) {
        int num = atoi(cmd);
        if (num == 1) { ch_registered = 1; ch_info(0, "Connected as %s", na ? args[0] : ch_nick); if (na) snprintf(ch_nick, sizeof(ch_nick), "%s", args[0]);
                        for (int i = 1; i < ch_nw; ++i) if (chw[i]->name[0] == '#') ch_send("JOIN %s", chw[i]->name);   // after a drop
                        for (int i = 0; i < ch_njoins; ++i) if (ch_find(ch_joins[i]) < 0) ch_send("JOIN %s", ch_joins[i]);
                        if (!ch_njoins && ch_nw < 2) { ch_info(0, "Tap the bar above for channels, or type /join #channel"); }
                        ch_dirty = 2; return; }
        if (num == 433 && !ch_registered) {   // the nick is taken: another
            size_t n = strlen(ch_nick);
            if (n < sizeof(ch_nick) - 1) { ch_nick[n] = '_'; ch_nick[n + 1] = 0; }
            ch_send("NICK %s", ch_nick); return;
        }
        if (num == 332 && na >= 3) { ch_info(ch_open(args[1]), "Topic: %s", args[2]); return; }
        if (num == 353 || num == 366 || num == 333 || num == 329 || (num >= 2 && num <= 5) || num == 251 || num == 252 || num == 253 || num == 254 || num == 255 || num == 265 || num == 266 || num == 250 || num == 375 || num == 376) return;
        if (num >= 400) { ch_info(ch_cur, "%s", last); ch_dirty = 2; return; }
        ch_info(0, "%s", last);   // the message of the day and the rest
        return;
    }
}
static void ch_read(void) {   // whatever the server sent; split into lines
    for (;;) {
        if (ch_inlen >= sizeof(ch_in) - 1) ch_inlen = 0;   // a line too long: dropped
        size_t k = 0;
        CURLcode r = curl_easy_recv(ch_c, ch_in + ch_inlen, sizeof(ch_in) - 1 - ch_inlen, &k);
        if (r == CURLE_AGAIN) return;
        if (r != CURLE_OK || k == 0) { ch_info(0, "Disconnected%s%s", r != CURLE_OK ? ": " : "", r != CURLE_OK ? curl_easy_strerror(r) : ""); ch_disconnect(); ch_dirty = 2; return; }
        ch_inlen += k;
        size_t start = 0;
        for (size_t i = 0; i < ch_inlen; ++i)
            if (ch_in[i] == '\n') { ch_in[i] = 0; if (i > start && ch_in[i - 1] == '\r') ch_in[i - 1] = 0; ch_line_in(ch_in + start); start = i + 1; if (!ch_c) return; }
        memmove(ch_in, ch_in + start, ch_inlen - start); ch_inlen -= start;
    }
}
static void ch_command(const char* t) {   // what was typed: a command, or a message to this window
    struct ch_win* w = chw[ch_cur];
    if (t[0] != '/') {
        if (!ch_cur) { ch_info(0, "This is the server window: /join #channel, or /msg nick text"); return; }
        if (!ch_up) { ch_info(ch_cur, "Not connected"); return; }
        ch_send("PRIVMSG %s :%s", w->name, t); ch_add(ch_cur, 'm', ch_nick, t); w->back = 0; return;
    }
    char buf[400]; snprintf(buf, sizeof(buf), "%s", t + 1);
    char* p = buf; const char* cmd = ch_word(&p);
    while (*p == ' ') ++p;
    if (!strcasecmp(cmd, "join") || !strcasecmp(cmd, "j")) { if (*p) { const char* c = ch_word(&p); ch_send(c[0] == '#' ? "JOIN %s" : "JOIN #%s", c); } }
    else if (!strcasecmp(cmd, "part") || !strcasecmp(cmd, "close")) {
        if (!ch_cur) return;
        if (w->name[0] == '#') ch_send("PART %s", w->name);
        else { ch_close(ch_cur); ch_dirty = 2; }
    }
    else if (!strcasecmp(cmd, "msg") || !strcasecmp(cmd, "query")) {
        const char* to = ch_word(&p); while (*p == ' ') ++p;
        if (!*to) return;
        int wi = ch_open(to); ch_cur = wi;
        if (*p) { ch_send("PRIVMSG %s :%s", to, p); ch_add(wi, 'm', ch_nick, p); }
    }
    else if (!strcasecmp(cmd, "me")) { if (ch_cur) { ch_send("PRIVMSG %s :\001ACTION %s\001", w->name, p); ch_add(ch_cur, 'a', ch_nick, p); } }
    else if (!strcasecmp(cmd, "nick")) { if (*p) { if (ch_registered) ch_send("NICK %s", ch_word(&p)); else snprintf(ch_nick, sizeof(ch_nick), "%s", ch_word(&p)); } }
    else if (!strcasecmp(cmd, "quote") || !strcasecmp(cmd, "raw")) ch_send("%s", p);
    else if (!strcasecmp(cmd, "quit")) { ch_send("QUIT :%s", *p ? p : "e-ink out"); stop = 1; }
    else ch_info(ch_cur, "Commands: /join #channel, /part, /msg nick text, /me text, /nick name, /quote LINE, /quit");
}

// ---- drawing ----------------------------------------------------------------------------------------
#define CH_X 16
#define CH_W (W - 2 * CH_X)
// One message: the sender in bold, then the text in body, wrapped to the width; continuation lines
// start at the left edge. Draws only if draw; returns the height.
static int ch_msg(const struct ch_line* l, int y, int draw) {
    const struct face* tf = l->kind == 'n' ? &f_small : &f_body;
    int lh = tf->line, x = CH_X, x1 = CH_X + CH_W, base0 = y + tf->asc, base = base0;
    if (l->kind == 'n') {}
    else {
        char who[40]; snprintf(who, sizeof(who), l->kind == 'a' ? "* %s" : "%s", l->who);
        const char* e = who + strlen(who);
        if (draw) draw_text(&f_bold, x, base, who, e);
        x += text_w(&f_bold, who, e) + 10;
    }
    const char* s = l->text, * end = s + strlen(s);
    int sp = text_w(tf, " ", " " + 1);
    while (s < end) {
        while (s < end && *s == ' ') ++s;
        const char* we = s; while (we < end && *we != ' ') ++we;
        if (we == s) break;
        int ww = text_w(tf, s, we);
        if (x > CH_X && x + ww > x1) { x = CH_X; base += lh; }   // the word to the next line
        if (ww > CH_W) {   // longer than a line: cut it where it reaches the edge
            const char* c = s;
            while (c < we) {
                const char* n = c; next_cp(&n, we);
                int cw = text_w(tf, c, n);
                if (x + cw > x1) { x = CH_X; base += lh; }
                if (draw) draw_text(tf, x, base, c, n);
                x += cw; c = n;
            }
        } else { if (draw) draw_text(tf, x, base, s, we); x += ww; }
        x += sp; s = we;
    }
    dither = 0;
    return base - base0 + lh + (l->kind == 'n' ? 2 : 6);
}
static void ch_top_bar(const char* title, int list) {
    clear_area(0, 0, W, BAR); hline(0, W, BAR - 1);
    int cy = CLOSE_CY;
    if (!list) { for (int i = 0; i < 3; ++i) { int y = cy - 10 + i * 10; line(26, y, 48, y, 3); } }   // the list of windows
    else { line(48, cy - 13, 35, cy, 3); line(35, cy, 48, cy + 13, 3); }   // back to the window
    int others = 0;
    for (int i = 0; i < ch_nw; ++i) if (i != ch_cur && chw[i]->unread) ++others;
    if (others && !list) {   // windows with new messages: their number in a ring
        char m[8]; snprintf(m, sizeof(m), "%d", others > 9 ? 9 : others);
        for (int yy = -15; yy <= 15; ++yy) for (int xx = -15; xx <= 15; ++xx) { int d = xx * xx + yy * yy; if (d <= 225 && d >= 144) px(80 + xx, cy + yy); }
        text_mid(&f_small, 80, cy + 6, m, 30);
    }
    text_fit(&f_bold, others && !list ? 108 : 72, cy + 7, title, 330);
    close_draw(bdot, 0);
}
static int ch_area_bottom(void) { return ch_typing ? KY - 8 - IN_H : H - IN_H; }
static void ch_input_bar(void) {
    int y0 = ch_area_bottom(), y1 = y0 + IN_H;
    clear_area(0, y0, W, y1); hline(0, W, y0);
    round_box(12, y0 + 9, W - 12, y1 - 9, 22, 2);
    int x = 32, base = y0 + IN_H / 2 + 7, maxw = W - 64;
    if (ch_tl) {
        const char* s = ch_typed, * e = ch_typed + ch_tl;
        while (text_w(&f_body, s, e) > maxw - 6) next_cp(&s, e);
        x = draw_text(&f_body, x, base, s, e);
    } else {
        char m[96];
        snprintf(m, sizeof(m), ch_cur ? "Message %s" : "Type /join #channel", chw[ch_cur]->name);
        dither = 1; text_fit(&f_body, x + 4, base, m, maxw); dither = 0;
    }
    if (ch_typing) line(x + 1, base - 20, x + 1, base + 6, 2);
}
static void ch_draw_window(void) {
    struct ch_win* w = chw[ch_cur];
    memset(fb, 0, FBSZ);
    ch_top_bar(ch_cur ? w->name : (ch_registered ? "Libera.Chat" : ch_up ? "Connecting..." : "Not connected"), 0);
    int y0 = BAR + 8, y1 = ch_area_bottom() - 6;
    if (w->back > w->n) w->back = w->n;
    int y = y1, k = w->n - 1 - w->back;
    for (; k >= 0; --k) {   // from the newest shown, upwards, as many as fit whole
        const struct ch_line* l = w->l[(w->first + k) % CH_LINES];
        int h = ch_msg(l, 0, 0);
        if (y - h < y0) break;
        y -= h;
        ch_msg(l, y, 1);
    }
    if (w->back) {   // reading older messages: say how many are below
        char m[40]; snprintf(m, sizeof(m), "%d newer below", w->back);
        int bw = text_w(&f_small, m, m + strlen(m)) + 28, bx = (W - bw) / 2, by = y1 - 34;
        for (int yy = by; yy < by + 30; ++yy) for (int xx = bx; xx < bx + bw; ++xx) px(xx, yy);
        for (int yy = by + 2; yy < by + 28; ++yy) for (int xx = bx + 2; xx < bx + bw - 2; ++xx) unpx(xx, yy);
        text_mid(&f_small, W / 2, by + 20, m, bw);
    }
    if (k >= 0 && w->n) { dither = 1; hline(CH_X, W - CH_X, y0 - 4); dither = 0; }   // older above
    ch_input_bar();
    if (ch_typing) draw_keyboard();
    w->unread = 0;
}
// The list of windows, and channels to try. Rows: 72 px.
#define CH_ROW 72
static const char* const ch_suggest[] = { "#libera", "#linux", "##chat", "#esp32" };
static int ch_list_rows(void) { return ch_nw + 1 + (int)(sizeof(ch_suggest) / sizeof(ch_suggest[0])); }
static void ch_draw_list(void) {
    memset(fb, 0, FBSZ);
    ch_top_bar("Channels", 1);
    int y = BAR - CH_ROW;
    for (int i = 0; i < ch_list_rows(); ++i) {
        if (i > ch_nw && ch_find(ch_suggest[i - ch_nw - 1]) >= 0) continue;   // joined already
        y += CH_ROW;
        if (y + CH_ROW > ch_area_bottom()) break;
        char m[96]; const char* sub = NULL; int bold = 0;
        if (i < ch_nw) {
            snprintf(m, sizeof(m), "%s", i ? chw[i]->name : "Server messages");
            bold = chw[i]->unread > 0;
            if (chw[i]->unread) { static char u[24]; snprintf(u, sizeof(u), "%d new", chw[i]->unread); sub = u; }
        } else if (i == ch_nw) snprintf(m, sizeof(m), "Join a channel...");
        else {
            snprintf(m, sizeof(m), "Join %s", ch_suggest[i - ch_nw - 1]);
        }
        text_fit(bold ? &f_bold : &f_body, 24, y + CH_ROW / 2 + 7, m, 380);
        if (sub) text_fit(&f_small, 420, y + CH_ROW / 2 + 6, sub, 100);
        if (i == ch_cur && i < ch_nw) for (int yy = y + 16; yy < y + CH_ROW - 16; ++yy) for (int xx = 6; xx < 12; ++xx) px(xx, yy);
        dither = 1; hline(16, W - 16, y + CH_ROW - 1); dither = 0;
    }
    ch_input_bar();
    if (ch_typing) draw_keyboard();
}
static void ch_redraw(void) {
    if (ch_list) ch_draw_list(); else ch_draw_window();
    flush_panel();
    ch_dirty = 0;
}
static void ch_status_screen(const char* m) { (void)m; if (fd >= 0) ch_redraw(); }
static int ch_list_hit(int y) {   // the row tapped: a window (0..), -1 join, -2-k a suggestion, -100 none
    int r = (y - BAR) / CH_ROW, i = 0;
    if (y < BAR) return -100;
    for (int k = 0; k < ch_list_rows(); ++k) {
        if (k > ch_nw && ch_find(ch_suggest[k - ch_nw - 1]) >= 0) continue;
        if (i++ == r) return k < ch_nw ? k : k == ch_nw ? -1 : -2 - (k - ch_nw - 1);
    }
    return -100;
}

// ---- the program ------------------------------------------------------------------------------------
static unsigned long long ch_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (unsigned long long)t.tv_sec * 1000ull + (unsigned long long)t.tv_nsec / 1000000u; }
static void ch_dump(void) {
    const char* p = getenv("CHAT_DUMP");
    FILE* f = p ? fopen(p, "wb") : NULL;
    if (!f) return;
    fprintf(f, "P5\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) fputc(fb[x][y >> 3] >> (y & 7) & 1 ? 0 : 255, f);
    fclose(f);
}
static void ch_tap(int x, int y) {
    if (close_hit(x, y)) { stop = 1; return; }
    if (ch_typing && y >= KY - 8) {
        int k = kb_tap(x, y);   // ../common/kblayout.h, the terminal's keys
        if (k < 0) { ch_dirty = 2; return; }
        if (k == 3) { stop = 1; return; }                      // Ctrl-C: quit, as in the shell
        if (k == 27) { ch_typing = 0; ch_dirty = 2; return; }  // Esc: the keyboard away
        if (k == K_DEL) { if (ch_tl) { --ch_tl; while (ch_tl && ((unsigned char)ch_typed[ch_tl] & 0xc0) == 0x80) --ch_tl; } }
        else if (k == K_GO) {
            ch_typed[ch_tl] = 0;
            if (ch_tl) { ch_command(ch_typed); ch_tl = 0; ch_typed[0] = 0; }
            if (ch_list && ch_cur >= 0) ch_list = 0;
        }
        else if (k >= ' ' && ch_tl < (int)sizeof(ch_typed) - 1) ch_typed[ch_tl++] = (char)k;
        ch_typed[ch_tl] = 0;
        ch_dirty = 2; return;
    }
    int ib = ch_area_bottom();
    if (y >= ib && y < ib + IN_H) { if (!ch_typing) { ch_typing = 1; kb_reset(KBL_ABC); } ch_dirty = 2; return; }
    if (y < BAR) { if (x < 200) { ch_list = !ch_list; ch_typing = 0; ch_dirty = 2; } return; }
    if (ch_typing) { ch_typing = 0; ch_dirty = 2; return; }   // a tap on the messages: the keyboard away
    if (ch_list) {
        int h = ch_list_hit(y);
        if (h >= 0) { ch_cur = h; ch_list = 0; chw[h]->back = 0; }
        else if (h == -1) { ch_typing = 1; kb_reset(KBL_ABC); snprintf(ch_typed, sizeof(ch_typed), "/join #"); ch_tl = 7; }
        else if (h <= -2 && h > -100) { if (ch_up) ch_send("JOIN %s", ch_suggest[-2 - h]); else ch_info(0, "Not connected"); }
        ch_dirty = 2;
    }
}
static void ch_swipe(int dy) {   // down: older; up: newer
    if (ch_list) return;
    struct ch_win* w = chw[ch_cur];
    int step = (ch_area_bottom() - BAR) / (f_body.line + 6) - 2; if (step < 3) step = 3;
    if (dy > 0) { w->back += step; if (w->back > w->n - 1) w->back = w->n > 0 ? w->n - 1 : 0; }
    else { w->back -= step; if (w->back < 0) w->back = 0; }
    ch_dirty = 2;
}
static int chat_main(void) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    srand((unsigned)time(NULL) ^ (unsigned)getpid());
    snprintf(ch_nick, sizeof(ch_nick), "papers3_%04d", rand() % 10000);
    ch_conf_load();
    if (getenv("CHAT_NICK")) snprintf(ch_nick, sizeof(ch_nick), "%s", getenv("CHAT_NICK"));
    if (getenv("CHAT_SERVER")) snprintf(ch_server, sizeof(ch_server), "%s", getenv("CHAT_SERVER"));
    unsigned long long quit_at = getenv("CHAT_SECONDS") ? ch_ms() + 1000ull * (unsigned long long)atoi(getenv("CHAT_SECONDS")) : 0;
    fb = calloc(W, NB); shown = calloc(W, NB);
    if (!fb || !shown) { fprintf(stderr, "chat: no memory for the screen\n"); return 1; }
    ch_open("*server*");
    const char* epd = getenv("CHAT_EPD");
    fd = epd ? open(epd, O_WRONLY | O_CREAT | O_TRUNC, 0644) : open("/dev/epd", O_WRONLY);
    if (fd < 0) { perror(epd ? epd : "chat: /dev/epd"); return 1; }
    if (isatty(STDIN_FILENO) && !tcgetattr(STDIN_FILENO, &saved)) {
        struct termios t = saved; t.c_lflag &= ~(ICANON | ECHO | ISIG); t.c_iflag &= ~(ICRNL | IXON); t.c_cc[VMIN] = 0; t.c_cc[VTIME] = 0;
        raw = !tcsetattr(STDIN_FILENO, TCSANOW, &t);
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig); signal(SIGHUP, on_sig); signal(SIGPIPE, SIG_IGN);
    ctl("\033]pbgfx=3\007");
    ctl("\033]pbtouch=1\007");
    kb_go_label = "Send";
    unsigned long long retry_at = 0, last_draw = 0;
    int tdown = 0, tsx = 0, tsy = 0, tlx = 0, tly = 0, draws = 0, in_eof = 0;
    unsigned char ib[256]; int il = 0;
    ch_redraw();
    if (ch_connect() == 0) ch_dirty = 2; else retry_at = ch_ms() + 15000;
    while (!stop) {
        unsigned long long now = ch_ms();
        if (quit_at && now >= quit_at) break;
        if (!ch_up && retry_at && now >= retry_at) { retry_at = 0; if (ch_connect()) retry_at = ch_ms() + 30000; ch_dirty = 2; }
        if (!ch_up && !retry_at) retry_at = now + 15000;   // dropped: try again in a while
        struct pollfd pf[2] = { { in_eof ? -1 : STDIN_FILENO, POLLIN, 0 }, { ch_up ? (int)ch_sock : -1, POLLIN, 0 } };
        int wait = ch_dirty == 1 ? 300 : 1000;
        poll(pf, 2, wait);
        if (ch_up && (pf[1].revents & (POLLIN | POLLHUP | POLLERR))) ch_read();
        if (pf[0].revents & POLLIN) {
            ssize_t r = read(STDIN_FILENO, ib + il, sizeof(ib) - (size_t)il);
            if (r > 0) il += (int)r;
            else if (r == 0 && !isatty(STDIN_FILENO)) in_eof = 1;   // testing: the touches ran out
        }
        int i = 0;
        while (i < il) {   // touch reports (ESC G T n xy..); q or Ctrl-C from a keyboard quits
            if (ib[i] != 27) {   // a keyboard: types into the field while it is open
                unsigned char c = ib[i++];
                if (c == 3) stop = 1;
                else if (!ch_typing) { if (c == 'q') stop = 1; }
                else if (c == '\r' || c == '\n') { ch_typed[ch_tl] = 0; if (ch_tl) { ch_command(ch_typed); ch_tl = 0; ch_typed[0] = 0; } ch_dirty = 2; }
                else if (c == 127 || c == 8) { if (ch_tl) { --ch_tl; while (ch_tl && ((unsigned char)ch_typed[ch_tl] & 0xc0) == 0x80) --ch_tl; } ch_typed[ch_tl] = 0; ch_dirty = 2; }
                else if (c >= ' ' && ch_tl < (int)sizeof(ch_typed) - 1) { ch_typed[ch_tl++] = (char)c; ch_typed[ch_tl] = 0; ch_dirty = 2; }
                continue;
            }
            if (il - i < 4) break;
            if (ib[i + 1] != 'G' || ib[i + 2] != 'T') { i += 2; continue; }
            int n = ib[i + 3] - '0';
            if (n < 0 || n > 2) { i += 4; continue; }
            if (il - i < 4 + 4 * n) break;
            const unsigned char* xy = ib + i + 4;
            i += 4 + 4 * n;
            if (n) {
                int x = (xy[0] - '0') << 6 | (xy[1] - '0'), y = (xy[2] - '0') << 6 | (xy[3] - '0');
                if (!tdown) { tdown = 1; tsx = x; tsy = y; }
                tlx = x; tly = y; continue;
            }
            if (!tdown) continue;
            tdown = 0;
            int dx = tlx - tsx, dy = tly - tsy;
            if (abs(dy) > 40 && abs(dy) >= abs(dx)) ch_swipe(dy);
            else if (abs(dx) <= 25 && abs(dy) <= 25) ch_tap(tsx, tsy);
        }
        if (i >= il) il = 0; else if (i > 0) { memmove(ib, ib + i, (size_t)(il - i)); il -= i; }
        now = ch_ms();
        // Incoming messages wait up to 2 s, so a busy channel refreshes the panel at most that often.
        if (ch_dirty == 2 || (ch_dirty == 1 && now - last_draw >= 2000)) {
            if (++draws % 60 == 0) ctl("\033]pbclear\007");   // now and then, a clean refresh against ghosting
            ch_redraw(); last_draw = now;
        }
    }
    if (ch_up) ch_send("QUIT :e-ink out");
    ch_disconnect();
    ctl("\033]pbtouch=0\007");
    ch_dump();
    ctl("\033]pbgfx=0\007");
    if (raw) tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    curl_global_cleanup();
    return 0;
}
