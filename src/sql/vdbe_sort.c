/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe_sort.c
 * @brief The VM's temporaries (vdbe.h): sorters (ORDER BY, with a top-N cut under LIMIT),
 *        ephemeral sets (DISTINCT, DISTINCT aggregates) and rowid lists (UPDATE / DELETE's
 *        first pass). In memory up to the statement's budget, then spilled to a temporary
 *        IngotDB (spec v2 §23.4).
 *
 * @status Complete for Phase 14b.
 * @issues A spilled sort key or set key is a v1 key: past 60,000 bytes the statement fails
 *         ("unsupported: ..."); in memory there is no such limit.
 * @todo None
 *
 * Records: key = the mixed-type key encoding (keyenc.h) of each key value, every byte inverted
 * for a DESC column (an inverted prefix-free code is prefix-free and sorts in reverse), then for
 * a sorter an 8-byte big-endian insertion number, so ties keep insertion order (SQLite's
 * ephemeral sorter index carries the same sequence column) and memcmp is the whole order.
 * Payload = each value as a tag byte (its class), then 8 bytes (INTEGER / REAL) or a uvarint
 * length and the bytes (TEXT / BLOB).
 *
 * The spill store is one IngotDB per statement run at <store>/tmp/<tag>-<n>/ (IDB_SYNC_NONE),
 * one table per temporary: key BLOB -> payload BLOB (a rowid list: seq INT -> rowid INT). It is
 * written in one write transaction committed every 32 MiB (the overlay cap is 256 MiB) and
 * removed when the run ends.
 */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "idb_buf.h"
#include "sql/keyenc.h"
#include "sql/vdbe.h"

#define SPILL_KEY_MAX 60000
#define SPILL_COMMIT_BYTES ((size_t)32 << 20)

typedef struct {
    uint8_t *p;     /* key ‖ payload */
    uint32_t nkey;  /* key bytes */
    uint32_t n;     /* all bytes */
} vrec;

typedef struct {
    idb *db;
    idb_txn *wt;     /* the open write transaction, or NULL */
    size_t pending;  /* bytes written in wt */
    int ntables;
    char path[1024];
} spill_store;

struct idb_vtemp {
    int mode, nkey;
    const char *desc;
    int64_t limit;     /* SORT: keep this many (-1 = all) */
    vrec *v;
    size_t n, cap, bytes;
    uint64_t seq;
    uint32_t *hash;    /* SET: record index + 1, open addressing */
    size_t hcap;
    int64_t *ids;      /* LIST */
    size_t pos;        /* SORT / LIST read position */
    int spilled;
    char table[16];
    idb_txn *rt;       /* spilled SORT / LIST: the read transaction of it */
    idb_iter *it;
    idb_val cur[2];
    int have_cur;
};

static int nomem(idb_vm *vm)
{
    return idb_vm_error(vm, IDB_VM_NOMEM, 0, "out of memory");
}

/* ---- record codec ---- */

static int encode_key(idb_buf *b, const idb_sql_value *k, int n, const char *desc)
{
    for (int i = 0; i < n; i++) {
        idb_val v;
        size_t at = b->len;

        if (idb_sql_value_expand((idb_sql_value *)&k[i]))
            return IDB_ENOMEM;
        idb_vc_to_val((idb_sql_value *)&k[i], &v);
        if (idb_sql_key_put(b, &v))
            return IDB_ENOMEM;
        if (desc && desc[i] == 'D' && !b->failed) {
            for (size_t j = at; j < b->len; j++)
                b->p[j] = (uint8_t)~b->p[j];
        }
    }
    return b->failed ? IDB_ENOMEM : 0;
}

