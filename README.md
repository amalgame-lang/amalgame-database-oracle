# amalgame-database-oracle

Oracle Database binding for
[Amalgame](https://github.com/amalgame-lang/Amalgame). Dynamic-
linked to the **Oracle Call Interface (OCI)** shipped with the
vendor-distributed **Oracle Instant Client** — no vendored
library. Sibling of
[`amalgame-database-postgresql`](https://github.com/amalgame-lang/amalgame-database-postgresql),
[`amalgame-database-mysql`](https://github.com/amalgame-lang/amalgame-database-mysql),
and
[`amalgame-database-mssql`](https://github.com/amalgame-lang/amalgame-database-mssql);
same dynamic-link manifest pattern.

Works against any Oracle Database release supported by the
installed Instant Client — typically the last four major
versions (19c, 21c, 23ai, plus older).

## Prerequisites

Oracle ships a single redistributable kit, the **Instant Client**,
that contains both runtime (`libclntsh.so*`) and the SDK headers
(`oci.h`). Download from:

<https://www.oracle.com/database/technologies/instant-client/downloads.html>

You need *two* packages from that page:

1. **Basic** (or *Basic Light*) — runtime shared library
2. **SDK** — `oci.h` + import library

Unpack both into the same directory:

```bash
cd /opt
sudo unzip -o ~/Downloads/instantclient-basic-linux.x64-21.13.0.0.0dbru.zip
sudo unzip -o ~/Downloads/instantclient-sdk-linux.x64-21.13.0.0.0dbru.zip
# → /opt/instantclient_21_13/{libclntsh.so.21.1, sdk/include/oci.h, …}
```

Point amc at the unpacked install via the standard env vars
amc forwards to gcc:

```bash
export AMALGAME_EXTRA_CFLAGS="-I/opt/instantclient_21_13/sdk/include"
export AMALGAME_EXTRA_LDFLAGS="-L/opt/instantclient_21_13 -Wl,-rpath,/opt/instantclient_21_13"
```

On the **deploy** machine you need the Instant Client *Basic*
package (the SDK is build-time only). Either install to a system
path on `LD_LIBRARY_PATH` / `DYLD_LIBRARY_PATH`, or ship the
shared lib alongside the binary with an explicit `-Wl,-rpath,…`
at link time.

### Per-OS quick reference

| OS | Notes |
|---|---|
| Linux x86_64 | Glibc 2.17+; both `.zip` and `.rpm` flavours shipped by Oracle |
| Linux ARM64 | Available since Instant Client 19.10+ |
| macOS (Intel) | `.dmg` installer; ship through Gatekeeper notarisation if redistributing |
| macOS (Apple Silicon) | Available since Instant Client 19.16+ |
| Windows x64 | `.zip` shipped; link `-lclntsh` against the `oci.dll` import lib |

## Install

```bash
amc package add oracle                                              # via index
amc package add github.com/amalgame-lang/amalgame-database-oracle@v0.4.0
```

Requires **amc 0.8.40+** (for `returns_generic` on QueryAll).

## Surface

```amalgame
import Amalgame.Database.Oracle

let db = Oracle.Open("system", "oracle", "//127.0.0.1:1521/XEPDB1")
if (!Oracle.IsOpen(db)) {
    Console.WriteLine("connect failed: " + Oracle.LastError(db))
    return
}

// Oracle has no "DROP TABLE IF EXISTS" pre-23ai — swallow ORA-00942.
Oracle.Exec(db, "DROP TABLE notes")
Oracle.Exec(db, "CREATE TABLE notes ("
    + "id NUMBER GENERATED ALWAYS AS IDENTITY PRIMARY KEY, "
    + "body VARCHAR2(200))")
Oracle.Exec(db, "INSERT INTO notes (body) VALUES ('hello oracle')")

let rows = Oracle.QueryAll(db, "SELECT id, body FROM notes ORDER BY id")
let i: int = 0
while (i < rows.Count()) {
    let row = rows.Get(i)
    Console.WriteLine(row.Get(0) + ": " + row.Get(1))
    i = i + 1
}

Oracle.Close(db)
```

### v0.1.0 method surface

| Method | Returns | Notes |
|---|---|---|
| `Oracle.Open(user, password, connStr)` | `AmalgameOracle*` | Easy Connect form or TNS alias |
| `Oracle.Close(db)` | `void` | Idempotent; GC also closes leaked handles |
| `Oracle.IsOpen(db)` | `bool` | Live connection check |
| `Oracle.LastError(db)` | `string` | Empty on success; ORA-xxxxx text |
| `Oracle.Exec(db, sql)` | `bool` | DDL / INSERT / UPDATE / DELETE; autocommit when no transaction is open |
| `Oracle.QueryAll(db, sql)` | `List<List<string>>` | SELECT, text mode (`SQLT_STR`) |
| `Oracle.Changes(db)` | `int` | Rows affected by last Exec / row count of last QueryAll |
| `Oracle.ServerVersion(db)` | `string` | "Oracle Database 23ai Free Release 23.4.0.24.05 …" |
| `Oracle.ExecBind(db, sql, params)` | `bool` | `:1`/`:2`/… placeholders via `OCIBindByPos` (v0.3+) |
| `Oracle.QueryBindAll(db, sql, params)` | `List<List<string>>` | Parameterised SELECT (v0.3+) |
| `Oracle.Begin(db)` | `bool` | Start transaction; suppresses Exec autocommit (v0.3+) |
| `Oracle.Commit(db)` | `bool` | `OCITransCommit` then restore autocommit (v0.3+) |
| `Oracle.Rollback(db)` | `bool` | `OCITransRollback` then restore autocommit (v0.3+) |
| `Oracle.Query(db, sql, params)` | `OracleRows` | Parameterised statement, typed result set (v0.4+) |
| `Oracle.RowCount(rows)` / `ColumnCount(rows)` | `int` | Result shape (v0.4+) |
| `Oracle.ColumnName(rows, col)` / `ColumnIndex(rows, name)` | `string` / `int` | Column names; `ColumnIndex` gives -1 for an unknown name (v0.4+) |
| `Oracle.IsNull(rows, row, col)` | `bool` | SQL NULL (Oracle stores `''` as NULL) (v0.4+) |
| `Oracle.GetString(rows, row, col)` | `string` | Cell text; `""` for NULL (v0.4+) |
| `Oracle.GetInt(rows, row, col)` | `int` | 64-bit integer (v0.4+) |
| `Oracle.GetFloat(rows, row, col)` | `float` | Double precision (v0.4+) |
| `Oracle.GetBool(rows, row, col)` | `bool` | `1`/`0` (`NUMBER(1)` flags), `true`/`false` (any case), `t`/`f` (v0.4+) |
| `Oracle.RowsError(rows)` | `string` | Query error, or the last accessor error (v0.4+) |

### Parameter binding (v0.3+)

```amalgame
let params: List<string> = new List<string>()
params.Add("Alice")
params.Add("30")
Oracle.ExecBind(db, "INSERT INTO users (name, age) VALUES (:1, :2)", params)
```

Positional `:1`, `:2`, … placeholders — Oracle's native convention.
SQLite/DuckDB/MySQL/MSSQL use `?`; PostgreSQL uses `$1`. Binding
goes through `OCIBindByPos` with `SQLT_STR`; Oracle applies its
implicit type conversion server-side. Arity mismatches surface as
`"param count mismatch: got X, sql expects Y"` in `LastError` via
`OCI_ATTR_BIND_COUNT`.

### Transactions (v0.3+)

The v1 `Exec` autocommits every statement via
`OCI_COMMIT_ON_SUCCESS`. `Begin` sets a flag that switches `Exec` /
`ExecBind` to `OCI_DEFAULT`, so multi-statement transactions
survive across calls. `Commit` invokes `OCITransCommit` and
restores autocommit; `Rollback` invokes `OCITransRollback` and
restores autocommit. Backwards compatible — code that never calls
`Begin` keeps v1's autocommit-per-Exec behaviour.

### Typed result sets (v0.4+)

```amalgame
let params: List<string> = new List<string>()
params.Add("18")
let rows = Oracle.Query(db,
    "SELECT id, name, score, active FROM users WHERE age >= :1 ORDER BY id", params)
if (String_Length(Oracle.RowsError(rows)) > 0) {
    Console.WriteLine("query failed: " + Oracle.RowsError(rows))
    return
}
let nameCol: int = Oracle.ColumnIndex(rows, "NAME")
for i in 0..Oracle.RowCount(rows) {
    let id: int       = Oracle.GetInt(rows, i, 0)
    let name: string  = if (Oracle.IsNull(rows, i, nameCol)) { "(none)" } else { Oracle.GetString(rows, i, nameCol) }
    let score: float  = Oracle.GetFloat(rows, i, 2)
    let active: bool  = Oracle.GetBool(rows, i, 3)
}
```

Same API as `amalgame-database-postgresql` (v0.4+) and
`amalgame-database-sqlite` (v0.5+): code moves between the drivers by
changing the placeholders only (`:1` here, `$1` for PostgreSQL, `?`
for the others).

`Query` takes the same `:1`, `:2` parameters as `ExecBind` (pass an
empty list when there are none). A `SELECT` is copied once and the
accessors then parse cells on demand. Any other statement (`INSERT`,
`UPDATE`, `DELETE`, PL/SQL) runs once, gives 0 rows and updates
`Changes`; outside `Begin` / `Commit` it is committed, like
`ExecBind`.

Two Oracle rules to keep in mind when moving code from another
driver:

- Oracle stores `''` as NULL, so `IsNull` is true for a value written
  as `''` (`GetString` gives `""` either way).
- Unquoted column names come back in upper case: `ColumnIndex(rows,
  "NAME")`, or quote the alias (`SELECT name AS "name"`).

| Column type | Read with | Notes |
|---|---|---|
| `NUMBER`, `INTEGER`, `FLOAT` | `GetInt` / `GetFloat` | Exact decimal text (`2.5`, `-0.125`, `9007199254740993`): 64-bit integers stay exact |
| `NUMBER(1)` flags | `GetBool` | `1` / `0` |
| `BINARY_FLOAT`, `BINARY_DOUBLE` | `GetFloat` | `GetString` gives the shortest exact text |
| `DATE` | `GetString` | `2026-12-22 10:30:00` |
| `TIMESTAMP(n)` | `GetString` | `2026-12-22 10:30:00.123456` (n digits) |
| `VARCHAR2`, `CHAR`, `NVARCHAR2`, `NCHAR` | `GetString` | Client character set: set `NLS_LANG=.AL32UTF8` for UTF-8 |
| `CLOB`, `LONG` | `GetString` | Up to 1 MiB |
| `RAW`, `BLOB` | `GetString` | Hex text; `BLOB` up to 64 KiB |
| `TIMESTAMP WITH TIME ZONE`, `INTERVAL`, `ROWID` | `GetString` | Oracle's text conversion (follows NLS settings) |

Numbers, `DATE` and `TIMESTAMP` do not depend on NLS settings: the
decimal separator is always `.` and dates are ISO-like. A value longer
than its limit is cut and `RowsError` names the column.

Accessors never crash. A NULL cell, an out-of-range index or a
cell that does not parse returns the zero value (`0`, `0.0`,
`false`, `""`); the last two also set `RowsError(rows)`.

### Connection string (Easy Connect)

```text
//127.0.0.1:1521/XEPDB1              # local Oracle XE PDB
//db.example.com/PRODSVC             # default port 1521
//db.example.com:1521/PRODSVC:dedicated  # explicit server mode
myalias                              # TNS alias from tnsnames.ora
```

Easy Connect (`//host:port/service`) is the recommended form: it
needs no `tnsnames.ora` and no `$ORACLE_HOME`-relative config. If
you prefer TNS aliases, set `TNS_ADMIN` to the directory
containing your `tnsnames.ora` before calling `Open`.

## Data model

`QueryAll` and `QueryBindAll` bind every output column with
`SQLT_STR` and a fixed 4001-byte buffer. That covers VARCHAR2(4000)
(Oracle's non-LOB string maximum), NUMBER (~40 chars text-formatted),
DATE/TIMESTAMP (~30 chars), RAW (~hex-pair-per-byte up to ~2 KB),
and ROWID (~18 chars). CLOB / BLOB / LONG columns truncate at
4000 bytes. NULL cells materialise as `""`; numbers and dates follow
the session's NLS settings.

Use `Query` (v0.4+) when NULL must be reported, when you want numbers
and booleans, or for NLS-independent numbers and dates.

`Exec()` autocommits (`OCI_COMMIT_ON_SUCCESS`) unless `Begin` opened
a transaction (see above).

## Not yet supported

- `OCIStmtPrepare2` + statement / cursor caching
- Session pooling (`OCISessionPool*`) — Oracle connections are
  expensive enough that pooling is a real ask
- PL/SQL OUT / INOUT bind variables, `RETURNING … INTO`
- LOB streaming (`OCILobRead` / `OCILobWrite` / `OCILobAppend`)
- Continuous query notification

## Threading

`AmalgameOracle*` is single-owner. OCI is thread-safe when each
thread owns its own service-context handle — which is the
single-owner property anyway. Distinct handles per thread are
fine.

## Tests

```bash
./tests/run_tests.sh /path/to/amc
```

The offline cases (v0.4+) need only the Instant Client:
`tests/unit_rows.c` builds result sets by hand and checks every typed
accessor (NULL handling, 64-bit integers, parse errors, out-of-range
indexes) plus the OCI number / DATE / TIMESTAMP text conversions,
which work without a server; `tests/stdlib_oracle_offline.am` runs
`Query` on a connection that failed.

The server cases are triple-gated. The Instant Client SDK AND a reachable
Oracle server on `127.0.0.1:1521` AND `ORACLE_USER` +
`ORACLE_PASSWORD` env vars all need to be set, else every case
SKIPs cleanly. Start a server locally with:

```bash
docker run --rm -d --name oratest -p 1521:1521 \
  -e ORACLE_PASSWORD=oracle \
  gvenzl/oracle-xe:21-slim
```

(The `gvenzl/oracle-xe` image is a community-maintained
slimmed-down Oracle XE; the official `container-registry.oracle.com`
images work too but require an oracle.com SSO login.)

Then export:

```bash
export ORACLE_HOST=127.0.0.1 ORACLE_PORT=1521
export ORACLE_USER=system ORACLE_PASSWORD=oracle
export ORACLE_CONNSTR=//127.0.0.1:1521/XEPDB1
export ORACLE_HOME=/opt/instantclient_21_13   # where you unpacked it
```

before running the suite.

## Licence

Apache-2.0 — see [`LICENSE`](LICENSE) and [`NOTICE.md`](NOTICE.md).

The Oracle Instant Client is distributed by Oracle under their
[OTN Development and Distribution Licence](https://www.oracle.com/downloads/licenses/instant-client-lic.html)
— free for development and production use, restricted on
redistribution. This package neither bundles nor redistributes
Oracle's binaries or headers; users install the Instant Client
themselves.
