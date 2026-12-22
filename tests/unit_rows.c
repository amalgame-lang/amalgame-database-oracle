/*
 * Offline unit tests for the typed result-set accessors (v0.4).
 * No database server needed: rows are built by hand with the same
 * internal helpers Query() uses, then read back through the public
 * accessors. Prints one "[PASS] name" / "[FAIL] name" line per case;
 * run_tests.sh greps for them.
 */
#include "_runtime.h"
#include "Amalgame_Collections.h"
#include "Amalgame_Database_Oracle.h"

static int failures = 0;

static void check(int ok, const char* name) {
    printf("%s %s\n", ok ? "[PASS]" : "[FAIL]", name);
    if (!ok) failures++;
}

static int has_error(AmalgameOracleRows* rs) {
    return strlen(Amalgame_Database_Oracle_RowsError(rs)) > 0;
}

static AmalgameOracleRows* sample(void) {
    /* id | name | score | active   — mirrors the integration test */
    AmalgameOracleRows* rs = _amor_rows_alloc();
    _amor_rows_set_columns(rs, 4);
    rs->names[0] = (char*) "id";
    rs->names[1] = (char*) "name";
    rs->names[2] = (char*) "score";
    rs->names[3] = (char*) "active";
    const char* data[3][4] = {
        { "9007199254740993", "Zo\xc3\xa9", "2.5",    "1"  },
        { "3",                NULL,       "-0.125", NULL },
        { "2",                "",         NULL,     "0"  },
    };
    for (int i = 0; i < 3; i++) {
        char** row = _amor_rows_add_row(rs);
        for (int j = 0; j < 4; j++) {
            if (data[i][j]) row[j] = _amor_cell_dup(data[i][j], strlen(data[i][j]));
        }
    }
    return rs;
}

