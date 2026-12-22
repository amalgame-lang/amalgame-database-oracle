/*
 * Amalgame Standard Library — Amalgame.Database.Oracle
 * Copyright (c) 2026 Bastien MOUGET
 * https://github.com/amalgame-lang/Amalgame
 *
 * Oracle Database binding — dynamic-linked to the Oracle Call
 * Interface (OCI) C library shipped with the vendor-distributed
 * *Oracle Instant Client*. No vendored implementation; the user
 * binary links against `-lclntsh` from the Instant Client install.
 *
 * Works against any Oracle Database release supported by the
 * installed Instant Client (typically the last four major
 * versions: 19c, 21c, 23ai, plus older).
 *
 * Surface (v1):
 *   Open(user, password, connStr) / Close /
 *     IsOpen / LastError                          lifecycle + diag
 *   Exec(sql)                                      DDL / INSERT / UPDATE / DELETE
 *   QueryAll(sql) -> List<List<string>>            SELECT all rows × cols
 *   Changes()                                      rows affected by last Exec
 *   ServerVersion()                                Oracle server release string
 *
 * `connStr` follows the Oracle "Easy Connect" form (no
 * tnsnames.ora needed):
 *
 *   "//127.0.0.1:1521/XEPDB1"
 *   "//db.example.com/PRODSVC"
 *   "myalias"  (TNS alias from $ORACLE_HOME/network/admin/tnsnames.ora)
 *
 * Surface (v0.3): ExecBind / QueryBindAll (:1 placeholders),
 *   Begin / Commit / Rollback.
 * Surface (v0.4): Query(sql, params) -> OracleRows with RowCount,
 *   ColumnCount, ColumnName, ColumnIndex, IsNull, GetString, GetInt,
 *   GetFloat, GetBool, RowsError.
 *
 * NULL cells in QueryAll materialise as the empty string —
 * callers that need to distinguish NULL from `""` should use
 * Query() + IsNull() (v0.4).
 *
 * Threading: AmalgameOracle* is single-owner. OCI is thread-safe
 * when each thread owns its own service-context handle, which is
 * the single-owner property anyway. Distinct handles per thread
 * are fine.
 *
 * Memory: OCI statement handles are OCIHandleFree'd as soon as
 * we've copied the data we need. The service-context, error,
 * and environment handles live for the lifetime of the
 * AmalgameOracle* and are released in Close(). GC finalizer
 * registered so a leaked handle still releases everything
 * eventually.
 *
 * Column buffers: v1 allocates a 4001-byte buffer per column and
 * binds it as SQLT_STR. That covers VARCHAR2(4000), NUMBER (~40
 * chars when text-formatted by OCI), DATE/TIMESTAMP (~30 chars),
 * and ROWID (~18 chars) without truncation. CLOB / LONG / BLOB
 * columns truncate at 4000 bytes in QueryAll (Query reads CLOB / LONG
 * up to 1 MiB).
 *
 * Out of scope (later):
 *   - OCIStmtPrepare2 + cursor / statement caching
 *   - Session pooling (OCISessionPool*) — Oracle connections
 *     are expensive enough that pooling is a real ask
 *   - PL/SQL OUT / INOUT bind variables
 *   - LOB streaming (OCILobRead / OCILobWrite)
 *   - Continuous query notification
 */

#ifndef AMALGAME_DATABASE_ORACLE_H
#define AMALGAME_DATABASE_ORACLE_H

#include "_runtime.h"
#include "Amalgame_Collections.h"

/* The Instant Client SDK installs oci.h directly on the include
 * path the user wires in via AMALGAME_EXTRA_CFLAGS — no need for
 * <oracle/oci.h> nested layouts. */
#if defined(__has_include)
#  if __has_include(<oci.h>)
#    include <oci.h>
#  elif __has_include(<oracle/oci.h>)
#    include <oracle/oci.h>
#  else
#    error "oci.h not found. Install the Oracle Instant Client SDK and set AMALGAME_EXTRA_CFLAGS=-I.../sdk/include."
#  endif
#else
#  include <oci.h>
#endif

#include <errno.h>
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Default per-column buffer size for SELECT result binding.
 * 4000 bytes covers VARCHAR2(4000), the maximum non-LOB string
 * column width in standard Oracle. Plus 1 for the NUL terminator
 * OCI writes when we bind via SQLT_STR. */
#ifndef AMORA_COL_BUFSZ
#  define AMORA_COL_BUFSZ 4001
#endif

typedef struct AmalgameOracle {
    OCIEnv*    env;          /* OCI environment; NULL when closed */
    OCIError*  err;          /* shared error handle */
    OCISvcCtx* svc;          /* service context (post-login); NULL when closed */
    char*      last_error;   /* GC-strdup'd, or NULL */
    i64        last_changes; /* rows affected by the last Exec */
    int        tx_open;      /* v0.3: set by Begin, cleared by Commit/Rollback.
                              * When 1, Exec / ExecBind suppress
                              * OCI_COMMIT_ON_SUCCESS so the user's transaction
                              * survives multiple statements. */
} AmalgameOracle;

/* ── Helpers ────────────────────────────────────────── */

static inline code_string _amor_err_dup(const char* msg) {
    if (!msg) return NULL;
    size_t n = strlen(msg);
    char* p = (char*) code_alloc(n + 1);
    memcpy(p, msg, n + 1);
    return p;
}

/* Pull the latest message off OCIErrorGet against the shared
 * error handle. Strips the trailing newline OCI always appends. */
static inline code_string _amor_err_from_handle(OCIError* err) {
    if (!err) return _amor_err_dup("null error handle");
    text buf[1024];
    sb4  code = 0;
    sword rc = OCIErrorGet(err, 1, NULL, &code, buf, (ub4) sizeof(buf),
                           OCI_HTYPE_ERROR);
    if (rc != OCI_SUCCESS) return _amor_err_dup("OCIErrorGet failed");
    size_t n = strlen((const char*) buf);
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) n--;
    char* p = (char*) code_alloc(n + 1);
    if (n > 0) memcpy(p, buf, n);
    p[n] = '\0';
    return p;
}

/* GC finalizer — releases OCI handles if the user dropped the
 * AmalgameOracle* without calling Close. Safe to call twice
 * because Close zeroes the pointers. */
static void _amor_finalize(void* obj, void* cd) {
    (void) cd;
    AmalgameOracle* db = (AmalgameOracle*) obj;
    if (!db) return;
    if (db->svc && db->err) {
        OCILogoff(db->svc, db->err);
        db->svc = NULL;
    }
    if (db->err) {
        OCIHandleFree(db->err, OCI_HTYPE_ERROR);
        db->err = NULL;
    }
    if (db->env) {
        OCIHandleFree(db->env, OCI_HTYPE_ENV);
        db->env = NULL;
    }
}

