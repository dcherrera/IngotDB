/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file json_path.c
 * @brief JSON paths over JSONB: lookup with the edit applied where the path lands
 *        (jsonLookupStep: delete, replace, insert, set, with the substructure an insert into a
 *        missing deeper path creates), in-place byte edits, RFC 7396 merge patch
 *        (jsonMergePatch), and the path error texts (json.h).
 *
 * @status Complete.
 * @issues None
 * @todo Phase 33b: json_array_insert's edit (JEDIT_AINS).
 *
 * Path syntax (after the leading '$'): ".key", ".\"quoted key\"", "[N]", "[#]", "[#-N]",
 * repeated. Keys compare after unescaping on both sides.
 */
#include <stdlib.h>
#include <string.h>

#include "sql/json.h"
#include "sql/num.h"

uint32_t idb_json_array_count(idb_json *p, uint32_t root)
{
    uint32_t n, sz, i, end, k = 0;

    n = idb_json_payload(p, root, &sz);
    end = root + n + sz;
    for (i = root + n; n > 0 && i < end; i += sz + n, k++)
        n = idb_json_payload(p, i, &sz);
    return k;
}

/* jsonAfterEditSizeAdjust: grow or shrink the header of the container at root by p->delta. */
static void size_adjust(idb_json *p, uint32_t root)
{
    uint32_t sz = 0, nblob = p->nblob;

    p->nblob = p->nalloc;
    (void)idb_json_payload(p, root, &sz);
    p->nblob = nblob;
    sz = (uint32_t)((int64_t)sz + p->delta);
    p->delta += idb_json_set_payload_size(p, root, sz);
}

/* jsonBlobOverwrite: write ins (nins bytes) over d more bytes by widening its header. */
static int overwrite(uint8_t *out, const uint8_t *ins, uint32_t nins, uint32_t d)
{
    static const uint8_t types[] = {0xc0, 0xd0, 0, 0xe0, 0, 0, 0, 0xf0};
    uint32_t pay, i;
    uint8_t hdr;

    if ((ins[0] & 0x0f) <= 2)
        return 0; /* null, true and false cannot grow */
    switch (ins[0] >> 4) {
    default:
        if (((1u << d) & 0x116) == 0)
            return 0;
        i = d + 1;
        hdr = 1;
        break;
    case 12:
        if (((1u << d) & 0x8a) == 0)
            return 0;
        i = d + 2;
        hdr = 2;
        break;
    case 13:
        if (d != 2 && d != 6)
            return 0;
        i = d + 3;
        hdr = 3;
        break;
    case 14:
        if (d != 4)
            return 0;
        i = 9;
        hdr = 5;
        break;
    case 15:
        return 0;
    }
    out[0] = (uint8_t)((ins[0] & 0x0f) | types[i - 2]);
    memcpy(&out[i], &ins[hdr], nins - hdr);
    pay = nins - hdr;
    for (;;) {
        i--;
        out[i] = (uint8_t)(pay & 0xff);
        if (i == 1)
            break;
        pay >>= 8;
    }
    return 1;
}

void idb_json_edit(idb_json *p, uint32_t at, uint32_t ndel, const uint8_t *ins, uint32_t nins)
{
    int64_t d = (int64_t)nins - (int64_t)ndel;

    if (d < 0 && d >= -8 && ins && overwrite(&p->blob[at], ins, nins, (uint32_t)-d))
        return;
    if (d != 0) {
        if ((int64_t)p->nblob + d > (int64_t)p->nalloc) {
            uint64_t want = (uint64_t)((int64_t)p->nblob + d);
            uint64_t t = p->nalloc ? (uint64_t)p->nalloc * 2 : 100;
            if (t < want)
                t = want + 100;
            uint8_t *b = t <= 0x7fffffffu ? realloc(p->blob, (size_t)t) : NULL;
            if (!b) {
                p->oom = 1;
                return;
            }
            p->blob = b;
            p->nalloc = (uint32_t)t;
        }
        memmove(&p->blob[at + nins], &p->blob[at + ndel], p->nblob - (at + ndel));
        p->nblob = (uint32_t)((int64_t)p->nblob + d);
        p->delta += (int)d;
    }
    if (nins && ins)
        memcpy(&p->blob[at], ins, nins);
}

