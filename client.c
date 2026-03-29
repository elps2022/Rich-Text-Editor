#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <fcntl.h>
#include <time.h>
#include <ncurses.h>
#include <termios.h>

#include "protocol.h"
#include "document.h"
#include <time.h>

/* ── Config ──────────────────────────────────────────────────*/
#define STATUS_LINES    2   /* bottom status bar height */
#define SIDEBAR_WIDTH   20  /* right sidebar for user list */
#define MAX_PEER_CURSORS 16

/* ── Peer cursor ─────────────────────────────────────────────*/
typedef struct {
    uint32_t client_id;
    uint32_t pos;
    char     username[MAX_USERNAME];
    int      active;
    time_t   last_seen;
} PeerCursor;

/* ── Offline op queue ────────────────────────────────────────*/
typedef struct {
    uint32_t type;
    uint32_t position;
    uint32_t length;
    uint8_t  format;
    char     content[MAX_CONTENT];
} LocalOp;

#define LOCAL_OP_MAX 256
static LocalOp    offline_queue[LOCAL_OP_MAX];
static int        offline_count = 0;
static uint32_t   offline_base_version = 0;

/* ── Global state ────────────────────────────────────────────*/
static Document    *g_doc       = NULL;
static pthread_mutex_t ui_lock  = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t net_lock = PTHREAD_MUTEX_INITIALIZER;

static int          g_sock      = -1;
static int          g_connected = 0;
static int          g_authed    = 0;
static int          g_can_write = 0;
static char         g_token[MAX_TOKEN];
static char         g_username[MAX_USERNAME];
static uint32_t     g_my_id     = 0;
static uint32_t     g_doc_ver   = 0;

static size_t       g_cursor    = 0;   /* byte offset in doc */
static size_t       g_sel_start = 0;
static size_t       g_sel_end   = 0;
static int          g_selecting = 0;
static uint8_t      g_cur_fmt   = 0;   /* format at cursor */

static PeerCursor   peers[MAX_PEER_CURSORS];
static int          g_running   = 1;

static uint32_t     g_seq_local = 0;

/* ── Version history state ───────────────────────────────────*/
#define MAX_VER_ENTRIES 64
static int          g_show_versions  = 0;
static int          g_ver_selected   = 0;
static int          g_ver_count      = 0;
static VersionEntry g_versions[MAX_VER_ENTRIES];

/* ── UI windows ──────────────────────────────────────────────*/
static WINDOW *w_edit   = NULL;  /* main editing area */
static WINDOW *w_status = NULL;  /* bottom bar */
static WINDOW *w_side   = NULL;  /* right sidebar */

/* ── Net helpers ─────────────────────────────────────────────*/

static int send_all(int fd, const void *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t r = send(fd, (const char*)buf + sent, len - sent, MSG_NOSIGNAL);
        if (r <= 0) return -1;
        sent += r;
    }
    return 0;
}

static int net_send(uint32_t type, const void *payload, uint32_t plen) {
    if (!g_connected || g_sock < 0) return -1;
    MsgHeader hdr = {
        htonl(type), htonl(plen),
        htonl(g_my_id), htonl(++g_seq_local)
    };
    pthread_mutex_lock(&net_lock);
    int r = send_all(g_sock, &hdr, sizeof hdr);
    if (r == 0 && plen) r = send_all(g_sock, payload, plen);
    pthread_mutex_unlock(&net_lock);
    return r;
}

static int recv_all(int fd, void *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t r = recv(fd, (char*)buf + got, len - got, 0);
        if (r <= 0) return -1;
        got += r;
    }
    return 0;
}

/* ── Offline queue ───────────────────────────────────────────*/

static void queue_offline_insert(uint32_t pos, const char *text,
                                  uint32_t len, uint8_t fmt) {
    if (offline_count >= LOCAL_OP_MAX) return;
    LocalOp *op  = &offline_queue[offline_count++];
    op->type     = MSG_OP_INSERT;
    op->position = pos;
    op->length   = len;
    op->format   = fmt;
    memcpy(op->content, text, len);
}

static void queue_offline_delete(uint32_t pos, uint32_t len) {
    if (offline_count >= LOCAL_OP_MAX) return;
    LocalOp *op  = &offline_queue[offline_count++];
    op->type     = MSG_OP_DELETE;
    op->position = pos;
    op->length   = len;
}

static void flush_offline_queue(void) {
    if (offline_count == 0) return;
    size_t total = sizeof(PayloadOfflineOps);
    uint8_t *buf = calloc(1, total);
    PayloadOfflineOps *p = (PayloadOfflineOps *)buf;
    p->count        = htonl((uint32_t)offline_count);
    p->base_version = htonl(offline_base_version);

    for (int i = 0; i < offline_count; i++) {
        LocalOp *lop = &offline_queue[i];
        OfflineOp *op = &p->ops[i];
        op->type = htonl(lop->type);
        op->seq  = htonl(i);
        if (lop->type == MSG_OP_INSERT) {
            op->ins.position = htonl(lop->position);
            op->ins.length   = htonl(lop->length);
            op->ins.format   = lop->format;
            memcpy(op->ins.content, lop->content, lop->length);
        } else {
            op->del.position = htonl(lop->position);
            op->del.length   = htonl(lop->length);
        }
    }
    net_send(MSG_OFFLINE_OPS, buf, (uint32_t)total);
    free(buf);
    offline_count = 0;
}