static inline AmalgameOracle* _amor_alloc(void) {
    AmalgameOracle* db =
        (AmalgameOracle*) GC_MALLOC(sizeof(AmalgameOracle));
    db->env          = NULL;
    db->err          = NULL;
    db->svc          = NULL;
    db->last_error   = NULL;
    db->last_changes = 0;
    db->tx_open      = 0;
    GC_register_finalizer(db, _amor_finalize, NULL, NULL, NULL);
    return db;
}

/* ── Lifecycle ──────────────────────────────────────── */

static inline AmalgameOracle* Amalgame_Database_Oracle_Open(
        code_string user, code_string password, code_string connStr) {
    AmalgameOracle* db = _amor_alloc();
    if (!user)     { db->last_error = _amor_err_dup("null user");     return db; }
    if (!password) { db->last_error = _amor_err_dup("null password"); return db; }
    if (!connStr)  { db->last_error = _amor_err_dup("null connStr");  return db; }

    sword rc = OCIEnvCreate(&db->env, OCI_DEFAULT | OCI_OBJECT,
                            NULL, NULL, NULL, NULL, 0, NULL);
    if (rc != OCI_SUCCESS || !db->env) {
        db->last_error = _amor_err_dup("OCIEnvCreate failed");
        return db;
    }
    rc = OCIHandleAlloc(db->env, (void**) &db->err,
                        OCI_HTYPE_ERROR, 0, NULL);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_dup("OCIHandleAlloc(ERROR) failed");
        OCIHandleFree(db->env, OCI_HTYPE_ENV);
        db->env = NULL;
        return db;
    }

    rc = OCILogon2(db->env, db->err, &db->svc,
                   (const OraText*) user,     (ub4) strlen(user),
                   (const OraText*) password, (ub4) strlen(password),
                   (const OraText*) connStr,  (ub4) strlen(connStr),
                   OCI_DEFAULT);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(db->err, OCI_HTYPE_ERROR);
        OCIHandleFree(db->env, OCI_HTYPE_ENV);
        db->err = NULL;
        db->env = NULL;
        db->svc = NULL;
        return db;
    }
    return db;
}

static inline void Amalgame_Database_Oracle_Close(AmalgameOracle* db) {
    if (!db) return;
    if (db->svc && db->err) {
        OCILogoff(db->svc, db->err);
        db->svc = NULL;
    }
    if (db->err) {
        OCIHandleFree(db->err, OCI_HTYPE_ERROR);
        db->err = NULL;
    }
    if (db->env) {
        OCIHandleFree(db->env, OCI_HTYPE_ENV);
        db->env = NULL;
    }
}

static inline code_bool Amalgame_Database_Oracle_IsOpen(AmalgameOracle* db) {
    return (db && db->svc) ? 1 : 0;
}

static inline code_string Amalgame_Database_Oracle_LastError(AmalgameOracle* db) {
    if (!db || !db->last_error) return (code_string) "";
    return db->last_error;
}

/* ── Exec ───────────────────────────────────────────── */

/* Run a no-result SQL statement (DDL / INSERT / UPDATE / DELETE).
 * Autocommits via OCI_COMMIT_ON_SUCCESS — Oracle defaults to
 * implicit transactions, and exposing transaction control to v1
 * would multiply the surface area without a clear ask. v2 will
 * add Begin/Commit/Rollback. */
static inline code_bool Amalgame_Database_Oracle_Exec(
        AmalgameOracle* db, code_string sql) {
    if (!db || !db->svc || !db->err) {
        if (db) db->last_error = _amor_err_dup("connection not open");
        return 0;
    }
    if (!sql) {
        db->last_error = _amor_err_dup("null sql");
        return 0;
    }

    OCIStmt* stmt = NULL;
    sword rc = OCIHandleAlloc(db->env, (void**) &stmt,
                              OCI_HTYPE_STMT, 0, NULL);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_dup("OCIHandleAlloc(STMT) failed");
        return 0;
    }

    rc = OCIStmtPrepare(stmt, db->err,
                        (const OraText*) sql, (ub4) strlen(sql),
                        OCI_NTV_SYNTAX, OCI_DEFAULT);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return 0;
    }

    /* iters=1 for non-SELECT; OCI silently ignores it for DDL.
     * Skip OCI_COMMIT_ON_SUCCESS while a user-controlled transaction
     * is open (Begin → Commit/Rollback) so multi-statement
     * transactions survive across Exec calls. Outside a transaction
     * we keep the v1 autocommit-on-success behaviour for backwards
     * compatibility. */
    ub4 exec_mode = db->tx_open ? OCI_DEFAULT : OCI_COMMIT_ON_SUCCESS;
    rc = OCIStmtExecute(db->svc, stmt, db->err,
                        1, 0, NULL, NULL,
                        exec_mode);
    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return 0;
    }

    ub4 n = 0;
    if (OCIAttrGet(stmt, OCI_HTYPE_STMT, &n, NULL,
                   OCI_ATTR_ROW_COUNT, db->err) == OCI_SUCCESS) {
        db->last_changes = (i64) n;
    } else {
        db->last_changes = 0;
    }

    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    db->last_error = _amor_err_dup("");
    return 1;
}

/* ── QueryAll ───────────────────────────────────────── */

/* SELECT and return every row as a List<List<string>>. Each cell
 * is bound via OCIDefineByPos with SQLT_STR — OCI does the text
 * conversion for NUMBER, DATE, TIMESTAMP, RAW, ROWID. NULL cells
 * materialise as "" via the indicator vector.
 *
 * On error the outer list is empty and LastError is set. */