/* jsonCreateEditSubstructure: what an insert at a missing path creates ({"b":{"c":v}} for
 * json_insert('{}', '$.a.b.c', v)). */
static uint32_t edit_substructure(idb_json *p, idb_json *ins, const char *tail)
{
    static const uint8_t empty[] = {IDB_JSONB_ARRAY, IDB_JSONB_OBJECT};
    uint32_t rc;

    memset(ins, 0, sizeof *ins);
    if (tail[0] == 0) {
        ins->blob = (uint8_t *)p->ins;
        ins->nblob = p->nins;
        return 0;
    }
    ins->nblob = 1;
    ins->blob = (uint8_t *)&empty[tail[0] == '.'];
    ins->edit = p->edit;
    ins->nins = p->nins;
    ins->ins = p->ins;
    ins->depth = (uint16_t)(p->depth + 1);
    if (ins->depth >= IDB_JSON_MAX_DEPTH)
        return IDB_JSON_LOOKUP_TOODEEP;
    rc = idb_json_lookup(ins, 0, tail, 0);
    p->depth--;
    p->oom |= ins->oom;
    return rc;
}

static uint32_t lookup_key(idb_json *p, uint32_t root, const char *path)
{
    uint32_t i, j, k, nkey, sz, n, end, rc;
    const char *key;
    int raw = 1;
    uint8_t x = p->blob[root];

    path++;
    if (path[0] == '"') {
        key = path + 1;
        for (i = 1; path[i] && path[i] != '"'; i++)
            if (path[i] == '\\' && path[i + 1] != 0)
                i++;
        nkey = i - 1;
        if (!path[i])
            return IDB_JSON_LOOKUP_PATHERROR;
        i++;
        raw = memchr(key, '\\', nkey) == NULL;
    } else {
        key = path;
        for (i = 0; path[i] && path[i] != '.' && path[i] != '['; i++) {
        }
        nkey = i;
        if (nkey == 0)
            return IDB_JSON_LOOKUP_PATHERROR;
    }
    if ((x & 0x0f) != IDB_JSONB_OBJECT)
        return IDB_JSON_LOOKUP_NOTFOUND;
    n = idb_json_payload(p, root, &sz);
    j = root + n; /* a label */
    end = j + sz;
    while (j < end) {
        x = p->blob[j] & 0x0f;
        if (x < IDB_JSONB_TEXT || x > IDB_JSONB_TEXTRAW)
            return IDB_JSON_LOOKUP_ERROR;
        n = idb_json_payload(p, j, &sz);
        if (n == 0)
            return IDB_JSON_LOOKUP_ERROR;
        k = j + n; /* the label's text */
        if (k + sz >= end)
            return IDB_JSON_LOOKUP_ERROR;
        int rawlabel = x == IDB_JSONB_TEXT || x == IDB_JSONB_TEXTRAW;
        if (idb_json_label_eq(key, nkey, raw, (const char *)&p->blob[k], sz, rawlabel)) {
            uint32_t v = k + sz; /* the value */
            if ((p->blob[v] & 0x0f) > IDB_JSONB_OBJECT)
                return IDB_JSON_LOOKUP_ERROR;
            n = idb_json_payload(p, v, &sz);
            if (n == 0 || v + n + sz > end)
                return IDB_JSON_LOOKUP_ERROR;
            if (++p->depth >= IDB_JSON_MAX_DEPTH)
                return IDB_JSON_LOOKUP_TOODEEP;
            rc = idb_json_lookup(p, v, &path[i], j);
            p->depth--;
            if (p->delta)
                size_adjust(p, root);
            return rc;
        }
        j = k + sz;
        if ((p->blob[j] & 0x0f) > IDB_JSONB_OBJECT)
            return IDB_JSON_LOOKUP_ERROR;
        n = idb_json_payload(p, j, &sz);
        if (n == 0)
            return IDB_JSON_LOOKUP_ERROR;
        j += n + sz;
    }
    if (j > end)
        return IDB_JSON_LOOKUP_ERROR;
    if (p->edit >= IDB_JEDIT_INS) {
        idb_json v, ix = {0};
        idb_json_append_node(&ix, raw ? IDB_JSONB_TEXTRAW : IDB_JSONB_TEXT5, nkey, NULL);
        p->oom |= ix.oom;
        rc = edit_substructure(p, &v, &path[i]);
        if (!IDB_JSON_LOOKUP_ISERROR(rc) && !p->oom &&
            idb_json_make_editable(p, ix.nblob + nkey + v.nblob)) {
            uint32_t nins = ix.nblob + nkey + v.nblob;
            idb_json_edit(p, j, 0, NULL, nins);
            if (!p->oom) {
                memcpy(&p->blob[j], ix.blob, ix.nblob);
                k = j + ix.nblob;
                memcpy(&p->blob[k], key, nkey);
                k += nkey;
                memcpy(&p->blob[k], v.blob, v.nblob);
                if (p->delta)
                    size_adjust(p, root);
            }
        }
        idb_json_reset(&v);
        idb_json_reset(&ix);
        return rc;
    }
    return IDB_JSON_LOOKUP_NOTFOUND;
}

