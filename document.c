#include "document.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <ctype.h>

/* ── helpers ────────────────────────────────────────────────*/

static size_t _real(const Document *d, size_t logical) {
    /* convert logical index → physical index in buf */
    if (logical < d->gap_start) return logical;
    return logical + (d->gap_end - d->gap_start);
}

static int _ensure_gap(Document *d, size_t needed) {
    size_t gap_size = d->gap_end - d->gap_start;
    if (gap_size >= needed) return 0;

    size_t extra   = needed + GAP_MIN;
    size_t new_cap = d->capacity + extra;
    char    *nb = realloc(d->buf, new_cap);
    uint8_t *nf = realloc(d->fmt, new_cap);
    if (!nb || !nf) return -1;
    d->buf = nb; d->fmt = nf;

    /* shift everything after gap_end right by extra */
    size_t tail = d->capacity - d->gap_end;
    memmove(d->buf + d->gap_end + extra, d->buf + d->gap_end, tail);
    memmove(d->fmt + d->gap_end + extra, d->fmt + d->gap_end, tail);
    d->gap_end  += extra;
    d->capacity  = new_cap;
    return 0;
}

static void _move_gap(Document *d, size_t pos) {
    if (pos == d->gap_start) return;
    size_t gap_size = d->gap_end - d->gap_start;

    if (pos < d->gap_start) {
        size_t delta = d->gap_start - pos;
        memmove(d->buf + d->gap_end - delta, d->buf + pos, delta);
        memmove(d->fmt + d->gap_end - delta, d->fmt + pos, delta);
        d->gap_start -= delta;
        d->gap_end   -= delta;
    } else {
        /* pos > gap_start (logical), physical pos = pos + gap_size */
        size_t phys_pos = pos + gap_size;
        size_t delta    = phys_pos - d->gap_end;
        memmove(d->buf + d->gap_start, d->buf + d->gap_end, delta);
        memmove(d->fmt + d->gap_start, d->fmt + d->gap_end, delta);
        d->gap_start += delta;
        d->gap_end   += delta;
    }
}

/* ── lifecycle ──────────────────────────────────────────────*/

Document *doc_create(void) {
    Document *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->buf      = malloc(INITIAL_CAP);
    d->fmt      = malloc(INITIAL_CAP);
    if (!d->buf || !d->fmt) { free(d->buf); free(d->fmt); free(d); return NULL; }
    d->gap_start = 0;
    d->gap_end   = INITIAL_CAP;
    d->capacity  = INITIAL_CAP;
    d->version   = 0;
    return d;
}

void doc_destroy(Document *d) {
    if (!d) return;
    free(d->buf);
    free(d->fmt);
    free(d);
}

/* ── core ops ───────────────────────────────────────────────*/

int doc_insert(Document *d, size_t pos, const char *text, size_t len, uint8_t fmt) {
    if (!d || !text || len == 0) return -1;
    size_t doc_len = doc_length(d);
    if (pos > doc_len) pos = doc_len;

    if (_ensure_gap(d, len) < 0) return -1;
    _move_gap(d, pos);

    memcpy(d->buf + d->gap_start, text, len);
    memset(d->fmt + d->gap_start, fmt,  len);
    d->gap_start += len;
    d->version++;
    return 0;
}

int doc_delete(Document *d, size_t pos, size_t len) {
    if (!d || len == 0) return -1;
    size_t doc_len = doc_length(d);
    if (pos >= doc_len) return -1;
    if (pos + len > doc_len) len = doc_len - pos;

    _move_gap(d, pos);
    /* just widen the gap */
    d->gap_end += len;
    d->version++;
    return 0;
}

void doc_format(Document *d, size_t start, size_t end, uint8_t mask) {
    if (!d || start >= end) return;
    size_t len = doc_length(d);
    if (end > len) end = len;
    for (size_t i = start; i < end; i++) {
        size_t p = _real(d, i);
        d->fmt[p] ^= mask;
    }
    d->version++;
}

/* ── query ──────────────────────────────────────────────────*/

size_t doc_length(const Document *d) {
    return d->capacity - (d->gap_end - d->gap_start);
}

