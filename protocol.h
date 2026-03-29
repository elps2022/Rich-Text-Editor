#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdint.h>

#define MAX_USERNAME    32
#define MAX_PASSWORD    64
#define MAX_TOKEN       64
#define MAX_CONTENT     4096
#define MAX_CLIENTS     32
#define SERVER_PORT     9090
#define DOC_FILE        "document.dat"
#define USERS_FILE      "users.txt"
#define VERSION_FILE    "versions.dat"

/* ── Message types ─────────────────────────────────────────── */
typedef enum {
    MSG_AUTH_REQ    = 1,   /* client → server: login */
    MSG_AUTH_OK     = 2,   /* server → client: token */
    MSG_AUTH_FAIL   = 3,   /* server → client: bad creds */

    MSG_OP_INSERT   = 10,  /* client → server → all: insert text */
    MSG_OP_DELETE   = 11,  /* client → server → all: delete chars */
    MSG_OP_FORMAT   = 12,  /* client → server → all: toggle format */

    MSG_CURSOR      = 20,  /* client → server → all: cursor pos */
    MSG_FULL_DOC    = 21,  /* server → client: full document on join */

    MSG_USER_JOIN   = 30,  /* server → all: user joined */
    MSG_USER_LEAVE  = 31,  /* server → all: user left */

    MSG_PING        = 40,
    MSG_PONG        = 41,

    MSG_OFFLINE_OPS = 50,  /* client → server: batch of offline ops */
    MSG_CONFLICT_OK = 51,  /* server → client: offline ops accepted */
    MSG_CONFLICT_REJECT = 52, /* server → client: conflict, here's real doc */

    MSG_VERSION_LIST   = 60, /* client → server: list versions */
    MSG_VERSION_LIST_R = 61, /* server → client: version list response */
    MSG_VERSION_RESTORE= 62, /* client → server: restore to version #N */
} MsgType;

/* ── Format flags (bitmask) ────────────────────────────────── */
#define FMT_BOLD      0x01
#define FMT_ITALIC    0x02
#define FMT_UNDERLINE 0x04
#define FMT_CODE      0x08

/* ── Wire message header (fixed-size prefix) ───────────────── */
typedef struct {
    uint32_t type;          /* MsgType */
    uint32_t length;        /* payload bytes that follow */
    uint32_t client_id;     /* sender's assigned ID (0 = server) */
    uint32_t seq;           /* sequence number for ordering */
} MsgHeader;

/* ── Payloads ──────────────────────────────────────────────── */

typedef struct {
    char username[MAX_USERNAME];
    char password[MAX_PASSWORD];
} PayloadAuthReq;

typedef struct {
    char token[MAX_TOKEN];
    uint32_t client_id;
    uint8_t can_write;      /* 1 = read+write, 0 = read-only */
} PayloadAuthOk;

typedef struct {
    uint32_t position;      /* byte offset in document */
    uint32_t length;        /* bytes to insert */
    uint8_t  format;        /* format flags at insert point */
    char     content[MAX_CONTENT];
} PayloadInsert;

typedef struct {
    uint32_t position;      /* byte offset */
    uint32_t length;        /* bytes to delete */
} PayloadDelete;

typedef struct {
    uint32_t start;
    uint32_t end;
    uint8_t  format_mask;   /* which bits to toggle */
} PayloadFormat;

typedef struct {
    uint32_t position;      /* cursor byte offset */
    uint32_t sel_start;
    uint32_t sel_end;
    char     username[MAX_USERNAME];
} PayloadCursor;

typedef struct {
    uint32_t doc_length;
    uint32_t version;
    char     content[0];    /* flexible array: doc_length bytes follow */
} PayloadFullDoc;

typedef struct {
    char username[MAX_USERNAME];
    uint32_t client_id;
    uint8_t  can_write;
} PayloadUserJoin;

typedef struct {
    uint32_t client_id;
    char     username[MAX_USERNAME];
} PayloadUserLeave;

/* Offline op – stored in a queue on client, sent as batch */
typedef struct {
    uint32_t type;   /* MSG_OP_INSERT or MSG_OP_DELETE */
    uint32_t seq;
    union {
        PayloadInsert ins;
        PayloadDelete del;
    };
} OfflineOp;

#define MAX_OFFLINE_OPS 256

typedef struct {
    uint32_t   count;
    uint32_t   base_version;  /* doc version when offline started */
    OfflineOp  ops[MAX_OFFLINE_OPS];
} PayloadOfflineOps;

/* Version history */
#define MAX_VERSIONS 64

typedef struct {
    uint64_t timestamp;
    uint32_t doc_version;
    char     author[MAX_USERNAME];
} VersionEntry;

typedef struct {
    uint32_t     count;
    VersionEntry entries[MAX_VERSIONS];
} PayloadVersionList;

typedef struct {
    uint32_t index;  /* which version to restore */
} PayloadVersionRestore;

#endif /* PROTOCOL_H */