static uint32_t lookup_index(idb_json *p, uint32_t root, const char *path)
{
    uint64_t kk = 0;
    uint32_t i, j, n, sz, end, rc;

    if ((p->blob[root] & 0x0f) != IDB_JSONB_ARRAY)
        return IDB_JSON_LOOKUP_NOTFOUND;
    n = idb_json_payload(p, root, &sz);
    for (i = 1; idb_sql_isdigit((unsigned char)path[i]); i++)
        if (kk < 0xffffffffu) /* big enough for NOTFOUND rather than PATHERROR */
            kk = kk * 10 + (uint64_t)(path[i] - '0');
    if (i < 2 || path[i] != ']') {
        if (path[1] != '#')
            return IDB_JSON_LOOKUP_PATHERROR;
        kk = idb_json_array_count(p, root);
        i = 2;
        if (path[2] == '-' && idb_sql_isdigit((unsigned char)path[3])) {
            uint64_t nn = 0;
            i = 3;
            do {
                if (nn < 0xffffffffu)
                    nn = nn * 10 + (uint64_t)(path[i] - '0');
                i++;
            } while (idb_sql_isdigit((unsigned char)path[i]));
            if (nn > kk)
                return IDB_JSON_LOOKUP_NOTFOUND;
            kk -= nn;
        }
        if (path[i] != ']')
            return IDB_JSON_LOOKUP_PATHERROR;
    }
    j = root + n;
    end = j + sz;
    while (j < end) {
        if (kk == 0) {
            if (++p->depth >= IDB_JSON_MAX_DEPTH)
                return IDB_JSON_LOOKUP_TOODEEP;
            rc = idb_json_lookup(p, j, &path[i + 1], 0);
            p->depth--;
            if (p->delta)
                size_adjust(p, root);
            return rc;
        }
        kk--;
        n = idb_json_payload(p, j, &sz);
        if (n == 0)
            return IDB_JSON_LOOKUP_ERROR;
        j += n + sz;
    }
    if (j > end)
        return IDB_JSON_LOOKUP_ERROR;
    if (kk > 0)
        return IDB_JSON_LOOKUP_NOTFOUND;
    if (p->edit >= IDB_JEDIT_INS) {
        idb_json v;
        rc = edit_substructure(p, &v, &path[i + 1]);
        if (!IDB_JSON_LOOKUP_ISERROR(rc) && !p->oom && idb_json_make_editable(p, v.nblob))
            idb_json_edit(p, j, 0, v.blob, v.nblob);
        idb_json_reset(&v);
        if (p->delta)
            size_adjust(p, root);
        return rc;
    }
    return IDB_JSON_LOOKUP_NOTFOUND;
}