static inline AmalgameList* Amalgame_Database_Oracle_QueryAll(
        AmalgameOracle* db, code_string sql) {
    AmalgameList* rows = AmalgameList_new();
    if (!db || !db->svc || !db->err) {
        if (db) db->last_error = _amor_err_dup("connection not open");
        return rows;
    }
    if (!sql) {
        db->last_error = _amor_err_dup("null sql");
        return rows;
    }

    OCIStmt* stmt = NULL;
    sword rc = OCIHandleAlloc(db->env, (void**) &stmt,
                              OCI_HTYPE_STMT, 0, NULL);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_dup("OCIHandleAlloc(STMT) failed");
        return rows;
    }

    rc = OCIStmtPrepare(stmt, db->err,
                        (const OraText*) sql, (ub4) strlen(sql),
                        OCI_NTV_SYNTAX, OCI_DEFAULT);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return rows;
    }

    /* iters=0 → describe-only execute (don't fetch a row yet,
     * just expose result-set metadata via OCIParamGet). */
    rc = OCIStmtExecute(db->svc, stmt, db->err,
                        0, 0, NULL, NULL, OCI_DEFAULT);
    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return rows;
    }

    ub4 ncols = 0;
    if (OCIAttrGet(stmt, OCI_HTYPE_STMT, &ncols, NULL,
                   OCI_ATTR_PARAM_COUNT, db->err) != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return rows;
    }
    if (ncols == 0) {
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        db->last_error = _amor_err_dup("");
        return rows;
    }

    /* Allocate one re-used buffer + indicator + length per column.
     * code_alloc places them on the GC heap so they're collected
     * when this function returns and `rows` no longer references
     * them. */
    char** bufs = (char**) code_alloc(ncols * sizeof(char*));
    sb2*   inds = (sb2*)   code_alloc(ncols * sizeof(sb2));
    ub2*   lens = (ub2*)   code_alloc(ncols * sizeof(ub2));

    for (ub4 j = 0; j < ncols; j++) {
        bufs[j] = (char*) code_alloc(AMORA_COL_BUFSZ);
        inds[j] = 0;
        lens[j] = 0;
        OCIDefine* def = NULL;
        sword drc = OCIDefineByPos(stmt, &def, db->err, (ub4) (j + 1),
                                    bufs[j], (sb4) AMORA_COL_BUFSZ,
                                    SQLT_STR,
                                    &inds[j], &lens[j], NULL,
                                    OCI_DEFAULT);
        if (drc != OCI_SUCCESS) {
            db->last_error = _amor_err_from_handle(db->err);
            OCIHandleFree(stmt, OCI_HTYPE_STMT);
            return rows;
        }
    }

    i64 nrows = 0;
    while (1) {
        sword frc = OCIStmtFetch2(stmt, db->err, 1,
                                   OCI_FETCH_NEXT, 0, OCI_DEFAULT);
        if (frc == OCI_NO_DATA) break;
        if (frc != OCI_SUCCESS && frc != OCI_SUCCESS_WITH_INFO) {
            db->last_error = _amor_err_from_handle(db->err);
            OCIHandleFree(stmt, OCI_HTYPE_STMT);
            return rows;
        }
        AmalgameList* one = AmalgameList_new();
        for (ub4 j = 0; j < ncols; j++) {
            if (inds[j] == -1) {
                /* NULL cell. */
                char* dup = (char*) code_alloc(1);
                dup[0] = '\0';
                AmalgameList_add(one, (void*) dup);
            } else {
                /* OCI null-terminates SQLT_STR; lens[j] is the
                 * byte count incl. NUL on some platforms, sans NUL
                 * on others — strlen is the portable measure. */
                size_t n = strlen(bufs[j]);
                char* dup = (char*) code_alloc(n + 1);
                if (n > 0) memcpy(dup, bufs[j], n);
                dup[n] = '\0';
                AmalgameList_add(one, (void*) dup);
            }
        }
        AmalgameList_add(rows, (void*) one);
        nrows++;
    }

    db->last_changes = nrows;
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    db->last_error = _amor_err_dup("");
    return rows;
}

/* Rows affected by the last Exec, or row count of the last QueryAll. */
static inline i64 Amalgame_Database_Oracle_Changes(AmalgameOracle* db) {
    return db ? db->last_changes : 0;
}

/* ────────────────────────────────────────────────────────────────
 * v0.3 surface — parameter binding + transactions.
 *
 * Placeholders are Oracle's `:1`, `:2`, … (NOT `?`). Binding goes
 * through OCIBindByPos with SQLT_STR; Oracle applies its standard
 * implicit type conversion at server side (CHAR → NUMBER /
 * DATE / TIMESTAMP / etc.).
 *
 * NULL list entries become SQL NULL via the indicator (-1).
 *
 * Arity mismatches surface as "param count mismatch: got X, sql
 * expects Y" via OCI_ATTR_BIND_COUNT.
 *
 * Transactions: Begin sets `tx_open=1`, which causes Exec/ExecBind
 * to skip OCI_COMMIT_ON_SUCCESS. Commit/Rollback invoke
 * OCITransCommit / OCITransRollback then clear the flag, returning
 * autocommit semantics for subsequent standalone statements.
 * Backwards-compatible: existing code that never calls Begin keeps
 * v1's autocommit behaviour.
 * ──────────────────────────────────────────────────────────────── */

/* Shared bind helper: allocates the statement, prepares, validates
 * arity, binds every param via OCIBindByPos (SQLT_STR). Returns the
 * statement handle on success (caller frees), NULL on failure (with
 * db->last_error set). Caller-allocated lens/inds buffers survive
 * the call so the indicator pointers passed to OCIBindByPos stay
 * valid through OCIStmtExecute. */
static inline OCIStmt* _amor_prepare_bound(
    AmalgameOracle* db, code_string sql, AmalgameList* params,
    sb2** outInds, ub2** outLens)
{
    OCIStmt* stmt = NULL;
    sword rc = OCIHandleAlloc(db->env, (void**) &stmt,
                              OCI_HTYPE_STMT, 0, NULL);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_dup("OCIHandleAlloc(STMT) failed");
        return NULL;
    }
    rc = OCIStmtPrepare(stmt, db->err,
                        (const OraText*) sql, (ub4) strlen(sql),
                        OCI_NTV_SYNTAX, OCI_DEFAULT);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return NULL;
    }
    int n = params ? (int) AmalgameList_size(params) : 0;
    ub4 bcount = 0;
    if (OCIAttrGet(stmt, OCI_HTYPE_STMT, &bcount, NULL,
                   OCI_ATTR_BIND_COUNT, db->err) != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return NULL;
    }
    if ((ub4) n != bcount) {
        char buf[128];
        snprintf(buf, sizeof(buf),
            "param count mismatch: got %d, sql expects %u", n, (unsigned) bcount);
        db->last_error = _amor_err_dup(buf);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        return NULL;
    }
    sb2* inds = (n > 0) ? (sb2*) calloc((size_t)n, sizeof(sb2)) : NULL;
    ub2* lens = (n > 0) ? (ub2*) calloc((size_t)n, sizeof(ub2)) : NULL;
    for (int i = 0; i < n; i++) {
        code_string v = (code_string) AmalgameList_get(params, i);
        OCIBind* bnd = NULL;
        if (v) {
            ub4 vlen = (ub4) strlen(v);
            inds[i] = 0;
            lens[i] = (ub2) (vlen + 1);   /* incl. NUL for SQLT_STR */
            rc = OCIBindByPos(stmt, &bnd, db->err, (ub4)(i + 1),
                              (void*) v, (sb4) lens[i],
                              SQLT_STR,
                              &inds[i], NULL, NULL,
                              0, NULL, OCI_DEFAULT);
        } else {
            inds[i] = -1;
            lens[i] = 0;
            rc = OCIBindByPos(stmt, &bnd, db->err, (ub4)(i + 1),
                              NULL, 0, SQLT_STR,
                              &inds[i], NULL, NULL,
                              0, NULL, OCI_DEFAULT);
        }
        if (rc != OCI_SUCCESS) {
            db->last_error = _amor_err_from_handle(db->err);
            free(inds); free(lens);
            OCIHandleFree(stmt, OCI_HTYPE_STMT);
            return NULL;
        }
    }
    *outInds = inds;
    *outLens = lens;
    return stmt;
}