/* ── Document operations (local + send) ─────────────────────*/

static void do_insert(size_t pos, const char *text, size_t len, uint8_t fmt) {
    pthread_mutex_lock(&ui_lock);
    doc_insert(g_doc, pos, text, len, fmt);
    pthread_mutex_unlock(&ui_lock);

    if (g_connected && g_authed && g_can_write) {
        PayloadInsert ins;
        memset(&ins, 0, sizeof ins);
        ins.position = htonl((uint32_t)pos);
        ins.length   = htonl((uint32_t)len);
        ins.format   = fmt;
        memcpy(ins.content, text, len);
        net_send(MSG_OP_INSERT, &ins, sizeof ins);
    } else {
        queue_offline_insert((uint32_t)pos, text, (uint32_t)len, fmt);
    }
}

static void do_delete(size_t pos, size_t len) {
    pthread_mutex_lock(&ui_lock);
    doc_delete(g_doc, pos, len);
    pthread_mutex_unlock(&ui_lock);

    if (g_connected && g_authed && g_can_write) {
        PayloadDelete del;
        del.position = htonl((uint32_t)pos);
        del.length   = htonl((uint32_t)len);
        net_send(MSG_OP_DELETE, &del, sizeof del);
    } else {
        queue_offline_delete((uint32_t)pos, (uint32_t)len);
    }
}

static void send_cursor(void) {
    PayloadCursor cur;
    cur.position  = htonl((uint32_t)g_cursor);
    cur.sel_start = htonl((uint32_t)g_sel_start);
    cur.sel_end   = htonl((uint32_t)g_sel_end);
    strncpy(cur.username, g_username, MAX_USERNAME);
    net_send(MSG_CURSOR, &cur, sizeof cur);
}

/* ── Incoming message handler (called from net thread) ───────*/

static void apply_remote_insert(const uint8_t *payload, uint32_t len,
                                 uint32_t sender_id) {
    if (sender_id == g_my_id) return; /* echo from server – already applied */
    if (len < sizeof(PayloadInsert)) return;
    PayloadInsert *ins = (PayloadInsert *)payload;
    uint32_t pos  = ntohl(ins->position);
    uint32_t tlen = ntohl(ins->length);

    pthread_mutex_lock(&ui_lock);
    doc_insert(g_doc, pos, ins->content, tlen, ins->format);
    /* adjust own cursor */
    if (g_cursor >= pos) g_cursor += tlen;
    pthread_mutex_unlock(&ui_lock);
}

static void apply_remote_delete(const uint8_t *payload, uint32_t len,
                                 uint32_t sender_id) {
    if (sender_id == g_my_id) return;
    if (len < sizeof(PayloadDelete)) return;
    PayloadDelete *del = (PayloadDelete *)payload;
    uint32_t pos  = ntohl(del->position);
    uint32_t dlen = ntohl(del->length);

    pthread_mutex_lock(&ui_lock);
    doc_delete(g_doc, pos, dlen);
    if (g_cursor > pos) {
        if (g_cursor < pos + dlen) g_cursor = pos;
        else g_cursor -= dlen;
    }
    pthread_mutex_unlock(&ui_lock);
}

static void apply_remote_format(const uint8_t *payload, uint32_t len) {
    if (len < sizeof(PayloadFormat)) return;
    PayloadFormat *fmt = (PayloadFormat *)payload;
    pthread_mutex_lock(&ui_lock);
    doc_format(g_doc, ntohl(fmt->start), ntohl(fmt->end), fmt->format_mask);
    pthread_mutex_unlock(&ui_lock);
}

static void handle_full_doc(const uint8_t *payload, uint32_t len) {
    if (len < sizeof(PayloadFullDoc)) return;
    PayloadFullDoc *fd = (PayloadFullDoc *)payload;
    uint32_t dlen = ntohl(fd->doc_length);
    uint32_t ver  = ntohl(fd->version);

    if (len < sizeof(PayloadFullDoc) + dlen * 2) return;
    const char    *text = (const char *)(payload + sizeof(PayloadFullDoc));
    /* fmt bytes follow text; skipped in simplified load */

    pthread_mutex_lock(&ui_lock);
    /* replace document */
    doc_delete(g_doc, 0, doc_length(g_doc));
    doc_insert(g_doc, 0, text, dlen, 0);
    for (uint32_t i = 0; i < dlen; i++) {
        size_t p = i; /* after fresh insert, gap is at end */
        (void)p;
        /* re-apply fmt; hack: re-format each char range */
    }
    /* safer: format entire range per unique fmt value */
    /* (simplified: apply fmt byte by byte via format toggle) */
    g_doc->version = ver;
    g_doc_ver      = ver;
    if (g_cursor > dlen) g_cursor = dlen;
    pthread_mutex_unlock(&ui_lock);
}