uint32_t idb_json_lookup(idb_json *p, uint32_t root, const char *path, uint32_t label)
{
    if (path[0] == 0) {
        if (p->edit && idb_json_make_editable(p, p->nins)) {
            uint32_t sz, n = idb_json_payload(p, root, &sz);
            sz += n;
            if (p->edit == IDB_JEDIT_DEL) {
                if (label > 0) {
                    sz += root - label;
                    root = label;
                }
                idb_json_edit(p, root, sz, NULL, 0);
            } else if (p->edit != IDB_JEDIT_INS) { /* json_insert: it exists, nothing to do */
                idb_json_edit(p, root, sz, p->ins, p->nins);
            }
        }
        p->label = label;
        return root;
    }
    if (path[0] == '.')
        return lookup_key(p, root, path);
    if (path[0] == '[')
        return lookup_index(p, root, path);
    return IDB_JSON_LOOKUP_PATHERROR;
}

int idb_json_merge_patch(idb_json *t, uint32_t it, const idb_json *pa, uint32_t ip, uint32_t depth)
{
    uint32_t n, sz = 0, tcur, tstart, tend_be, tend;
    uint32_t tlabel = 0, ntlabel = 0, sztlabel = 0, tvalue = 0, ntvalue = 0, sztvalue = 0;
    uint32_t pcur, pend, plabel, nplabel, szplabel, pvalue, npvalue, szpvalue;
    uint8_t x = pa->blob[ip] & 0x0f;

    if (x != IDB_JSONB_OBJECT) { /* a patch that is not an object replaces the target */
        uint32_t szp, szt;
        n = idb_json_payload(pa, ip, &sz);
        szp = n + sz;
        sz = 0;
        n = idb_json_payload(t, it, &sz);
        szt = n + sz;
        idb_json_edit(t, it, szt, pa->blob + ip, szp);
        return t->oom ? 3 : 0;
    }
    x = t->blob[it] & 0x0f;
    if (x != IDB_JSONB_OBJECT) { /* the target becomes {} */
        n = idb_json_payload(t, it, &sz);
        idb_json_edit(t, it + n, sz, NULL, 0);
        x = t->blob[it];
        t->blob[it] = (uint8_t)((x & 0xf0) | IDB_JSONB_OBJECT);
    }
    n = idb_json_payload(pa, ip, &sz);
    if (n == 0)
        return 2;
    pcur = ip + n;
    pend = pcur + sz;
    n = idb_json_payload(t, it, &sz);
    if (n == 0)
        return 1;
    tstart = it + n;
    tend_be = tstart + sz;

    while (pcur < pend) {
        uint8_t eplabel, etlabel = 0;
        plabel = pcur;
        eplabel = pa->blob[pcur] & 0x0f;
        if (eplabel < IDB_JSONB_TEXT || eplabel > IDB_JSONB_TEXTRAW)
            return 2;
        nplabel = idb_json_payload(pa, pcur, &szplabel);
        if (nplabel == 0)
            return 2;
        pvalue = pcur + nplabel + szplabel;
        if (pvalue >= pend)
            return 2;
        npvalue = idb_json_payload(pa, pvalue, &szpvalue);
        if (npvalue == 0)
            return 2;
        pcur = pvalue + npvalue + szpvalue;
        if (pcur > pend)
            return 2;

        tcur = tstart;
        tend = (uint32_t)((int64_t)tend_be + t->delta);
        while (tcur < tend) {
            tlabel = tcur;
            etlabel = t->blob[tcur] & 0x0f;
            if (etlabel < IDB_JSONB_TEXT || etlabel > IDB_JSONB_TEXTRAW)
                return 1;
            ntlabel = idb_json_payload(t, tcur, &sztlabel);
            if (ntlabel == 0)
                return 1;
            tvalue = tlabel + ntlabel + sztlabel;
            if (tvalue >= tend)
                return 1;
            ntvalue = idb_json_payload(t, tvalue, &sztvalue);
            if (ntvalue == 0)
                return 1;
            if (tvalue + ntvalue + sztvalue > tend)
                return 1;
            if (idb_json_label_eq((const char *)&pa->blob[plabel + nplabel], szplabel,
                                  eplabel == IDB_JSONB_TEXT || eplabel == IDB_JSONB_TEXTRAW,
                                  (const char *)&t->blob[tlabel + ntlabel], sztlabel,
                                  etlabel == IDB_JSONB_TEXT || etlabel == IDB_JSONB_TEXTRAW))
                break;
            tcur = tvalue + ntvalue + sztvalue;
        }
        x = pa->blob[pvalue] & 0x0f;
        if (tcur < tend) { /* the key exists */
            if (x == 0) { /* null removes it */
                idb_json_edit(t, tlabel, ntlabel + sztlabel + ntvalue + sztvalue, NULL, 0);
                if (t->oom)
                    return 3;
            } else {
                int rc, saved = t->delta;
                t->delta = 0;
                if (depth >= IDB_JSON_MAX_DEPTH)
                    return 4;
                rc = idb_json_merge_patch(t, tvalue, pa, pvalue, depth + 1);
                if (rc)
                    return rc;
                t->delta += saved;
            }
        } else if (x > 0) { /* a new key with a non-null value */
            uint32_t sznew = szplabel + nplabel;
            if ((pa->blob[pvalue] & 0x0f) != IDB_JSONB_OBJECT) {
                idb_json_edit(t, tend, 0, NULL, szpvalue + npvalue + sznew);
                if (t->oom)
                    return 3;
                memcpy(&t->blob[tend], &pa->blob[plabel], sznew);
                memcpy(&t->blob[tend + sznew], &pa->blob[pvalue], szpvalue + npvalue);
            } else {
                int rc, saved;
                idb_json_edit(t, tend, 0, NULL, sznew + 1);
                if (t->oom)
                    return 3;
                memcpy(&t->blob[tend], &pa->blob[plabel], sznew);
                t->blob[tend + sznew] = 0x00;
                saved = t->delta;
                t->delta = 0;
                if (depth >= IDB_JSON_MAX_DEPTH)
                    return 4;
                rc = idb_json_merge_patch(t, tend + sznew, pa, pvalue, depth + 1);
                if (rc)
                    return rc;
                t->delta += saved;
            }
        }
    }
    if (t->delta)
        size_adjust(t, it);
    return t->oom ? 3 : 0;
}

