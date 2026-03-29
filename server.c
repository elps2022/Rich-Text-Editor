#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <time.h>

#include "protocol.h"
#include "document.h"
#include "auth.h"

/* ── Client state ───────────────────────────────────────────*/

typedef struct {
    int      fd;
    uint32_t id;
    int      authenticated;
    uint8_t  can_write;
    char     username[MAX_USERNAME];
    char     token[MAX_TOKEN];

    /* cursor info */
    uint32_t cursor_pos;
    uint32_t sel_start;
    uint32_t sel_end;

    /* read buffer */
    uint8_t  rbuf[sizeof(MsgHeader) + sizeof(PayloadOfflineOps)];
    size_t   rbuf_len;
} Client;

/* ── Globals ─────────────────────────────────────────────────*/

static Client    clients[MAX_CLIENTS];
static int       client_count = 0;
static pthread_mutex_t doc_lock  = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t net_lock  = PTHREAD_MUTEX_INITIALIZER;
static Document *g_doc   = NULL;
static uint32_t  g_seq   = 0;
static int       g_epoll = -1;
static int       g_lsock = -1;
static volatile int running = 1;

/* ── Network helpers ─────────────────────────────────────────*/

static int send_all(int fd, const void *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t r = send(fd, (const char *)buf + sent, len - sent, MSG_NOSIGNAL);
        if (r <= 0) return -1;
        sent += r;
    }
    return 0;
}

static int send_msg(int fd, uint32_t type, uint32_t client_id,
                    const void *payload, uint32_t plen) {
    MsgHeader hdr = { htonl(type), htonl(plen), htonl(client_id), htonl(++g_seq) };
    if (send_all(fd, &hdr, sizeof hdr) < 0) return -1;
    if (plen && send_all(fd, payload, plen) < 0) return -1;
    return 0;
}

static void broadcast(uint32_t type, uint32_t sender_id,
                      const void *payload, uint32_t plen) {
    pthread_mutex_lock(&net_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd > 0 && clients[i].authenticated)
            send_msg(clients[i].fd, type, sender_id, payload, plen);
    }
    pthread_mutex_unlock(&net_lock);
}

static void broadcast_except(int except_fd, uint32_t type, uint32_t sender_id,
                              const void *payload, uint32_t plen) {
    pthread_mutex_lock(&net_lock);
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd > 0 && clients[i].fd != except_fd
            && clients[i].authenticated)
            send_msg(clients[i].fd, type, sender_id, payload, plen);
    }
    pthread_mutex_unlock(&net_lock);
}

/* ── Client lookup ───────────────────────────────────────────*/

static Client *find_client_fd(int fd) {
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd == fd) return &clients[i];
    return NULL;
}

static Client *alloc_client(int fd) {
    for (int i = 0; i < MAX_CLIENTS; i++) {
        if (clients[i].fd == 0) {
            memset(&clients[i], 0, sizeof clients[i]);
            clients[i].fd = fd;
            clients[i].id = (uint32_t)(i + 1);
            client_count++;
            return &clients[i];
        }
    }
    return NULL;
}

static void free_client(Client *c) {
    if (!c) return;
    if (c->authenticated) {
        auth_logout(c->token);
        PayloadUserLeave lv;
        lv.client_id = htonl(c->id);
        strncpy(lv.username, c->username, MAX_USERNAME);
        broadcast(MSG_USER_LEAVE, 0, &lv, sizeof lv);
        fprintf(stderr, "[server] %s disconnected\n", c->username);
    }
    close(c->fd);
    c->fd = 0;
    client_count--;
}

/* ── Message handlers ────────────────────────────────────────*/