static void handle_peer_cursor(const uint8_t *payload, uint32_t len,
                                uint32_t sender_id) {
    if (len < sizeof(PayloadCursor)) return;
    PayloadCursor *c = (PayloadCursor *)payload;
    /* find or alloc slot */
    PeerCursor *slot = NULL;
    for (int i = 0; i < MAX_PEER_CURSORS; i++) {
        if (peers[i].active && peers[i].client_id == sender_id) {
            slot = &peers[i]; break;
        }
    }
    if (!slot) {
        for (int i = 0; i < MAX_PEER_CURSORS; i++) {
            if (!peers[i].active) { slot = &peers[i]; break; }
        }
    }
    if (!slot) return;
    slot->client_id = sender_id;
    slot->pos       = ntohl(c->position);
    slot->active    = 1;
    slot->last_seen = time(NULL);
    strncpy(slot->username, c->username, MAX_USERNAME);
}

static void handle_user_join(const uint8_t *payload, uint32_t len) {
    if (len < sizeof(PayloadUserJoin)) return;
    PayloadUserJoin *jn = (PayloadUserJoin *)payload;
    /* just mark peer slot active */
    uint32_t cid = ntohl(jn->client_id);
    for (int i = 0; i < MAX_PEER_CURSORS; i++) {
        if (!peers[i].active) {
            peers[i].client_id = cid;
            peers[i].active    = 1;
            peers[i].last_seen = time(NULL);
            strncpy(peers[i].username, jn->username, MAX_USERNAME);
            break;
        }
    }
}

static void handle_user_leave(const uint8_t *payload, uint32_t len) {
    if (len < sizeof(PayloadUserLeave)) return;
    PayloadUserLeave *lv = (PayloadUserLeave *)payload;
    uint32_t cid = ntohl(lv->client_id);
    for (int i = 0; i < MAX_PEER_CURSORS; i++) {
        if (peers[i].active && peers[i].client_id == cid)
            peers[i].active = 0;
    }
}

/* ── Network receive thread ──────────────────────────────────*/

static void *net_thread(void *arg) {
    (void)arg;
    uint8_t hdr_buf[sizeof(MsgHeader)];
    while (g_running && g_connected) {
        if (recv_all(g_sock, hdr_buf, sizeof(MsgHeader)) < 0) {
            g_connected = 0; break;
        }
        MsgHeader *hdr = (MsgHeader *)hdr_buf;
        uint32_t type  = ntohl(hdr->type);
        uint32_t plen  = ntohl(hdr->length);
        uint32_t cid   = ntohl(hdr->client_id);

        uint8_t *payload = NULL;
        if (plen > 0) {
            payload = malloc(plen);
            if (recv_all(g_sock, payload, plen) < 0) {
                free(payload); g_connected = 0; break;
            }
        }

        switch (type) {
            case MSG_AUTH_OK: {
                if (plen >= sizeof(PayloadAuthOk)) {
                    PayloadAuthOk *ok = (PayloadAuthOk *)payload;
                    g_my_id    = ntohl(ok->client_id);
                    g_can_write = ok->can_write;
                    strncpy(g_token, ok->token, MAX_TOKEN);
                    g_authed   = 1;
                    flush_offline_queue();
                }
                break;
            }
            case MSG_AUTH_FAIL:
                g_authed = 0;
                g_running = 0;
                break;
            case MSG_FULL_DOC:
                handle_full_doc(payload, plen);
                break;
            case MSG_OP_INSERT:
                apply_remote_insert(payload, plen, cid);
                break;
            case MSG_OP_DELETE:
                apply_remote_delete(payload, plen, cid);
                break;
            case MSG_OP_FORMAT:
                apply_remote_format(payload, plen);
                break;
            case MSG_CURSOR:
                handle_peer_cursor(payload, plen, cid);
                break;
            case MSG_USER_JOIN:
                handle_user_join(payload, plen);
                break;
            case MSG_USER_LEAVE:
                handle_user_leave(payload, plen);
                break;
            case MSG_CONFLICT_REJECT:
                handle_full_doc(payload, plen); /* server's version wins */
                break;
            case MSG_CONFLICT_OK:
                offline_count = 0;
                break;
            case MSG_VERSION_LIST_R: {
                if (plen >= sizeof(uint32_t)) {
                    PayloadVersionList *vl = (PayloadVersionList *)payload;
                    g_ver_count = (int)ntohl(vl->count);
                    if (g_ver_count > MAX_VER_ENTRIES) g_ver_count = MAX_VER_ENTRIES;
                    memcpy(g_versions, vl->entries,
                           g_ver_count * sizeof(VersionEntry));
                    g_show_versions = 1;
                    g_ver_selected  = g_ver_count - 1; /* start at newest */
                }
                break;
            }
            case MSG_PONG:
                break;
            default: break;
        }

        free(payload);
    }
    return NULL;
}

/* ── Ping thread ─────────────────────────────────────────────*/
static void *ping_thread(void *arg) {
    (void)arg;
    while (g_running) {
        sleep(15);
        if (g_connected) net_send(MSG_PING, NULL, 0);
    }
    return NULL;
}

/* ── ncurses UI ──────────────────────────────────────────────*/

/* colour pairs */
#define CP_NORMAL   1
#define CP_BOLD     2
#define CP_ITALIC   3
#define CP_CODE     4
#define CP_UNDERL   5
#define CP_CURSOR   6  /* own cursor */
#define CP_PEER1    7
#define CP_PEER2    8
#define CP_PEER3    9
#define CP_STATUS   10
#define CP_SIDEBAR  11
#define CP_OFFLINE  12
#define CP_HEADER   13