/* %Q: the text between single quotes, each ' doubled. */
char *idb_json_path_error_text(const char *path, uint32_t rc)
{
    const char *head;
    size_t n = 0, len = strlen(path);
    char *z, *o;

    if (rc == IDB_JSON_LOOKUP_NOTARRAY)
        head = "not an array element: ";
    else if (rc == IDB_JSON_LOOKUP_ERROR)
        head = "malformed JSON";
    else if (rc == IDB_JSON_LOOKUP_TOODEEP)
        head = "JSON path too deep";
    else
        head = "bad JSON path: ";
    if (rc == IDB_JSON_LOOKUP_ERROR || rc == IDB_JSON_LOOKUP_TOODEEP) {
        z = malloc(strlen(head) + 1);
        if (z)
            memcpy(z, head, strlen(head) + 1);
        return z;
    }
    for (size_t i = 0; i < len; i++)
        n += path[i] == '\'' ? 2 : 1;
    z = malloc(strlen(head) + n + 3);
    if (!z)
        return NULL;
    o = z;
    memcpy(o, head, strlen(head));
    o += strlen(head);
    *o++ = '\'';
    for (size_t i = 0; i < len; i++) {
        if (path[i] == '\'')
            *o++ = '\'';
        *o++ = path[i];
    }
    *o++ = '\'';
    *o = 0;
    return z;
}

void idb_json_path_error(idb_sql_func_ctx *c, const char *path, uint32_t rc)
{
    char *msg = idb_json_path_error_text(path, rc);

    if (!msg) {
        idb_sql_func_error(c, IDB_SQL_NOMEM, "out of memory");
        return;
    }
    idb_sql_func_error_text(c, IDB_SQL_ERROR, msg);
    free(msg);
}