static void handle_auth(Client *c, const uint8_t *payload, uint32_t len) {
    if (len < sizeof(PayloadAuthReq)) return;
    PayloadAuthReq *req = (PayloadAuthReq *)payload;
    req->username[MAX_USERNAME-1] = 0;
    req->password[MAX_PASSWORD-1] = 0;

    AuthSession sess;
    if (auth_login(req->username, req->password, &sess) < 0) {
        send_msg(c->fd, MSG_AUTH_FAIL, 0, NULL, 0);
        fprintf(stderr, "[auth] Failed login: %s\n", req->username);
        return;
    }

    strncpy(c->username, sess.username, MAX_USERNAME);
    strncpy(c->token, sess.token, MAX_TOKEN);
    c->can_write     = sess.can_write;
    c->authenticated = 1;

    /* send token back */
    PayloadAuthOk ok;
    strncpy(ok.token, sess.token, MAX_TOKEN);
    ok.client_id = htonl(c->id);
    ok.can_write = c->can_write;
    send_msg(c->fd, MSG_AUTH_OK, 0, &ok, sizeof ok);

    /* send full document */
    pthread_mutex_lock(&doc_lock);
    size_t dlen;
    char *flat = doc_flatten(g_doc, &dlen);
    uint8_t *ffmt = doc_flatten_fmt(g_doc, NULL);
    uint32_t ver  = (uint32_t)g_doc->version;
    pthread_mutex_unlock(&doc_lock);

    /* PayloadFullDoc is variable length: header + text + fmt */
    size_t total = sizeof(PayloadFullDoc) + dlen + dlen;
    uint8_t *buf = malloc(total);
    PayloadFullDoc *fdoc = (PayloadFullDoc *)buf;
    fdoc->doc_length = htonl((uint32_t)dlen);
    fdoc->version    = htonl(ver);
    memcpy(buf + sizeof(PayloadFullDoc), flat, dlen);
    memcpy(buf + sizeof(PayloadFullDoc) + dlen, ffmt, dlen);
    send_msg(c->fd, MSG_FULL_DOC, 0, buf, (uint32_t)total);
    free(buf); free(flat); free(ffmt);

    /* announce to others */
    PayloadUserJoin jn;
    jn.client_id = htonl(c->id);
    jn.can_write = c->can_write;
    strncpy(jn.username, c->username, MAX_USERNAME);
    broadcast_except(c->fd, MSG_USER_JOIN, 0, &jn, sizeof jn);

    fprintf(stderr, "[server] %s joined (%s)\n",
            c->username, c->can_write ? "rw" : "ro");
}

static void handle_insert(Client *c, const uint8_t *payload, uint32_t len) {
    if (!c->can_write) return;
    if (len < sizeof(PayloadInsert)) return;
    PayloadInsert *ins = (PayloadInsert *)payload;

    uint32_t pos  = ntohl(ins->position);
    uint32_t tlen = ntohl(ins->length);
    if (tlen == 0 || tlen > MAX_CONTENT) return;

    pthread_mutex_lock(&doc_lock);
    doc_insert(g_doc, pos, ins->content, tlen, ins->format);
    doc_save(g_doc, DOC_FILE);
    pthread_mutex_unlock(&doc_lock);

    /* forward to all (including sender for ack) */
    broadcast(MSG_OP_INSERT, c->id, payload, len);
}

static void handle_delete(Client *c, const uint8_t *payload, uint32_t len) {
    if (!c->can_write) return;
    if (len < sizeof(PayloadDelete)) return;
    PayloadDelete *del = (PayloadDelete *)payload;

    uint32_t pos  = ntohl(del->position);
    uint32_t dlen = ntohl(del->length);
    if (dlen == 0) return;

    pthread_mutex_lock(&doc_lock);
    doc_delete(g_doc, pos, dlen);
    doc_save(g_doc, DOC_FILE);
    pthread_mutex_unlock(&doc_lock);

    broadcast(MSG_OP_DELETE, c->id, payload, len);
}

