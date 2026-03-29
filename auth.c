#include "auth.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

/* ── Minimal SHA-256 (RFC 6234, no external deps) ───────────*/

#define ROTR(x,n) (((x) >> (n)) | ((x) << (32-(n))))
static const uint32_t K[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,
    0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
    0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
    0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,
    0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,
    0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
    0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
    0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,
    0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,
    0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
    0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};

void sha256_hex(const char *data, size_t len, char out[65]) {
    uint32_t h[8] = {
        0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,
        0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19
    };
    /* pad */
    size_t   total  = ((len + 8) / 64 + 1) * 64;
    uint8_t *msg    = calloc(1, total);
    memcpy(msg, data, len);
    msg[len] = 0x80;
    uint64_t bits   = (uint64_t)len * 8;
    for (int i = 0; i < 8; i++)
        msg[total - 1 - i] = (uint8_t)(bits >> (8 * i));

    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            w[i]  = (uint32_t)msg[off + i*4    ] << 24;
            w[i] |= (uint32_t)msg[off + i*4 + 1] << 16;
            w[i] |= (uint32_t)msg[off + i*4 + 2] << 8;
            w[i] |= (uint32_t)msg[off + i*4 + 3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = ROTR(w[i-15],7) ^ ROTR(w[i-15],18) ^ (w[i-15]>>3);
            uint32_t s1 = ROTR(w[i-2],17) ^ ROTR(w[i-2],19)  ^ (w[i-2]>>10);
            w[i] = w[i-16] + s0 + w[i-7] + s1;
        }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],
                 e=h[4],f=h[5],g=h[6],hh=h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1  = ROTR(e,6)^ROTR(e,11)^ROTR(e,25);
            uint32_t ch  = (e&f)^(~e&g);
            uint32_t t1  = hh + S1 + ch + K[i] + w[i];
            uint32_t S0  = ROTR(a,2)^ROTR(a,13)^ROTR(a,22);
            uint32_t maj = (a&b)^(a&c)^(b&c);
            uint32_t t2  = S0 + maj;
            hh=g; g=f; f=e; e=d+t1;
            d=c;  c=b; b=a; a=t1+t2;
        }
        h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d;
        h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
    }
    free(msg);
    snprintf(out, 65,
        "%08x%08x%08x%08x%08x%08x%08x%08x",
        h[0],h[1],h[2],h[3],h[4],h[5],h[6],h[7]);
}

/* ── Token store ────────────────────────────────────────────*/

#define MAX_SESSIONS 64

static AuthSession sessions[MAX_SESSIONS];
static pthread_mutex_t sess_lock = PTHREAD_MUTEX_INITIALIZER;
static char users_path[256];

int auth_init(const char *users_file) {
    strncpy(users_path, users_file, sizeof users_path - 1);
    memset(sessions, 0, sizeof sessions);

    /* create default admin user if file doesn't exist */
    FILE *f = fopen(users_file, "r");
    if (!f) {
        f = fopen(users_file, "w");
        if (!f) return -1;
        char hash[65];
        sha256_hex("admin", 5, hash);
        fprintf(f, "admin:%s:rw\n", hash);
        sha256_hex("guest", 5, hash);
        fprintf(f, "guest:%s:r\n", hash);
        fclose(f);
        fprintf(stderr, "[auth] Created default users: admin/admin (rw), guest/guest (r)\n");
    } else {
        fclose(f);
    }
    return 0;
}

static void _gen_token(const char *username, char out[MAX_TOKEN]) {
    char buf[256];
    char hash[65];
    snprintf(buf, sizeof buf, "%s:%ld:%d", username, time(NULL), rand());
    sha256_hex(buf, strlen(buf), hash);
    strncpy(out, hash, MAX_TOKEN - 1);
    out[MAX_TOKEN - 1] = 0;
}

int auth_login(const char *username, const char *password, AuthSession *out) {
    char hash[65];
    sha256_hex(password, strlen(password), hash);

    FILE *f = fopen(users_path, "r");
    if (!f) return -1;

    char line[256], u[MAX_USERNAME], h[65], perm[4];
    int found = 0;
    uint8_t can_write = 0;

    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\n")] = 0;
        if (sscanf(line, "%31[^:]:%64[^:]:%3s", u, h, perm) != 3) continue;
        if (strcmp(u, username) == 0 && strcmp(h, hash) == 0) {
            found     = 1;
            can_write = (strchr(perm, 'w') != NULL) ? 1 : 0;
            break;
        }
    }
    fclose(f);
    if (!found) return -1;

    pthread_mutex_lock(&sess_lock);
    /* find free slot */
    int slot = -1;
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (!sessions[i].valid) { slot = i; break; }
    }
    if (slot < 0) { pthread_mutex_unlock(&sess_lock); return -1; }

    strncpy(sessions[slot].username, username, MAX_USERNAME - 1);
    _gen_token(username, sessions[slot].token);
    sessions[slot].can_write = can_write;
    sessions[slot].valid     = 1;
    *out = sessions[slot];
    pthread_mutex_unlock(&sess_lock);
    return 0;
}

int auth_check_token(const char *token, AuthSession *out) {
    pthread_mutex_lock(&sess_lock);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (sessions[i].valid && strcmp(sessions[i].token, token) == 0) {
            if (out) *out = sessions[i];
            pthread_mutex_unlock(&sess_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&sess_lock);
    return -1;
}

void auth_logout(const char *token) {
    pthread_mutex_lock(&sess_lock);
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (sessions[i].valid && strcmp(sessions[i].token, token) == 0) {
            memset(&sessions[i], 0, sizeof sessions[i]);
            break;
        }
    }
    pthread_mutex_unlock(&sess_lock);
}

int auth_add_user(const char *username, const char *password, int can_write) {
    char hash[65];
    sha256_hex(password, strlen(password), hash);
    FILE *f = fopen(users_path, "a");
    if (!f) return -1;
    fprintf(f, "%s:%s:%s\n", username, hash, can_write ? "rw" : "r");
    fclose(f);
    return 0;
}