static void encode_payload(idb_buf *b, idb_sql_value *p, int n)
{
    for (int i = 0; i < n; i++) {
        idb_sql_value *v = &p[i];
        if (idb_sql_value_expand(v)) {
            b->failed = 1;
            return;
        }
        idb_buf_put_u8(b, v->type);
        if (v->type == IDB_SQL_INTEGER) {
            idb_buf_put_u64le(b, (uint64_t)v->i);
        } else if (v->type == IDB_SQL_FLOAT) {
            uint64_t bits;
            memcpy(&bits, &v->r, 8);
            idb_buf_put_u64le(b, bits);
        } else if (v->type == IDB_SQL_TEXT || v->type == IDB_SQL_BLOB) {
            idb_buf_put_str(b, v->z, (size_t)v->n);
        }
    }
}

static int decode_payload(const uint8_t *p, size_t n, idb_sql_value *out, int nout)
{
    size_t at = 0;

    for (int i = 0; i < nout; i++) {
        int type, rc = 0;
        idb_sql_value_clear(&out[i]);
        if (at >= n)
            return IDB_ECORRUPT;
        type = p[at++];
        if (type == IDB_SQL_INTEGER || type == IDB_SQL_FLOAT) {
            if (at + 8 > n)
                return IDB_ECORRUPT;
            uint64_t bits = idb_load_u64le(p + at);
            at += 8;
            if (type == IDB_SQL_INTEGER) {
                idb_sql_value_set_int(&out[i], (int64_t)bits);
            } else {
                double r;
                memcpy(&r, &bits, 8);
                idb_sql_value_set_real(&out[i], r);
            }
        } else if (type == IDB_SQL_TEXT || type == IDB_SQL_BLOB) {
            uint64_t len = 0;
            int shift = 0;
            while (at < n && shift < 64) {
                uint8_t c = p[at++];
                len |= (uint64_t)(c & 0x7f) << shift;
                if (!(c & 0x80))
                    break;
                shift += 7;
            }
            if (len > n - at)
                return IDB_ECORRUPT;
            rc = type == IDB_SQL_TEXT ? idb_sql_value_set_text(&out[i], (const char *)p + at, (int64_t)len)
                                      : idb_sql_value_set_blob(&out[i], p + at, (int64_t)len);
            at += len;
        }
        if (rc)
            return IDB_ENOMEM;
    }
    return 0;
}

/* ---- the spill store ---- */

int idb_vt_rmtree(const char *path)
{
    struct stat st;
    DIR *d;
    struct dirent *e;
    int rc = 0;

    if (lstat(path, &st) != 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISDIR(st.st_mode))
        return unlink(path);
    d = opendir(path);
    if (!d)
        return -1;
    while ((e = readdir(d)) != NULL) {
        char sub[1200];
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if ((size_t)snprintf(sub, sizeof sub, "%s/%s", path, e->d_name) >= sizeof sub) {
            rc = -1;
            continue;
        }
        if (idb_vt_rmtree(sub))
            rc = -1;
    }
    closedir(d);
    return rmdir(path) ? -1 : rc;
}

static spill_store *store_get(idb_vm *vm)
{
    spill_store *s = vm->spill_store;
    idb_opts o = {0};
    char err[200];

    if (s)
        return s;
    if (!vm->spill.dir || !vm->spill.dir[0])
        return NULL;
    s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    mkdir(vm->spill.dir, 0700);
    snprintf(s->path, sizeof s->path, "%s/%llu-%d", vm->spill.dir, (unsigned long long)vm->spill.tag,
             vm->spill_seq++);
    idb_vt_rmtree(s->path);
    o.flags = IDB_OPEN_CREATE;
    o.sync = IDB_SYNC_NONE;
    o.lock_timeout_ms = -1;
    if (idb_open(s->path, &o, &s->db, err, sizeof err) != 0) {
        idb_vt_rmtree(s->path);
        free(s);
        return NULL;
    }
    vm->spill_store = s;
    return s;
}

static int store_commit(spill_store *s)
{
    int rc = 0;

    if (s->wt)
        rc = idb_commit(s->wt, NULL);
    s->wt = NULL;
    s->pending = 0;
    return rc;
}