static void handle_format(Client *c, const uint8_t *payload, uint32_t len) {
    if (!c->can_write) return;
    if (len < sizeof(PayloadFormat)) return;
    PayloadFormat *fmt = (PayloadFormat *)payload;

    pthread_mutex_lock(&doc_lock);
    doc_format(g_doc, ntohl(fmt->start), ntohl(fmt->end), fmt->format_mask);
    doc_save(g_doc, DOC_FILE);
    pthread_mutex_unlock(&doc_lock);

    broadcast(MSG_OP_FORMAT, c->id, payload, len);
}

static void handle_cursor(Client *c, const uint8_t *payload, uint32_t len) {
    if (len < sizeof(PayloadCursor)) return;
    PayloadCursor *cur = (PayloadCursor *)payload;
    c->cursor_pos = ntohl(cur->position);
    c->sel_start  = ntohl(cur->sel_start);
    c->sel_end    = ntohl(cur->sel_end);

    /* fill in username and forward */
    PayloadCursor fwd = *cur;
    strncpy(fwd.username, c->username, MAX_USERNAME);
    broadcast_except(c->fd, MSG_CURSOR, c->id, &fwd, sizeof fwd);
}

static void handle_offline_ops(Client *c, const uint8_t *payload, uint32_t len) {
    if (!c->can_write) return;
    if (len < offsetof(PayloadOfflineOps, ops)) return;
    PayloadOfflineOps *ops = (PayloadOfflineOps *)payload;
    uint32_t count = ntohl(ops->count);
    uint32_t base  = ntohl(ops->base_version);

    pthread_mutex_lock(&doc_lock);
    uint32_t cur_ver = (uint32_t)g_doc->version;

    if (base == cur_ver) {
        /* clean apply */
        for (uint32_t i = 0; i < count && i < MAX_OFFLINE_OPS; i++) {
            OfflineOp *op = &ops->ops[i];
            if (ntohl(op->type) == MSG_OP_INSERT) {
                uint32_t pos  = ntohl(op->ins.position);
                uint32_t tlen = ntohl(op->ins.length);
                doc_insert(g_doc, pos, op->ins.content, tlen, op->ins.format);
                /* broadcast each op */
                PayloadInsert pi = op->ins;
                broadcast(MSG_OP_INSERT, c->id, &pi, sizeof pi);
            } else {
                uint32_t pos  = ntohl(op->del.position);
                uint32_t dlen = ntohl(op->del.length);
                doc_delete(g_doc, pos, dlen);
                PayloadDelete pd = op->del;
                broadcast(MSG_OP_DELETE, c->id, &pd, sizeof pd);
            }
        }
        doc_save(g_doc, DOC_FILE);
        pthread_mutex_unlock(&doc_lock);
        send_msg(c->fd, MSG_CONFLICT_OK, 0, NULL, 0);
    } else {
        /* version mismatch: send full doc back */
        size_t dlen;
        char *flat   = doc_flatten(g_doc, &dlen);
        uint8_t *fmt = doc_flatten_fmt(g_doc, NULL);
        uint32_t ver = (uint32_t)g_doc->version;
        pthread_mutex_unlock(&doc_lock);

        size_t total = sizeof(PayloadFullDoc) + dlen * 2;
        uint8_t *buf = malloc(total);
        PayloadFullDoc *fd2 = (PayloadFullDoc *)buf;
        fd2->doc_length = htonl((uint32_t)dlen);
        fd2->version    = htonl(ver);
        memcpy(buf + sizeof(PayloadFullDoc), flat, dlen);
        memcpy(buf + sizeof(PayloadFullDoc) + dlen, fmt, dlen);
        send_msg(c->fd, MSG_CONFLICT_REJECT, 0, buf, (uint32_t)total);
        free(buf); free(flat); free(fmt);
    }
}

