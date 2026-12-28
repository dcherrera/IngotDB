/* SPDX-License-Identifier: AGPL-3.0-or-later */
/* Copyright (C) 2026 David (Corey) Herrera */
/**
 * @file sqlite3.h
 * @brief Test shim: a store source compiled unchanged (its `#include <sqlite3.h>` kept) finds this
 *        header first (-Itests/compat/shim) and gets IngotDB's compat names instead
 *        (tests/compat/compile_store.sh). Never installed, never on a product include path.
 *
 * @status Complete
 * @issues None
 * @todo None
 */
#include "idb_sqlite_compat.h"