static int store_write_txn(spill_store *s)
{
    if (s->wt)
        return 0;
    return idb_begin(s->db, IDB_WRITE, &s->wt);
}

void idb_vt_spill_drop(idb_vm *vm)
{
    spill_store *s = vm->spill_store;

    if (!s)
        return;
    if (s->wt)
        idb_rollback(s->wt);
    idb_close(s->db);
    idb_vt_rmtree(s->path);
    free(s);
    vm->spill_store = NULL;
}

static int store_put(idb_vm *vm, idb_vtemp *t, const idb_val *row)
{
    spill_store *s = vm->spill_store;
    int rc = store_write_txn(s);

    if (rc == 0)
        rc = idb_put(s->wt, t->table, row, 2);
    if (rc)
        return idb_vm_storage_error(vm, rc);
    s->pending += row[0].len + row[1].len + 16;
    if (s->pending > SPILL_COMMIT_BYTES && (rc = store_commit(s)) != 0)
        return idb_vm_storage_error(vm, rc);
    return 0;
}

static int put_rec(idb_vm *vm, idb_vtemp *t, const uint8_t *p, size_t nkey, size_t n)
{
    idb_val row[2] = {{.type = IDB_BLOB, .p = p, .len = nkey},
                      {.type = IDB_BLOB, .p = p + nkey, .len = n - nkey}};

    if (nkey > SPILL_KEY_MAX)
        return idb_vm_error(vm, IDB_VM_ERROR, 0, "unsupported: a sort or set key over %d bytes in a spilled temporary",
                            SPILL_KEY_MAX);
    return store_put(vm, t, row);
}

static int list_put(idb_vm *vm, idb_vtemp *t, uint64_t seq, int64_t rowid)
{
    idb_val row[2] = {{.type = IDB_INT, .i = (int64_t)seq}, {.type = IDB_INT, .i = rowid}};

    return store_put(vm, t, row);
}

/* Move t's records into the spill store. 1 = no store (stay in memory), 0 done, else error. */
static int spill(idb_vm *vm, idb_vtemp *t)
{
    spill_store *s = store_get(vm);
    idb_col_def cols[2] = {{.name = "k", .type = IDB_BLOB}, {.name = "v", .type = IDB_BLOB}};
    idb_table_def def = {.cols = cols, .ncols = 2, .nkey = 1};
    int rc;

    if (!s)
        return 1;
    if (t->mode == IDB_VT_LIST)
        cols[0].type = cols[1].type = IDB_INT;
    snprintf(t->table, sizeof t->table, "t%d", s->ntables++);
    def.name = t->table;
    if ((rc = store_commit(s)) != 0 || (rc = idb_table_create(s->db, &def)) != 0)
        return idb_vm_storage_error(vm, rc);
    t->spilled = 1;
    for (size_t i = 0; i < t->n; i++) {
        rc = t->mode == IDB_VT_LIST ? list_put(vm, t, i, t->ids[i]) : put_rec(vm, t, t->v[i].p, t->v[i].nkey, t->v[i].n);
        if (rc)
            return rc;
    }
    if (t->mode != IDB_VT_LIST) {
        for (size_t i = 0; i < t->n; i++)
            free(t->v[i].p);
    }
    free(t->v);
    free(t->ids);
    free(t->hash);
    t->v = NULL;
    t->ids = NULL;
    t->hash = NULL;
    t->cap = t->hcap = 0;
    vm->held -= t->bytes < vm->held ? t->bytes : vm->held;
    t->bytes = 0;
    return 0;
}

/* Account for n more bytes in memory: spill t when the statement's budget is passed. */
static int charge(idb_vm *vm, idb_vtemp *t, size_t n)
{
    if (t->spilled)
        return 0;
    t->bytes += n;
    vm->held += n;
    if (vm->held <= vm->spill.budget)
        return 0;
    int rc = spill(vm, t);
    return rc == 1 ? 0 : rc;
}