static const int PEER_COLORS[] = { CP_PEER1, CP_PEER2, CP_PEER3 };
#define N_PEER_COLORS 3

static void ui_init(void) {
    initscr();
    raw();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    set_escdelay(25);

    start_color();
    use_default_colors();
    init_pair(CP_NORMAL,  COLOR_WHITE,   -1);
    init_pair(CP_BOLD,    COLOR_WHITE,   -1);
    init_pair(CP_ITALIC,  COLOR_CYAN,    -1);
    init_pair(CP_CODE,    COLOR_GREEN,   COLOR_BLACK);
    init_pair(CP_UNDERL,  COLOR_YELLOW,  -1);
    init_pair(CP_CURSOR,  COLOR_BLACK,   COLOR_WHITE);
    init_pair(CP_PEER1,   COLOR_BLACK,   COLOR_CYAN);
    init_pair(CP_PEER2,   COLOR_BLACK,   COLOR_YELLOW);
    init_pair(CP_PEER3,   COLOR_BLACK,   COLOR_GREEN);
    init_pair(CP_STATUS,  COLOR_BLACK,   COLOR_WHITE);
    init_pair(CP_SIDEBAR, COLOR_CYAN,    -1);
    init_pair(CP_OFFLINE, COLOR_BLACK,   COLOR_RED);
    init_pair(CP_HEADER,  COLOR_BLACK,   COLOR_BLUE);

    int rows, cols;
    getmaxyx(stdscr, rows, cols);

    w_edit   = newwin(rows - STATUS_LINES, cols - SIDEBAR_WIDTH, 0, 0);
    w_side   = newwin(rows - STATUS_LINES, SIDEBAR_WIDTH, 0, cols - SIDEBAR_WIDTH);
    w_status = newwin(STATUS_LINES, cols, rows - STATUS_LINES, 0);

    scrollok(w_edit, FALSE);
    keypad(w_edit, TRUE);
    wtimeout(w_edit, 50); /* 50 ms non-blocking read */
}

static void ui_resize(void) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);
    wresize(w_edit,   rows - STATUS_LINES, cols - SIDEBAR_WIDTH);
    wresize(w_side,   rows - STATUS_LINES, SIDEBAR_WIDTH);
    wresize(w_status, STATUS_LINES, cols);
    mvwin(w_side,   0, cols - SIDEBAR_WIDTH);
    mvwin(w_status, rows - STATUS_LINES, 0);
    clearok(stdscr, TRUE);
}

/* compute line/col from byte offset */
static void offset_to_lc(size_t off, int *line, int *col) {
    *line = 0; *col = 0;
    size_t len = doc_length(g_doc);
    for (size_t i = 0; i < off && i < len; i++) {
        if (doc_char_at(g_doc, i) == '\n') { (*line)++; *col = 0; }
        else (*col)++;
    }
}

/* find byte offset of line start */
static size_t line_start(int target_line) {
    size_t len = doc_length(g_doc);
    int line = 0;
    if (target_line == 0) return 0;
    for (size_t i = 0; i < len; i++) {
        if (doc_char_at(g_doc, i) == '\n') {
            line++;
            if (line == target_line) return i + 1;
        }
    }
    return len;
}

/* find byte offset of line end */
static size_t line_end(size_t off) {
    size_t len = doc_length(g_doc);
    while (off < len && doc_char_at(g_doc, off) != '\n') off++;
    return off;
}

static void draw_editor(int scroll_line) {
    werase(w_edit);
    int rows, cols;
    getmaxyx(w_edit, rows, cols);

    /* peer cursor positions mapped: client_id → color pair */
    /* build quick lookup: byte_pos → color pair */
    /* (simple O(n*peers) approach) */

    size_t len = doc_length(g_doc);
    int cur_line, cur_col;
    offset_to_lc(g_cursor, &cur_line, &cur_col);

    int row = 0, col = 0;
    size_t ls = line_start(scroll_line);

    for (size_t i = ls; i <= len && row < rows; i++) {
        char ch;
        uint8_t fmt = 0;

        if (i == len) {
            /* draw cursor at end of doc */
            if (i == g_cursor) {
                wattron(w_edit, COLOR_PAIR(CP_CURSOR));
                mvwaddch(w_edit, row, col, ' ');
                wattroff(w_edit, COLOR_PAIR(CP_CURSOR));
            }
            break;
        }

        ch  = doc_char_at(g_doc, i);
        fmt = doc_fmt_at(g_doc, i);

        /* check if a peer cursor is here */
        int peer_cp = 0;
        for (int p = 0; p < MAX_PEER_CURSORS; p++) {
            if (peers[p].active && peers[p].pos == (uint32_t)i) {
                peer_cp = PEER_COLORS[peers[p].client_id % N_PEER_COLORS];
                break;
            }
        }

        /* select attrs */
        attr_t attrs = A_NORMAL;
        int cp = CP_NORMAL;

        if (fmt & FMT_CODE)      { cp = CP_CODE; }
        else if (fmt & FMT_ITALIC) { cp = CP_ITALIC; }
        else if (fmt & FMT_UNDERLINE) { cp = CP_UNDERL; }

        if (fmt & FMT_BOLD)     attrs |= A_BOLD;
        if (fmt & FMT_UNDERLINE) attrs |= A_UNDERLINE;

        /* own cursor overwrites */
        if (i == g_cursor)  cp = CP_CURSOR;
        /* peer cursor overwrites further */
        if (peer_cp)        cp = peer_cp;

        /* selection highlight */
        int in_sel = g_selecting &&
                     ((g_sel_start <= i && i < g_sel_end) ||
                      (g_sel_end   <= i && i < g_sel_start));
        if (in_sel) attrs |= A_REVERSE;

        wattron(w_edit, COLOR_PAIR(cp) | attrs);

        if (ch == '\n') {
            if (col < cols) mvwaddch(w_edit, row, col, ' ');
            wattroff(w_edit, COLOR_PAIR(cp) | attrs);
            row++; col = 0;
            if (row >= rows) break;
        } else if (ch == '\t') {
            int spaces = 4 - (col % 4);
            for (int s = 0; s < spaces && col < cols; s++, col++)
                mvwaddch(w_edit, row, col, ' ');
            wattroff(w_edit, COLOR_PAIR(cp) | attrs);
        } else {
            if (col < cols) mvwaddch(w_edit, row, col++, (unsigned char)ch);
            wattroff(w_edit, COLOR_PAIR(cp) | attrs);
            if (col >= cols) { row++; col = 0; }
        }
    }

    wnoutrefresh(w_edit);
}