static inline code_bool Amalgame_Database_Oracle_ExecBind(
        AmalgameOracle* db, code_string sql, AmalgameList* params)
{
    if (!db || !db->svc || !db->err) {
        if (db) db->last_error = _amor_err_dup("connection not open");
        return 0;
    }
    if (!sql) { db->last_error = _amor_err_dup("null sql"); return 0; }
    sb2* inds = NULL;
    ub2* lens = NULL;
    OCIStmt* stmt = _amor_prepare_bound(db, sql, params, &inds, &lens);
    if (!stmt) return 0;
    ub4 exec_mode = db->tx_open ? OCI_DEFAULT : OCI_COMMIT_ON_SUCCESS;
    sword rc = OCIStmtExecute(db->svc, stmt, db->err,
                              1, 0, NULL, NULL, exec_mode);
    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        free(inds); free(lens);
        return 0;
    }
    ub4 nrc = 0;
    if (OCIAttrGet(stmt, OCI_HTYPE_STMT, &nrc, NULL,
                   OCI_ATTR_ROW_COUNT, db->err) == OCI_SUCCESS) {
        db->last_changes = (i64) nrc;
    } else {
        db->last_changes = 0;
    }
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    free(inds); free(lens);
    db->last_error = _amor_err_dup("");
    return 1;
}

static inline AmalgameList* Amalgame_Database_Oracle_QueryBindAll(
        AmalgameOracle* db, code_string sql, AmalgameList* params)
{
    AmalgameList* rows = AmalgameList_new();
    if (!db || !db->svc || !db->err) {
        if (db) db->last_error = _amor_err_dup("connection not open");
        return rows;
    }
    if (!sql) { db->last_error = _amor_err_dup("null sql"); return rows; }
    sb2* inds = NULL;
    ub2* lens = NULL;
    OCIStmt* stmt = _amor_prepare_bound(db, sql, params, &inds, &lens);
    if (!stmt) return rows;
    /* iters=0 → describe-only execute (same pattern as QueryAll). */
    sword rc = OCIStmtExecute(db->svc, stmt, db->err,
                              0, 0, NULL, NULL, OCI_DEFAULT);
    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        free(inds); free(lens);
        return rows;
    }
    ub4 ncols = 0;
    if (OCIAttrGet(stmt, OCI_HTYPE_STMT, &ncols, NULL,
                   OCI_ATTR_PARAM_COUNT, db->err) != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        free(inds); free(lens);
        return rows;
    }
    if (ncols == 0) {
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        free(inds); free(lens);
        db->last_error = _amor_err_dup("");
        return rows;
    }
    char** bufs   = (char**) code_alloc(ncols * sizeof(char*));
    sb2*   outI   = (sb2*)   code_alloc(ncols * sizeof(sb2));
    ub2*   outL   = (ub2*)   code_alloc(ncols * sizeof(ub2));
    for (ub4 j = 0; j < ncols; j++) {
        bufs[j] = (char*) code_alloc(AMORA_COL_BUFSZ);
        outI[j] = 0;
        outL[j] = 0;
        OCIDefine* def = NULL;
        sword drc = OCIDefineByPos(stmt, &def, db->err, (ub4)(j + 1),
                                    bufs[j], (sb4) AMORA_COL_BUFSZ,
                                    SQLT_STR,
                                    &outI[j], &outL[j], NULL,
                                    OCI_DEFAULT);
        if (drc != OCI_SUCCESS) {
            db->last_error = _amor_err_from_handle(db->err);
            OCIHandleFree(stmt, OCI_HTYPE_STMT);
            free(inds); free(lens);
            return rows;
        }
    }
    i64 nrows = 0;
    while (1) {
        sword frc = OCIStmtFetch2(stmt, db->err, 1,
                                   OCI_FETCH_NEXT, 0, OCI_DEFAULT);
        if (frc == OCI_NO_DATA) break;
        if (frc != OCI_SUCCESS && frc != OCI_SUCCESS_WITH_INFO) {
            db->last_error = _amor_err_from_handle(db->err);
            OCIHandleFree(stmt, OCI_HTYPE_STMT);
            free(inds); free(lens);
            return rows;
        }
        AmalgameList* one = AmalgameList_new();
        for (ub4 j = 0; j < ncols; j++) {
            if (outI[j] == -1) {
                char* dup = (char*) code_alloc(1);
                dup[0] = '\0';
                AmalgameList_add(one, (void*) dup);
            } else {
                size_t nn = strlen(bufs[j]);
                char* dup = (char*) code_alloc(nn + 1);
                if (nn > 0) memcpy(dup, bufs[j], nn);
                dup[nn] = '\0';
                AmalgameList_add(one, (void*) dup);
            }
        }
        AmalgameList_add(rows, (void*) one);
        nrows++;
    }
    db->last_changes = nrows;
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    free(inds); free(lens);
    db->last_error = _amor_err_dup("");
    return rows;
}

static inline code_bool Amalgame_Database_Oracle_Begin(AmalgameOracle* db) {
    if (!db || !db->svc || !db->err) {
        if (db) db->last_error = _amor_err_dup("connection not open");
        return 0;
    }
    /* Oracle starts an implicit transaction on the first DML
     * statement; the only state we need to track is whether the
     * user has opened a multi-statement transaction. */
    db->tx_open = 1;
    db->last_error = _amor_err_dup("");
    return 1;
}

static inline code_bool Amalgame_Database_Oracle_Commit(AmalgameOracle* db) {
    if (!db || !db->svc || !db->err) {
        if (db) db->last_error = _amor_err_dup("connection not open");
        return 0;
    }
    sword rc = OCITransCommit(db->svc, db->err, OCI_DEFAULT);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        return 0;
    }
    db->tx_open = 0;
    db->last_error = _amor_err_dup("");
    return 1;
}

static inline code_bool Amalgame_Database_Oracle_Rollback(AmalgameOracle* db) {
    if (!db || !db->svc || !db->err) {
        if (db) db->last_error = _amor_err_dup("connection not open");
        return 0;
    }
    sword rc = OCITransRollback(db->svc, db->err, OCI_DEFAULT);
    if (rc != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        return 0;
    }
    db->tx_open = 0;
    db->last_error = _amor_err_dup("");
    return 1;
}