char doc_char_at(const Document *d, size_t pos) {
    return d->buf[_real(d, pos)];
}

uint8_t doc_fmt_at(const Document *d, size_t pos) {
    return d->fmt[_real(d, pos)];
}

char *doc_flatten(const Document *d, size_t *out_len) {
    size_t len = doc_length(d);
    char *flat = malloc(len + 1);
    if (!flat) return NULL;
    memcpy(flat, d->buf, d->gap_start);
    memcpy(flat + d->gap_start, d->buf + d->gap_end,
           d->capacity - d->gap_end);
    flat[len] = '\0';
    if (out_len) *out_len = len;
    return flat;
}

uint8_t *doc_flatten_fmt(const Document *d, size_t *out_len) {
    size_t len = doc_length(d);
    uint8_t *flat = malloc(len);
    if (!flat) return NULL;
    memcpy(flat, d->fmt, d->gap_start);
    memcpy(flat + d->gap_start, d->fmt + d->gap_end,
           d->capacity - d->gap_end);
    if (out_len) *out_len = len;
    return flat;
}

/* ── persistence ────────────────────────────────────────────*/
/*
 * File format:
 *   [4 bytes: version][4 bytes: length][length bytes: text][length bytes: fmt]
 */

int doc_save(const Document *d, const char *path) {
    FILE *f = fopen(path, "wb");
    if (!f) return -1;

    size_t len  = doc_length(d);
    uint32_t v  = (uint32_t)d->version;
    uint32_t l  = (uint32_t)len;

    char    *text = doc_flatten(d, NULL);
    uint8_t *fmt  = doc_flatten_fmt(d, NULL);

    fwrite(&v,    4, 1,   f);
    fwrite(&l,    4, 1,   f);
    fwrite(text,  1, len, f);
    fwrite(fmt,   1, len, f);

    free(text); free(fmt);
    fclose(f);
    return 0;
}

int doc_load(Document *d, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    uint32_t v, l;
    if (fread(&v, 4, 1, f) != 1) { fclose(f); return -1; }
    if (fread(&l, 4, 1, f) != 1) { fclose(f); return -1; }

    char    *text = malloc(l + 1);
    uint8_t *fmt  = malloc(l + 1);
    if (!text || !fmt) { free(text); free(fmt); fclose(f); return -1; }

    if (fread(text, 1, l, f) != l) { free(text); free(fmt); fclose(f); return -1; }
    if (fread(fmt,  1, l, f) != l) { free(text); free(fmt); fclose(f); return -1; }
    fclose(f);

    /* re-init gap buffer */
    free(d->buf); free(d->fmt);
    d->capacity  = l + INITIAL_CAP;
    d->buf       = malloc(d->capacity);
    d->fmt       = malloc(d->capacity);
    d->gap_start = 0;
    d->gap_end   = d->capacity;
    d->version   = (size_t)v;

    doc_insert(d, 0, text, l, 0); /* fmt is overwritten below */
    for (size_t i = 0; i < l; i++) {
        size_t p = _real(d, i);
        d->fmt[p] = fmt[i];
    }
    free(text); free(fmt);
    return 0;
}

/* ── statistics ─────────────────────────────────────────────*/

DocStats doc_stats(const Document *d) {
    DocStats s = {0, 0, 1};
    size_t len = doc_length(d);
    int in_word = 0;
    for (size_t i = 0; i < len; i++) {
        char c = doc_char_at(d, i);
        s.chars++;
        if (c == '\n') s.lines++;
        if (isspace((unsigned char)c)) {
            in_word = 0;
        } else if (!in_word) {
            in_word = 1;
            s.words++;
        }
    }
    return s;
}

/* ── Version history ─────────────────────────────────────────
 *
 * History file format (append-only):
 *   Per snapshot:
 *     [8B: time_t timestamp]
 *     [4B: uint32_t doc version]
 *     [4B: uint32_t doc length]
 *     [32B: author username]
 *     [length bytes: text]
 *     [length bytes: fmt]
 *     [4B: magic 0xCAFEBABE]   <- integrity sentinel
 * ──────────────────────────────────────────────────────────*/

#define HIST_MAGIC 0xCAFEBABEu
#define HIST_MAX_AUTHOR 32

