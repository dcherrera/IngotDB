/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file ingotdb_cli.c
 * @brief Implementation of the ingotdb commands that need no SQLite: check, dump, stats,
 *        compact, snapshot (docs/cli.md).
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "ingotdb_cli.h"

#include <stdlib.h>
#include <string.h>

#include "idb_internal.h"

static int usage(FILE *err)
{
    fprintf(err,
            "usage: ingotdb check <store> [--deep]\n"
            "       ingotdb dump <store> <table>\n"
            "       ingotdb stats <store>\n"
            "       ingotdb compact <store>\n"
            "       ingotdb snapshot <store> <new dir>\n"
            "       ingotdb sql <store> [--json|--tsv] [--write] [\"SQL\"]\n"
            "       ingotdb import-sqlite [--schema] <sqlite db> <store> [table...]\n"
            "       ingotdb verify-against-sqlite [--schema] <sqlite db> <store> [table...]\n");
    return 2;
}

static int open_store(const char *dir, uint32_t flags, idb **db, FILE *err)
{
    idb_opts o = {.flags = flags};
    char msg[256] = "";
    int rc = idb_open(dir, &o, db, msg, sizeof msg);

    if (rc)
        fprintf(err, "ingotdb: %s: %s\n", dir, msg[0] ? msg : idb_error_name(rc));
    return rc;
}

/* ---- check ---- */

static int cmd_check(int argc, char **argv, FILE *out, FILE *err)
{
    size_t cap = 1u << 16;
    char *report;
    int deep = argc == 4 && strcmp(argv[3], "--deep") == 0, rc;

    if (argc != 3 && !deep)
        return usage(err);
    report = malloc(cap);
    if (!report)
        return 1;
    rc = idb_check(argv[2], deep ? IDB_CHECK_DEEP : 0, report, cap);
    fputs(report, out);
    free(report);
    return rc ? 1 : 0;
}

/* ---- dump ---- */

void idb_cli_put_field(FILE *out, int type, long long i, double r, const void *p, size_t len)
{
    const unsigned char *b = p;

    switch (type) {
    case IDB_NULL:
        fputs("\\N", out);
        break;
    case IDB_INT:
        fprintf(out, "%lld", i);
        break;
    case IDB_REAL:
        fprintf(out, "%.17g", r);
        break;
    case IDB_TEXT:
        for (size_t k = 0; k < len; k++) {
            switch (b[k]) {
            case '\t':
                fputs("\\t", out);
                break;
            case '\n':
                fputs("\\n", out);
                break;
            case '\r':
                fputs("\\r", out);
                break;
            case '\\':
                fputs("\\\\", out);
                break;
            default:
                fputc(b[k], out);
            }
        }
        break;
    default:
        fputs("x'", out);
        for (size_t k = 0; k < len; k++)
            fprintf(out, "%02x", b[k]);
        fputc('\'', out);
        break;
    }
}

typedef struct {
    FILE *out;
} dump_arg;

static int dump_row(void *arg, const idb_val *row, int ncols)
{
    dump_arg *d = arg;

    for (int c = 0; c < ncols; c++) {
        if (c)
            fputc('\t', d->out);
        idb_cli_put_field(d->out, row[c].type, (long long)row[c].i, row[c].r, row[c].p,
                          row[c].len);
    }
    fputc('\n', d->out);
    return ferror(d->out) ? IDB_EIO : 0;
}

static int cmd_dump(int argc, char **argv, FILE *out, FILE *err)
{
    const idb_stable *tab;
    dump_arg d = {out};
    idb_txn *t = NULL;
    idb *db = NULL;
    int rc;

    if (argc != 4)
        return usage(err);
    if (open_store(argv[2], IDB_OPEN_READONLY, &db, err))
        return 1;
    rc = idb_begin(db, IDB_READ, &t);
    tab = rc ? NULL : idb_schema_table(t->schema, argv[3]);
    if (rc == 0 && !tab)
        rc = IDB_ENOTFOUND;
    if (rc == 0) { /* the header: column names */
        for (int c = 0; c < tab->ncols; c++)
            fprintf(out, "%s%s", c ? "\t" : "", tab->cols[c].name);
        fputc('\n', out);
        rc = idb_txn_rows(t, tab->name, dump_row, &d);
    }
    idb_rollback(t);
    idb_close(db);
    if (rc)
        fprintf(err, "ingotdb: dump %s: %s\n", argv[3], idb_error_name(rc));
    return rc ? 1 : 0;
}

/* ---- stats ---- */

typedef struct {
    uint64_t rows, bytes;
} tstat;

static int stat_row(void *arg, const idb_val *row, int ncols)
{
    tstat *s = arg;

    s->rows++;
    for (int c = 0; c < ncols; c++)
        s->bytes += row[c].type == IDB_TEXT || row[c].type == IDB_BLOB ? row[c].len : 8;
    return 0;
}