/* Oracle server release string via OCIServerVersion — e.g.
 * "Oracle Database 23ai Free Release 23.4.0.24.05 - Develop, Learn,
 * and Run for Free". Empty when the connection is closed. */
static inline code_string Amalgame_Database_Oracle_ServerVersion(AmalgameOracle* db) {
    if (!db || !db->svc || !db->err) return (code_string) "";
    text buf[512];
    sword rc = OCIServerVersion(db->svc, db->err, buf,
                                (ub4) sizeof(buf), OCI_HTYPE_SVCCTX);
    if (rc != OCI_SUCCESS) return (code_string) "";
    return _amor_err_dup((const char*) buf);
}

/* ────────────────────────────────────────────────────────────────
 * v0.4 surface — typed result sets. Same API as
 * amalgame-database-postgresql v0.4 and amalgame-database-sqlite
 * v0.5, so code moves between the drivers with only the placeholder
 * style changing (`:1` here, `$1` for PostgreSQL, `?` elsewhere).
 *
 *   let rows = Oracle.Query(db, "SELECT id, name, score FROM t WHERE id > :1", params)
 *   for i in 0..Oracle.RowCount(rows) {
 *       let id: int     = Oracle.GetInt(rows, i, 0)
 *       let name        = Oracle.GetString(rows, i, 1)
 *       let missing     = Oracle.IsNull(rows, i, 2)
 *   }
 *
 * Query() binds `:1`, `:2`, … like ExecBind (pass an empty list when
 * there are none), copies every row of a SELECT into a GC-owned
 * OracleRows and frees the statement. Unlike QueryAll it keeps SQL
 * NULL apart from the empty string (IsNull), keeps column names
 * (ColumnName / ColumnIndex), and parses cells into int / float /
 * bool on demand. Any other statement (INSERT / UPDATE / DELETE,
 * PL/SQL) runs once, gives 0 rows and updates Changes(); outside a
 * Begin / Commit transaction it is committed, like ExecBind.
 *
 * Oracle stores '' as NULL, so IsNull() is true for a value written
 * as ''. Unquoted column names come back in upper case (ID, NAME):
 * quote an alias (SELECT id AS "id") for a lower-case name.
 *
 * Column types — numbers and dates do not depend on NLS settings:
 *   NUMBER, INTEGER, FLOAT   exact decimal text ("2.5", "-0.125",
 *                            "9007199254740993"), so GetInt keeps all
 *                            64 bits and GetString keeps every digit
 *   BINARY_FLOAT / _DOUBLE   shortest text that reads back exactly
 *   DATE                     "2026-12-22 10:30:00"
 *   TIMESTAMP(n)             "2026-12-22 10:30:00.123456" (n digits)
 *   VARCHAR2, CHAR, NCHAR,   text in the client character set (set
 *   NVARCHAR2, CLOB, LONG    NLS_LANG=.AL32UTF8 for UTF-8); CLOB and
 *                            LONG up to 1 MiB
 *   RAW, BLOB                hex text (BLOB up to 64 KiB)
 *   anything else            Oracle's text conversion (TIMESTAMP WITH
 *                            TIME ZONE, INTERVAL, ROWID, …)
 * A value longer than its limit is cut and RowsError says so.
 *
 * Accessors never crash on bad input: an out-of-range row/column, a
 * NULL cell or a cell that does not parse gives the zero value (0,
 * 0.0, false, "") and the last two set RowsError(rows). On a failed
 * query RowCount is 0 and the error is in both LastError(db) and
 * RowsError(rows).
 * ──────────────────────────────────────────────────────────────── */

#ifndef AMORA_LOB_BUFSZ
#  define AMORA_LOB_BUFSZ (1024 * 1024 + 1)
#endif

/* Result set copied out of the driver: every cell is kept as text,
 * NULL pointer = SQL NULL. Accessors parse on demand. */
typedef struct AmalgameOracleRows {
    int    nrows;
    int    ncols;
    int    cap;        /* allocated rows */
    char** values;     /* nrows * ncols, row-major; NULL = SQL NULL */
    char** names;      /* ncols column names */
    char*  last_error; /* error of the query or of the last accessor */
} AmalgameOracleRows;

static inline AmalgameOracleRows* _amor_rows_alloc(void) {
    AmalgameOracleRows* rs = (AmalgameOracleRows*) GC_MALLOC(sizeof(AmalgameOracleRows));
    rs->nrows = 0;
    rs->ncols = 0;
    rs->cap = 0;
    rs->values = NULL;
    rs->names = NULL;
    rs->last_error = _amor_err_dup("");
    return rs;
}

/* Set the column count; names start as "" and are filled by the caller. */
static inline void _amor_rows_set_columns(AmalgameOracleRows* rs, int ncols) {
    rs->ncols = ncols;
    rs->names = (char**) GC_MALLOC((size_t)(ncols > 0 ? ncols : 1) * sizeof(char*));
    for (int j = 0; j < ncols; j++) rs->names[j] = (char*) "";
}

/* Append a row of NULL cells and return its first cell. */
static inline char** _amor_rows_add_row(AmalgameOracleRows* rs) {
    size_t w = (size_t)(rs->ncols > 0 ? rs->ncols : 1);
    if (rs->nrows == rs->cap) {
        int ncap = rs->cap ? rs->cap * 2 : 16;
        char** nv = (char**) GC_MALLOC((size_t) ncap * w * sizeof(char*));
        if (rs->values) memcpy(nv, rs->values, (size_t) rs->nrows * w * sizeof(char*));
        rs->values = nv;
        rs->cap = ncap;
    }
    char** row = rs->values + (size_t) rs->nrows * w;
    for (int j = 0; j < rs->ncols; j++) row[j] = NULL;
    rs->nrows++;
    return row;
}

/* GC copy of n bytes plus a NUL terminator. */
static inline char* _amor_cell_dup(const char* p, size_t n) {
    char* c = (char*) code_alloc(n + 1);
    if (p && n > 0) memcpy(c, p, n);
    c[n] = '\0';
    return c;
}

/* Shortest text that reads back as the same double (or float when
 * `single` is set): 2.5 -> "2.5", 0.1 -> "0.1". */
static inline void _amor_fmt_real(double v, int single, char* out, size_t cap) {
    if (v != v) { snprintf(out, cap, "NaN"); return; }
    if (v > DBL_MAX)  { snprintf(out, cap, "Infinity"); return; }
    if (v < -DBL_MAX) { snprintf(out, cap, "-Infinity"); return; }
    int maxp = single ? 9 : 17;
    for (int p = 1; p <= maxp; p++) {
        snprintf(out, cap, "%.*g", p, v);
        double back = strtod(out, NULL);
        if (single ? ((float) back == (float) v) : (back == v)) return;
    }
}

static inline i64 Amalgame_Database_Oracle_RowCount(AmalgameOracleRows* rs) {
    return rs ? (i64) rs->nrows : 0;
}

