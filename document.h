#ifndef DOCUMENT_H
#define DOCUMENT_H

#include <stdint.h>
#include <stddef.h>
#include <time.h>

#define MAX_USERNAME 32   /* keep in sync with protocol.h */

/* ── Gap buffer ─────────────────────────────────────────────
 * The document is stored as a gap buffer for O(1) amortised
 * insertions near the cursor. Each character also carries a
 * format byte (bold/italic/underline/code bitmask).
 * ──────────────────────────────────────────────────────────*/

#define INITIAL_CAP  4096
#define GAP_MIN      64

typedef struct {
    char    *buf;        /* text + gap interleaved */
    uint8_t *fmt;        /* parallel format array  */
    size_t   gap_start;
    size_t   gap_end;    /* [gap_start, gap_end) is the gap */
    size_t   capacity;
    uint32_t version;    /* incremented on every mutation */
} Document;

/* lifecycle */
Document *doc_create(void);
void      doc_destroy(Document *d);

/* core ops */
int  doc_insert(Document *d, size_t pos, const char *text, size_t len, uint8_t fmt);
int  doc_delete(Document *d, size_t pos, size_t len);
void doc_format(Document *d, size_t start, size_t end, uint8_t mask);

/* query */
size_t doc_length(const Document *d);
char   doc_char_at(const Document *d, size_t pos);
uint8_t doc_fmt_at(const Document *d, size_t pos);

/* serialise to a flat buffer (caller frees) */
char   *doc_flatten(const Document *d, size_t *out_len);
uint8_t *doc_flatten_fmt(const Document *d, size_t *out_len);

/* load / save to file */
int  doc_save(const Document *d, const char *path);
int  doc_load(Document *d, const char *path);

/* version history – appends a snapshot to a history file */
int  doc_save_version(const Document *d, const char *hist_path,
                      const char *author);

/* list snapshots: fills times[] and authors[] (caller provides arrays of cap) */
int  doc_list_versions(const char *hist_path,
                       time_t *times, char authors[][MAX_USERNAME],
                       uint32_t *versions, int cap);

/* restore snapshot #index (0 = oldest) into d */
int  doc_restore_version(Document *d, const char *hist_path, int index);

/* statistics */
typedef struct {
    size_t chars;
    size_t words;
    size_t lines;
} DocStats;
DocStats doc_stats(const Document *d);

#endif /* DOCUMENT_H */
