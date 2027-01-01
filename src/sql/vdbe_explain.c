/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file vdbe_explain.c
 * @brief The program listing (vdbe.h): one line per op, "addr opcode p1 p2 p3 p4 p5", for
 *        idb_sql_prep_explain and the tests that check a program's shape.
 *
 * @status Complete.
 * @issues None
 * @todo None
 */
#include <stdio.h>
#include <string.h>

#include "sql/vdbe.h"

static size_t put(char *buf, size_t cap, size_t n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));

#include <stdarg.h>

static size_t put(char *buf, size_t cap, size_t n, const char *fmt, ...)
{
    va_list ap;
    int k;

    va_start(ap, fmt);
    k = vsnprintf(buf && n < cap ? buf + n : NULL, buf && n < cap ? cap - n : 0, fmt, ap);
    va_end(ap);
    return k > 0 ? n + (size_t)k : n;
}

size_t idb_vprog_listing(const idb_vprog *p, char *buf, size_t cap)
{
    size_t n = 0;

    if (buf && cap)
        buf[0] = 0;
    for (int i = 0; i < p->nops; i++) {
        const idb_vop *o = &p->ops[i];
        char p4[96];

        p4[0] = 0;
        switch (o->op) {
        case IDB_OP_Value:
            if (o->p4.val->type == IDB_SQL_INTEGER)
                snprintf(p4, sizeof p4, "%lld", (long long)o->p4.val->i);
            else if (o->p4.val->type == IDB_SQL_FLOAT)
                snprintf(p4, sizeof p4, "%.17g", o->p4.val->r);
            else
                snprintf(p4, sizeof p4, "%s(%d bytes)", o->p4.val->type == IDB_SQL_TEXT ? "text" : "blob", o->p4.val->n);
            break;
        case IDB_OP_Function:
            snprintf(p4, sizeof p4, "%s()", o->p4.bx && o->p4.bx->func ? o->p4.bx->func->name : "?");
            break;
        case IDB_OP_Halt: case IDB_OP_HaltIfNull: case IDB_OP_SorterOpen: case IDB_OP_Ddl:
        case IDB_OP_Savepoint: case IDB_OP_AddColumn:
            snprintf(p4, sizeof p4, "%.80s", o->p4.z ? o->p4.z : "");
            break;
        case IDB_OP_Affinity:
            for (int k = 0; k < o->p2 && k < (int)sizeof p4 - 1; k++)
                p4[k] = o->p4.z[k] ? (char)(o->p4.z[k] - 0x40 + '@') : '?';
            p4[o->p2 < (int)sizeof p4 - 1 ? o->p2 : (int)sizeof p4 - 1] = 0;
            break;
        case IDB_OP_InCmp: case IDB_OP_SeekGE: case IDB_OP_IdxEnd: case IDB_OP_SorterInsert:
        case IDB_OP_Found:
            snprintf(p4, sizeof p4, "%lld", (long long)o->p4.i);
            break;
        case IDB_OP_Insert: case IDB_OP_Update: case IDB_OP_Delete:
            snprintf(p4, sizeof p4, "%.80s", o->p4.wt ? o->p4.wt->name : "");
            break;
        case IDB_OP_NoConflict:
            snprintf(p4, sizeof p4, "%.80s", o->p4.uq ? o->p4.uq->name : "");
            break;
        case IDB_OP_FkParent: case IDB_OP_FkChildren:
            snprintf(p4, sizeof p4, "%.40s->%.40s", o->p4.fk ? o->p4.fk->child : "", o->p4.fk ? o->p4.fk->parent : "");
            break;
        case IDB_OP_Program:
            snprintf(p4, sizeof p4, "%.80s", o->p4.sub && o->p4.sub->token ? (const char *)o->p4.sub->token : "fk action");
            break;
        default:
            break;
        }
        n = put(buf, cap, n, "%d %s %d %d %d %s %u\n", i, idb_vdbe_opname(o->op), o->p1, o->p2, o->p3,
                p4[0] ? p4 : "-", (unsigned)o->p5);
    }
    return n;
}