static void handle_version_list(Client *c) {
    time_t   times[MAX_VERSIONS];
    char     authors[MAX_VERSIONS][MAX_USERNAME];
    uint32_t versions[MAX_VERSIONS];

    int n = doc_list_versions(VERSION_FILE, times, authors, versions, MAX_VERSIONS);

    PayloadVersionList resp;
    resp.count = htonl((uint32_t)n);
    for (int i = 0; i < n; i++) {
        resp.entries[i].timestamp   = (uint64_t)times[i];
        resp.entries[i].doc_version = htonl(versions[i]);
        strncpy(resp.entries[i].author, authors[i], MAX_USERNAME - 1);
    }
    send_msg(c->fd, MSG_VERSION_LIST_R, 0, &resp,
             (uint32_t)(sizeof(uint32_t) + n * sizeof(VersionEntry)));
}

static void handle_version_restore(Client *c, const uint8_t *payload, uint32_t len) {
    if (!c->can_write) return;
    if (len < sizeof(PayloadVersionRestore)) return;
    PayloadVersionRestore *req = (PayloadVersionRestore *)payload;
    int index = (int)ntohl(req->index);

    pthread_mutex_lock(&doc_lock);
    if (doc_restore_version(g_doc, VERSION_FILE, index) == 0) {
        doc_save(g_doc, DOC_FILE);
        /* broadcast full doc to everyone */
        size_t dlen;
        char    *flat = doc_flatten(g_doc, &dlen);
        uint8_t *fmt  = doc_flatten_fmt(g_doc, NULL);
        uint32_t ver  = (uint32_t)g_doc->version;

        size_t total = sizeof(PayloadFullDoc) + dlen * 2;
        uint8_t *buf = malloc(total);
        PayloadFullDoc *fd2 = (PayloadFullDoc *)buf;
        fd2->doc_length = htonl((uint32_t)dlen);
        fd2->version    = htonl(ver);
        memcpy(buf + sizeof(PayloadFullDoc), flat, dlen);
        memcpy(buf + sizeof(PayloadFullDoc) + dlen, fmt, dlen);
        pthread_mutex_unlock(&doc_lock);

        broadcast(MSG_FULL_DOC, 0, buf, (uint32_t)total);
        free(buf); free(flat); free(fmt);
        fprintf(stderr, "[server] restored to version index %d by %s\n",
                index, c->username);
    } else {
        pthread_mutex_unlock(&doc_lock);
    }
}

static void process_client_data(Client *c) {
    /* drain socket into rbuf */
    while (1) {
        ssize_t r = recv(c->fd,
                         c->rbuf + c->rbuf_len,
                         sizeof(c->rbuf) - c->rbuf_len, 0);
        if (r == 0) { free_client(c); return; }
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            free_client(c); return;
        }
        c->rbuf_len += r;
    }

    /* parse as many complete messages as possible */
    while (c->rbuf_len >= sizeof(MsgHeader)) {
        MsgHeader *hdr = (MsgHeader *)c->rbuf;
        uint32_t type  = ntohl(hdr->type);
        uint32_t plen  = ntohl(hdr->length);

        if (c->rbuf_len < sizeof(MsgHeader) + plen) break; /* wait for rest */

        uint8_t *payload = c->rbuf + sizeof(MsgHeader);

        if (!c->authenticated && type != MSG_AUTH_REQ) {
            /* drop unauthenticated messages */
        } else {
            switch (type) {
                case MSG_AUTH_REQ:    handle_auth(c, payload, plen);         break;
                case MSG_OP_INSERT:   handle_insert(c, payload, plen);       break;
                case MSG_OP_DELETE:   handle_delete(c, payload, plen);       break;
                case MSG_OP_FORMAT:   handle_format(c, payload, plen);       break;
                case MSG_CURSOR:      handle_cursor(c, payload, plen);       break;
                case MSG_OFFLINE_OPS:       handle_offline_ops(c, payload, plen);    break;
                case MSG_PING:              send_msg(c->fd, MSG_PONG, 0, NULL, 0);   break;
                case MSG_VERSION_LIST:      handle_version_list(c);                  break;
                case MSG_VERSION_RESTORE:   handle_version_restore(c, payload, plen);break;
                default: break;
            }
        }

        /* consume message from buffer */
        size_t consumed = sizeof(MsgHeader) + plen;
        memmove(c->rbuf, c->rbuf + consumed, c->rbuf_len - consumed);
        c->rbuf_len -= consumed;
    }
}