static inline i64 Amalgame_Database_Oracle_ColumnCount(AmalgameOracleRows* rs) {
    return rs ? (i64) rs->ncols : 0;
}

static inline code_string Amalgame_Database_Oracle_RowsError(AmalgameOracleRows* rs) {
    if (!rs || !rs->last_error) return (code_string) "";
    return rs->last_error;
}

static inline code_string Amalgame_Database_Oracle_ColumnName(AmalgameOracleRows* rs, i64 col) {
    if (!rs || col < 0 || col >= rs->ncols) {
        if (rs) rs->last_error = _amor_err_dup("column index out of range");
        return (code_string) "";
    }
    return rs->names[col];
}

/* Index of the column called `name`, or -1 when there is none. */
static inline i64 Amalgame_Database_Oracle_ColumnIndex(AmalgameOracleRows* rs, code_string name) {
    if (!rs || !name) return -1;
    for (int j = 0; j < rs->ncols; j++) {
        if (strcmp(rs->names[j], name) == 0) return (i64) j;
    }
    rs->last_error = _amor_err_dup("no such column");
    return -1;
}

/* Pointer to the cell, or NULL for SQL NULL / out of range (the
 * latter also sets last_error). `*inRange` tells the two apart. */
static inline const char* _amor_cell(AmalgameOracleRows* rs, i64 row, i64 col, int* inRange) {
    *inRange = 0;
    if (!rs || row < 0 || row >= rs->nrows || col < 0 || col >= rs->ncols) {
        if (rs) rs->last_error = _amor_err_dup("row or column index out of range");
        return NULL;
    }
    *inRange = 1;
    return rs->values[(size_t) row * (size_t) rs->ncols + (size_t) col];
}

static inline code_bool Amalgame_Database_Oracle_IsNull(AmalgameOracleRows* rs, i64 row, i64 col) {
    int ok;
    const char* v = _amor_cell(rs, row, col, &ok);
    return (ok && v == NULL) ? 1 : 0;
}

/* Text of the cell; "" for NULL (check IsNull to tell them apart). */
static inline code_string Amalgame_Database_Oracle_GetString(AmalgameOracleRows* rs, i64 row, i64 col) {
    int ok;
    const char* v = _amor_cell(rs, row, col, &ok);
    return v ? (code_string) v : (code_string) "";
}

static inline i64 Amalgame_Database_Oracle_GetInt(AmalgameOracleRows* rs, i64 row, i64 col) {
    int ok;
    const char* v = _amor_cell(rs, row, col, &ok);
    if (!v) return 0;
    char* end = NULL;
    errno = 0;
    long long x = strtoll(v, &end, 10);
    if (end == v || *end != '\0' || errno == ERANGE) {
        rs->last_error = _amor_err_dup("cell is not a 64-bit integer");
        return 0;
    }
    return (i64) x;
}

static inline double Amalgame_Database_Oracle_GetFloat(AmalgameOracleRows* rs, i64 row, i64 col) {
    int ok;
    const char* v = _amor_cell(rs, row, col, &ok);
    if (!v) return 0.0;
    char* end = NULL;
    double x = strtod(v, &end);
    if (end == v || *end != '\0') {
        rs->last_error = _amor_err_dup("cell is not a number");
        return 0.0;
    }
    return x;
}

/* ASCII case-insensitive equality. */
static inline int _amor_ieq(const char* a, const char* b) {
    for (; *a && *b; a++, b++) {
        char x = (*a >= 'A' && *a <= 'Z') ? (char)(*a + 32) : *a;
        char y = (*b >= 'A' && *b <= 'Z') ? (char)(*b + 32) : *b;
        if (x != y) return 0;
    }
    return *a == *b;
}

/* "1" / "0", "t" / "f" and "true" / "false" (any case). */
static inline code_bool Amalgame_Database_Oracle_GetBool(AmalgameOracleRows* rs, i64 row, i64 col) {
    int ok;
    const char* v = _amor_cell(rs, row, col, &ok);
    if (!v) return 0;
    if (strcmp(v, "1") == 0 || _amor_ieq(v, "t") || _amor_ieq(v, "true")) return 1;
    if (strcmp(v, "0") == 0 || _amor_ieq(v, "f") || _amor_ieq(v, "false")) return 0;
    rs->last_error = _amor_err_dup("cell is not a boolean");
    return 0;
}

/* Oracle's text-minimum number format drops the leading zero
 * (".5", "-.125"); put it back so other languages parse it too. */
static inline char* _amor_fix_number(const char* s, size_t n) {
    if (n > 0 && s[0] == '.') {
        char* c = (char*) code_alloc(n + 2);
        c[0] = '0';
        memcpy(c + 1, s, n);
        c[n + 1] = '\0';
        return c;
    }
    if (n > 1 && s[0] == '-' && s[1] == '.') {
        char* c = (char*) code_alloc(n + 2);
        c[0] = '-';
        c[1] = '0';
        memcpy(c + 2, s + 1, n - 1);
        c[n + 1] = '\0';
        return c;
    }
    return _amor_cell_dup(s, n);
}

/* Bytes as upper-case hex, like Oracle shows RAW. */
static inline char* _amor_hex(const unsigned char* p, size_t n) {
    static const char digits[] = "0123456789ABCDEF";
    char* c = (char*) code_alloc(n * 2 + 1);
    for (size_t i = 0; i < n; i++) {
        c[2 * i]     = digits[p[i] >> 4];
        c[2 * i + 1] = digits[p[i] & 0x0F];
    }
    c[n * 2] = '\0';
    return c;
}

/* NUMBER as exact decimal text, whatever NLS_NUMERIC_CHARACTERS the
 * session uses. NULL on error (the error handle says why). */
static inline char* _amor_number_text(OCIError* err, const OCINumber* num) {
    static const char fmt[] = "TM9";
    static const char nls[] = "NLS_NUMERIC_CHARACTERS='.,'";
    char buf[128];
    ub4 len = (ub4) sizeof(buf);
    if (OCINumberToText(err, num,
                        (const oratext*) fmt, (ub4) (sizeof(fmt) - 1),
                        (const oratext*) nls, (ub4) (sizeof(nls) - 1),
                        &len, (oratext*) buf) != OCI_SUCCESS) {
        return NULL;
    }
    return _amor_fix_number(buf, (size_t) len);
}

/* DATE as "YYYY-MM-DD HH:MM:SS". */
static inline char* _amor_date_text(const OCIDate* d) {
    sb2 yy; ub1 mm, dd, hh, mi, ss;
    OCIDateGetDate(d, &yy, &mm, &dd);
    OCIDateGetTime(d, &hh, &mi, &ss);
    char buf[64];
    snprintf(buf, sizeof(buf), "%04d-%02u-%02u %02u:%02u:%02u",
             (int) yy, (unsigned) mm, (unsigned) dd,
             (unsigned) hh, (unsigned) mi, (unsigned) ss);
    return _amor_cell_dup(buf, strlen(buf));
}