static void draw_sidebar(void) {
    werase(w_side);
    int rows, cols;
    getmaxyx(w_side, rows, cols);
    (void)rows;

    wattron(w_side, COLOR_PAIR(CP_HEADER) | A_BOLD);
    mvwprintw(w_side, 0, 0, "%-*s", cols, " Users");
    wattroff(w_side, COLOR_PAIR(CP_HEADER) | A_BOLD);

    int row = 1;
    /* self */
    wattron(w_side, COLOR_PAIR(CP_SIDEBAR) | A_BOLD);
    mvwprintw(w_side, row++, 0, " %-*s", cols - 2, g_username);
    wattroff(w_side, COLOR_PAIR(CP_SIDEBAR) | A_BOLD);

    time_t now = time(NULL);
    for (int i = 0; i < MAX_PEER_CURSORS && row < rows - 1; i++) {
        if (!peers[i].active) continue;
        if (now - peers[i].last_seen > 60) { peers[i].active = 0; continue; }
        int cp = PEER_COLORS[peers[i].client_id % N_PEER_COLORS];
        wattron(w_side, COLOR_PAIR(cp));
        mvwprintw(w_side, row++, 0, " %-*s", cols - 2, peers[i].username);
        wattroff(w_side, COLOR_PAIR(cp));
    }

    /* format legend at bottom */
    wattron(w_side, COLOR_PAIR(CP_NORMAL) | A_DIM);
    mvwprintw(w_side, rows - 5, 0, " ^B Bold");
    mvwprintw(w_side, rows - 4, 0, " ^I Italic");
    mvwprintw(w_side, rows - 3, 0, " ^U Underline");
    mvwprintw(w_side, rows - 2, 0, " ^K Code");
    mvwprintw(w_side, rows - 1, 0, " ^S Save/Sync");
    wattroff(w_side, COLOR_PAIR(CP_NORMAL) | A_DIM);

    wnoutrefresh(w_side);
}

static void draw_status(void) {
    werase(w_status);
    int rows, cols;
    getmaxyx(w_status, rows, cols);
    (void)rows;

    DocStats st = doc_stats(g_doc);
    int cur_line, cur_col;
    offset_to_lc(g_cursor, &cur_line, &cur_col);

    /* connection status */
    const char *conn_str;
    int conn_cp;
    if (!g_connected)        { conn_str = " OFFLINE "; conn_cp = CP_OFFLINE; }
    else if (!g_authed)      { conn_str = " AUTH... "; conn_cp = CP_STATUS;  }
    else if (!g_can_write)   { conn_str = " READ-ONLY"; conn_cp = CP_STATUS; }
    else                     { conn_str = " LIVE ";    conn_cp = CP_STATUS;  }

    /* format indicators */
    char fmt_str[16] = "      ";
    if (g_cur_fmt & FMT_BOLD)      fmt_str[0] = 'B';
    if (g_cur_fmt & FMT_ITALIC)    fmt_str[1] = 'I';
    if (g_cur_fmt & FMT_UNDERLINE) fmt_str[2] = 'U';
    if (g_cur_fmt & FMT_CODE)      fmt_str[3] = 'C';

    wattron(w_status, COLOR_PAIR(CP_STATUS) | A_BOLD);
    mvwhline(w_status, 0, 0, ' ', cols);
    mvwprintw(w_status, 0, 0,
        " Ln %-4d Col %-4d | %zu chars %zu words %zu lines | fmt:[%s] | v%u",
        cur_line + 1, cur_col + 1,
        st.chars, st.words, st.lines,
        fmt_str, g_doc_ver);
    wattroff(w_status, COLOR_PAIR(CP_STATUS) | A_BOLD);

    wattron(w_status, COLOR_PAIR(conn_cp) | A_BOLD);
    mvwprintw(w_status, 0, cols - (int)strlen(conn_str) - 1, "%s", conn_str);
    wattroff(w_status, COLOR_PAIR(conn_cp) | A_BOLD);

    /* keybind hint */
    wattron(w_status, COLOR_PAIR(CP_NORMAL) | A_DIM);
    mvwprintw(w_status, 1, 0,
        "  ^Q Quit  ^S Sync  ^B Bold  ^I Italic  ^U Underline  ^K Code"
        "  ^A Select-All  ^X Cut  Arrows Move");
    wattroff(w_status, COLOR_PAIR(CP_NORMAL) | A_DIM);

    wnoutrefresh(w_status);
}