/* ── Autosave thread ─────────────────────────────────────────*/

static void *autosave_thread(void *arg) {
    (void)arg;
    while (running) {
        sleep(30);
        pthread_mutex_lock(&doc_lock);
        if (g_doc) {
            doc_save(g_doc, DOC_FILE);
            doc_save_version(g_doc, VERSION_FILE, "autosave");
        }
        pthread_mutex_unlock(&doc_lock);
        fprintf(stderr, "[server] autosave ok (v%u)\n", (unsigned)g_doc->version);
    }
    return NULL;
}

/* ── Main ────────────────────────────────────────────────────*/

static void sig_handler(int s) { (void)s; running = 0; }

int main(void) {
    signal(SIGINT,  sig_handler);
    signal(SIGTERM, sig_handler);
    signal(SIGPIPE, SIG_IGN);

    srand((unsigned)time(NULL));

    /* init auth */
    if (auth_init(USERS_FILE) < 0) {
        fprintf(stderr, "auth_init failed\n"); return 1;
    }

    /* init document */
    g_doc = doc_create();
    if (!g_doc) { fprintf(stderr, "doc_create failed\n"); return 1; }
    if (doc_load(g_doc, DOC_FILE) == 0)
        fprintf(stderr, "[server] loaded %s (v%u)\n", DOC_FILE, (unsigned)g_doc->version);
    else
        fprintf(stderr, "[server] starting fresh document\n");

    /* listen socket */
    g_lsock = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(g_lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof opt);
    fcntl(g_lsock, F_SETFL, O_NONBLOCK);

    struct sockaddr_in addr = {
        .sin_family      = AF_INET,
        .sin_port        = htons(SERVER_PORT),
        .sin_addr.s_addr = INADDR_ANY
    };
    if (bind(g_lsock, (struct sockaddr *)&addr, sizeof addr) < 0) {
        perror("bind"); return 1;
    }
    listen(g_lsock, 16);

    /* epoll */
    g_epoll = epoll_create1(0);
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = g_lsock };
    epoll_ctl(g_epoll, EPOLL_CTL_ADD, g_lsock, &ev);

    /* autosave thread */
    pthread_t save_tid;
    pthread_create(&save_tid, NULL, autosave_thread, NULL);

    fprintf(stderr, "[server] listening on port %d\n", SERVER_PORT);

    struct epoll_event events[64];
    while (running) {
        int n = epoll_wait(g_epoll, events, 64, 1000);
        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            if (fd == g_lsock) {
                /* new connection */
                struct sockaddr_in caddr;
                socklen_t clen = sizeof caddr;
                int cfd = accept(g_lsock, (struct sockaddr *)&caddr, &clen);
                if (cfd < 0) continue;
                fcntl(cfd, F_SETFL, O_NONBLOCK);

                Client *c = alloc_client(cfd);
                if (!c) { close(cfd); continue; }

                struct epoll_event cev = { .events = EPOLLIN | EPOLLET, .data.fd = cfd };
                epoll_ctl(g_epoll, EPOLL_CTL_ADD, cfd, &cev);
                fprintf(stderr, "[server] new connection from %s (fd=%d)\n",
                        inet_ntoa(caddr.sin_addr), cfd);
            } else {
                Client *c = find_client_fd(fd);
                if (c) process_client_data(c);
            }
        }
    }

    /* cleanup */
    pthread_cancel(save_tid);
    pthread_join(save_tid, NULL);
    pthread_mutex_lock(&doc_lock);
    doc_save(g_doc, DOC_FILE);
    doc_destroy(g_doc);
    pthread_mutex_unlock(&doc_lock);
    close(g_lsock);
    close(g_epoll);
    fprintf(stderr, "[server] shutdown\n");
    return 0;
}