static int cmd_stats(int argc, char **argv, FILE *out, FILE *err)
{
    uint64_t disk = 0, logical = 0, blob_bytes = 0, blob_live = 0;
    idb_txn *t = NULL;
    idb *db = NULL;
    int rc;

    if (argc != 3)
        return usage(err);
    if (open_store(argv[2], IDB_OPEN_READONLY, &db, err))
        return 1;
    fprintf(out, "store %s: manifest gen %llu, last seq %llu, %d logs\n", argv[2],
            (unsigned long long)db->man.gen, (unsigned long long)db->last_seq, db->man.nlogs);
    for (int i = 0; i < db->view->nsegs; i++) {
        const idb_seg *s = db->view->segs[i];
        const idb_man_seg *ms = NULL;

        for (int j = 0; j < db->man.nsegs && !ms; j++)
            ms = db->man.segs[j].number == s->number ? &db->man.segs[j] : NULL;
        if (!ms)
            continue;
        disk += ms->bytes;
        fprintf(out, "segment level %u: %llu bytes, %llu records, %u blocks, seq %llu-%llu%s\n",
                s->level, (unsigned long long)ms->bytes, (unsigned long long)s->nrec,
                s->nblocks, (unsigned long long)s->seq_lo, (unsigned long long)s->seq_hi,
                s->dict ? ", dictionary" : "");
    }
    for (int i = 0; i < db->man.nblobs; i++) {
        blob_bytes += db->man.blobs[i].bytes;
        blob_live += db->man.blobs[i].live;
    }
    fprintf(out, "blob shards: %d, %llu bytes, %llu live\n", db->man.nblobs,
            (unsigned long long)blob_bytes, (unsigned long long)blob_live);
    fprintf(out, "dictionaries: %d\n", db->man.ndicts);
    rc = idb_begin(db, IDB_READ, &t);
    for (int i = 0; rc == 0 && i < t->schema->ntables; i++) {
        const idb_stable *tab = &t->schema->tables[i];
        tstat s = {0};

        rc = idb_txn_rows(t, tab->name, stat_row, &s);
        logical += s.bytes;
        fprintf(out, "table %s: %llu rows, %llu logical bytes\n", tab->name,
                (unsigned long long)s.rows, (unsigned long long)s.bytes);
    }
    if (rc == 0 && disk)
        fprintf(out, "segments: %llu bytes for %llu logical bytes in tables (%.2fx)\n",
                (unsigned long long)disk, (unsigned long long)logical,
                (double)logical / (double)disk);
    idb_rollback(t);
    idb_close(db);
    if (rc)
        fprintf(err, "ingotdb: stats: %s\n", idb_error_name(rc));
    return rc ? 1 : 0;
}

/* ---- compact, snapshot ---- */

static int cmd_compact(int argc, char **argv, FILE *out, FILE *err)
{
    idb *db = NULL;
    int rc, n = 0;

    if (argc != 3)
        return usage(err);
    if (open_store(argv[2], 0, &db, err))
        return 1;
    db->compact_auto = 0;
    while ((rc = idb_seal_step(db)) == 1) /* frozen logs first: they become level 0 */
        ;
    if (rc == 0)
        rc = idb_compact_step(db, 1);
    if (rc == 1) {
        const idb_compact_stats *s = &db->clast;

        n = 1;
        fprintf(out, "compacted: %d segments into %d, %llu versions kept, %llu dropped, "
                     "%llu tombstones, %d dictionaries made, %d blob shards rewritten, %d dropped, "
                     "%llu leftovers deleted\n",
                s->inputs, s->outputs, (unsigned long long)s->kept,
                (unsigned long long)s->dropped, (unsigned long long)s->tombs, s->dicts_new,
                s->blobs_rewritten, s->blobs_dropped, (unsigned long long)s->leftovers);
    }
    idb_close(db);
    if (rc < 0) {
        fprintf(err, "ingotdb: compact: %s\n", idb_error_name(rc));
        return 1;
    }
    if (!n)
        fprintf(out, "nothing to compact\n");
    return 0;
}

static int cmd_snapshot(int argc, char **argv, FILE *out, FILE *err)
{
    idb *db = NULL;
    int rc;

    if (argc != 4)
        return usage(err);
    if (open_store(argv[2], IDB_OPEN_READONLY, &db, err))
        return 1;
    rc = idb_snapshot_copy(db, argv[3]);
    idb_close(db);
    if (rc) {
        fprintf(err, "ingotdb: snapshot %s: %s\n", argv[3], idb_error_name(rc));
        return 1;
    }
    fprintf(out, "snapshot: %s\n", argv[3]);
    return 0;
}

int idb_cli_run(int argc, char **argv, FILE *out, FILE *err)
{
    if (argc < 3)
        return usage(err);
    if (strcmp(argv[1], "check") == 0)
        return cmd_check(argc, argv, out, err);
    if (strcmp(argv[1], "dump") == 0)
        return cmd_dump(argc, argv, out, err);
    if (strcmp(argv[1], "stats") == 0)
        return cmd_stats(argc, argv, out, err);
    if (strcmp(argv[1], "compact") == 0)
        return cmd_compact(argc, argv, out, err);
    if (strcmp(argv[1], "snapshot") == 0)
        return cmd_snapshot(argc, argv, out, err);
    if (strcmp(argv[1], "sql") == 0)
        return idb_cli_sql(argc, argv, out, err);
    if (strcmp(argv[1], "import-sqlite") == 0)
        return idb_cli_import_sqlite(argc, argv, out, err);
    if (strcmp(argv[1], "verify-against-sqlite") == 0)
        return idb_cli_verify_sqlite(argc, argv, out, err);
    return usage(err);
}