/* TIMESTAMP(fprec) as "YYYY-MM-DD HH:MM:SS[.fff…]" with fprec
 * fractional digits. NULL on error (the error handle says why). */
static inline char* _amor_timestamp_text(OCIEnv* env, OCIError* err,
                                         OCIDateTime* ts, int fprec) {
    char fmt[40];
    if (fprec > 0)
        snprintf(fmt, sizeof(fmt), "YYYY-MM-DD HH24:MI:SS.FF%d", fprec);
    else
        snprintf(fmt, sizeof(fmt), "YYYY-MM-DD HH24:MI:SS");
    char buf[128];
    ub4 len = (ub4) sizeof(buf);
    if (OCIDateTimeToText(env, err, ts, (const oratext*) fmt, (ub1) strlen(fmt),
                          (ub1) (fprec > 0 ? fprec : 0), NULL, 0,
                          &len, (oratext*) buf) != OCI_SUCCESS) {
        return NULL;
    }
    return _amor_cell_dup(buf, (size_t) len);
}

/* How Query fetches each result column. */
enum { _AMOR_K_TEXT = 0, _AMOR_K_NUMBER, _AMOR_K_BFLOAT, _AMOR_K_BDOUBLE,
       _AMOR_K_DATE, _AMOR_K_TIMESTAMP, _AMOR_K_LONGTEXT, _AMOR_K_BLOB };

static inline int _amor_column_kind(ub2 t) {
    switch (t) {
        case SQLT_NUM:
        case SQLT_INT:
        case SQLT_FLT:
        case SQLT_VNU:
            return _AMOR_K_NUMBER;
        case SQLT_IBFLOAT:
        case SQLT_BFLOAT:
            return _AMOR_K_BFLOAT;
        case SQLT_IBDOUBLE:
        case SQLT_BDOUBLE:
            return _AMOR_K_BDOUBLE;
        case SQLT_DAT:
            return _AMOR_K_DATE;
        case SQLT_TIMESTAMP:
            return _AMOR_K_TIMESTAMP;
        case SQLT_CLOB:
        case SQLT_LNG:
            return _AMOR_K_LONGTEXT;
        case SQLT_BLOB:
            return _AMOR_K_BLOB;
        default:
            return _AMOR_K_TEXT;
    }
}