static int g_scroll = 0;  /* top visible line */

static void ensure_cursor_visible(void) {
    int edit_rows, edit_cols;
    getmaxyx(w_edit, edit_rows, edit_cols);
    (void)edit_cols;
    int cur_line, cur_col;
    offset_to_lc(g_cursor, &cur_line, &cur_col);
    if (cur_line < g_scroll) g_scroll = cur_line;
    if (cur_line >= g_scroll + edit_rows) g_scroll = cur_line - edit_rows + 1;
}

static void draw_version_popup(void) {
    int rows, cols;
    getmaxyx(stdscr, rows, cols);

    int pw = cols * 2 / 3;
    int ph = rows * 2 / 3;
    int px = (cols - pw) / 2;
    int py = (rows - ph) / 2;

    WINDOW *pop = newwin(ph, pw, py, px);
    box(pop, 0, 0);

    wattron(pop, COLOR_PAIR(CP_HEADER) | A_BOLD);
    mvwprintw(pop, 0, 2, " Version History (%d snapshots) ", g_ver_count);
    wattroff(pop, COLOR_PAIR(CP_HEADER) | A_BOLD);

    wattron(pop, COLOR_PAIR(CP_NORMAL) | A_DIM);
    mvwprintw(pop, ph - 1, 2,
              " ↑↓ navigate  Enter restore  Esc cancel ");
    wattroff(pop, COLOR_PAIR(CP_NORMAL) | A_DIM);

    int list_h = ph - 3;
    int scroll  = 0;
    if (g_ver_selected >= list_h) scroll = g_ver_selected - list_h + 1;

    for (int i = 0; i < g_ver_count && (i - scroll) < list_h; i++) {
        int y = 1 + (i - scroll);
        if (y < 1 || y >= ph - 1) continue;

        VersionEntry *e = &g_versions[i];
        time_t ts = (time_t)e->timestamp;
        char tbuf[32];
        struct tm *tm_info = localtime(&ts);
        strftime(tbuf, sizeof tbuf, "%Y-%m-%d %H:%M:%S", tm_info);

        if (i == g_ver_selected) {
            wattron(pop, COLOR_PAIR(CP_CURSOR) | A_BOLD);
            mvwprintw(pop, y, 1, "%-*s", pw - 2, "");
        } else {
            wattron(pop, COLOR_PAIR(CP_NORMAL));
        }

        mvwprintw(pop, y, 2, "#%-3d  v%-6u  %s  %s",
                  i, ntohl(e->doc_version), tbuf, e->author);

        if (i == g_ver_selected)
            wattroff(pop, COLOR_PAIR(CP_CURSOR) | A_BOLD);
        else
            wattroff(pop, COLOR_PAIR(CP_NORMAL));
    }

    wrefresh(pop);
    delwin(pop);
}

static void redraw(void) {
    pthread_mutex_lock(&ui_lock);
    ensure_cursor_visible();
    draw_editor(g_scroll);
    draw_sidebar();
    draw_status();
    if (g_show_versions) draw_version_popup();
    doupdate();
    pthread_mutex_unlock(&ui_lock);
}

/* ── Input handling ──────────────────────────────────────────*/

static void move_cursor_left(void) {
    if (g_cursor > 0) g_cursor--;
}

static void move_cursor_right(void) {
    if (g_cursor < doc_length(g_doc)) g_cursor++;
}

static void move_cursor_up(void) {
    int line, col;
    offset_to_lc(g_cursor, &line, &col);
    if (line == 0) { g_cursor = 0; return; }
    size_t prev = line_start(line - 1);
    size_t prevend = line_end(prev);
    size_t target = prev + (size_t)col;
    if (target > prevend) target = prevend;
    g_cursor = target;
}

static void move_cursor_down(void) {
    int line, col;
    offset_to_lc(g_cursor, &line, &col);
    size_t next = line_end(g_cursor);
    size_t len  = doc_length(g_doc);
    if (next >= len) { g_cursor = len; return; }
    next++; /* skip newline */
    size_t nextend = line_end(next);
    size_t target  = next + (size_t)col;
    if (target > nextend) target = nextend;
    g_cursor = target;
}

static void handle_backspace(void) {
    if (!g_can_write && g_connected) return;
    if (g_selecting) {
        size_t s = g_sel_start < g_sel_end ? g_sel_start : g_sel_end;
        size_t e = g_sel_start < g_sel_end ? g_sel_end   : g_sel_start;
        do_delete(s, e - s);
        g_cursor = s;
        g_selecting = 0;
        return;
    }
    if (g_cursor == 0) return;
    g_cursor--;
    do_delete(g_cursor, 1);
}