int doc_save_version(const Document *d, const char *hist_path,
                     const char *author) {
    FILE *f = fopen(hist_path, "ab");
    if (!f) return -1;

    size_t   len  = doc_length(d);
    uint64_t ts   = (uint64_t)time(NULL);
    uint32_t ver  = (uint32_t)d->version;
    uint32_t l32  = (uint32_t)len;
    uint32_t magic= HIST_MAGIC;

    char auth_buf[HIST_MAX_AUTHOR] = {0};
    strncpy(auth_buf, author ? author : "unknown", HIST_MAX_AUTHOR - 1);

    char    *text = doc_flatten(d, NULL);
    uint8_t *fmt  = doc_flatten_fmt(d, NULL);

    fwrite(&ts,       8, 1,   f);
    fwrite(&ver,      4, 1,   f);
    fwrite(&l32,      4, 1,   f);
    fwrite(auth_buf,  1, HIST_MAX_AUTHOR, f);
    fwrite(text,      1, len, f);
    fwrite(fmt,       1, len, f);
    fwrite(&magic,    4, 1,   f);

    free(text); free(fmt);
    fclose(f);
    return 0;
}

int doc_list_versions(const char *hist_path,
                      time_t *times, char authors[][MAX_USERNAME],
                      uint32_t *versions, int cap) {
    FILE *f = fopen(hist_path, "rb");
    if (!f) return 0;

    int count = 0;
    while (count < cap) {
        uint64_t ts;  uint32_t ver, l32, magic;
        char auth_buf[HIST_MAX_AUTHOR];

        if (fread(&ts,       8, 1, f) != 1) break;
        if (fread(&ver,      4, 1, f) != 1) break;
        if (fread(&l32,      4, 1, f) != 1) break;
        if (fread(auth_buf,  1, HIST_MAX_AUTHOR, f) != HIST_MAX_AUTHOR) break;

        /* skip text + fmt */
        if (fseek(f, (long)(l32 * 2), SEEK_CUR) != 0) break;

        if (fread(&magic, 4, 1, f) != 1) break;
        if (magic != HIST_MAGIC) break;   /* corrupted */

        times[count]   = (time_t)ts;
        versions[count]= ver;
        auth_buf[HIST_MAX_AUTHOR - 1] = 0;
        strncpy(authors[count], auth_buf, MAX_USERNAME - 1);
        count++;
    }
    fclose(f);
    return count;
}

int doc_restore_version(Document *d, const char *hist_path, int index) {
    FILE *f = fopen(hist_path, "rb");
    if (!f) return -1;

    int   cur = 0;
    int   found = 0;
    while (1) {
        uint64_t ts;  uint32_t ver, l32, magic;
        char auth_buf[HIST_MAX_AUTHOR];

        if (fread(&ts,       8, 1, f) != 1) break;
        if (fread(&ver,      4, 1, f) != 1) break;
        if (fread(&l32,      4, 1, f) != 1) break;
        if (fread(auth_buf,  1, HIST_MAX_AUTHOR, f) != HIST_MAX_AUTHOR) break;

        if (cur == index) {
            char    *text = malloc(l32 + 1);
            uint8_t *fmt  = malloc(l32 + 1);
            if (!text || !fmt) { free(text); free(fmt); fclose(f); return -1; }

            if (fread(text, 1, l32, f) != l32 ||
                fread(fmt,  1, l32, f) != l32) {
                free(text); free(fmt); fclose(f); return -1;
            }

            /* replace document content */
            doc_delete(d, 0, doc_length(d));
            doc_insert(d, 0, text, l32, 0);
            /* re-apply format */
            for (uint32_t i = 0; i < l32; i++) {
                if (fmt[i]) doc_format(d, i, i + 1, fmt[i] ^ doc_fmt_at(d, i));
            }
            d->version = ver;
            free(text); free(fmt);
            found = 1;
            break;
        } else {
            if (fseek(f, (long)(l32 * 2), SEEK_CUR) != 0) break;
        }

        if (fread(&magic, 4, 1, f) != 1) break;
        if (magic != HIST_MAGIC) break;
        cur++;
    }

    fclose(f);
    return found ? 0 : -1;
}