static inline AmalgameOracleRows* Amalgame_Database_Oracle_Query(
        AmalgameOracle* db, code_string sql, AmalgameList* params)
{
    AmalgameOracleRows* rs = _amor_rows_alloc();
    if (!db || !db->svc || !db->err) {
        if (db) db->last_error = _amor_err_dup("connection not open");
        rs->last_error = _amor_err_dup("connection not open");
        return rs;
    }
    if (!sql) {
        db->last_error = _amor_err_dup("null sql");
        rs->last_error = db->last_error;
        return rs;
    }
    sb2* pinds = NULL;
    ub2* plens = NULL;
    OCIStmt* stmt = _amor_prepare_bound(db, sql, params, &pinds, &plens);
    if (!stmt) {
        rs->last_error = db->last_error;
        return rs;
    }
    ub2 stype = 0;
    if (OCIAttrGet(stmt, OCI_HTYPE_STMT, &stype, NULL,
                   OCI_ATTR_STMT_TYPE, db->err) != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        rs->last_error = db->last_error;
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        free(pinds); free(plens);
        return rs;
    }
    if (stype != OCI_STMT_SELECT) {
        /* DML / DDL / PL/SQL: run once, same commit rule as ExecBind. */
        ub4 exec_mode = db->tx_open ? OCI_DEFAULT : OCI_COMMIT_ON_SUCCESS;
        sword rc = OCIStmtExecute(db->svc, stmt, db->err, 1, 0, NULL, NULL, exec_mode);
        if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
            db->last_error = _amor_err_from_handle(db->err);
            rs->last_error = db->last_error;
            OCIHandleFree(stmt, OCI_HTYPE_STMT);
            free(pinds); free(plens);
            return rs;
        }
        ub4 nrc = 0;
        if (OCIAttrGet(stmt, OCI_HTYPE_STMT, &nrc, NULL,
                       OCI_ATTR_ROW_COUNT, db->err) == OCI_SUCCESS) {
            db->last_changes = (i64) nrc;
        } else {
            db->last_changes = 0;
        }
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        free(pinds); free(plens);
        db->last_error = _amor_err_dup("");
        return rs;
    }
    /* iters=0 → describe only; rows come from OCIStmtFetch2 below. */
    sword rc = OCIStmtExecute(db->svc, stmt, db->err, 0, 0, NULL, NULL, OCI_DEFAULT);
    if (rc != OCI_SUCCESS && rc != OCI_SUCCESS_WITH_INFO) {
        db->last_error = _amor_err_from_handle(db->err);
        rs->last_error = db->last_error;
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        free(pinds); free(plens);
        return rs;
    }
    ub4 ncols = 0;
    if (OCIAttrGet(stmt, OCI_HTYPE_STMT, &ncols, NULL,
                   OCI_ATTR_PARAM_COUNT, db->err) != OCI_SUCCESS) {
        db->last_error = _amor_err_from_handle(db->err);
        rs->last_error = db->last_error;
        OCIHandleFree(stmt, OCI_HTYPE_STMT);
        free(pinds); free(plens);
        return rs;
    }
    _amor_rows_set_columns(rs, (int) ncols);
    size_t nc = ncols > 0 ? (size_t) ncols : 1;
    int*          kinds = (int*)          calloc(nc, sizeof(int));
    sb2*          inds  = (sb2*)          calloc(nc, sizeof(sb2));
    ub2*          alens = (ub2*)          calloc(nc, sizeof(ub2));
    char**        bufs  = (char**)        calloc(nc, sizeof(char*));
    size_t*       caps  = (size_t*)       calloc(nc, sizeof(size_t));
    OCINumber*    nums  = (OCINumber*)    calloc(nc, sizeof(OCINumber));
    double*       dbls  = (double*)       calloc(nc, sizeof(double));
    OCIDate*      dates = (OCIDate*)      calloc(nc, sizeof(OCIDate));
    OCIDateTime** stamps = (OCIDateTime**) calloc(nc, sizeof(OCIDateTime*));
    int*          fprec = (int*)          calloc(nc, sizeof(int));
    int failed = 0;
    int truncated = -1;
    for (ub4 j = 0; j < ncols && !failed; j++) {
        OCIParam* prm = NULL;
        if (OCIParamGet(stmt, OCI_HTYPE_STMT, db->err, (void**) &prm, j + 1) != OCI_SUCCESS) {
            db->last_error = _amor_err_from_handle(db->err);
            failed = 1;
            break;
        }
        ub2 dtype = 0, dsize = 0;
        sb1 scale = 0;
        text* name = NULL;
        ub4 nlen = 0;
        OCIAttrGet(prm, OCI_DTYPE_PARAM, &dtype, NULL, OCI_ATTR_DATA_TYPE, db->err);
        OCIAttrGet(prm, OCI_DTYPE_PARAM, &dsize, NULL, OCI_ATTR_DATA_SIZE, db->err);
        OCIAttrGet(prm, OCI_DTYPE_PARAM, &scale, NULL, OCI_ATTR_SCALE, db->err);
        OCIAttrGet(prm, OCI_DTYPE_PARAM, &name, &nlen, OCI_ATTR_NAME, db->err);
        rs->names[j] = _amor_cell_dup((const char*) name, name ? (size_t) nlen : 0);
        OCIDescriptorFree(prm, OCI_DTYPE_PARAM);

        kinds[j] = _amor_column_kind(dtype);
        void* valuep = NULL;
        sb4 vsize = 0;
        ub2 dty = SQLT_STR;
        switch (kinds[j]) {
            case _AMOR_K_NUMBER:
                valuep = &nums[j]; vsize = (sb4) sizeof(OCINumber); dty = SQLT_VNU;
                break;
            case _AMOR_K_BFLOAT:
            case _AMOR_K_BDOUBLE:
                valuep = &dbls[j]; vsize = (sb4) sizeof(double); dty = SQLT_BDOUBLE;
                break;
            case _AMOR_K_DATE:
                valuep = &dates[j]; vsize = (sb4) sizeof(OCIDate); dty = SQLT_ODT;
                break;
            case _AMOR_K_TIMESTAMP:
                if (OCIDescriptorAlloc(db->env, (void**) &stamps[j],
                                       OCI_DTYPE_TIMESTAMP, 0, NULL) != OCI_SUCCESS) {
                    db->last_error = _amor_err_dup("OCIDescriptorAlloc(TIMESTAMP) failed");
                    failed = 1;
                    break;
                }
                fprec[j] = (scale > 0 && scale <= 9) ? (int) scale : 0;
                valuep = &stamps[j]; vsize = (sb4) sizeof(OCIDateTime*); dty = SQLT_TIMESTAMP;
                break;
            case _AMOR_K_BLOB:
                caps[j] = 65535;
                bufs[j] = (char*) malloc(caps[j]);
                valuep = bufs[j]; vsize = (sb4) caps[j]; dty = SQLT_BIN;
                break;
            case _AMOR_K_LONGTEXT:
                caps[j] = AMORA_LOB_BUFSZ;
                bufs[j] = (char*) malloc(caps[j]);
                valuep = bufs[j]; vsize = (sb4) caps[j]; dty = SQLT_STR;
                break;
            default: {
                /* Up to 4 bytes per character in the client charset. */
                size_t cap = (size_t) dsize * 4 + 1;
                if (cap < 256) cap = 256;
                caps[j] = cap;
                bufs[j] = (char*) malloc(cap);
                valuep = bufs[j]; vsize = (sb4) cap; dty = SQLT_STR;
                break;
            }
        }
        if (failed) break;
        OCIDefine* def = NULL;
        if (OCIDefineByPos(stmt, &def, db->err, j + 1, valuep, vsize, dty,
                           &inds[j], &alens[j], NULL, OCI_DEFAULT) != OCI_SUCCESS) {
            db->last_error = _amor_err_from_handle(db->err);
            failed = 1;
        }
    }

    while (!failed) {
        sword frc = OCIStmtFetch2(stmt, db->err, 1, OCI_FETCH_NEXT, 0, OCI_DEFAULT);
        if (frc == OCI_NO_DATA) break;
        if (frc != OCI_SUCCESS && frc != OCI_SUCCESS_WITH_INFO) {
            db->last_error = _amor_err_from_handle(db->err);
            failed = 1;
            break;
        }
        char** row = _amor_rows_add_row(rs);
        for (ub4 j = 0; j < ncols; j++) {
            if (inds[j] == -1) continue;   /* SQL NULL stays a NULL pointer */
            if (inds[j] == -2 || inds[j] > 0) {
                if (truncated < 0) truncated = (int) j;
            }
            char tmp[128];
            switch (kinds[j]) {
                case _AMOR_K_NUMBER:
                    row[j] = _amor_number_text(db->err, &nums[j]);
                    if (!row[j]) {
                        db->last_error = _amor_err_from_handle(db->err);
                        failed = 1;
                    }
                    break;
                case _AMOR_K_BFLOAT:
                case _AMOR_K_BDOUBLE:
                    _amor_fmt_real(dbls[j], kinds[j] == _AMOR_K_BFLOAT, tmp, sizeof(tmp));
                    row[j] = _amor_cell_dup(tmp, strlen(tmp));
                    break;
                case _AMOR_K_DATE:
                    row[j] = _amor_date_text(&dates[j]);
                    break;
                case _AMOR_K_TIMESTAMP:
                    row[j] = _amor_timestamp_text(db->env, db->err, stamps[j], fprec[j]);
                    if (!row[j]) {
                        db->last_error = _amor_err_from_handle(db->err);
                        failed = 1;
                    }
                    break;
                case _AMOR_K_BLOB:
                    row[j] = _amor_hex((const unsigned char*) bufs[j], (size_t) alens[j]);
                    break;
                default:
                    /* SQLT_STR is NUL-terminated. */
                    row[j] = _amor_cell_dup(bufs[j], strnlen(bufs[j], caps[j]));
                    break;
            }
            if (failed) break;
        }
    }

    for (ub4 j = 0; j < ncols; j++) {
        free(bufs[j]);
        if (stamps[j]) OCIDescriptorFree(stamps[j], OCI_DTYPE_TIMESTAMP);
    }
    free(kinds); free(inds); free(alens); free(bufs); free(caps);
    free(nums); free(dbls); free(dates); free(stamps); free(fprec);
    OCIHandleFree(stmt, OCI_HTYPE_STMT);
    free(pinds); free(plens);
    if (failed) {
        rs->last_error = db->last_error;
        rs->nrows = 0;
        return rs;
    }
    db->last_changes = (i64) rs->nrows;
    db->last_error = _amor_err_dup("");
    if (truncated >= 0) {
        char msg[160];
        snprintf(msg, sizeof(msg), "value truncated in column %d (%s)",
                 truncated, rs->names[truncated]);
        rs->last_error = _amor_err_dup(msg);
    }
    return rs;
}

#endif /* AMALGAME_DATABASE_ORACLE_H */