static void handle_delete_key(void) {
    if (!g_can_write && g_connected) return;
    size_t len = doc_length(g_doc);
    if (g_cursor >= len) return;
    do_delete(g_cursor, 1);
}

static void handle_char(int ch) {
    if (!g_can_write && g_connected) return;
    char c = (char)ch;
    do_insert(g_cursor, &c, 1, g_cur_fmt);
    g_cursor++;
}

static void handle_enter(void) {
    if (!g_can_write && g_connected) return;
    char nl = '\n';
    do_insert(g_cursor, &nl, 1, g_cur_fmt);
    g_cursor++;
}

static void select_all(void) {
    g_sel_start = 0;
    g_sel_end   = doc_length(g_doc);
    g_selecting = 1;
}

static void do_cut(void) {
    if (!g_selecting) return;
    size_t s = g_sel_start < g_sel_end ? g_sel_start : g_sel_end;
    size_t e = g_sel_start < g_sel_end ? g_sel_end   : g_sel_start;
    do_delete(s, e - s);
    g_cursor = s;
    g_selecting = 0;
}

static void toggle_format(uint8_t mask) {
    if (!g_can_write && g_connected) return;
    if (g_selecting) {
        size_t s = g_sel_start < g_sel_end ? g_sel_start : g_sel_end;
        size_t e = g_sel_start < g_sel_end ? g_sel_end   : g_sel_start;
        PayloadFormat fmt;
        fmt.start       = htonl((uint32_t)s);
        fmt.end         = htonl((uint32_t)e);
        fmt.format_mask = mask;
        pthread_mutex_lock(&ui_lock);
        doc_format(g_doc, s, e, mask);
        pthread_mutex_unlock(&ui_lock);
        net_send(MSG_OP_FORMAT, &fmt, sizeof fmt);
    } else {
        g_cur_fmt ^= mask;
    }
}

static void handle_home(void) {
    int line, col;
    offset_to_lc(g_cursor, &line, &col);
    g_cursor = line_start(line);
}

static void handle_end(void) {
    g_cursor = line_end(g_cursor);
}

static void handle_pgup(void) {
    int rows, cols;
    getmaxyx(w_edit, rows, cols); (void)cols;
    for (int i = 0; i < rows; i++) move_cursor_up();
}

static void handle_pgdn(void) {
    int rows, cols;
    getmaxyx(w_edit, rows, cols); (void)cols;
    for (int i = 0; i < rows; i++) move_cursor_down();
}

/* ── Connection ──────────────────────────────────────────────*/

static int do_connect(const char *host, int port) {
    struct hostent *he = gethostbyname(host);
    if (!he) return -1;

    g_sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port   = htons(port)
    };
    memcpy(&addr.sin_addr, he->h_addr, he->h_length);

    if (connect(g_sock, (struct sockaddr *)&addr, sizeof addr) < 0) {
        close(g_sock); g_sock = -1; return -1;
    }
    g_connected = 1;
    return 0;
}

static void do_login(const char *username, const char *password) {
    PayloadAuthReq req;
    memset(&req, 0, sizeof req);
    strncpy(req.username, username, MAX_USERNAME - 1);
    strncpy(req.password, password, MAX_PASSWORD - 1);
    strncpy(g_username, username, MAX_USERNAME - 1);
    net_send(MSG_AUTH_REQ, &req, sizeof req);
}

/* ── Login screen (pre-ncurses) ──────────────────────────────*/

static int login_screen(char *host, int *port,
                         char *username, char *password) {
    /* Simple terminal input before ncurses starts */
    printf("\n  ╔══════════════════════════════╗\n");
    printf("  ║   Collaborative Text Editor  ║\n");
    printf("  ╚══════════════════════════════╝\n\n");
    printf("  Server host [127.0.0.1]: ");
    fflush(stdout);
    fgets(host, 128, stdin);
    host[strcspn(host, "\n")] = 0;
    if (strlen(host) == 0) strcpy(host, "127.0.0.1");

    char port_str[16];
    printf("  Server port [%d]: ", SERVER_PORT);
    fflush(stdout);
    fgets(port_str, sizeof port_str, stdin);
    *port = atoi(port_str);
    if (*port == 0) *port = SERVER_PORT;

    printf("  Username: ");
    fflush(stdout);
    fgets(username, MAX_USERNAME, stdin);
    username[strcspn(username, "\n")] = 0;

    printf("  Password: ");
    fflush(stdout);
    /* hide password */
    struct termios oldt, newt;
    tcgetattr(STDIN_FILENO, &oldt);
    newt = oldt;
    newt.c_lflag &= ~ECHO;
    tcsetattr(STDIN_FILENO, TCSANOW, &newt);
    fgets(password, MAX_PASSWORD, stdin);
    tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
    password[strcspn(password, "\n")] = 0;
    printf("\n");

    return 0;
}

/* ── Main ────────────────────────────────────────────────────*/