/* ---- create / free ---- */

int idb_vt_new(idb_vm *vm, int mode, int nkey, const char *desc, int64_t limit, idb_vtemp **out)
{
    idb_vtemp *t;

    if (*out) { /* reopened (a loop runs the open again): start empty */
        idb_vt_free(vm, *out);
        *out = NULL;
    }
    t = calloc(1, sizeof *t);
    if (!t)
        return nomem(vm);
    t->mode = mode;
    t->nkey = nkey;
    t->desc = desc;
    t->limit = limit;
    *out = t;
    return 0;
}

static void close_read(idb_vtemp *t)
{
    idb_iter_free(t->it);
    t->it = NULL;
    if (t->rt)
        idb_rollback(t->rt);
    t->rt = NULL;
    t->have_cur = 0;
}

void idb_vt_free(idb_vm *vm, idb_vtemp *t)
{
    if (!t)
        return;
    close_read(t);
    for (size_t i = 0; t->v && i < t->n; i++)
        free(t->v[i].p);
    free(t->v);
    free(t->ids);
    free(t->hash);
    if (vm)
        vm->held -= t->bytes < vm->held ? t->bytes : vm->held;
    free(t);
}

int idb_vt_spilled(const idb_vtemp *t)
{
    return t && t->spilled;
}

static int grow(idb_vtemp *t)
{
    if (t->n < t->cap)
        return 0;
    size_t cap = t->cap ? t->cap * 2 : 64;
    vrec *v = realloc(t->v, sizeof *v * cap);
    if (!v)
        return -1;
    t->v = v;
    t->cap = cap;
    return 0;
}

/* ---- SORT ---- */

static int rec_cmp(const void *a, const void *b)
{
    const vrec *x = a, *y = b;
    uint32_t n = x->nkey < y->nkey ? x->nkey : y->nkey;
    int c = memcmp(x->p, y->p, n);

    if (c)
        return c;
    return x->nkey < y->nkey ? -1 : x->nkey > y->nkey;
}

/* The top-N cut: sort, keep the first limit records. */
static void cut(idb_vm *vm, idb_vtemp *t)
{
    if (t->n > 1) /* glibc declares qsort's array nonnull, even for 0 elements */
        qsort(t->v, t->n, sizeof *t->v, rec_cmp);
    while (t->n > (size_t)t->limit) {
        vrec *r = &t->v[--t->n];
        t->bytes -= r->n;
        vm->held -= r->n < vm->held ? r->n : vm->held;
        free(r->p);
    }
}

int idb_vt_sort_add(idb_vm *vm, idb_vtemp *t, const idb_sql_value *k, const idb_sql_value *p, int npay)
{
    idb_buf b = {0};
    uint64_t seq = t->seq++;
    int rc;

    if (encode_key(&b, k, t->nkey, t->desc)) {
        idb_buf_free(&b);
        return nomem(vm);
    }
    for (int i = 7; i >= 0; i--)
        idb_buf_put_u8(&b, (uint8_t)(seq >> (i * 8)));
    size_t nkey = b.len;
    encode_payload(&b, (idb_sql_value *)p, npay);
    if (b.failed) {
        idb_buf_free(&b);
        return nomem(vm);
    }
    if (t->spilled) {
        rc = put_rec(vm, t, b.p, nkey, b.len);
        idb_buf_free(&b);
        return rc;
    }
    if (grow(t)) {
        idb_buf_free(&b);
        return nomem(vm);
    }
    t->v[t->n++] = (vrec){.p = b.p, .nkey = (uint32_t)nkey, .n = (uint32_t)b.len};
    if (t->limit >= 0 && t->n > (size_t)t->limit * 2 + 64)
        cut(vm, t);
    return charge(vm, t, b.len);
}

