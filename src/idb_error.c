/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file idb_error.c
 * @brief Implementation of idb_error_name: IDB_E* codes by name, IngotTS codes passed to IngotTS.
 *
 * @status Complete for the codes in ingotdb.h.
 * @issues None
 * @todo None
 */
#include "ingotdb.h"

#include "ingot/ingotts/ingotts.h"

/* Indexed by IDB_EBUSY - code; one entry per IDB_E* in ingotdb.h, in order. */
static const char *const idb_names[] = {
    "IDB_EBUSY",     "IDB_ENOTFOUND", "IDB_EEXIST",   "IDB_ETYPE",     "IDB_ECORRUPT",
    "IDB_EIO",       "IDB_ENOSPC",    "IDB_ENOMEM",   "IDB_EARG",      "IDB_ESCHEMA",
    "IDB_EREADONLY", "IDB_EREMOTEFS", "IDB_EFAILED",  "IDB_ENOTIMPL",  "IDB_EFULL",
};

_Static_assert(sizeof idb_names / sizeof idb_names[0] == IDB_EBUSY - IDB_ERROR_MIN + 1,
               "idb_names must list every IDB_E* code");
_Static_assert((int)ITS_EARG > (int)IDB_EBUSY, "IDB_E* codes must stay below every ITS_E* code");

const char *idb_error_name(int code)
{
    if (code == IDB_OK)
        return "IDB_OK";
    if (code <= IDB_EBUSY && code >= IDB_ERROR_MIN)
        return idb_names[IDB_EBUSY - code];
    if ((code <= ITS_EVERSION && code >= ITS_EARG) || (code < 0 && code >= ITS_ZSTD_EARG))
        return its_error_name(code);
    return "IDB_UNKNOWN";
}