static void test_common(void) {
    AmalgameOracleRows* t = sample();
    check(Amalgame_Database_Oracle_RowCount(t) == 3 && Amalgame_Database_Oracle_ColumnCount(t) == 4 && !has_error(t),
          "unit shape");
    check(strcmp(Amalgame_Database_Oracle_ColumnName(t, 2), "score") == 0
          && Amalgame_Database_Oracle_ColumnIndex(t, "active") == 3
          && Amalgame_Database_Oracle_ColumnIndex(t, "nope") == -1,
          "unit column names");
    check(Amalgame_Database_Oracle_GetInt(t, 0, 0) == 9007199254740993LL, "unit getint 64-bit");
    check(strcmp(Amalgame_Database_Oracle_GetString(t, 0, 1), "Zo\xc3\xa9") == 0, "unit getstring utf-8");
    check(Amalgame_Database_Oracle_GetFloat(t, 0, 2) == 2.5 && Amalgame_Database_Oracle_GetFloat(t, 1, 2) == -0.125,
          "unit getfloat");
    check(Amalgame_Database_Oracle_GetBool(t, 0, 3) && !Amalgame_Database_Oracle_GetBool(t, 2, 3) && Amalgame_Database_Oracle_IsNull(t, 1, 3)
          && !Amalgame_Database_Oracle_GetBool(t, 1, 3),
          "unit getbool");
    check(Amalgame_Database_Oracle_IsNull(t, 1, 1) && !Amalgame_Database_Oracle_IsNull(t, 2, 1)
          && strcmp(Amalgame_Database_Oracle_GetString(t, 1, 1), "") == 0
          && strcmp(Amalgame_Database_Oracle_GetString(t, 2, 1), "") == 0
          && Amalgame_Database_Oracle_IsNull(t, 2, 2) && Amalgame_Database_Oracle_GetFloat(t, 2, 2) == 0.0
          && !Amalgame_Database_Oracle_IsNull(t, 0, 0),
          "unit isnull vs empty string");

    AmalgameOracleRows* e = sample();
    check(Amalgame_Database_Oracle_GetInt(e, 0, 1) == 0 && has_error(e), "unit getint on text sets RowsError");
    e = sample();
    check(Amalgame_Database_Oracle_GetFloat(e, 0, 1) == 0.0 && has_error(e), "unit getfloat on text sets RowsError");
    e = sample();
    check(Amalgame_Database_Oracle_GetBool(e, 0, 1) == 0 && has_error(e), "unit getbool on text sets RowsError");
    e = sample();
    check(Amalgame_Database_Oracle_GetInt(e, 1, 2) == 0 && has_error(e), "unit getint on decimal sets RowsError");

    e = sample();
    check(strcmp(Amalgame_Database_Oracle_GetString(e, 99, 0), "") == 0 && !Amalgame_Database_Oracle_IsNull(e, 99, 0)
          && Amalgame_Database_Oracle_GetInt(e, 0, -1) == 0 && strcmp(Amalgame_Database_Oracle_ColumnName(e, 4), "") == 0
          && has_error(e),
          "unit out of range is safe");

    /* GetBool spellings */
    AmalgameOracleRows* b = _amor_rows_alloc();
    _amor_rows_set_columns(b, 1);
    const char* words[] = { "TRUE", "False", "t", "F", "true", "0" };
    for (int i = 0; i < 6; i++) {
        char** row = _amor_rows_add_row(b);
        row[0] = _amor_cell_dup(words[i], strlen(words[i]));
    }
    check(Amalgame_Database_Oracle_GetBool(b, 0, 0) && !Amalgame_Database_Oracle_GetBool(b, 1, 0) && Amalgame_Database_Oracle_GetBool(b, 2, 0)
          && !Amalgame_Database_Oracle_GetBool(b, 3, 0) && Amalgame_Database_Oracle_GetBool(b, 4, 0) && !Amalgame_Database_Oracle_GetBool(b, 5, 0)
          && !has_error(b),
          "unit getbool spellings");

    /* Many rows: the row array grows past its first allocation. */
    AmalgameOracleRows* g = _amor_rows_alloc();
    _amor_rows_set_columns(g, 2);
    for (int i = 0; i < 1000; i++) {
        char num[32];
        snprintf(num, sizeof(num), "%d", i);
        char** row = _amor_rows_add_row(g);
        row[0] = _amor_cell_dup(num, strlen(num));
    }
    check(Amalgame_Database_Oracle_RowCount(g) == 1000 && Amalgame_Database_Oracle_GetInt(g, 999, 0) == 999
          && Amalgame_Database_Oracle_GetInt(g, 500, 0) == 500 && Amalgame_Database_Oracle_IsNull(g, 999, 1),
          "unit row growth");

    /* Real-number text: shortest form that reads back exactly. */
    char buf[64];
    int ok = 1;
    _amor_fmt_real(2.5, 0, buf, sizeof(buf));          ok &= strcmp(buf, "2.5") == 0;
    _amor_fmt_real(0.1, 0, buf, sizeof(buf));          ok &= strcmp(buf, "0.1") == 0;
    _amor_fmt_real(-0.125, 0, buf, sizeof(buf));       ok &= strcmp(buf, "-0.125") == 0;
    _amor_fmt_real((double) 0.1f, 1, buf, sizeof(buf)); ok &= strcmp(buf, "0.1") == 0;
    _amor_fmt_real(1.0 / 3.0, 0, buf, sizeof(buf));    ok &= strtod(buf, NULL) == 1.0 / 3.0;
    _amor_fmt_real(1e300, 0, buf, sizeof(buf));        ok &= strtod(buf, NULL) == 1e300;
    check(ok, "unit real formatting");

    /* Query on a handle that never connected. */
    AmalgameOracleRows* q = Amalgame_Database_Oracle_Query(NULL, "SELECT 1", AmalgameList_new());
    check(Amalgame_Database_Oracle_RowCount(q) == 0 && Amalgame_Database_Oracle_ColumnCount(q) == 0
          && strcmp(Amalgame_Database_Oracle_RowsError(q), "connection not open") == 0
          && Amalgame_Database_Oracle_GetInt(q, 0, 0) == 0 && !Amalgame_Database_Oracle_IsNull(q, 0, 0),
          "unit query without connection");
    check(Amalgame_Database_Oracle_RowCount(NULL) == 0 && Amalgame_Database_Oracle_ColumnIndex(NULL, "x") == -1
          && strcmp(Amalgame_Database_Oracle_RowsError(NULL), "") == 0
          && strcmp(Amalgame_Database_Oracle_GetString(NULL, 0, 0), "") == 0,
          "unit null rows handle");
}