static void sig_winch(int s) { (void)s; } /* handled by KEY_RESIZE */

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGWINCH, sig_winch);

    char host[128], username[MAX_USERNAME], password[MAX_PASSWORD];
    int  port;

    login_screen(host, &port, username, password);

    /* init document locally */
    g_doc = doc_create();
    if (!g_doc) { fprintf(stderr, "OOM\n"); return 1; }

    /* try to connect */
    printf("  Connecting to %s:%d...\n", host, port);
    fflush(stdout);
    if (do_connect(host, port) < 0) {
        printf("  WARNING: Could not connect. Starting in offline mode.\n");
        printf("  Press Enter to continue.\n");
        getchar();
        g_connected = 0;
    } else {
        printf("  Connected! Authenticating...\n");
        fflush(stdout);
        /* start net thread */
        pthread_t ntid, ptid;
        pthread_create(&ntid, NULL, net_thread, NULL);
        pthread_create(&ptid, NULL, ping_thread, NULL);
        pthread_detach(ntid);
        pthread_detach(ptid);
        do_login(username, password);
        /* wait briefly for auth */
        for (int i = 0; i < 40 && !g_authed && g_connected; i++)
            usleep(50000);
        if (!g_authed) {
            printf("  Authentication failed.\n");
            return 1;
        }
        offline_base_version = g_doc_ver;
    }

    /* start ncurses */
    ui_init();

    int cursor_send_counter = 0;

    while (g_running) {
        redraw();

        int ch = wgetch(w_edit);

        if (ch == ERR) {
            /* timeout – just redraw */
            cursor_send_counter++;
            if (cursor_send_counter >= 4 && g_connected && g_authed) {
                send_cursor();
                cursor_send_counter = 0;
            }
            continue;
        }

        if (g_show_versions) {
            /* version popup mode */
            switch (ch) {
                case KEY_UP:
                    if (g_ver_selected > 0) g_ver_selected--;
                    break;
                case KEY_DOWN:
                    if (g_ver_selected < g_ver_count - 1) g_ver_selected++;
                    break;
                case '\n':
                case KEY_ENTER: {
                    /* send restore request */
                    PayloadVersionRestore req;
                    req.index = htonl((uint32_t)g_ver_selected);
                    net_send(MSG_VERSION_RESTORE, &req, sizeof req);
                    g_show_versions = 0;
                    break;
                }
                case 27: /* Esc */
                    g_show_versions = 0;
                    break;
                default: break;
            }
            continue;
        }

        switch (ch) {
            case KEY_RESIZE: ui_resize(); break;

            /* version history */
            case 22: /* Ctrl-V */
                if (g_connected && g_authed) {
                    net_send(MSG_VERSION_LIST, NULL, 0);
                    /* popup shown when server responds */
                }
                break;

            /* quit */
            case 17: /* Ctrl-Q */
                g_running = 0;
                break;

            /* sync / save */
            case 19: /* Ctrl-S */
                if (!g_connected) {
                    doc_save(g_doc, "offline_doc.dat");
                } else if (offline_count > 0) {
                    flush_offline_queue();
                }
                break;

            /* movement */
            case KEY_LEFT:  move_cursor_left();  g_selecting = 0; break;
            case KEY_RIGHT: move_cursor_right(); g_selecting = 0; break;
            case KEY_UP:    move_cursor_up();    g_selecting = 0; break;
            case KEY_DOWN:  move_cursor_down();  g_selecting = 0; break;
            case KEY_HOME:  handle_home();       g_selecting = 0; break;
            case KEY_END:   handle_end();        g_selecting = 0; break;
            case KEY_PPAGE: handle_pgup();       g_selecting = 0; break;
            case KEY_NPAGE: handle_pgdn();       g_selecting = 0; break;

            /* shift+arrows for selection */
            case KEY_SLEFT:
                if (!g_selecting) { g_sel_start = g_cursor; g_selecting = 1; }
                move_cursor_left();
                g_sel_end = g_cursor;
                break;
            case KEY_SRIGHT:
                if (!g_selecting) { g_sel_start = g_cursor; g_selecting = 1; }
                move_cursor_right();
                g_sel_end = g_cursor;
                break;

            /* editing */
            case KEY_BACKSPACE:
            case 127:
            case 8:
                handle_backspace(); break;

            case KEY_DC:
                handle_delete_key(); break;

            case '\n':
            case KEY_ENTER:
                handle_enter(); break;

            case '\t':
                handle_char('\t'); break;

            /* format toggles */
            case 2:  toggle_format(FMT_BOLD);      break; /* Ctrl-B */
            case 6:  toggle_format(FMT_ITALIC);    break; /* Ctrl-F for Italic */
            case 21: toggle_format(FMT_UNDERLINE); break; /* Ctrl-U */
            case 11: toggle_format(FMT_CODE);      break; /* Ctrl-K */

            /* select all / cut */
            case 1:  select_all(); break; /* Ctrl-A */
            case 24: do_cut();     break; /* Ctrl-X */

            default:
                if (ch >= 32 && ch < 256) handle_char(ch);
                break;
        }
    }

    /* cleanup */
    endwin();
    if (g_connected) {
        doc_save(g_doc, DOC_FILE);
        close(g_sock);
    }
    doc_destroy(g_doc);
    printf("Goodbye!\n");
    return 0;
}