int idb_vt_sort(idb_vm *vm, idb_vtemp *t, int *empty)
{
    int rc;

    *empty = 1;
    close_read(t);
    t->pos = 0;
    if (!t->spilled) {
        if (t->limit >= 0)
            cut(vm, t);
        else if (t->n > 1)
            qsort(t->v, t->n, sizeof *t->v, rec_cmp);
        *empty = t->n == 0;
        return 0;
    }
    spill_store *s = vm->spill_store;
    idb_range r = {.table = t->table};
    if ((rc = store_commit(s)) != 0 || (rc = idb_begin(s->db, IDB_READ, &t->rt)) != 0 ||
        (rc = idb_scan(t->rt, &r, &t->it)) != 0)
        return idb_vm_storage_error(vm, rc);
    rc = idb_iter_next(t->it, t->cur, 2);
    if (rc < 0)
        return idb_vm_storage_error(vm, rc);
    t->have_cur = rc == 1;
    *empty = rc == 0;
    return 0;
}

int idb_vt_sort_payload(idb_vm *vm, idb_vtemp *t, idb_sql_value *out, int npay)
{
    const uint8_t *p;
    size_t n;

    if (t->spilled) {
        if (!t->have_cur)
            return 0;
        p = t->cur[1].p;
        n = t->cur[1].len;
    } else {
        if (t->pos >= t->n)
            return 0;
        p = t->v[t->pos].p + t->v[t->pos].nkey;
        n = t->v[t->pos].n - t->v[t->pos].nkey;
    }
    int rc = decode_payload(p, n, out, npay);
    if (rc == IDB_ENOMEM)
        return nomem(vm);
    if (rc)
        return idb_vm_error(vm, IDB_VM_CORRUPT, 0, "sorter record is malformed");
    return 0;
}

int idb_vt_sort_next(idb_vm *vm, idb_vtemp *t, int *more)
{
    *more = 0;
    if (!t->spilled) {
        *more = ++t->pos < t->n;
        return 0;
    }
    int rc = idb_iter_next(t->it, t->cur, 2);
    if (rc < 0)
        return idb_vm_storage_error(vm, rc);
    t->have_cur = rc == 1;
    *more = rc == 1;
    return 0;
}

/* ---- SET ---- */

static uint32_t fnv(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;

    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 16777619u;
    return h;
}

/* The hash slot holding key, or the empty slot where it goes. */
static size_t slot_of(const idb_vtemp *t, const uint8_t *k, size_t n)
{
    size_t i = fnv(k, n) & (t->hcap - 1);

    while (t->hash[i]) {
        const vrec *r = &t->v[t->hash[i] - 1];
        if (r->nkey == n && memcmp(r->p, k, n) == 0)
            break;
        i = (i + 1) & (t->hcap - 1);
    }
    return i;
}

static int rehash(idb_vtemp *t)
{
    size_t cap = t->hcap ? t->hcap * 2 : 64;
    uint32_t *h = calloc(cap, sizeof *h);

    if (!h)
        return -1;
    free(t->hash);
    t->hash = h;
    t->hcap = cap;
    for (size_t r = 0; r < t->n; r++)
        t->hash[slot_of(t, t->v[r].p, t->v[r].nkey)] = (uint32_t)(r + 1);
    return 0;
}