static void test_oracle(void) {
    check(strcmp(_amor_fix_number(".5", 2), "0.5") == 0
          && strcmp(_amor_fix_number("-.125", 5), "-0.125") == 0
          && strcmp(_amor_fix_number("2.5", 3), "2.5") == 0
          && strcmp(_amor_fix_number("-7", 2), "-7") == 0
          && strcmp(_amor_fix_number("9007199254740993", 16), "9007199254740993") == 0,
          "unit number text keeps a leading zero");
    const unsigned char raw[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01 };
    check(strcmp(_amor_hex(raw, 6), "DEADBEEF0001") == 0 && strcmp(_amor_hex(raw, 0), "") == 0,
          "unit blob to hex text");
    check(_amor_column_kind(SQLT_NUM) == _AMOR_K_NUMBER
          && _amor_column_kind(SQLT_IBDOUBLE) == _AMOR_K_BDOUBLE
          && _amor_column_kind(SQLT_IBFLOAT) == _AMOR_K_BFLOAT
          && _amor_column_kind(SQLT_DAT) == _AMOR_K_DATE
          && _amor_column_kind(SQLT_TIMESTAMP) == _AMOR_K_TIMESTAMP
          && _amor_column_kind(SQLT_CLOB) == _AMOR_K_LONGTEXT
          && _amor_column_kind(SQLT_BLOB) == _AMOR_K_BLOB
          && _amor_column_kind(SQLT_CHR) == _AMOR_K_TEXT
          && _amor_column_kind(SQLT_TIMESTAMP_TZ) == _AMOR_K_TEXT,
          "unit column type mapping");
}


/* OCI's number and date conversions work without a server: only an
 * environment and an error handle are needed. NLS_LANG is set to a
 * territory with ',' as decimal separator to prove the number text
 * does not follow it. */
static void test_oci_conversions(void) {
    setenv("NLS_LANG", "FRENCH_FRANCE.AL32UTF8", 1);
    OCIEnv* env = NULL;
    OCIError* err = NULL;
    if (OCIEnvCreate(&env, OCI_DEFAULT | OCI_OBJECT, NULL, NULL, NULL, NULL, 0, NULL) != OCI_SUCCESS
            || OCIHandleAlloc(env, (void**) &err, OCI_HTYPE_ERROR, 0, NULL) != OCI_SUCCESS) {
        check(0, "unit oci number text");
        check(0, "unit oci date text");
        check(0, "unit oci timestamp text");
        return;
    }
    int ok = 1;
    const double reals[] = { 2.5, -0.125, 0.5, 0.0 };
    const char* want[]   = { "2.5", "-0.125", "0.5", "0" };
    for (int i = 0; i < 4; i++) {
        OCINumber n;
        OCINumberFromReal(err, &reals[i], sizeof(double), &n);
        char* t = _amor_number_text(err, &n);
        if (!t || strcmp(t, want[i]) != 0) {
            printf("    number %d -> %s\n", i, t ? t : "(error)");
            ok = 0;
        }
    }
    long long big = 9007199254740993LL;
    OCINumber nb;
    OCINumberFromInt(err, &big, sizeof(big), OCI_NUMBER_SIGNED, &nb);
    char* tb = _amor_number_text(err, &nb);
    ok = ok && tb && strcmp(tb, "9007199254740993") == 0;
    check(ok, "unit oci number text");

    OCIDate d;
    OCIDateSetDate(&d, 2026, 12, 22);
    OCIDateSetTime(&d, 10, 30, 5);
    check(strcmp(_amor_date_text(&d), "2026-12-22 10:30:05") == 0, "unit oci date text");

    OCIDateTime* ts = NULL;
    int tok = OCIDescriptorAlloc(env, (void**) &ts, OCI_DTYPE_TIMESTAMP, 0, NULL) == OCI_SUCCESS
           && OCIDateTimeConstruct(env, err, ts, 2026, 12, 22, 10, 30, 0, 123456000, NULL, 0) == OCI_SUCCESS;
    char* t6 = tok ? _amor_timestamp_text(env, err, ts, 6) : NULL;
    char* t0 = tok ? _amor_timestamp_text(env, err, ts, 0) : NULL;
    if (tok && (!t6 || !t0)) printf("    timestamp: %s\n", _amor_err_from_handle(err));
    check(t6 && t0 && strcmp(t6, "2026-12-22 10:30:00.123456") == 0
          && strcmp(t0, "2026-12-22 10:30:00") == 0,
          "unit oci timestamp text");
    if (!(t6 && t0)) {} else if (strcmp(t6, "2026-12-22 10:30:00.123456") != 0) printf("    got %s / %s\n", t6, t0);
    if (ts) OCIDescriptorFree(ts, OCI_DTYPE_TIMESTAMP);
    OCIHandleFree(err, OCI_HTYPE_ERROR);
    OCIHandleFree(env, OCI_HTYPE_ENV);
}

int main(void) {
    GC_INIT();
    test_common();
    test_oracle();
    test_oci_conversions();
    printf("unit failures: %d\n", failures);
    return failures == 0 ? 0 : 1;
}