int idb_vt_set_add(idb_vm *vm, idb_vtemp *t, const idb_sql_value *k, int n, int *found)
{
    idb_buf b = {0};
    int rc = 0;

    *found = 0;
    if (encode_key(&b, k, n, NULL)) {
        idb_buf_free(&b);
        return nomem(vm);
    }
    if (t->spilled) {
        idb_val key = {.type = IDB_BLOB, .p = b.p, .len = b.len}, got[2];
        spill_store *s = vm->spill_store;
        if (b.len > SPILL_KEY_MAX) {
            idb_buf_free(&b);
            return idb_vm_error(vm, IDB_VM_ERROR, 0, "unsupported: a sort or set key over %d bytes in a spilled temporary",
                                SPILL_KEY_MAX);
        }
        rc = store_write_txn(s);
        if (rc == 0) {
            rc = idb_get(s->wt, t->table, &key, got, 2);
            if (rc == 0)
                *found = 1;
            else if (rc == IDB_ENOTFOUND)
                rc = 0;
        }
        if (rc)
            rc = idb_vm_storage_error(vm, rc);
        else if (!*found)
            rc = put_rec(vm, t, b.p, b.len, b.len);
        idb_buf_free(&b);
        return rc;
    }
    if (t->n * 2 >= t->hcap && rehash(t)) {
        idb_buf_free(&b);
        return nomem(vm);
    }
    size_t i = slot_of(t, b.p, b.len);
    if (t->hash[i]) {
        *found = 1;
        idb_buf_free(&b);
        return 0;
    }
    if (grow(t)) {
        idb_buf_free(&b);
        return nomem(vm);
    }
    t->v[t->n] = (vrec){.p = b.p, .nkey = (uint32_t)b.len, .n = (uint32_t)b.len};
    t->hash[i] = (uint32_t)++t->n;
    return charge(vm, t, b.len + 16);
}

int idb_vt_set_found(idb_vm *vm, idb_vtemp *t, const idb_sql_value *k, int n, int *found)
{
    idb_buf b = {0};
    int rc = 0;

    *found = 0;
    if (encode_key(&b, k, n, NULL)) {
        idb_buf_free(&b);
        return nomem(vm);
    }
    if (t->spilled) {
        idb_val key = {.type = IDB_BLOB, .p = b.p, .len = b.len}, got[2];
        spill_store *s = vm->spill_store;
        rc = b.len > SPILL_KEY_MAX ? IDB_ENOTFOUND : store_write_txn(s);
        if (rc == 0)
            rc = idb_get(s->wt, t->table, &key, got, 2);
        *found = rc == 0;
        rc = rc == IDB_ENOTFOUND ? 0 : rc;
        idb_buf_free(&b);
        return rc ? idb_vm_storage_error(vm, rc) : 0;
    }
    if (t->hcap)
        *found = t->hash[slot_of(t, b.p, b.len)] != 0;
    idb_buf_free(&b);
    return 0;
}

int idb_vt_set_insert(idb_vm *vm, idb_vtemp *t, const idb_sql_value *k, int n)
{
    int found;

    return idb_vt_set_add(vm, t, k, n, &found);
}

/* ---- LIST ---- */

int idb_vt_list_add(idb_vm *vm, idb_vtemp *t, int64_t rowid)
{
    if (t->spilled)
        return list_put(vm, t, t->seq++, rowid);
    if (t->n == t->cap) {
        size_t cap = t->cap ? t->cap * 2 : 64;
        int64_t *ids = realloc(t->ids, sizeof *ids * cap);
        if (!ids)
            return nomem(vm);
        t->ids = ids;
        t->cap = cap;
    }
    t->ids[t->n++] = rowid;
    t->seq = t->n;
    return charge(vm, t, sizeof(int64_t));
}

int idb_vt_list_read(idb_vm *vm, idb_vtemp *t, int64_t *rowid, int *done)
{
    int rc;

    *done = 1;
    if (!t->spilled) {
        if (t->pos >= t->n)
            return 0;
        *rowid = t->ids[t->pos++];
        *done = 0;
        return 0;
    }
    if (!t->it) {
        spill_store *s = vm->spill_store;
        idb_range r = {.table = t->table};
        if ((rc = store_commit(s)) != 0 || (rc = idb_begin(s->db, IDB_READ, &t->rt)) != 0 ||
            (rc = idb_scan(t->rt, &r, &t->it)) != 0)
            return idb_vm_storage_error(vm, rc);
    }
    rc = idb_iter_next(t->it, t->cur, 2);
    if (rc < 0)
        return idb_vm_storage_error(vm, rc);
    if (rc == 1) {
        *rowid = t->cur[1].i;
        *done = 0;
    }
    return 0;
}
