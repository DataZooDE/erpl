# ERPL Extension Suite — API Reference

> Complete function reference for SAP data integration in DuckDB

**DuckDB Version:** v1.5.6 (binaries are built per DuckDB release; see the matrix in CHANGELOG.md)
**Extensions:** erpl_rfc, erpl_bics, erpl_odp, erpl_ape

---

## Overview

The ERPL extension suite brings SAP data integration directly into DuckDB. It enables analysts, data engineers, and scientists to query SAP ERP tables, SAP BW cubes, and replicate data using familiar SQL — no middleware, no data movement.

**Key Benefits:**
- **SQL-native**: All operations expressed as SQL functions, pragmas, and secrets
- **Zero middleware**: Connect directly to SAP via RFC, BICS and the ABAP Pipeline Engine
- **Parallel extraction**: Multi-threaded reads for large tables
- **Virtual catalog**: ATTACH SAP systems as DuckDB databases

| Extension | Purpose |
|-----------|---------|
| **erpl_rfc** | Core SAP RFC connectivity — table reads, function calls, metadata |
| **erpl_bics** | SAP BW queries via BICS — cubes, hierarchies, lineage |
| **erpl_odp** | SAP ODP data extraction and replication |
| **erpl_ape** | SAP CDS entity extraction via the ABAP Pipeline Engine — full and delta reads including deletes |
| *(SSH tunnelling)* | moved to the [erpl_tunnel](https://github.com/DataZooDE/erpl-tunnel) extension |

> **Working with an AI assistant?** The [Claude Code plugin](./README.md#-claude-code-plugin) carries this
> reference as task-oriented skills; `make check_skill_names` keeps both in sync with the build.

---

## Quick Start

```sql
-- 1. Install and load
INSTALL 'erpl' FROM 'https://get.erpl.io';
LOAD 'erpl';

-- 2. Create SAP connection secret
CREATE SECRET my_sap (
    TYPE sap_rfc,
    ASHOST 'sap-server.example.com',
    SYSNR '00',
    CLIENT '100',
    USER 'DEVELOPER',
    PASSWD 'secret',
    LANG 'EN'
);

-- 3. Read a table
SELECT * FROM sap_read_table('SFLIGHT');

-- 4. Attach SAP as a virtual database
ATTACH '' AS sap (TYPE sap_rfc);
SELECT * FROM sap."SFLIGHT" WHERE CARRID = 'LH';

-- 5. Query SAP BW
SELECT * FROM sap_bics_show_cubes();
```

---

## Quick Reference

| Function | Purpose | Example |
|----------|---------|---------|
| `sap_read_table` | Read SAP table data | `SELECT * FROM sap_read_table('SFLIGHT')` |
| `sap_rfc_invoke` | Call any RFC function | `SELECT * FROM sap_rfc_invoke('STFC_CONNECTION', {'REQUTEXT': 'Hi'})` |
| `sap_rfc_invoke_units` | One transactional unit (tRFC/qRFC/bgRFC) per row, exactly once | `SELECT * FROM sap_rfc_invoke_units((SELECT ...), 'IDOC_INBOUND_ASYNCHRONOUS', unit := 'bgrfc', no_commit_check := true)` |
| `sap_rfc_unit_confirm` | Confirm units sent with `confirm := false` | `SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent))` |
| `sap_rfc_unit_state` | SAP-side state of bgRFC units | `SELECT * FROM sap_rfc_unit_state((SELECT tid, unit_type, queue FROM sent))` |
| `sap_show_tables` | Search SAP tables | `SELECT * FROM sap_show_tables(TABLENAME='*FLIGHT*')` |
| `sap_describe_fields` | Get table field metadata | `SELECT * FROM sap_describe_fields('SFLIGHT')` |
| `sap_rfc_authorizations` | List RFC modules each function uses (for S_RFC) | `SELECT * FROM sap_rfc_authorizations()` |
| `sap_bics_show_cubes` | List BW cubes | `SELECT * FROM sap_bics_show_cubes()` |
| `sap_bics_hierarchy` | Extract BW hierarchy | `SELECT * FROM sap_bics_hierarchy('MY_HIER')` |
| `sap_bics_set_char_prop` | AO-style char property (Display/Sort/Totals) | `SELECT * FROM sap_bics_set_char_prop('q1', '0CNTRY', 'DISPLAY', 'TEXT')` |
| `sap_bics_hidden_members` | Show / hide the structure members a query hides with "Hide (can be shown)" | `SELECT * FROM sap_bics_hidden_members('q1', '<structure>', 'SHOW')` |
| `sap_bics_attributes` | Show / hide a characteristic's display attributes as `<char>__<attr>` result columns | `SELECT * FROM sap_bics_attributes('q1', '0D_NW_PROD', '0D_NW_PRDGP')` |
| `sap_bics_end` | Release a session's stored state versions | `SELECT * FROM sap_bics_end('q1')` |
| `sap_bics_sessions` | List the stored sessions | `SELECT * FROM sap_bics_sessions()` |
| `sap_bics_gc` | Remove old session versions and stale sessions | `SELECT * FROM sap_bics_gc(keep_versions => 1)` |
| `sap_bics_structure_members` | One row per structure member: uid, text, position, visibility, in_selection | `SELECT * FROM sap_bics_structure_members('MY_QUERY') WHERE visibility = 'HIDDEN'` |
| `sap_odp_read_full` | Extract ODP data (full snapshot) | `SELECT * FROM sap_odp_read_full('BW', 'MY_ODP')` |
| `sap_odp_read_delta` | Extract ODP data (incremental delta) | `SELECT * FROM sap_odp_read_delta('BW', 'MY_ODP', 'MY_PIPELINE')` |
| `sap_odp_get_last_modified` | Last-modified timestamp of an ODP object (cheap delta probe) | `SELECT * FROM sap_odp_get_last_modified('ABAP_CDS', 'MY_CDS$E')` |
| `sap_odp_get_subscriptions` | List subscriptions for one ODP object | `SELECT * FROM sap_odp_get_subscriptions('ABAP_CDS', 'MY_CDS$E')` |
| `sap_ape_show` | List CDS entities via the ABAP Pipeline Engine | `SELECT * FROM sap_ape_show(search => 'I_GL%')` |
| `sap_ape_preview` | Sample a CDS entity (no graph, no subscription) | `SELECT * FROM sap_ape_preview('ZERPL_APE_FLIGHT')` |
| `sap_ape_read_full` | Extract a CDS entity via the ABAP Pipeline Engine | `SELECT * FROM sap_ape_read_full('ZERPL_APE_FLIGHT')` |
| `ATTACH` | Mount SAP as database | `ATTACH '' AS sap (TYPE sap_rfc)` |

---

## erpl_rfc — SAP RFC Connectivity

### Data Access

#### `sap_read_table(table_name [, THREADS, COLUMNS, FILTER, ...])`

Read data from an SAP table or CDS view. Supports projection pushdown, filter pushdown, and parallel reads.

**Every row is one SAP row.** Each projected column is read in its own `RFC_READ_TABLE` call
and the results are put side by side. Every call also carries the table's key fields (without
the client): each batch is put into key order, and every chunk must carry the same keys in
every column. If the table changes while it is being
read, so that the calls return different rows, the query fails with "the table changed while
it was being read". It never returns a row that mixes values from different SAP rows. Run it
again. The cost is the key's width added to every column call and one extra pass per batch.

**A key that repeats, or none.** Matching by key needs a key that identifies a row. Some tables
declare one that does not: the active table of a BW DataStore object with non-cumulative key
figures (`/BIC/A<name>2`), or a view. When the column reads meet two rows with the same key, the
read goes on with whole rows, all columns in one call instead of in parallel, and no row is mixed,
lost or repeated. Some views SAP cannot sort at all: those with no key besides the client, and those
whose fields are all key fields, which many of SAP's own are. They are read whole in a single call.
`WHOLE_ROWS = true` reads whole rows without trying the columns first, `false` never does. Limits:
- `PARTITIONS` and `ROWSKIPS` count rows in key order, which is not defined among rows with the
  same key. If the key repeats, such a read fails with "several rows have the same key". With
  `WHOLE_ROWS = true`, or for a view that SAP cannot sort, `PARTITIONS` has no effect and `ROWSKIPS`
  is refused.
- The rows of one key, or of a view that SAP cannot sort, must fit into one call: 1,310,720 rows, or
  `fetch_size` if that is larger. More is an error, not a part of the rows.
- A row with a `STRING` or `RAW` column or more than 512 characters needs SAP Note 2246160, and
  cannot include a `DECFLOAT` or `UTCLONG` column, or an integer or `FLTP` column with a conversion
  exit. Such a read fails if the key repeats: read
  fewer columns, or add a filter that leaves one row per key.

**Binary columns and keys (GUIDs) are read whole.** `RFC_READ_TABLE`'s fixed-width output has only
the first half of a `RAW` value, 8 of a GUID's 16 bytes. A read that involves a `RAW` column or key
therefore uses the function's second output (`USE_ET_DATA_4_RETURN`, SAP Note 2246160). So does one
with a `STRING` column, or a column that together with the key has more than 512 characters. Columns
are still read in parallel and matched by key.
On a system without that note, reading a `RAW` column fails with "RFC_READ_TABLE on this system
returns only the first half of its bytes": apply the note, use another reader function, or leave the
column out. The other columns of such a table can be read; SAP's sort order then keeps rows with
equal half keys together, and a key that really repeats is not noticed.

**A `RAW` column of more than 127 bytes cannot be read.** The second output has 255 characters for a
`RAW` value, which is 127 bytes and a half, and the fixed-width output has half of it. Such a read
fails with "no more than 127 bytes"; leave the column out.

**Integers and `FLTP` use the second output too.** The fixed-width output rounds `FLTP` to nine
digits without saying so: 1/7 arrives as 0.1428571429. It also gives `INT2` 5, `INT4` 10 and `INT8`
19 characters and puts the sign at the end, so a negative number with that many digits does not fit
(`INT4` from -1,000,000,000 down). A read that involves such a column therefore uses
`USE_ET_DATA_4_RETURN` as well, which has the whole number, with either decimal sign the SAP user may
have. A scan that takes the second output for any reason reads all its columns there; a text value
that holds the control character U+001F then cannot be read next to other columns of a row.

`DECFLOAT` and `UTCLONG` columns cannot be read from the second output. Nor can an integer or `FLTP`
column whose domain has a conversion exit: the server writes it there as the exit shows it (with
`SDURA` the number 361 is `6:01`). Other types arrive without their exit (`ALPHA`, `MATN1`, `CUNIT`,
`ISOLA`, date and time exits). ERPL therefore reads the stored number of such a column from the
fixed-width output, and the other columns of the query from the second one where they need it. That
takes a key that both outputs write alike: `CHAR`, `NUMC`, `DATS` and `TIMS` fields only. A query that
selects one column has nothing to match and always works. With two or more columns, the query fails,
naming the column, if it also needs the second output for a `STRING` or `RAW` column (or one with more
than 512 characters together with the key) and

- the column with the exit is a key field (selected or not), or
- another key field is of a type that the two outputs write differently, or
- the column with the exit has more than 512 characters together with the key.

The column with the exit itself has the limits of the fixed-width output: nine digits for `FLTP`, and
no room for the sign of the longest negative integers.

**One case still rounds another `FLTP` column to nine digits.** If the key cannot match the two outputs
(it has the exit, or a number, `FLTP` or `RAW` field) and the query needs no `STRING`, `RAW` or very wide
column, all columns come from the fixed-width output, so a plain `FLTP` column next to the column with
the exit has nine digits there. Select it without that column to get all of them. The same holds for
every `FLTP` column of a query with such a column under `WHOLE_ROWS = true`, which reads a row in one
call and so from one output, and for a view that SAP cannot sort, which is always read that way.

Where the columns of a query come from both outputs and the key then repeats, the read does not go on with
whole rows, which would round: it fails with "several rows have the same key". Add a filter that leaves
one row per key, read fewer columns, or ask for `WHOLE_ROWS = true` if nine digits will do.

Next to a `DECFLOAT` or `UTCLONG` column, or on a system without SAP Note 2246160:

- `FLTP` values have nine significant digits;
- a negative integer that does not fit fails with "the number does not fit into RFC_READ_TABLE's
  fixed-width output".

Only the columns a query uses count: to get all digits, do not select the column that holds the
others back. The same two limits hold for a view without a key that is read column by column
(`ROWSKIPS`, or `WHOLE_ROWS = false`), which always uses the fixed-width output. Where an integer
that does not fit is in the key but not selected, the read goes on with whole rows; with
`PARTITIONS`, `ROWSKIPS` or `WHOLE_ROWS = false` it fails and says that the key holds a number that
does not fit.

This applies to readers with `RFC_READ_TABLE`'s fixed-width `DATA` layout: `RFC_READ_TABLE`
itself and Z wrappers around it. Some reads are not covered and are still put side by side by
position, as before:
- reads through `/SAPDS/RFC_READ_TABLE*` or another `TBLOUTxxxx`/`ET_DATA` reader. Their rows
  are not padded to fixed offsets, and they have no `GET_SORTED`;
- reads that include a `STRING`, `XSTRING` or `RAW` column, or one that together with the key has
  more than 512 characters, on a system without SAP Note 2246160 or next to a `DECFLOAT` or
  `UTCLONG` column.

A row-count mismatch between the column reads still fails the query in these cases too.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `table_name` | VARCHAR | *required* | SAP table or CDS view name |
| `THREADS` | UINTEGER | `erpl_rfc_max_threads` (4) | RFC calls in flight at once, across columns or partitions; `0` for no limit |
| `COLUMNS` | LIST(VARCHAR) | all | Columns to retrieve |
| `FILTER` | VARCHAR | — | SAP WHERE clause filter |
| `fetch_size` | UINTEGER | `erpl_rfc_fetch_size` | Concurrent result rows per round-trip; transport only, never changes the rows returned |
| `partitions` | UINTEGER | `erpl_rfc_partitions` | Read this many row ranges in parallel. Same rows, unspecified order |
| `MAX_ROWS` | UINTEGER | 0 (all) | Maximum rows to return (after skipping `ROWSKIPS` rows) |
| `ROWSKIPS` | UINTEGER | 0 | Number of leading rows to skip server-side via SAP `ROWSKIPS` (0..2,147,483,647) |
| `WHOLE_ROWS` | BOOLEAN | automatic | `true`: read all columns of a row in one call. `false`: never. Unset: only if the key repeats or SAP cannot sort by it |
| `READ_TABLE_FUNCTION` | VARCHAR | `erpl_rfc_read_table_function` (default `'RFC_READ_TABLE'`) | RFC function module to use for table extraction (see note) |
| `READ_TABLE_DELIMITER` | VARCHAR | — | Single printable non-whitespace ASCII character (e.g. `'~'`, `'|'`) for custom or TABLE2 reader functions |
| `SECRET` | VARCHAR | — | Named secret to use |

**Custom `READ_TABLE_FUNCTION`, Delimiter & Precedence:**

*Quickstart:*
```sql
-- 1. Per query:
SELECT * FROM sap_read_table('SFLIGHT', READ_TABLE_FUNCTION='/SAPDS/RFC_READ_TABLE2', READ_TABLE_DELIMITER='|');

-- 2. In connection secret:
CREATE SECRET my_sap (
    TYPE sap_rfc,
    ASHOST 'sap-host',
    read_table_function '/SAPDS/RFC_READ_TABLE2',
    read_table_delimiter '|'
);

-- 3. In session:
SET erpl_rfc_read_table_function = '/SAPDS/RFC_READ_TABLE2';
SET erpl_rfc_read_table_delimiter = '|';
```

Any RFC-enabled function module that implements the standard `RFC_READ_TABLE` interface contract (import parameter `QUERY_TABLE`, table parameter `FIELDS`, table parameter `OPTIONS`, import parameters `ROWSKIPS` and `ROWCOUNT`, and a supported tabular data output parameter such as `DATA`, `ET_DATA`, or `TBLOUT*`) can be used. Supported examples include standard `RFC_READ_TABLE`, `/BODS/RFC_READ_TABLE2`, `/SAPDS/RFC_READ_TABLE2`, or custom customer modules (`Z_RFC_READ_TABLE`, `/MYNS/READ_TABLE`). Function module names are automatically trimmed of leading/trailing whitespace and converted to uppercase upon resolution. Custom or custom-authorized function modules require appropriate SAP authorizations in the target system (authorization object `S_RFC` with `RFC_TYPE = 'FUGR'`, `ACTVT = '16'`, and `RFC_NAME` covering the function module's function group).

Before configuring a custom reader, you can inspect its interface contract and parameters on the target system:
```sql
SELECT parameter, direction, type, length, optional
FROM sap_rfc_describe_function('Z_CUSTOM_READ_TABLE');
```

> [!NOTE]
> Custom reader function modules must be strictly read-only and side-effect-free. ATTACH options and secret parameters provide operational defaults and convenience, not security boundaries or isolation guarantees. Users with SQL query execution access can override `READ_TABLE_FUNCTION` or execute RFC functions via `sap_rfc_invoke`.
>
> Furthermore, `FILTER` conditions and DuckDB pushed-down predicates reach custom readers as raw ABAP `WHERE` clause fragments via the `OPTIONS` table. Custom reader implementations must handle these fragments safely and avoid unsafe dynamic SQL string concatenation.

The function module and delimiter are resolved independently using the 5-tier precedence hierarchy:
- **Tier 1 (Per-query named parameters)**: `sap_read_table(..., READ_TABLE_FUNCTION='...', READ_TABLE_DELIMITER='~')` (case-insensitive)
- **Tier 2 (Catalog mount option)**: `ATTACH '' AS sap (TYPE sap_rfc, read_table_function '...', read_table_delimiter '~')`
- **Tier 3 (Secret configuration)**: `CREATE SECRET (TYPE sap_rfc, read_table_function '...', read_table_delimiter '~')`
- **Tier 4 (Session settings)**: `SET erpl_rfc_read_table_function = '...'`; `SET erpl_rfc_read_table_delimiter = '~'`
- **Tier 5 (Default)**: `RFC_READ_TABLE` (delimiter empty by default, defaulting to `~` when reading via `ET_DATA`)

*Empty-String Semantics by Tier:*
| Tier | `read_table_function = ''` | `read_table_delimiter = ''` |
|---|---|---|
| **Tier 1 (Per-query)** | Explicitly resets reader to built-in default `RFC_READ_TABLE` (restores automatic fallback) | Explicitly clears any inherited delimiter (restores default delimiter behavior) |
| **Tiers 2–4 (Attach, Secret, Session)** | Unset / inherit from next lower tier or built-in default | Unset / inherit from next lower tier or built-in default |

*Precedence Rules:*
1. **Function resolution**: The function module is determined by the highest tier that specifies one. An explicit override at Tier 1 (`READ_TABLE_FUNCTION = 'RFC_READ_TABLE'`) pins the reader to `RFC_READ_TABLE`, disabling automatic fallback. Specifying `READ_TABLE_FUNCTION = ''` at Tier 1 unpins and resets the reader to default `RFC_READ_TABLE` (re-enabling automatic fallback).
2. **Independent delimiter resolution**: Function and delimiter are resolved independently. The highest tier that supplies a delimiter wins, regardless of which tier supplied the function module.
3. **Delimiter constraints**: `READ_TABLE_DELIMITER` must be a single printable non-whitespace ASCII character (ASCII 0x21 to 0x7E, e.g. `~`, `|`, `;`). Whitespace characters (including space `' '`, tab, newline) and multi-byte characters are rejected with an `InvalidInputException`.

*Resolution Example:*
| Secret Configuration | Per-Query Override | Resolved Function | Resolved Delimiter |
|---|---|---|---|
| `function='Z_CUSTOM', delimiter='~'` | *(none)* | `Z_CUSTOM` | `~` |
| `function='Z_CUSTOM', delimiter='~'` | `READ_TABLE_FUNCTION='RFC_READ_TABLE'` | `RFC_READ_TABLE` (pinned) | `~` (inherited from secret) |
| `function='Z_CUSTOM', delimiter='~'` | `READ_TABLE_FUNCTION='RFC_READ_TABLE', READ_TABLE_DELIMITER=''` | `RFC_READ_TABLE` (pinned) | default (cleared by per-query `''`) |
| `function='Z_CUSTOM', delimiter='~'` | `READ_TABLE_FUNCTION=''` | `RFC_READ_TABLE` (unpinned) | `~` (inherited from secret) |

*String/Xstring Column Requirements:*
When reading string or xstring columns, `ET_DATA` is required. Standard `RFC_READ_TABLE` supports `ET_DATA` when SAP Note 2246160 is installed (`USE_ET_DATA_4_RETURN`). Alternatively, a custom reader function declaring `ET_DATA` may be configured. If the active reader function lacks `ET_DATA` support, querying string or xstring columns fails immediately with an `InvalidInputException` naming the table, column, reader module, and configuration source.

*BICS and ODP Requirements:*
The configured read table function applies to `sap_read_table`, `sap_show_tables`, `ATTACH (TYPE sap_rfc)`, BICS query execution (`sap_bics_begin` on a query or cube), and ODP subscription queries (`sap_odp_show_subscriptions`). BICS query execution requires a `DELIMITER` parameter in the reader function module; if a custom reader lacking `DELIMITER` is configured, query execution fails fast with an `InvalidInputException`. (Note: BICS catalog metadata scanners `sap_bics_meta_*` currently use standard `RFC_READ_TABLE`).

**Server-side `ROWSKIPS` alignment & ordering:**

When `ROWSKIPS > 0`, `sap_read_table` pushes skipping down to SAP using `RFC_READ_TABLE`'s `ROWSKIPS` import parameter rather than fetching from row 0 and discarding client-side. SAP strictly requires `ROWSKIPS MOD ROWCOUNT = 0` on every call; `erpl` automatically selects an aligned batch size (`ROWCOUNT`) so `aligned_skip = (ROWSKIPS / ROWCOUNT) * ROWCOUNT` satisfies SAP's divisibility rule, and discards only the small remainder (`ROWSKIPS - aligned_skip`) client-side before emitting rows. When combined with `MAX_ROWS > 0`, up to `MAX_ROWS` rows are returned *after* skipping `ROWSKIPS` rows. Passing a `ROWSKIPS` value past the end of the table returns 0 rows cleanly; values exceeding SAP's 32-bit `INT4` ceiling (`2,147,483,647`) are rejected with an error.

> [!NOTE]
> Standard `RFC_READ_TABLE` sets `GET_SORTED = 'X'`, so serial scans skip rows in primary-key order (matching `OFFSET`/`LIMIT` over the primary key). Custom reader modules without `GET_SORTED` (such as `/SAPDS/RFC_READ_TABLE*`) and partitioned scans (`PARTITIONS > 1`) do not guarantee output row order; add a `WHERE` filter or `ORDER BY` when deterministic paging is required.

```sql
-- Basic read
SELECT * FROM sap_read_table('SFLIGHT');

-- With DuckDB filter pushdown (automatically pushed to SAP)
SELECT * FROM sap_read_table('SFLIGHT') WHERE CARRID = 'LH';

-- SAP-side filter, column selection, parallel threads, server-side skip & row limit
SELECT * FROM sap_read_table('SFLIGHT',
    COLUMNS=['CARRID', 'CONNID', 'FLDATE'],
    FILTER='CARRID = ''LH''',
    THREADS=4,
    ROWSKIPS=100,
    MAX_ROWS=10
);

-- Using a named secret
SELECT * FROM sap_read_table('SFLIGHT', SECRET='my_sap');
```

---

#### `sap_rfc_invoke(function_name, ...args [, path, secret, unit, queue, tid, confirm, no_commit_check])`

Invoke any SAP RFC function module. Accepts variable arguments as STRUCT or scalar values. With `unit` the call runs
as a transactional unit instead; see [Transactional units](#transactional-units-trfc-qrfc-bgrfc).

The function module runs when the statement **executes**, exactly once per execution. Binding reads only the
function's metadata (to derive the result columns from its export, changing and table parameters, or from the
structure `path` selects), so `EXPLAIN`, `DESCRIBE` and `PREPARE` never call it, and a client that binds a
statement twice (a prepared statement's rebind, the DuckDB 2.0 CLI's agent mode) does not call it twice.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `function_name` | VARCHAR | *required* | RFC function module name |
| `...args` | ANY (varargs) | — | Function parameters as structs/values |
| `path` | VARCHAR | — | Path to select specific output (e.g. `'/RFCTABLE'`) |
| `secret` | VARCHAR | — | Named secret to use |
| `unit`, `queue`, `tid`, `confirm`, `no_commit_check` | | — | Transactional unit options, see below |

```sql
-- Simple function call
SELECT * FROM sap_rfc_invoke('STFC_CONNECTION', {'REQUTEXT': 'Hello SAP'});

-- Select specific output table via path
SELECT * FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST',
    {'AIRLINE': 'LH'},
    path='/FLIGHT_LIST'
);
```

#### Transactions: the DuckDB transaction is the SAP LUW

Write BAPIs (`BAPI_*_CREATE*`, `BAPI_*_CHANGE`, …) post through SAP's update task: the BAPI and
`BAPI_TRANSACTION_COMMIT` must run on the **same** RFC session. erpl therefore maps the DuckDB transaction onto
the SAP logical unit of work (LUW):

| Statement | What erpl does on the SAP side |
|---|---|
| `BEGIN` | nothing yet |
| any erpl function or pragma that talks to SAP, between `BEGIN` and `COMMIT`/`ROLLBACK`: all of erpl_rfc (`sap_rfc_invoke`, `sap_read_table`, `sap_describe_fields`, `sap_rfc_describe_function`, `sap_rfc_show_function`, `sap_rfc_show_groups`, `PRAGMA sap_rfc_ping`, `ATTACH`ed tables), erpl_bics (`sap_bics_*`), erpl_odp (`sap_odp_*`, `PRAGMA sap_odp_*` — except the extraction calls of `sap_odp_read_full` / `sap_odp_read_delta`, see below) and erpl_ape (`sap_ape_*`, `PRAGMA sap_ape_*` — except the read graphs of `sap_ape_read_full` / `sap_ape_read_delta`, see below) | runs on **one** RFC session per secret, opened on first use and held until the transaction ends |
| `COMMIT` | `BAPI_TRANSACTION_COMMIT` with `WAIT = 'X'` on each held session, then closes it. If SAP returns `TYPE` `E` or `A` in its `RETURN`, the `COMMIT` statement fails with SAP's message ("SAP rejected the commit … not committed"). If the call itself fails (connection lost, runtime error), the outcome is **unknown** and the error says so: check the SAP side (SM13, or the objects) before retrying |
| `ROLLBACK`, a failed statement followed by `COMMIT`/`ROLLBACK`, or closing the DuckDB connection with an open transaction | `BAPI_TRANSACTION_ROLLBACK`, then closes the session |
| autocommit statement (no `BEGIN`) | unchanged: a connection per call, no commit — a write BAPI called this way is discarded |

```sql
BEGIN;
-- preview / write: the BAPI's RETURN comes back as data
SELECT TYPE, MESSAGE FROM sap_rfc_invoke('BAPI_FLCUST_CHANGE', {
    'CUSTOMERNUMBER': '00004687',
    'CUSTOMER_DATA':   {'EMAIL': 'new@example.com'},
    'CUSTOMER_DATA_X': {'EMAIL': 'X'}
}, path='/RETURN');
COMMIT;   -- BAPI_TRANSACTION_COMMIT (WAIT='X') on the same session
```

- **A BAPI error is still data.** `RETURN` rows with `TYPE` `E`/`A` inside the transaction are returned to you;
  erpl does not roll back on its own. Check `RETURN` and issue `ROLLBACK` yourself.
- **The call happens when the statement executes, once per execution.** Binding a `sap_rfc_invoke` only reads
  the function's metadata to derive the result columns, so `EXPLAIN`, `DESCRIBE` and `PREPARE` do not call it,
  and each `EXECUTE` of a prepared statement calls it exactly once — on the session of the transaction the
  `EXECUTE` runs in.
- **Prepared statements belong to their transaction.** A statement prepared inside a transaction keeps that
  transaction's session where its bind data holds a connection (e.g. `sap_bics_result_stats`); executed after
  `COMMIT`/`ROLLBACK` it fails with "the SAP transaction this statement was bound in has ended … prepare the
  statement again". `sap_read_table` and `sap_rfc_invoke` open their connections per execution and are not
  affected. A statement
  prepared *outside* a transaction and executed inside one keeps the connection it was bound with and so does not
  take part in the LUW (again except `sap_read_table` and `sap_rfc_invoke`): prepare erpl statements inside the
  transaction they are meant for.
- **SAP locks are held until the transaction ends.** Write BAPIs take SAP enqueue locks that live as long as the
  session's LUW, i.e. until `COMMIT`/`ROLLBACK`; keep transactions short.
- **One session, serial reads.** Inside a transaction `sap_read_table` uses the transaction's session for all of
  its calls: no row partitions, no per-column parallel connections — a large read is therefore slower inside
  `BEGIN` than outside it. Reads inside the transaction do not see its
  own BAPI changes yet — update-task writes reach the database only at `COMMIT`; after `COMMIT` (`WAIT = 'X'`)
  every read sees them.
- **SAP commits first, then DuckDB.** `COMMIT` runs `BAPI_TRANSACTION_COMMIT` before DuckDB commits its own
  changes. If SAP rejects it, the `COMMIT` statement fails and the DuckDB transaction is aborted: it can only be
  rolled back (a further `COMMIT` acts as `ROLLBACK`), so DuckDB-local writes of that transaction are discarded
  too. The two are still **not atomic**: if SAP commits and DuckDB's own commit then fails (e.g. a primary key
  another connection committed first), the SAP changes stay committed. That case is not silent: the next erpl call
  on the connection raises "SAP was committed by a COMMIT that DuckDB then rolled back". Keep DuckDB writes that
  must match SAP in a separate, later transaction.
- **Several secrets** in one transaction are committed one after the other; if one is rejected, the ones not yet
  committed are rolled back — the ones already committed stay committed, and the error names them ("1 of 2 SAP
  sessions were already committed and stay committed"): do not rerun the whole transaction.
- A `COMMIT` that is prepared first and executed later (a client library's `commit()`, `Connection::Prepare`)
  commits SAP before DuckDB too, so a SAP rejection fails it the same way. A transaction that DuckDB commits
  without any `COMMIT` statement erpl saw first is rolled back on the SAP side, and the next erpl call says the
  SAP changes were **not** committed.
- **A lost session ends the LUW.** If a round-trip on the transaction's session fails with a communication error,
  a short dump, a `MESSAGE`-raised ABAP failure or a cancel, SAP has discarded the session and its changes: the
  next erpl call in the transaction and the `COMMIT` fail with "the SAP session of this transaction was lost";
  `ROLLBACK` and run the transaction again. A declared ABAP exception leaves the session usable.
- **`COMMIT` waits for the update task.** `WAIT = 'X'` returns only when SAP's update has finished; a stuck V1
  update keeps the `COMMIT` statement waiting, and interrupting the query does not cancel the RFC call. The
  commit duration is traced at `erpl_trace_level = 'INFO'`.
- `sap_rfc_live_connections()` is 1 per secret while such a transaction is open, and back to 0 after it ends —
  in the statically linked build, and in an installed release as long as the transaction's first SAP call came
  from erpl_rfc. In a release install each erpl extension is its own binary with its own counters: a session
  opened by a `sap_bics_*`/`sap_odp_*`/`sap_ape_*` call is shared by all of them (checked on 1.5.6, BICS first,
  then RFC/ODP/APE and a write BAPI committed), but `sap_rfc_live_connections()` does not count it.
- **ODP extraction keeps its own connections.** Inside a transaction the binds and metadata calls of `sap_odp_*`
  (describe, show, subscriptions, cursors, the bind of a read) use the transaction's session, but the extraction
  calls of `sap_odp_read_full` / `sap_odp_read_delta` — `RODPS_REPL_ODP_OPEN`, `_FETCH`, `_CLOSE` — open their own
  connections as outside a transaction: they are read-only, the ODQ commits them itself (delta pointers move
  regardless of `COMMIT`/`ROLLBACK`), and their packages are fetched in parallel, which one shared session would
  serialise. `sap_rfc_connections_opened()` therefore grows by more than one during such a read; the extra
  connections are released when it ends.
- **APE read graphs keep their own connections.** The ABAP Pipeline Engine commits as it hands over packages, and
  a commit on a session commits that session's whole LUW: measured on the A4H trial, `BEGIN; <write BAPI>;
  sap_ape_read_full(...); ROLLBACK` left the write committed when the read ran on the transaction's session. So
  the read graphs of `sap_ape_read_full` / `sap_ape_read_delta` — the subscription lookup, the graph session and
  the eraser that drops a full read's subscription — run on connections of their own even inside a transaction;
  the read's bind (schema lookup) and the APE metadata calls (`sap_ape_describe`, `sap_ape_preview`, `sap_ape_show`,
  `sap_ape_show_subscriptions`, `sap_ape_system_info`, `sap_ape_check_authorizations`, `PRAGMA sap_ape_ping`,
  `PRAGMA sap_ape_drop`) use the transaction's session. The engine still commits its own progress (subscriptions,
  packages), so `ROLLBACK` does not undo an extraction step.
- **Measured, not assumed.** On A4H none of these committed pending writes when run on the transaction's session:
  `sap_read_table`, the APE metadata calls above, `PRAGMA sap_odp_drop` and `PRAGMA sap_odp_close_delta_cursor`
  (for a subscription that does not exist), the binds of `sap_odp_read_full`, `sap_bics_begin`/`sap_bics_result`,
  `sap_bics_describe`. **Not verified:** the ODP/APE administrative pragmas on an *existing* subscription (they may
  take a code path that commits), and `sap_ape_read_delta` (no CDC-enabled entity on the trial). BICS navigation state (`sap_bics_begin` … `sap_bics_end`) is stored
  by erpl through its own DuckDB connection, so it is kept on `ROLLBACK` as well.

#### Transactional units: tRFC, qRFC, bgRFC

A **transactional unit** is executed by SAP exactly once. The client identifies it by a transaction ID (tRFC/qRFC:
24 characters) or a bgRFC unit ID (32 hexadecimal characters); SAP remembers the ID until the unit is
**confirmed**. Until then, a second submission with the same ID is recognised as a duplicate and not executed
again. That makes a resend after a timeout or a crash safe, which a synchronous `sap_rfc_invoke` cannot offer.
Typical use: sending IDocs to `IDOC_INBOUND_ASYNCHRONOUS`.

```sql
-- one unit, executed once, confirmed in the same call
SELECT * FROM sap_rfc_invoke('STFC_WRITE_TO_TCPIC', {'TCPICDAT': [{'LINE': 'hello'}]}, unit := 'trfc');
-- tid                       unit_type  queue  status
-- AC1100034A606B13E2350008  trfc       NULL   confirmed
```

| Named parameter | `sap_rfc_invoke` | `sap_rfc_invoke_units` | Meaning |
|---|---|---|---|
| `unit` | optional | **required** | `'trfc'`, `'qrfc'` or `'bgrfc'` (case-insensitive). Without it `sap_rfc_invoke` is the synchronous call. |
| `queue` | optional | optional, or a `queue` column | qRFC: the inbound queue (required, at most 24 characters). bgRFC: makes the unit type Q (queued) instead of type T. Not allowed for `trfc`. |
| `tid` | optional | a `tid` column | Resend with an ID the caller persisted. Empty: SAP issues a new one. |
| `confirm` | default `true` | default `true` | `false` leaves the unit submitted, so its ID still protects a resend; confirm later with `sap_rfc_unit_confirm`. |
| `no_commit_check` | default `false` | default `false` | bgRFC only: lets the function module run `COMMIT WORK` itself. Without it bgRFC aborts such a unit (`SYSTEM_ILLEGAL_STATEMENT`). **`IDOC_INBOUND_ASYNCHRONOUS` needs it.** |

A unit call returns one row `tid, unit_type, queue, status` (`status`: `submitted` or `confirmed`) and no exports;
`path` is refused. Unit calls are refused inside `BEGIN … COMMIT`: a unit commits on its own and would not follow
the DuckDB transaction's `COMMIT` or `ROLLBACK`.

**Exactly once, after a crash.** Persist the IDs, resend what you are unsure about, then confirm:

```sql
-- 1. send without confirming; keep the TIDs next to your own keys
CREATE TABLE sent AS
SELECT * FROM sap_rfc_invoke_units((SELECT job_id, payload AS TCPICDAT FROM jobs),
                                   'STFC_WRITE_TO_TCPIC', unit := 'bgrfc', confirm := false);
-- 2. after a restart: resend with the persisted TIDs; SAP does not execute them twice
SELECT * FROM sap_rfc_invoke_units((SELECT j.job_id, j.payload AS TCPICDAT, s.tid FROM jobs j JOIN sent s USING (job_id)),
                                   'STFC_WRITE_TO_TCPIC', unit := 'bgrfc', confirm := false);
-- 3. confirm: SAP forgets the TIDs
SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent));
```

After the confirm SAP has forgotten the ID: **a resend with a confirmed ID executes again.** Resend only units you
have not confirmed.

What SAP does with each kind (observed on the A4H trial):

| Unit | Executed | Needs on the SAP side |
|---|---|---|
| `trfc` | while it is submitted | nothing |
| `qrfc` | when its inbound queue runs, in queue order | the queue registered in the QIN scheduler (SMQR); until then the units wait in TRFCQIN (`READY`). `TRFC_QIN_ACTIVATE` runs a queue by hand |
| `bgrfc`, type T (no `queue`) | while it is submitted | nothing |
| `bgrfc`, type Q (`queue`) | asynchronously by the bgRFC inbound scheduler, within seconds | SBGRFCCONF: a supervisor destination and an inbound destination owning the queue's prefix. Without an owning inbound destination SAP stores the unit as a classic qRFC LUW in TRFCQIN |

#### `sap_rfc_invoke_units(rows, function_name, unit := ... [, queue, confirm, no_commit_check, secret])`

One transactional unit per input row; the bulk form of `sap_rfc_invoke(..., unit := ...)`, whose arguments must be
constants. `rows` is a subquery. Columns named after the function's parameters (case-insensitive) are its arguments;
`tid` and `queue` columns set the unit per row; every other column passes through, ahead of `tid, unit_type, queue,
status`.

#### `sap_rfc_unit_confirm(units [, secret])`

Confirms units submitted with `confirm := false`. `units` is a subquery with the columns `tid` and `unit_type`, and
`queue` for a bgRFC unit of type Q, as the unit calls return them. Returns `tid, unit_type, queue, status`
(`confirmed`).

#### `sap_rfc_unit_state(units [, secret])`

The state SAP reports for bgRFC units: `not_found`, `in_process`, `committed` (executed or persisted, waiting for the
confirm), `rolled_back` (resend it) or `confirmed`. Same input as `sap_rfc_unit_confirm`; returns `tid, unit_type,
queue, state`. Classic tRFC/qRFC units have no queryable state and are refused.

---

### Discovery & Metadata

#### `sap_show_tables([TABLENAME, TEXT, THREADS, SECRET, READ_TABLE_FUNCTION, READ_TABLE_DELIMITER])`

Search for SAP tables and views from the data dictionary (`DD02V`). No positional arguments.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `TABLENAME` | VARCHAR | `'%'` | Table name pattern (supports `*` and `%` wildcards) |
| `TEXT` | VARCHAR | `'%'` | Description text pattern |
| `THREADS` | UINTEGER | `erpl_rfc_max_threads` (4) | RFC calls in flight at once; `0` for no limit |
| `SECRET` | VARCHAR | — | Named secret to use |
| `READ_TABLE_FUNCTION` | VARCHAR | — | Custom RFC function module to read `DD02V` |
| `READ_TABLE_DELIMITER` | VARCHAR | — | Single printable non-whitespace ASCII character delimiter for custom reader function |

**Returns:** `table_name`, `text`, `class` (VIEW, TRANSP, POOL, CLUSTER)

```sql
SELECT * FROM sap_show_tables(TABLENAME='*FLIGHT*');
SELECT * FROM sap_show_tables(TEXT='%booking%');
SELECT * FROM sap_show_tables(TABLENAME='*FLIGHT*', read_table_function='/SAPDS/RFC_READ_TABLE2');
```

---

#### `sap_describe_fields(table_name [, LANGUAGE])`

Get field metadata for an SAP table or view.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `table_name` | VARCHAR | *required* | Table/view name |
| `LANGUAGE` | VARCHAR | `'E'` | Language for descriptions |

**Returns:** `pos`, `is_key`, `field`, `text`, `sap_type`, `length`, `decimals`, `check_table`, `ref_table`, `ref_field`, `language`

```sql
SELECT field, is_key, sap_type, length FROM sap_describe_fields('SFLIGHT');
```

---

#### `sap_rfc_show_function([FUNCNAME, GROUPNAME, LANGUAGE])`

Search for RFC function modules by name or group.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `FUNCNAME` | VARCHAR | `'*'` | Function name pattern (wildcard `*`) |
| `GROUPNAME` | VARCHAR | — | Function group name pattern |
| `LANGUAGE` | VARCHAR | — | Language for descriptions |

```sql
SELECT * FROM sap_rfc_show_function(FUNCNAME='BAPI_FLIGHT*');
SELECT * FROM sap_rfc_show_function(GROUPNAME='RSBOLAP_BICS');
```

---

#### `sap_rfc_show_groups([GROUPNAME, LANGUAGE])`

Search for RFC function groups.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `GROUPNAME` | VARCHAR | `'*'` | Group name pattern (wildcard `*`) |
| `LANGUAGE` | VARCHAR | — | Language for descriptions |

**Returns:** `name`, `text`

```sql
SELECT * FROM sap_rfc_show_groups(GROUPNAME='RSBOLAP*');
```

---

#### `sap_rfc_describe_function(function_name)`

Get detailed metadata about an RFC function module (parameters, types, structures).

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `function_name` | VARCHAR | *required* | Function module name |

```sql
SELECT * FROM sap_rfc_describe_function('STFC_CONNECTION');
```

---

#### `sap_rfc_authorizations()`

List which SAP RFC function modules each ERPL function invokes, so an SAP admin can scope the
`S_RFC` authorization object for the ERPL service user to least privilege. This is a **static
reference** — it needs no SAP connection (no secret required) and makes no RFC calls.

**Returns:** `extension`, `duckdb_function`, `rfc_function_module`, `invocation`, `purpose`

`invocation` is one of: `always` (called every time), `fallback` (one of a runtime-selected,
capability-dependent chain — e.g. the `RFC_READ_TABLE` variants), `optional` (attempted, skipped
gracefully on failure), `metadata` (a secondary DDIC/describe call), or `user-specified` (the FM is
the one you pass to `sap_rfc_invoke`). Note: opening a connection and `sap_rfc_ping` use the SDK
directly and invoke no function module.

```sql
-- All RFC modules to authorize for the whole ERPL suite
SELECT DISTINCT rfc_function_module FROM sap_rfc_authorizations()
WHERE rfc_function_module NOT IN ('<user-specified>', '<none>') ORDER BY 1;

-- Just what sap_read_table needs
SELECT rfc_function_module, invocation, purpose
FROM sap_rfc_authorizations() WHERE duckdb_function = 'sap_read_table';
```

---

### Connection & Diagnostics

#### `sap_rfc_live_connections()` / `sap_rfc_connections_opened()` / `sap_rfc_connections_closed()`

Scalar functions returning how many SAP RFC connections erpl has opened and closed in
this process, and how many it currently holds open (`opened - closed`).

Every open connection is a session and a work-process reservation on the SAP system, so
`sap_rfc_live_connections()` is the number that matters to a Basis team. **Between
queries it should be 0.** A non-zero value means erpl is still holding SAP sessions.

```sql
SELECT sap_rfc_live_connections();   -- 0 between queries
```

Inside an explicit transaction erpl holds one session per secret until `COMMIT` or `ROLLBACK`
(see [Transactions](#transactions-the-duckdb-transaction-is-the-sap-luw)), so the count is 1 per
secret there and returns to 0 when the transaction ends.
In an installed release the counters are those of erpl_rfc's binary: connections that erpl_bics,
erpl_odp or erpl_ape open (including a transaction's session whose first call came from one of them) are
not counted.

These are process-wide counters, not per-connection state, and they are `VOLATILE` so
DuckDB never constant-folds them at bind time. Their intended use is asserting in tests
and in the field that a scan released what it acquired — client-side timing shows nothing
when a connection is never released, because the entire cost falls on the SAP system.

#### `PRAGMA sap_rfc_ping([secret])`

Test SAP RFC connection. Returns `'PONG'` on success.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `secret` | VARCHAR | — | Named secret to use |

```sql
PRAGMA sap_rfc_ping;
PRAGMA sap_rfc_ping(secret='my_sap');
```

---

#### `sap_rfc_backend()`

Which implementation is serving SAP RFC calls: `'nwrfc'` or `'proto'`. Resolves the backend
if that has not happened yet. See [Selecting the RFC backend](#selecting-the-rfc-backend).

```sql
SELECT sap_rfc_backend();
```

---

#### `PRAGMA sap_rfc_set_trace_level(level)`

Set SAP NetWeaver RFC SDK trace level.

| Parameter | Type | Description |
|-----------|------|-------------|
| `level` | INTEGER | 0=Off, 1=Brief, 2=Verbose, 3=Detailed, 4=Full |

```sql
PRAGMA sap_rfc_set_trace_level(2);
```

---

#### `PRAGMA sap_rfc_set_trace_dir(directory)`

Set directory for SAP RFC SDK trace files.

```sql
PRAGMA sap_rfc_set_trace_dir('/tmp/sap_traces');
```

---

#### `PRAGMA sap_rfc_set_maximum_trace_file_size(size, unit)`

Set maximum size for SAP RFC trace files.

| Parameter | Type | Description |
|-----------|------|-------------|
| `size` | INTEGER | File size value |
| `unit` | ENUM | `'M'` (megabytes) or `'G'` (gigabytes) |

```sql
PRAGMA sap_rfc_set_maximum_trace_file_size(100, 'M');
```

---

#### `PRAGMA sap_rfc_set_maximum_stored_trace_files(count)`

Set maximum number of trace files to keep.

```sql
PRAGMA sap_rfc_set_maximum_stored_trace_files(10);
```

---

#### `PRAGMA sap_rfc_set_ini_path(path)`

Set path to SAP RFC INI configuration file (`sapnwrfc.ini`).

```sql
PRAGMA sap_rfc_set_ini_path('/etc/sap/sapnwrfc.ini');
```

---

#### `PRAGMA sap_rfc_reload_ini_file`

Reload the SAP RFC INI configuration file.

```sql
PRAGMA sap_rfc_reload_ini_file;
```

---

### ATTACH — Virtual SAP Catalog

Attach an SAP system as a virtual DuckDB database. Tables appear as views backed by `sap_read_table()`.

```sql
-- Attach with default secret
ATTACH '' AS sap (TYPE sap_rfc);
SELECT * FROM sap."SFLIGHT";

-- Attach with named secret
ATTACH '' AS sap (TYPE sap_rfc, SECRET 'my_sap');

-- Restrict to specific tables
ATTACH '' AS sap (TYPE sap_rfc, TABLES 'SFLIGHT,SPFLI,SCARR');

-- Scope to tables matching a glob pattern (resolved against the dictionary at ATTACH)
ATTACH '' AS sap (TYPE sap_rfc, TABLES '/DMO/*,Z*');
SHOW TABLES FROM sap;   -- lists the resolved set

-- Detach
DETACH sap;
```

| Option | Type | Description |
|--------|------|-------------|
| `TYPE` | — | Must be `sap_rfc` |
| `SECRET` | VARCHAR | Named secret for SAP connection |
| `read_table_function` | VARCHAR | RFC function module to use for catalog schema discovery and table queries (defaults to `RFC_READ_TABLE`) |
| `read_table_delimiter` | VARCHAR | Single printable non-whitespace ASCII character delimiter for table queries (e.g. `'~'`, `'|'`) |
| `TABLES` | VARCHAR | Comma-separated list of exact table names and/or glob patterns (`*`, `?`) to expose. Empty = on-demand lookup. |

**`SHOW TABLES` and table enumeration.** A SAP system exposes tens of thousands of
tables, so an attached catalog does **not** list them all. `SHOW TABLES FROM <catalog>`
(and `information_schema.tables`) reflect only the tables named or matched by `TABLES`:

- With `TABLES` (exact names and/or patterns) → those tables are listed and queryable;
  tables outside the set are not accessible through the catalog.
- Without `TABLES` → tables are resolved **on demand** when referenced by name
  (`SELECT * FROM sap."SFLIGHT"`), and `SHOW TABLES` is **empty by design**.

Patterns use `*` (any run of characters) and `?` (single character) and are resolved once,
at `ATTACH` time, against the data dictionary (`DD02V`, the same source as
`sap_show_tables()`). To browse the full catalog without scoping, use
[`sap_show_tables()`](#sap_show_tablestablename-text-threads-secret-read_table_function-read_table_delimiter).

---

## erpl_bics — SAP Business Warehouse

### Discovery

#### `sap_bics_show([obj_type, search, search_in_key, search_in_text, secret])`

List InfoProviders, cubes, queries, or info areas.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `obj_type` | ENUM | `'INFOPROVIDER'` | `'INFOPROVIDER'`, `'QUERY'`, `'CUBE'`, `'INFOAREA'` |
| `search` | VARCHAR | `'*'` | Search pattern (supports wildcards) |
| `search_in_key` | BOOLEAN | `true` | Search in technical names |
| `search_in_text` | BOOLEAN | `true` | Search in descriptions |
| `secret` | VARCHAR | — | Named secret to use |

**Returns:** `technical_name`, `text`, `type`, `cube_name`, `is_folder`, `last_changed`, `last_changed_by`, `level`

The result is the top level of the BW object tree: `level` is always 0, and folders (`is_folder = 'X'`) are not
expanded. There is no `fetch_levels` parameter.

```sql
SELECT * FROM sap_bics_show();
SELECT * FROM sap_bics_show(obj_type='QUERY', search='*SALES*');
```

---

#### `sap_bics_show_cubes([search, search_in_key, search_in_text, secret])`

Convenience function to list only BW cubes. Same parameters as `sap_bics_show` minus `obj_type`.

```sql
SELECT * FROM sap_bics_show_cubes();
SELECT * FROM sap_bics_show_cubes(search='*SALES*');
```

---

#### `sap_bics_show_queries([search, search_in_key, search_in_text, secret])`

Convenience function to list only BW queries.

```sql
SELECT * FROM sap_bics_show_queries();
```

---

#### `sap_bics_show_hierarchies([search, info_object, secret])`

List available BW hierarchies.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `search` | VARCHAR | — | Search pattern for hierarchy names |
| `info_object` | VARCHAR | — | Filter by InfoObject |
| `secret` | VARCHAR | — | Named secret |

**Returns:** `hierarchy_name`, `info_object`, `description`, `date_to`, `version`

```sql
SELECT * FROM sap_bics_show_hierarchies();
SELECT * FROM sap_bics_show_hierarchies(info_object='0COSTCENTER');
```

---

### Describe

#### `sap_bics_describe(name [, query_name, secret])` / `sap_bics_describe(id => ... [, version, secret])`

Retrieve metadata structure for cubes or queries, or for a session.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `name` | VARCHAR | *required* | An InfoProvider, or a BEx query name, resolved like `sap_bics_begin` resolves it (RSRREPDIR, active version) |
| `query_name` | VARCHAR | — | Query technical name; `name` is then the InfoProvider |
| `id` | VARCHAR | — | State ID of a session (only without positional arguments) |
| `version` | UINTEGER | — | State version |
| `secret` | VARCHAR | — | Named secret |

A query that exists only as delivered BI Content (RSRREPDIR has no active version) is an error saying
so; BW cannot open it. A session opened without its mandatory variables has no characteristics in its
state; its description then takes `technical_name`, `text`, `characteristics` and `keyfigures` from the
query definition, like the `(cube, query)` form.

```sql
-- Describe a cube
SELECT * FROM sap_bics_describe('MY_CUBE');

-- Describe a query
SELECT * FROM sap_bics_describe('MY_CUBE', 'MY_QUERY');
```

The query form returns `technical_name`, `text`, `characteristics`, `keyfigures` and
`variables`. `variables` is a `LIST<STRUCT(name, text, mandatory, input_enabled, is_exit_variable,
var_type, selection_type, entry_type, reference_char)>`, the same fields `sap_bics_variables`
returns, and an empty list for a query without variables. Before v2026.10.01 the column was a
VARCHAR that was always NULL.

```sql
SELECT v.name, v.mandatory
FROM (SELECT unnest(variables) AS v FROM sap_bics_describe('MY_CUBE', 'MY_QUERY'));
```

A structure (a key-figure structure under `keyfigures`, a characteristic structure under
`characteristics`) lists its members in `structures`, a `LIST<STRUCT(text, technical_name,
element_uid, visibility, in_selection)>`; `sap_bics_structure_members` (below) returns the same
rows flat:

| Field | Description |
|-------|-------------|
| `text` | The member's description |
| `technical_name` | The technical name given in the query designer; usually empty |
| `element_uid` | The 25-character element id BW addresses the member by. This is the value `sap_bics_filter` takes to select the member |
| `visibility` | `VISIBLE`, or `HIDDEN` for a member the query hides with **Hide (can be shown)**. This is the design-time setting: `sap_bics_hidden_members` does not change it. Members defined as **Hide** are not reported by BW at all and never appear. `NULL` on a release whose `BICS_PROV_META_DATA_CELL` has no `HIDDEN` field: it does not say which members are hidden, and `sap_bics_hidden_members` is then an error |
| `in_selection` | Whether an include/equal entry of the structure's current selection selects the member, i.e. whether it will appear in the result: `true` for every member when the selection has no entries (BW shows all then); a selection holding only exclusions or ranges selects nothing. `NULL` in the `(cube, query)` form, which has no session state; filled in `sap_bics_describe(id => ...)` and in the DESCRIBE return of the session functions, so the effect of `sap_bics_hidden_members` and `sap_bics_filter` is visible without a result fetch |

```sql
SELECT s.text, s.element_uid, s.visibility
FROM (SELECT unnest(c.structures) AS s
      FROM (SELECT unnest(characteristics) AS c FROM sap_bics_describe('MY_CUBE', 'MY_QUERY'))
      WHERE c.technical_name = '<structure>');
```

#### `sap_bics_structure_members(query | cube_name, query_name | id => state_id [, secret])`

One row per structure member of a query, the flat form of the `structures` lists above. A bare
cube name resolves like `sap_bics_begin`'s does; a cube has no structures and returns no rows. The
query forms and `id =>` are exclusive.

| Column | Type | Description |
|--------|------|-------------|
| `structure` | VARCHAR | The structure's uid, the value `sap_bics_describe` lists as its `technical_name` and the selection state lists it under; the argument of `sap_bics_hidden_members` |
| `structure_technical_name` | VARCHAR | The technical name given to the structure in the query designer, if any; `sap_bics_hidden_members` and `sap_bics_filter` accept it as well |
| `structure_text` | VARCHAR | Its description |
| `structure_kind` | VARCHAR | `KEY_FIGURES` or `CHARACTERISTIC` |
| `element_uid` | VARCHAR | The member's element id (the value `sap_bics_filter` takes) |
| `text` | VARCHAR | The member's description |
| `technical_name` | VARCHAR | The technical name given in the query designer; usually empty |
| `position` | INTEGER | The member's position in the structure, from 1 |
| `visibility` | VARCHAR | `VISIBLE` or `HIDDEN` (design time, see above) |
| `in_selection` | BOOLEAN | In the structure's current selection; `NULL` without `id =>` |

```sql
SELECT structure, text, element_uid FROM sap_bics_structure_members('MY_QUERY') WHERE visibility = 'HIDDEN';
SELECT text, in_selection FROM sap_bics_structure_members(id => 'q1');
```

---

#### `sap_bics_describe_infoobject(info_object_name [, secret])`

Get technical details about a BW InfoObject.

**Returns:** `info_object`, `data_type`, `conv_exit`, `output_length`, `length`, `decimals`

```sql
SELECT * FROM sap_bics_describe_infoobject('0COSTCENTER');
```

---

### Hierarchy Extraction

#### `sap_bics_hierarchy(hierarchy_name [, version, date_to, secret])`

Extract hierarchy structure with node relationships and paths.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `hierarchy_name` | VARCHAR | *required* | Hierarchy technical name |
| `version` | VARCHAR | — (the unversioned hierarchy) | Hierarchy version as in `RSHIEDIR-VERSION` (e.g. `'100'`); `'A'` is accepted for the unversioned one |
| `date_to` | VARCHAR | — | Valid-to date (`YYYYMMDD`) of a time-dependent hierarchy; without it the one valid longest |
| `secret` | VARCHAR | — | Named secret |

**Returns:** `node_id`, `parent_id`, `child_id`, `next_id`, `info_object`, `node_name`, `node_value`, `date_from`, `date_to`, `level`, `path`

- `node_value`: the node's text as BW shows it, in the logon language: a text node's text
  (`0HIER_NODE`), a leaf's master-data text from the characteristic's text table, else the name
  (also for a text node that has a text only in another language, as BW shows it).
- `date_from` / `date_to`: the node's validity in a time-dependent hierarchy structure, else the
  hierarchy's.
- `path`: the node names from the root, e.g. `/ROOT/MOB/MOB1`.

```sql
SELECT * FROM sap_bics_hierarchy('ZCOSTCENTER_H01');
SELECT * FROM sap_bics_hierarchy('ZCOSTCENTER_H01', version='100', date_to='20251231');
```

---

### Query Workflow (Stateful)

BICS queries use a stateful workflow: initialize a session, configure axes and filters, then fetch results.

#### Step 1: `sap_bics_begin(cube_name [, id, return, variables, hierarchy_variables, variant, rows, columns, filters, display, totals, units, secret])`

Initialize a BICS query session. `cube_name` may also be a BEx query technical
name, which is resolved to its InfoProvider via `RSRREPDIR`.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `cube_name` | VARCHAR | *required* | Cube or BEx query technical name |
| `id` | VARCHAR | — | User-defined state ID; omit it to get a generated one. An empty or blank id is an error |
| `return` | BICS_RETURN | `'DESCRIBE'` | `'DESCRIBE'` for metadata, `'RESULT'` for data |
| `variables` | LIST\<STRUCT\> | — | BEx variable values (see below) |
| `hierarchy_variables` | LIST\<STRUCT\> | — | Hierarchy-node variable values (see below) |
| `variant` | VARCHAR | — | Name of a saved BEx variant of the query (`RSRVARIANTDIR`) to fill the variables; an unknown name is an error listing the query's variants. It is stored with the session and applies to every later call |
| `rows` | LIST\<VARCHAR\> | — | Characteristics to put on the row axis, as `sap_bics_rows(..., op => 'SET')` would |
| `columns` | LIST\<VARCHAR\> | — | Characteristics to put on the column axis, as `sap_bics_columns(..., op => 'SET')` would |
| `filters` | LIST\<VARCHAR\> | — | Characteristic **names** to take off the axes and make free, so they can be filtered with `sap_bics_filter`; it takes no member values |
| `display` | VARCHAR | — | `'KEY'`, `'TEXT'` or `'BOTH'` for every characteristic on rows and columns, as `sap_bics_set_char_prop(..., 'DISPLAY', ...)` would set it for one |
| `totals` | VARCHAR | — | `'SHOW'` or `'HIDE'` for every characteristic on rows and columns, as `sap_bics_set_char_prop(..., 'TOTALS', ...)` would set it for one |
| `units` | VARCHAR | `'HIDE'` | `'SHOW'` adds the currency or unit of every value, with `return => 'RESULT'` only; see [the result's shape](#step-5-sap_bics_resultstate_id) |
| `secret` | VARCHAR | — | Named secret |

```sql
SELECT * FROM sap_bics_begin('MY_CUBE', id='my_session');
```

`display` and `totals` apply once, to the characteristics on an axis after `rows`, `columns` and `filters`; one put
on an axis later keeps the query's setting, and so does a structure such as the key figures. Where no characteristic is
on an axis, the two change nothing. `totals => 'HIDE'` takes off result rows, not the nodes of a hierarchy: a node is a
row and holds the sum of what is under it. A member that is not assigned has the key `''` or `'#'`, depending on the
characteristic. With `return => 'RESULT'`
a single statement returns plain keys without result rows, ready to join or compare:

```sql
SELECT * FROM sap_bics_begin('MY_CUBE', rows => ['0D_NW_DIV', '0D_NW_CNTRY'],
    display => 'KEY', totals => 'HIDE', return => 'RESULT');
```

**`variables` shape** — `LIST<STRUCT(NAME, SIGN, OP, LOW, HIGH)>`, mapped onto
SAP's `BICS_PROV_STATE_INIT_VARIABLES` row type and submitted with
`BICS_PROV_OPEN`. It mirrors the ODP `filters` shape, with `NAME` naming a BEx
variable instead of a field:

| Field | Type | Semantics |
|-------|------|-----------|
| `NAME` | VARCHAR | BEx variable technical name |
| `SIGN` | VARCHAR | `'I'` (include) or `'E'` (exclude); defaults to `'I'` |
| `OP` | VARCHAR | One of `'EQ'`, `'NE'`, `'GT'`, `'GE'`, `'LT'`, `'LE'`, `'BT'`, `'NB'`, `'CP'`, `'NP'`; defaults to `'BT'` when `HIGH` is given, else `'EQ'`. Anything else is rejected |
| `LOW` | VARCHAR | Value, or lower bound of an interval |
| `HIGH` | VARCHAR | Upper bound of an interval (`'BT'`, `'NB'`); empty otherwise. A `HIGH` with any other `OP` is rejected, because BW would ignore it |

`NAME` is matched in upper case and without padding: BEx variable names are upper case.

Repeat `NAME` to fill a multi-value variable — that is how multiple values
travel on the wire.

```sql
SELECT * FROM sap_bics_begin('MY_QUERY', id='q1',
    variables => [
        {'NAME':'ZVAR_YEAR', 'SIGN':'I', 'OP':'EQ', 'LOW':'2026', 'HIGH':''},
        {'NAME':'ZVAR_DATE', 'SIGN':'I', 'OP':'BT', 'LOW':'20260101', 'HIGH':'20260131'}
    ]);
```

Values go to BW in its internal format: dates as `YYYYMMDD`, NUMC and ALPHA keys with their
leading zeros. An ISO date (`'2026-01-31'`, which is also what a DuckDB `DATE` in the struct
becomes) given for a variable whose InfoObject is date-typed is converted to `YYYYMMDD`. A value
BW rejects (`Value 'X' is not valid for variable Y`) fails `sap_bics_begin` with BW's message; an
unfilled mandatory variable is reported when the result is read, since the chain may still fill
it. A value BW cannot convert, or one that makes BW refuse to open the query, names the
variables and values sent. BW's read-back of the variables is checked too: a value it silently replaced
by `#` (not assigned), or a hierarchy node it holds without its hierarchy, fails `sap_bics_begin` and
names the variable, and so does a value BW holds changed (a sign dropped, a key cut to its length). A formula
variable takes a plain number with `.` as the decimal separator (`'2.5'`; BW reads `'2,5'` as 25). Dates for a
date-typed variable are checked before they are sent, and an empty
`LOW` is refused for a variable whose entry type does not allow the initial value. Applying a
hierarchy-node variable as a node is not supported yet
([#227](https://github.com/DataZooDE/erpl/issues/227)).

Values are stored with the session state and replayed whenever the session is
restored, so a chained `begin → rows → result` workflow stays restricted.

**`hierarchy_variables` shape** — `LIST<STRUCT(NAME, LOW, HIERARCHY_NAME,
HIERARCHY_VERSION, HIERARCHY_DUE_DATE)>`. Separate from `variables` so the
common case does not have to spell out the hierarchy fields.
`HIERARCHY_DUE_DATE` takes `'YYYY-MM-DD'` or `'YYYYMMDD'`; empty or omitted means 9999-12-31,
the current hierarchy. `variables` and `hierarchy_variables` can be combined in one call.

A variable name the query does not expose as input-ready is rejected — BW would
otherwise ignore it silently and return an unrestricted result. This includes queries without
any input-ready variable and InfoProvider sessions, and the error lists the input-ready and the
not input-ready (e.g. customer-exit) variables. A single-value variable (`selection_type =
'SINGLE_VALUE'`) takes exactly one row with `OP = 'EQ'`, an interval variable exactly one row;
more rows are rejected, because BW would silently use only the first. Repeat `NAME` only for
`MULTIPLE_VALUES` and `SELECTION_OPTION` variables.

#### `sap_bics_end(state_id)`

Releases a session: removes every stored version of its state and returns `(state_id VARCHAR,
versions_removed BIGINT)`. It deletes when the statement executes, so a `DESCRIBE` of it changes
nothing; an unknown id removes nothing. `sap_bics_begin` on an id that already exists starts a new
session and discards the old versions.

**Where sessions live.** Sessions are persisted in the table `erpl_bics.bics_state` of one fixed
database: the main database of the DuckDB instance (so a file database keeps them across
restarts), or the attached database named by `SET erpl_bics_state_database = '<name>'`, which
applies to every connection of the instance. `USE` and `ATTACH` do not move them. When the main database is read-only, sessions go to an in-memory
database `erpl_bics_sessions` (with a trace warning) and last as long as the instance. Every
`sap_bics_begin` and every mutation stores a full version of the state (100–300 KB for typical
queries), and every version is kept until it is removed. The store is located on every call, so a
store file attached again (or under another name), or a dropped `erpl_bics` schema, is picked up
or set up again at once; the store name in `erpl_bics_state_database` is matched ignoring case.
Mutations of one session from several connections at once all apply: a mutation that finds a
newer version than the one it read applies itself again to that version, and `sap_bics_end` or
`sap_bics_gc` running at the same time from several connections all succeed.

#### `sap_bics_sessions()`

The stored sessions: `state_id`, `latest_version`, `versions`, `info_provider`, `query`,
`stored_bytes`, `last_saved` (UTC).

#### `sap_bics_gc([keep_versions, older_than])`

Removes old session versions and stale sessions, then checkpoints the store's database so the
space is reclaimed. Returns `(sessions_removed BIGINT, versions_removed BIGINT)`. At least one
parameter is required.

| Parameter | Type | Description |
|-----------|------|-------------|
| `keep_versions` | BIGINT | Keep the latest N versions of every session (0 keeps all) |
| `older_than` | INTERVAL | Remove whole sessions whose latest version was saved longer ago |

```sql
SELECT * FROM sap_bics_sessions();
SELECT * FROM sap_bics_gc(keep_versions => 1);
SELECT * FROM sap_bics_gc(older_than => INTERVAL '7 days');
```

```sql
SELECT * FROM sap_bics_end(getvariable('_bw_state_id'));
```

A NULL state id (a chain whose `sap_bics_begin` failed) is an error pointing back
to that `sap_bics_begin`.

#### `sap_bics_result_stats(state_id [, secret])`

Execute the result of a session exactly like `sap_bics_result`, but return a single row of
counts and labels instead of the data: BW's state and messages, the shape BW returned, where
every data cell went, and the environment (SAP release, BICS version, RFC user and host,
backend, DuckDB version). It contains no cell value and no member text, so it can be pasted
into a bug report as is. See `TROUBLESHOOTING.md`.

```sql
SELECT * FROM sap_bics_result_stats('my_state');
```

| Column | Type | Description |
|--------|------|-------------|
| `query`, `info_provider` | VARCHAR | What the session opened |
| `rfc_user`, `rfc_host` | VARCHAR | Who executed it, where |
| `bw_release`, `bw_support_package`, `bics_version` | INTEGER | Installed BW release and support package (CVERS `SAP_BW`, or `DW4CORE` on BW/4HANA; `BICS_PROV_GET_VERSION` when CVERS cannot be read); `bics_version` from `BICS_PROV_GET_VERSION` |
| `no_authority` | BOOLEAN | BW opened the provider without authority |
| `backend`, `duckdb_version`, `stream_result_tables` | VARCHAR, VARCHAR, BOOLEAN | Client environment |
| `error` | VARCHAR | The error `sap_bics_result` would raise, or NULL |
| `e_state`, `e_max_message_type`, `bw_messages` | INTEGER, VARCHAR, VARCHAR | BW's verdict on the read |
| `n_rows`, `n_columns`, `n_row_elements`, `column_entries`, `data_columns`, `data_cells` | BIGINT | The shape BW returned |
| `cell_value_rfc_type` | VARCHAR | RFC type of the cell value field (streamed path only) |
| `cells_read`, `cells_placed`, `cells_null_valued`, `cells_dropped_past_row`, `cells_dropped_header`, `cells_dropped_column_out_of_range`, `cells_dropped_output_out_of_range`, `first_dropped_row`, `first_dropped_column` | BIGINT | Where the cells went |
| `row_min`, `row_max`, `column_min`, `column_max` | BIGINT | Coordinate range of the cells BW sent |

---

#### `sap_bics_variables(info_provider [, query, id, secret])`

List the BEx variables of a query, to find out what `variables` has to fill.

| Column | Type | Description |
|--------|------|-------------|
| `name` | VARCHAR | Technical name |
| `text` | VARCHAR | Description |
| `mandatory` | BOOLEAN | BW refuses to produce a result until this one has a value |
| `input_enabled` | BOOLEAN | Can be filled by the caller (exit variables cannot) |
| `is_exit_variable` | BOOLEAN | Filled by a BW customer-exit, not by the caller. NULL on releases whose BICS does not report it (BW 7.50) |
| `var_type` | VARCHAR | `CHARACTERISTIC_VALUE`, `HIERARCHY_NODE` (selects nodes of a hierarchy), `TEXT`, `FORMULA`, `HIERARCHY` (selects a hierarchy) |
| `selection_type` | VARCHAR | `SINGLE_VALUE`, `INTERVAL`, `SELECTION_OPTION`, `MULTIPLE_VALUES`, `PRECALCULATED_VALUE_SET` |
| `entry_type` | VARCHAR | `OPTIONAL`, `MANDATORY`, `MANDATORY_NOT_INITIAL` |
| `reference_char` | VARCHAR | InfoObject the variable refers to. BICS leaves this empty for several variable kinds (hierarchy-node variables among them), so it is completed from the BW variable definition (`RSZGLOBV-IOBJNM`); empty only if neither source knows it |

```sql
SELECT * FROM sap_bics_variables('MY_QUERY');
```

BICS reports fewer of these fields on older BW releases. A field the connected release does not have
reads as NULL instead of failing the call; only `name` is always present.

#### Step 2: `sap_bics_rows(state_id, char1 [, char2, ..., op, return])`

Configure row axis characteristics.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `state_id` | VARCHAR | *required* | State ID from `sap_bics_begin` |
| `char1, ...` | VARCHAR | *required* | Characteristics to add/set |
| `op` | BICS_OPERATION | `'ADD'` | `'SET'`, `'ADD'`, or `'REMOVE'` |
| `return` | BICS_RETURN | `'DESCRIBE'` | Return format |

`'REMOVE'` takes a characteristic off this axis and makes it free; one that is not on this axis is
left where it is. Like `'ADD'`, it refuses a characteristic the query does not offer for navigation.

```sql
SELECT * FROM sap_bics_rows('my_session', '0CALDAY', '0MATERIAL');
```

#### Step 2b: `sap_bics_columns(state_id, char1 [, char2, ..., op, return])`

Configure column axis characteristics. Same signature as `sap_bics_rows`.

```sql
SELECT * FROM sap_bics_columns('my_session', '0AMOUNT', op='SET');
```

#### Step 3: `sap_bics_filter(state_id, char_name, member1 [, member2, ..., op, return])`

Restrict a characteristic to specific member values (AO "Keep Only" /
"Exclude" gesture). Members are positional varargs after the characteristic
name; pass zero members with `op='SET'` to clear the filter.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `state_id` | VARCHAR | *required* | State ID |
| `char_name` | VARCHAR | *required* | Characteristic technical name, or a structure's |
| `member1, …` | VARCHAR (varargs) | — | Member values to include (or remove with `op='REMOVE'`). For a structure: the members' `element_uid` (or alternative name) from `sap_bics_structure_members`, matched like every other name, ignoring case and padding; a value that is no member of the structure is an error listing the members |
| `op` | BICS_OPERATION | `'ADD'` if members supplied, else `'SET'` | `'SET'`, `'ADD'`, `'REMOVE'` |
| `return` | BICS_RETURN | `'DESCRIBE'` | Return format |

```sql
-- "Keep Only Germany and France" on country
SELECT * FROM sap_bics_filter('q1', '0D_NW_CNTRY', 'DE', 'FR', op='SET');
-- Append USA to the existing selection
SELECT * FROM sap_bics_filter('q1', '0D_NW_CNTRY', 'US', op='ADD');
-- Clear the filter
SELECT * FROM sap_bics_filter('q1', '0D_NW_CNTRY', op='SET');
-- Show one structure member the query hides ("Hide (can be shown)"), by its element_uid
SELECT * FROM sap_bics_filter('q1', '<structure>', '5J5XKC1FYZOI8O641M9D8XEYA');
```

A structure's selection is the list of its members that appear in the result. BW seeds it
with the members not hidden at design time, so an **empty** structure selection (`op='SET'`
without members) shows every member, the hidden ones included.

Values of a characteristic go to BW in its internal format, converted the way RSRT and Analysis for
Office convert what is typed: upper case unless the InfoObject allows lower-case keys, ALPHA and NUMC
keys padded with leading zeros (`'1001'` → `'0000001001'`), ISO dates for date characteristics, and
external periods through BW's own conversion exit (`'09.2004'` → `'200409'` for 0CALMONTH). BW does not
validate a period it converts (`'13.2004'` selects nothing).

`op='REMOVE'` takes values out of what the selection selects (AO "Exclude"): an include entry of
exactly the value is removed (taking the only listed value out leaves the characteristic unfiltered),
and a value the selection selects otherwise (no restriction, a range, a pattern) gets an exclusion.
`op='ADD'` lifts an exclusion of the value first, so it undoes a REMOVE. A range or an exclusion is never removed because its low value
matches. For a structure, REMOVE keeps the remaining visible members selected; removing the last ones
is an error, since an empty structure selection shows every member.

#### Step 3b (optional): `sap_bics_hidden_members(state_id, structure, action [, return])`

Show, or hide again, every member of a structure that the query hides with **Hide (can be
shown)**, as a BI client's "show hidden members" does. Members defined as **Hide** are never
reported by BW and stay hidden. Only the hidden members are touched: a filter the caller set
on the visible members survives both actions.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `state_id` | VARCHAR | *required* | State ID |
| `structure` | VARCHAR | *required* | The structure's `technical_name` as `sap_bics_describe` lists it, or the technical name given to the structure in the query designer; not a member's `element_uid`. An error for anything else, naming the query's structures |
| `action` | VARCHAR | *required* | `'SHOW'` or `'HIDE'` |
| `return` | BICS_RETURN | `'DESCRIBE'` | Return format |

```sql
SELECT * FROM sap_bics_hidden_members('q1', '77XQU2PNZ6PN6OYPMQAKRILDV', 'SHOW');
SELECT * FROM sap_bics_result('q1');   -- now carries the hidden key figures too
SELECT * FROM sap_bics_hidden_members('q1', '77XQU2PNZ6PN6OYPMQAKRILDV', 'HIDE');
```

`HIDE` on a selection that holds only hidden members falls back to the design-time visible
members instead of emptying it, because an empty selection would show everything; for the same
reason `SHOW` leaves an emptied selection alone. To hide a structure's totals instead, use
`sap_bics_set_char_prop(state, structure, 'TOTALS', 'HIDE')`.

**Rejected states.** When BW refuses a query state (`BICS_PROV_SET_STATE` answers with message
type E or A, for example while a mandatory variable is unfilled), the call that submits it,
`sap_bics_result` or any mutation with `return => 'RESULT'`, raises `BW rejected the query state
'<id>' ...` with BW's messages. The state id keeps its previous version: a mutation is persisted
only after BW accepted it, so undo the change, fill the variables, or open the query again with
`sap_bics_begin`.

#### Step 4 (optional): `sap_bics_set_char_prop(state_id, char_name, prop, value [, return])`

Set an AO-style per-characteristic property (Display, Sort, or Totals
visibility). Mutates `/E_TH_STATE_CHARACTERISTICS/<id>/<field>` on the
server and the change is honoured by the next `sap_bics_result` call.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `state_id` | VARCHAR | *required* | State ID |
| `char_name` | VARCHAR | *required* | Characteristic technical name |
| `prop` | VARCHAR | *required* | One of `'DISPLAY'`, `'TOTALS'`, `'SORT'` |
| `value` | VARCHAR | *required* | See table below |
| `return` | BICS_RETURN | `'DESCRIBE'` | Return format |

| `prop`    | Allowed `value`                | Server field mutated                                        |
|-----------|--------------------------------|-------------------------------------------------------------|
| `DISPLAY` | `'KEY'` \| `'TEXT'` \| `'BOTH'` | `RESULT_SET_PRESENTATION` + `MEMBER_ACCESS_PRESENTATION` (bit list over the presentation types; written as KEY=4, TEXT=32) |
| `TOTALS`  | `'SHOW'` \| `'HIDE'`            | `RESULT_VISIBILITY` (' ' / 'U', BW's visible / hidden)          |
| `SORT`    | `'ASC'` \| `'DESC'` \| `'NONE'`  | `RESULT_SET_SORTING.DIRECTION` ('A' / 'D' / '')             |

```sql
-- Show member texts instead of keys
SELECT * FROM sap_bics_set_char_prop('q1', '0D_NW_CNTRY', 'DISPLAY', 'TEXT');
-- Sort products descending
SELECT * FROM sap_bics_set_char_prop('q1', '0D_NW_PROD', 'SORT', 'DESC');
```

The result-set parser is display-mode aware. BW sends each member's internal key
(PRESENTATION type 0) and then the presentations the characteristic asks for: key
types 0–4, text types 5–8 (default, short, medium, long text). Entries are picked
by their type, not their position:

- `KEY`: the internal key, as `sap_read_table` and `sap_bics_filter` take it. BW's
  external display formatting (dates as `20.06.2013`, ALPHA keys without leading
  zeros, compounding with `/`) is not applied, so keys stay joinable and filterable.
- `TEXT`: the requested text (short, medium or long, as the query defines it). A
  value without a text, such as a date, shows its external key.
- `BOTH`: the key, a space, and the text.

The nodes of a display hierarchy on the rows follow the display of their characteristic.
Compounded characteristics take BW's internal compound key in `sap_bics_filter`, as `KEY`
shows it (e.g. `'DE 11'` with the compounding parent first).

`display` in the DESCRIBE payload reports `TEXT` for any text type. The DESCRIBE payload of `state_rows`,
`state_columns`, and `state_free` now carries `{display, totals, sort}` so
clients can read the current values without an extra round-trip.

`TOTALS = 'HIDE'` on the outermost row characteristic also removes the grand-total "SUMME" /
"Overall Result" row; on an inner one it removes that characteristic's subtotals. `'SHOW'` shows them always,
also under a group of one member; a query's own setting is reported as `SHOW`, `HIDE` or `CONDITIONAL`
(only with more than one member).

#### Step 4b (optional): `sap_bics_attributes(state_id, char_name [, attribute, ...] [, op, return])`

Show, or hide, display attributes of a characteristic on the row axis. Each active attribute
comes back from `sap_bics_result` as its own `VARCHAR` column named `<char>__<attr>`, e.g.
`0D_NW_PROD__0D_NW_PRDGP`. Attributes the query definition already activates are returned without
this call; use it to add others or to switch those off. Mutates the characteristic's
`RESULT_SET_ATTRIBUTES` in `/E_TH_STATE_CHARACTERISTICS`.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `state_id` | VARCHAR | *required* | State ID |
| `char_name` | VARCHAR | *required* | Characteristic technical name |
| `attribute, ...` | VARCHAR (varargs) | — | Attribute technical names as `sap_bics_describe` lists them in `characteristics[].attributes`, or the `<char>__<attr>` column name |
| `op` | BICS_OPERATION | `'ADD'` with attributes, `'SET'` without | `'ADD'` appends, `'SET'` replaces the list (order = column order), `'REMOVE'` drops the given ones |
| `return` | BICS_RETURN | `'DESCRIBE'` | Return format |

```sql
SELECT * FROM sap_bics_attributes('q1', '0D_NW_PROD', '0D_NW_PRDGP');                  -- add
SELECT * FROM sap_bics_attributes('q1', '0D_NW_PROD', '0D_NW_PRDCT', '0D_NW_PRDGP', op => 'SET');
SELECT * FROM sap_bics_attributes('q1', '0D_NW_PROD', '0D_NW_PRDGP', op => 'REMOVE');
SELECT * FROM sap_bics_attributes('q1', '0D_NW_PROD');                                 -- all off
```

An attribute value follows the characteristic's `DISPLAY` setting (key, text, or both); a
member without a value for it gets `NULL`. An unknown attribute raises an error listing the
characteristic's attributes. Attribute columns are returned for characteristics on the **row
axis** only; attributes active on a column-axis or free characteristic stay in the state and are
reported in the trace (`erpl_trace_level = 'INFO'`).

#### Step 5: `sap_bics_result(state_id)`

Fetch result set from configured query state.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `state_id` | VARCHAR | *required* | State ID |

**Result shape** — one `VARCHAR` column per row-axis element carrying the formatted
member key or text, one `INTEGER` `<name>_HIER_LEVEL` column per row-axis element, one
`VARCHAR` `<char>__<attr>` column per active display attribute (in row-axis order, then in the
characteristic's attribute order; see `sap_bics_attributes`), then one `DOUBLE` column per
column-axis tuple. A display attribute column whose name is already taken, for example by the
same navigation attribute drilled down on the row axis, gets a `__2` suffix.

With `units => 'SHOW'` (on `sap_bics_result`, or on `sap_bics_begin` with `return => 'RESULT'`) one `VARCHAR` column
`<data column>__UNIT` per data column follows at the end: the currency or unit BW gives that value (`EUR`, `PC`). `*`
marks a value that adds up different ones, which BW does without a message. A percentage has `%`; a counter, a
rank, a variance and a value without a unit have NULL; `?` is a unit that BW has no name for (EUR times EUR).

An amount is in its currency, as BW shows it: 106136 JPY are `106136.0`. SAP's tables hold every amount with two
decimals, so `sap_read_table` returns 1061.36 for it; multiply by `10 ^ (2 - decimals)` (table `TCURX`) to compare the
two. A formula that divides by zero is NULL.

The column axis is read as tuples, one data column per tuple (BW's `E_N_COLUMNS`). With one
element on the axis a column is named after its member (`0D_NW_NETV`); a cross-tab joins the
members of all elements outer to inner (`0D_NW_NETV_2010`, `0D_NW_NETV_SUMME`). Names that are
still equal get a `_1`, `_2` suffix. With every structure on the row axis (`sap_bics_rows(...,
op => 'SET')`) the column axis has no element and the result has a single data column, `VALUE`,
holding each row's value.

The `VALUE` column is there also when such a result is empty. A cross-tab's columns come from the data: an empty slice of a query with a characteristic on
the column axis has no member to name a column after, so it returns no data columns.

When BW aborts the read (message type `E` or `A`) and returns no data cells, the call fails
with BW's messages rather than returning an empty result; a selection that is legitimately
empty returns no rows without an error.

Local calculations of a BEx query ("Calculate Single Values As", "Calculate Results As") are
applied by erpl: BW returns the plain values and leaves the calculation to the client, so erpl
reads the whole result first and computes them along the rows, per data column, as BW's own
runtime does (#196):

- *Single values* (detail rows; result rows keep BW's total): minimum and maximum over the
  row's group (the detail rows under the same innermost result row), counter, counter of
  non-zero values, moving average and moving average of non-zero values running along the group
  in row order, rank (1 2 2 3) and olympic rank (1 2 2 4) descending within the group,
  normalisation to the group result and to the overall result (in percent, NULL when that total
  is 0), and hide (NULL).
- *Results* (result rows; detail rows keep their values): sum, maximum, minimum, count, count of
  non-zero values, average, average of non-zero values, standard deviation and variance (sample,
  n − 1), first value, last value and hide, each over the plain values of the detail rows the
  result row totals (the overall result over all of them).

A missing cell is no value. A normalisation needs its total in the result: where totals are hidden
(`totals => 'HIDE'`, or by the query), the read fails, except for a group of one detail row, which is its own total.

Not applied, and an error naming the member and the calculation: normalisation to the unrestricted overall result (the result set
does not carry that total), the hierarchy-node calculations, the cumulated and "normal values
only" variants, count all / average all, rounded sum, hide in hierarchy, cumulation, a
calculation direction other than the default, single values applied to the results, and any
calculation when a structure is on the row axis or a hierarchy is shown on it. `SET
erpl_bics_unapplied_calculations = 'ignore'` reads the plain values instead (NULL for a normalisation
without its total), with a trace warning.

The active conditions of a BEx query (Top N, Bottom N, thresholds) are applied, as BW's own
runtime does: a condition on specific characteristics while all of them are drilled down on one
axis (on two axes BW cannot use it, RSCRM 170), an
"all characteristics independently" condition to each drilled-down characteristic. The
characteristics of a Top/Bottom N condition come back ranked by its value (a condition that mixes Top and Bottom N keeps
their order; a characteristic shown as a hierarchy keeps its node order, because BW applies no sorting
to it, see [#223](https://github.com/DataZooDE/erpl/issues/223)), which wins over their
own sort. A condition erpl cannot send to BW (an operator it does not know, a release without
`I_TX_CONDITIONS`, or a release that exports no `E_DEFAULT_VIEW_DEFINITION` to read the conditions
from, in which case the query's element catalogue names them) is an error naming it; `SET erpl_bics_unapplied_conditions = 'ignore'` reads the
result without it, with a trace warning.

The number of row-axis columns follows the result set the BW server returns; when a
result carries no rows at all, the session state's axis is used instead so a query's
schema does not change shape just because it returned nothing.

Column names are resolved in order: the session state, then the query's design-time
metadata (one extra RFC call, made only when the state cannot name the axis — the case
for BEx queries whose drilldown lives in the query definition), then `ROW_1`, `ROW_2`,
…. Both metadata sources are matched on the member's characteristic id, never by
position, so a column is never labelled with an unrelated characteristic.

```sql
-- Complete workflow
SELECT * FROM sap_bics_begin('MY_CUBE', id='q1');
SELECT * FROM sap_bics_rows('q1', '0CALDAY', '0MATERIAL');
SELECT * FROM sap_bics_columns('q1', '0AMOUNT');
SELECT * FROM sap_bics_set_char_prop('q1', '0CALDAY', 'SORT', 'DESC');  -- optional
SELECT * FROM sap_bics_filter('q1', '0MATERIAL', 'M01', 'M02', op='SET');  -- optional
SELECT * FROM sap_bics_result('q1');
```

---

### Metadata Views

Functions for extracting BW system metadata from the BW repository tables (read with `RFC_READ_TABLE`).
Every function accepts an optional `secret` named parameter; all named parameters are optional unless stated.
Each requested repository field is checked against the connected system's DDIC: a field the release does not
have is an error naming table and field, never an empty result. Tables of object types a release may lack
(DataStore objects (advanced), CompositeProviders, classic DataStore objects, OLAP statistics) are skipped with a
WARN trace when missing, and the function returns no rows for that type.

Texts (InfoProviders, InfoObjects, query elements, DataSources and their fields, transformations, hierarchies)
are in the logon language of the secret, like `sap_bics_describe` and `sap_bics_result`; an object without a
text in that language falls back to English.

| Function | Description |
|----------|-------------|
| `sap_bics_meta_providers([type, secret])` | InfoProviders. `type`: `'CUBE'` (RSDCUBE: InfoCubes, MultiProviders, VirtualProviders, ...), `'ADSO'` (RSOADSO), `'HCPR'` (RSOHCPR), `'ODSO'` (RSDODSO); empty or omitted = all |
| `sap_bics_meta_provider_fields(provider [, provider_type, secret])` | Fields of an InfoProvider; `provider_type` (`CUBE`, `ADSO`, `HCPR`, `ODSO`) is detected when omitted |
| `sap_bics_meta_datasources([appcomp, secret])` | DataSources (ROOSOURCE, plus RSDS DataSources of remote source systems) |
| `sap_bics_meta_datasource_fields(datasource [, secret])` | Fields of a DataSource |
| `sap_bics_meta_transformations([active_only, secret])` | Transformations (RSTRAN, texts RSTRANT); `active_only` defaults to `true` |
| `sap_bics_meta_transform_fields(transid [, secret])` | Rules of a transformation (RSTRANFIELD) |
| `sap_bics_meta_hcpr_components(hcpr [, secret])` | Part providers of a CompositeProvider |
| `sap_bics_meta_hcpr_mapping([composite_provider, secret])` | Part providers and InfoObject fields of CompositeProviders |
| `sap_bics_meta_queries([secret])` | BEx queries (RSRREPDIR), active version only: a query that exists only as delivered content cannot be opened |
| `sap_bics_meta_query_usage(query [, secret])` | A query's InfoProvider, text and change information |
| `sap_bics_meta_query_elements(query [, secret])` | The elements of a query |
| `sap_bics_meta_query_stats([query_name, from_date, to_date, secret])` | Query runtime statistics per day (RSDDSTAT_OLAP); dates as `YYYYMMDD` |
| `sap_bics_meta_objxref([tlogo, objnm, tlogo_dep, secret])` | BW object cross reference (RSOOBJXREF) |
| `sap_bics_meta_infoobjects([iobjnm, iobjtp, secret])` | InfoObjects with type information |

```sql
SELECT * FROM sap_bics_meta_providers(type => 'CUBE');
SELECT * FROM sap_bics_meta_provider_fields('0D_NW_C01');
SELECT * FROM sap_bics_meta_queries();
SELECT * FROM sap_bics_meta_query_elements('0D_FC_NW_C01_Q0001');
```

BW object names (queries, InfoProviders, InfoObjects, hierarchies, DataSources, ...) are matched
ignoring case and surrounding blanks in every catalog and metadata function, as in `sap_bics_begin`.

**Returns and sources, where not obvious:**

- `sap_bics_meta_providers`: `provider`, `provider_type`, `objvers`, `txtlg`, `created_on`, `changed_on`
  (`YYYY-MM-DD` text). `created_on` is empty for `CUBE` and `ODSO` (BW stores no creation date for them) and
  for releases without `CRTSTP`. Open ODS views are not listed.
- `sap_bics_meta_provider_fields`: `provider`, `field_name`, `infoobject`, `is_key`, `data_type`, `length`,
  `decimals`, `text`. Fields: `CUBE` RSDCUBEIOBJ, `ADSO` RSDODSOFIELD (key fields have KEYFDTP set), `ODSO`
  RSDODSOIOBJ (KEYFLAG). A CompositeProvider's field list lives in its XML definition, which `RFC_READ_TABLE`
  cannot read; for `HCPR` the function lists the InfoObjects the CompositeProvider requires (RSOOBJXREF) and
  `is_key` is false. Types come from the InfoObject: `data_type`/`length` from RSDCHABAS (via the base
  characteristic in RSDCHA) for characteristics, `data_type`/`decimals` from RSDKYF for key figures; a value an
  InfoObject type does not have is NULL. A name that is no active InfoProvider returns no rows.
- `sap_bics_meta_datasources`: `datasource`, `objvers`, `source_system`, `type`, `applcomp`, `txtlg`, `txtmd`,
  `txtsh`.
- `sap_bics_meta_datasource_fields`: `datasource`, `fieldname`, `position`, `datatype`, `length`, `decimals`,
  `keyflag`, `txtlg`, `conversion_exit`, `selection_option`, `source_system`. A BW DataSource (RSDS) is read
  from RSDSSEGFD/RSDSSEGFDT, one set of fields per source system. A DataSource of the system itself
  (ROOSOURCE) is read from the DDIC of its extract structure, with `keyflag`/`selection_option` from ROOSFIELD
  and `txtlg` from the data element; `conversion_exit` and `source_system` are empty there. (The former
  `source_field` column is gone: no repository table records it.)
- `sap_bics_meta_hcpr_components`: `hcpr_name`, `part_name`, `part_type` — the providers the CompositeProvider
  "receives data from" (RSOOBJXREF association `005`).
- `sap_bics_meta_hcpr_mapping`: `composite_provider`, `source_provider`, `source_field`, `target_field`,
  `mapping_type`. `PART_PROVIDER` rows name a part provider, `INFOOBJECT` rows an InfoObject field of the
  CompositeProvider (RSOOBJXREF). The field-to-field mapping is in the CompositeProvider's XML definition,
  which `RFC_READ_TABLE` cannot read, so `source_field` is always empty.
- `sap_bics_meta_query_usage`: `query`, `infoprovider`, `objvers`, `query_text` (RSZELTTXT), `created_on`
  (RSZCOMPDIR-CREATED, NULL on releases without it), `changed_on` (RSZCOMPDIR-TSTPDAT), `changed_by`
  (RSZCOMPDIR-TSTPNM). A name that is no active query returns no rows.
- `sap_bics_meta_query_elements`: `query_name`, `element_uid`, `element_name`, `element_type`, `iobjnm`,
  `usage_type`, `description`, `selection_info`, `formula` — one row per element reachable from the query in
  RSZELTXREF (the query itself excluded). `element_type`: `CHA` (characteristic), `KYF` (a key figure without
  restriction), `SEL` (restricted key figure or other selection), `CAL` (calculated key figure or formula),
  otherwise RSZELTDIR-DEFTP (`STR`, `VAR`, `SHT`, `SOB`, ...). `element_name` is the technical name of a
  reusable element (RSZELTDIR-MAPNAME), else the InfoObject of a `CHA`/`KYF` element, else empty. `iobjnm` is the
  selected key figure or characteristic (RSZSELECT/RSZRANGE). `selection_info` renders the RSZRANGE rows as
  `IOBJNM SIGN OPT LOW[..HIGH]` joined by `; ` (variables as `VARIABLE <name>`); `formula` renders the RSZCALC
  steps as one expression, operands by technical name, else `'text'`, else `{uid}`. A name that is no active
  query returns no rows.
- `sap_bics_meta_query_stats`: `query_name`, `stat_date`, `exec_count`, `avg_duration_sec`,
  `total_duration_sec`, `user_count`, aggregated per query (OBJNAME) and day (CALDAY) from the event rows of
  RSDDSTAT_OLAP: `exec_count` = distinct navigation steps (STEPUID), `total_duration_sec` = sum of EVTIME,
  `avg_duration_sec` = total / steps, `user_count` = distinct UNAME. Without `query_name` the whole statistics
  view is read.
- `sap_bics_meta_infoobjects`: `iobjnm`, `objvers`, `iobjtp`, `datatp`, `leng` (RSDCHABAS-INTLEN), `decimals`
  (RSDKYF-KYFDECIM), `unitfix`, `currfix`, `attribfl`, `attronly` (RSDIOBJ-ATRONLYFL), `compobjnm` (the
  characteristics it is compounded to, RSDIOBJCMP, comma-separated), `txtlg`.

---

### Lineage & Impact Analysis

Functions for BW data lineage extraction from the repository. All accept an optional `secret` parameter. Every
row is derived from repository data; nothing is inferred.

#### `sap_bics_lineage_edges([scope, secret])`

Lineage edges between BW objects. `transformation` edges come from RSTRAN, one per source/target field pair of
each RSTRANFIELD rule (an object-level edge with empty fields when a transformation has no rules);
`query_usage` edges link an InfoProvider to each query defined on it (RSRREPDIR), one per InfoObject the
query's elements use. With `scope`, only transformations into or out of that object and the queries on it (or
the query of that name) are read. Kinds: `datasource`, `infocube`, `adso`, `odso`, `infoobject`,
`compositeprovider`, `infosource`, otherwise the object type in lower case.

**Returns:** `edge_type`, `src_kind`, `src_name`, `src_field`, `tgt_kind`, `tgt_name`, `tgt_field`

```sql
SELECT * FROM sap_bics_lineage_edges();
SELECT * FROM sap_bics_lineage_edges(scope => '0D_NW_C01');
```

---

#### `sap_bics_lineage_graph_json([scope, secret])`

The object-level graph of the same edges as one JSON document:
`{"nodes": [{"id", "type"}], "edges": [{"source", "target", "type"}]}`.

**Returns:** `lineage_graph_json`

```sql
SELECT * FROM sap_bics_lineage_graph_json(scope => '0D_NW_C01');
```

---

#### `sap_bics_lineage_trace(source_object => name [, source_field, secret])`

Downstream lineage from an object, or from one of its fields: the transformations that read it and the queries
defined on it, hop by hop. With `source_field`, only transformation rules that read the field and queries that
use the InfoObject are followed. `source_object` is required and named.

**Returns:** `hop`, `source_object`, `source_field`, `target_object`, `target_field`, `edge_type`
(`TRANSFORMATION`, `QUERY`), `path`

```sql
SELECT * FROM sap_bics_lineage_trace(source_object => '0D_NW_C01');
SELECT * FROM sap_bics_lineage_trace(source_object => '0TCTHP24O', source_field => '0CALDAY');
```

---

#### `sap_bics_query_lineage(query_name [, secret])`

Lineage of one BEx query, upstream. `level` is the distance from the query: 0 the query (`QUERY`), 1 its
InfoProvider (`INFOPROVIDER`, from RSRREPDIR) and the InfoObjects its elements use (`FIELD`), 2 the
transformations loading the provider (`TRANSFORMATION`, with their rules as `TRANSFORMATION_FIELD`), 3 their
sources (`DATASOURCE`, `INFOPROVIDER`, ...), then further upstream; a DataSource is followed by its
`SOURCE_SYSTEM` (RSDS-LOGSYS). A name that is not an active BEx query is an error.

**Returns:** `level`, `object_type`, `object_name`, `object_desc`, `field_name`, `target_type`, `target_name`,
`target_field`, `edge_type`, `metadata`, `path`

```sql
SELECT * FROM sap_bics_query_lineage('0D_FC_NW_C01_Q0001');
```

---

## erpl_odp — SAP Operational Data Provisioning

### Discovery

#### `sap_odp_show_contexts([secret])`

List available ODP contexts.

**Returns:** `technical_name`, `text`, `release`

```sql
SELECT * FROM sap_odp_show_contexts();
-- Typical contexts: BW, ABAP_CDS, SAPI, SLT, HANA
```

---

#### `sap_odp_show(odp_context [, search, secret])`

List ODP providers/sources within a context.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `odp_context` | VARCHAR | *required* | ODP context (e.g. `'BW'`, `'ABAP_CDS'`, `'SAPI'`) |
| `search` | VARCHAR | — | Search pattern (wildcards) |
| `secret` | VARCHAR | — | Named secret |

**Returns:** `technical_name`, `text`, `semantics`, `semantics_text`

```sql
SELECT * FROM sap_odp_show('BW');
SELECT * FROM sap_odp_show('ABAP_CDS', search='*FLIGHT*');
```

---

#### `sap_odp_describe(odp_context, odp_name [, secret])`

Get detailed metadata about an ODP provider.

```sql
SELECT * FROM sap_odp_describe('BW', 'MY_ODP_SOURCE');
```

---

### Data Extraction

#### `sap_odp_preview(odp_context, odp_name [, secret])`

Preview a small sample of data from an ODP provider.

```sql
SELECT * FROM sap_odp_preview('BW', 'MY_ODP_SOURCE');
```

---

#### `sap_odp_read_full(odp_context, odp_name [, threads, columns, filters, secret])`

Full extraction of ODP provider data with parallel processing. The cursor on
the SAP side is opened in **FULL** mode and auto-closed when the scan ends —
this is one-shot. For incremental extraction use
[`sap_odp_read_delta`](#sap_odp_read_deltaodp_context-odp_name-subscriber_process--).

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `odp_context` | VARCHAR | *required* | ODP context |
| `odp_name` | VARCHAR | *required* | ODP provider name |
| `threads` | UINTEGER | 5 | Parallel read threads |
| `columns` | LIST(VARCHAR) | all | Columns to extract |
| `filters` | LIST(STRUCT) | — | Server-side selection filters (see below) |
| `secret` | VARCHAR | — | Named secret |

**`filters` shape** — `LIST<STRUCT(FIELDNAME, SIGN, OP, LOW, HIGH)>` mapped
onto SAP's `RODPS_REPL_S_SELECTION` row type. Predicates are OR-combined
within the list:

| Field | Type | Semantics |
|-------|------|-----------|
| `FIELDNAME` | VARCHAR | ODP source field name |
| `SIGN` | VARCHAR | `'I'` (include) or `'E'` (exclude) |
| `OP` | VARCHAR | `'EQ'`, `'NE'`, `'GT'`, `'LT'`, `'GE'`, `'LE'`, `'BT'`, `'CP'`, ... |
| `LOW` | VARCHAR | Lower / single-value comparand |
| `HIGH` | VARCHAR | Upper comparand (only for `BT`) |

```sql
-- Simple equality
SELECT * FROM sap_odp_read_full('BW', 'MY_ODP_SOURCE');
SELECT * FROM sap_odp_read_full('ABAP_CDS', 'MY_CDS_VIEW', threads=8);

-- Server-side range filter (between two business partners, inclusive)
SELECT * FROM sap_odp_read_full('ABAP_CDS', 'SEPM_IBUPA$P',
    COLUMNS=['BUSINESSPARTNER','COMPANYNAME'],
    FILTERS=[{
        'FIELDNAME': 'BUSINESSPARTNER',
        'SIGN':      'I',
        'OP':        'BT',
        'LOW':       '0100000000',
        'HIGH':      '0100000099'
    }]);
```

---

#### `sap_odp_read_delta(odp_context, odp_name, subscriber_process [, …])`

Incremental delta extraction. The first call with a given `subscriber_process`
performs SAP's **auto-DELTAINIT** — returns the full current snapshot AND
registers a server-side delta pointer keyed by the subscriber tuple. Subsequent
calls with the same `subscriber_process` resume from the previous pointer and
return only the changes since then.

The cursor persists across calls (FULL cursors auto-close on scan completion;
DELTA cursors do not). Close them explicitly with
[`PRAGMA sap_odp_close_delta_cursor`](#pragma-sap_odp_close_delta_cursorodp_context-subscriber_process-odp_name--secret) when
your pipeline is done.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `odp_context` | VARCHAR | *required* | ODP context (e.g. `'BW'`, `'ABAP_CDS'`) |
| `odp_name` | VARCHAR | *required* | ODP provider name |
| `subscriber_process` | VARCHAR | *required* | **Stable** identifier that keys the server-side delta pointer across calls. Choose a deterministic name per pipeline (e.g. `'MY_ETL_BUPA_DAILY'`). |
| `threads` | UINTEGER | 1 | Accepted for API symmetry but **delta/RECOVER fetch is serialized** (capped to 1). Parallel package fetch can race a multi-package delta into an under-count, and delta packets are small; use `sap_odp_read_full` `threads` for large parallel snapshots. Must be ≥ 1. |
| `columns` | LIST(VARCHAR) | all | Columns to extract (not allowed together with `recover=true`) |
| `filters` | LIST(STRUCT) | — | Server-side selection predicates (same shape as `sap_odp_read_full`; not allowed together with `recover=true`) |
| `recover` | BOOLEAN | `false` | When true, re-stream the last unconfirmed packet (`I_EXTRACTION_MODE='R'`) without advancing the pointer, using the **original** open's projection/filters. Useful after a fetch was interrupted. Cannot be combined with `columns`/`filters`. |
| `secret` | VARCHAR | — | Named secret |

**Concurrency note:** do not run two `sap_odp_read_delta` calls with the same
`subscriber_process` in parallel — they will race the server-side pointer.

**Change semantics:** for `ABAP_CDS` byElement-tracked sources, inserts and
updates both surface as after-images (`ODQ_CHANGEMODE='U'`); physical deletes are
**not** reported by the byElement annotation (the row simply leaves the snapshot).

```sql
-- First call: SAP auto-DELTAINIT — returns full current snapshot, registers
-- a server-side delta pointer under subscriber_process 'NIGHTLY_ETL'.
SELECT * FROM sap_odp_read_delta('BW', '0D_FC_C01$F', 'NIGHTLY_ETL');

-- Run the same call later (e.g. next day): returns only the rows that
-- changed in the cube since the previous call.
SELECT * FROM sap_odp_read_delta('BW', '0D_FC_C01$F', 'NIGHTLY_ETL');

-- If a previous DELTA call was interrupted, re-stream its last packet:
SELECT * FROM sap_odp_read_delta('BW', '0D_FC_C01$F', 'NIGHTLY_ETL',
                                 recover=true);

-- Release the cursor when done:
PRAGMA sap_odp_close_delta_cursor('BW', 'NIGHTLY_ETL', '0D_FC_C01$F');
```

Delta-capable sources are identified by `supports_delta=true` in
[`sap_odp_describe`](#sap_odp_describeodp_context-odp_name--secret). Not every CDS view is delta-capable —
the underlying DDL must carry the `@Analytics.dataExtraction.delta.byElement`
annotation; BW fact tables (`*$F`) are typically delta-capable.

---

### Subscription Management

#### `sap_odp_show_subscriptions([ERPL_ONLY, secret, READ_TABLE_FUNCTION, READ_TABLE_DELIMITER])`

List active ODP subscriptions.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `ERPL_ONLY` | BOOLEAN | `false` | If true, only show subscriptions created by erpl |
| `secret` | VARCHAR | default secret | Named secret containing SAP credentials |
| `READ_TABLE_FUNCTION` | VARCHAR | `erpl_rfc_read_table_function` | RFC read table function module to query subscriptions |
| `READ_TABLE_DELIMITER` | VARCHAR | `erpl_rfc_read_table_delimiter` | Delimiter character for table queries |

```sql
SELECT * FROM sap_odp_show_subscriptions();
SELECT * FROM sap_odp_show_subscriptions(READ_TABLE_FUNCTION='/SAPDS/RFC_READ_TABLE2');
```

---

#### `sap_odp_show_cursors([secret])`

List ODP extraction cursors for delta tracking. Cursors created by
`sap_odp_read_delta` appear here with `is_delta_extension=true`; their
`subscriber_proc` column matches the `subscriber_process` argument you passed.

```sql
SELECT * FROM sap_odp_show_cursors();
```

---

#### `sap_odp_get_last_modified(odp_context, odp_name [, secret])`

Return the last-modified UTC timestamp of an ODP object (invokes
`RODPS_REPL_ODP_GET_LAST_MODIF`) **without** fetching any rows. Use it as a cheap
probe before `sap_odp_read_delta`: if the timestamp has not advanced since your
last run, there is nothing to extract.

Output columns: `odp_name` (VARCHAR), `last_modified` (DECIMAL(21,7) — a SAP UTC
timestamp; comparable against the `pointer` column of `sap_odp_show_cursors`).

```sql
SELECT * FROM sap_odp_get_last_modified('ABAP_CDS', 'MY_CDS_VIEW$E');
```

---

#### `sap_odp_get_subscriptions(odp_context, odp_name [, subscriber_name, subscriber_process, secret])`

List the subscriptions registered for a specific ODP object (invokes
`RODPS_REPL_ODP_GET_SUBSCR`). Unlike `sap_odp_show_subscriptions` (which lists all
subscriptions), this is scoped to one `odp_name` and can be further filtered.

Output columns: `subscriber_type`, `subscriber_name`, `subscriber_process`,
`queue_name`, `subscription_id`.

| Parameter | Type | Description |
|-----------|------|-------------|
| `odp_context` | VARCHAR | ODP context (e.g. `'BW'`, `'ABAP_CDS'`) |
| `odp_name` | VARCHAR | ODP object name |
| `subscriber_name` | VARCHAR | *(named)* optional subscriber-name filter |
| `subscriber_process` | VARCHAR | *(named)* optional subscriber-process filter |
| `secret` | VARCHAR | *(named)* optional secret name |

```sql
SELECT * FROM sap_odp_get_subscriptions('ABAP_CDS', 'MY_CDS_VIEW$E');
```

#### `PRAGMA sap_odp_close_delta_cursor(odp_context, subscriber_process, odp_name [, secret=...])`

Graceful counterpart to `sap_odp_drop`. Looks up the cursor for the given
subscriber tuple and calls `RODPS_REPL_ODP_CLOSE` on its pointer. **Idempotent**:
returns `'CLOSED'` if a cursor existed (open or already closed) and
`'NOT_FOUND'` if no cursor of that name was found.

Prefer this over `sap_odp_drop` at the end of a delta pipeline — close leaves
the subscription registered and resumable from its last pointer; drop wipes the
subscription so the next call performs DELTAINIT again.

| Parameter | Type | Description |
|-----------|------|-------------|
| `odp_context` | VARCHAR | ODP context (e.g. `'BW'`, `'ABAP_CDS'`) |
| `subscriber_process` | VARCHAR | Subscriber process identifier (the one passed to `sap_odp_read_delta`) |
| `odp_name` | VARCHAR | ODP object name |

**Named parameters:** `secret` — optional secret name.

```sql
PRAGMA sap_odp_close_delta_cursor('BW', 'NIGHTLY_ETL', '0D_FC_C01$F');
```

Cleanup hygiene matters: leaked open cursors accumulate server-side. If a
pipeline crashes mid-fetch the cursor may not be closeable via this pragma —
fall back to `sap_odp_drop` to fully reset, accepting that the next call
will re-snapshot via DELTAINIT.

---

#### `PRAGMA sap_odp_drop(odp_context, subscriber_name, subscriber_process, odp_name)`

Drop an ODP subscription/cursor on the SAP system (invokes `RODPS_REPL_ODP_RESET`).
The next `sap_odp_read_delta` with the same subscriber starts over with an initial load (DELTAINIT).

| Parameter | Type | Description |
|-----------|------|-------------|
| `odp_context` | VARCHAR | ODP context (e.g. `'ABAP_CDS'`, `'BW'`, `'SAPI'`) |
| `subscriber_name` | VARCHAR | Subscriber name registered against the queue |
| `subscriber_process` | VARCHAR | Subscriber process identifier |
| `odp_name` | VARCHAR | ODP object name |

**Named parameters:** `secret` — optional secret name.

```sql
-- Find the subscription to drop
SELECT queue_name, subscriber_name, subscriber_proc
  FROM sap_odp_show_subscriptions();

-- Drop it (values come from the row above)
PRAGMA sap_odp_drop(
    'ABAP_CDS',
    'ERPL_BW',
    'ERPL_ABAP_CDS_SEPM_IBUPA_4271',
    'SEPM_IBUPA$P'
);
```

---

## erpl_ape — SAP ABAP Pipeline Engine

Bundled with the `erpl` extension, so `LOAD erpl` makes it available alongside `erpl_rfc`,
`erpl_bics` and `erpl_odp`. Extraction against a customer system is normally set up as part
of an engagement, because it needs a role granted on the SAP side — see
`ape/docs/security.md`.

`erpl_ape` reads CDS entities through SAP's own **ABAP Pipeline Engine** (`DHAPE_*`) and its
metadata browser (`DHAMB_*`). Nothing is installed in SAP.

It loads alongside `erpl_rfc`, which owns the `sap_rfc` secret type — create the secret exactly as
for any other erpl module and pass `secret => '...'` to select a named one.

> **Reads are slow to start, by design of the SAP side.** SAP prepares an initial load with a
> background job (DHCDC "ACD"), and while that job is pending the engine returns neither data nor an
> error. `sap_ape_read_full` therefore polls; expect tens of seconds before the first rows on a
> small entity. A stalled job fails with a message naming the application log to check, rather than
> hanging forever.
>
> **Delta requires two annotations on the view.** `@Analytics.dataExtraction.enabled` alone permits
> initial load only; replication also needs
> `@Analytics.dataExtraction.delta.changeDataCapture.automatic`. The engine says so clearly if it is
> missing.

### Discovery

#### `sap_ape_show([search, released_only, max_depth, secret])`

Lists CDS entities from `DHAMB_SERVICE_DSET_BROWSE`.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `search` | VARCHAR | — | Name pattern, matched case-insensitively (upper-cased before sending) |
| `released_only` | BOOLEAN | `false` | Only entities with a release contract (`CDS_PUBLISHED`) |
| `max_depth` | UINTEGER | 8 | Folder recursion depth — the browser is a package tree |
| `secret` | VARCHAR | — | Named secret |

**Returns:** `cds_name`, `description`, `object_path`, `base_table`, `package`, `component`,
`is_released`, `cds_type`, `last_change`

Only the `/CDS` subtree is browsed. The metadata browser's root also exposes `/ODP_BW` and
`/ODP_SAPI`; erpl_ape never reads those, by design.

```sql
SELECT * FROM sap_ape_show(search => 'ZERPL%');
SELECT * FROM sap_ape_show(released_only => true);
```

---

#### `sap_ape_describe(cds_name [, secret])`

One row per field. `cds_name` may be the entity name or its full browser path.

**Returns:** `position`, `field_name`, `is_key`, `abap_type`, `length`, `decimals`, `duckdb_type`,
`description`, `data_element`, `reference_table`, `reference_field`, `cds_name`, `is_released`

Types go through the same DDIC mapper as `sap_read_table`, so both agree cell for cell.
`reference_table`/`reference_field` carry the currency or unit reference for amount and quantity
fields.

```sql
SELECT field_name, abap_type, duckdb_type FROM sap_ape_describe('ZERPL_APE_FLIGHT');
```

---

#### `sap_ape_preview(cds_name [, max_rows, secret])`

Samples rows via `DHAMB_SERVICE_DSET_PREVIEW`. **Starts no graph and creates no subscription**, so
it is the cheap way to look at an entity before committing to extraction.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `max_rows` | UINTEGER | 100 | Rows to sample; `0` leaves the limit to SAP |
| `secret` | VARCHAR | — | Named secret |

Columns come back in their DuckDB types, derived from `sap_ape_describe`. A value SAP reports in a
form that will not convert is returned as NULL and logged at WARN rather than failing the scan.

```sql
SELECT * FROM sap_ape_preview('ZERPL_APE_FLIGHT', max_rows => 10);
```

---

### Extraction

#### `sap_ape_read_full(cds_name [, columns, filters, chunk_size, wireformat, secret])`

Full snapshot of a CDS entity through the pipeline engine. Creates a subscription for the duration
of the scan and stops its graph when the scan ends.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `cds_name` | VARCHAR | *required* | CDS entity name, or its browser path |
| `columns` | LIST(VARCHAR) | all | Projection. Validated against the catalogue, so a typo fails at bind. Applied on the client — see below |
| `filters` | LIST(STRUCT) | — | **Refused on this release** — see below |
| `chunk_size` | UINTEGER | 1000 | Records per roundtrip |
| `wireformat` | VARCHAR | `'Required Conversions Plus Time Format and Currency'` | Engine conversion profile, checked at bind against the four the reader declares — a typo does not fail on the SAP side, it quietly changes the semantics the decoder is written against. The default renders dates ISO and decimals as plain text |
| `secret` | VARCHAR | — | Named secret |

Output is the entity's own columns, typed from the package's self-describing field metadata — no
system columns — so the schema can seed a target table:

```sql
CREATE TABLE flights AS SELECT * FROM sap_ape_read_full('ZERPL_APE_FLIGHT') WHERE 1=0;
```

**Projection is applied on the client, not in SAP.** The pipeline reader available on current
releases takes no schema in its configuration, so the engine streams every column of the entity and
`erpl_ape` maps the ones asked for out of the package's self-describing field metadata. The contract
a caller sees is unchanged — these columns and no others — but the saving is in DuckDB, not on the
wire.

**`filters` is refused rather than ignored.** The same reader reads no filter from its
configuration either. Accepting the parameter would return every row while the query looks like it
asked for a subset, so passing it raises:

```sql
-- Error: server-side filters are not available on this system's pipeline reader ...
SELECT * FROM sap_ape_read_full('ZERPL_APE_FLIGHT',
    filters => [{'FIELDNAME': 'Carrid', 'SIGN': 'I', 'OP': 'EQ', 'LOW': 'LH', 'HIGH': NULL}]);

-- Do this instead. The scan streams, so DuckDB applies the predicate as rows arrive.
SELECT * FROM sap_ape_read_full('ZERPL_APE_FLIGHT',
    columns => ['Carrid', 'Fldate', 'Price'])
WHERE Carrid = 'LH';
```

The parameter stays declared, with `erpl_odp`'s
`LIST<STRUCT(FIELDNAME, SIGN, OP, LOW, HIGH)>` shape, because the next-generation reader does
support pushdown; it is not yet usable from here. `OP` accepts `EQ`, `NE`, `GT`, `GE`, `LT`, `LE`,
`BT`, `CP`, and an operator the engine cannot express raises rather than being dropped.

Entities with no release contract are refused unless `erpl_ape_allow_unreleased` is on.

**A value that will not convert raises rather than becoming NULL.** The engine's classic wire format
emits sentinels for absent values, and those become NULL deliberately — but **only where the column
cannot hold them**: `9999-99-99` in a `DATE`, `NaN` in a numeric, and so on. In a text column `?` and
`NaN` are ordinary data and come through unchanged. A blank cell is NULL for any non-text column.

Anything else that fails to cast is an error naming the package, row, column and a bounded fragment
of the text, because a silent NULL is a wrong answer the caller cannot see. For the same reason, a
column the catalogue reports but the package does not carry is an error rather than a column of
NULLs. For a delta read the offending package is still in `erpl_ape.delta_spill`, so the row can be
inspected there, and `recover => true` replays the batch once the cause is addressed — by excluding
the column with `columns`, or by a different `wireformat`.

The default `wireformat` is the profile this build's decoder is written against. The others are
accepted but not verified; with raise-on-cast, a profile that renders values differently will fail
loudly rather than quietly.

**Amounts are currency-shifted, unlike `sap_read_table`.** The default wire format applies SAP's
currency-specific decimal shift, so a `CURR` field comes back as the business amount. For a
0-decimal currency such as JPY that differs from the raw stored value by a factor of 100:

| | `sap_ape_read_full` | `sap_read_table` |
|---|---|---|
| `PRICE` where `CURRENCY = 'JPY'` | `106136.00` (the actual amount) | `1061.36` (raw internal value) |
| `PRICE` where `CURRENCY = 'USD'` | `422.94` | `422.94` |

This is the engine's conversion, not erpl's, and it is what the `wireformat` name
("…Plus Currency") refers to. Pass a different `wireformat` if you need the unshifted value; expect
to have to apply `TCURX` yourself if you do.

---

#### `sap_ape_read_delta(cds_name, subscriber_process [, …])`

Changes since the previous call. `subscriber_process` names the server-side subscription and must be
stable across runs — re-using it is what lets SAP resume. At most 30 characters, no control
characters.

Named parameters are the same as `sap_ape_read_full` — including that `columns` is applied on the
client and `filters` is refused on this release — plus `recover`.

Output is the entity's columns **plus the engine's own change indicator as the last column**,
`/1DH/OPERATION` (VARCHAR) — the engine's name is used rather than an invented one.

The first call on a fresh `subscriber_process` returns the current contents with a blank indicator
(the initial-load phase) and registers the subscription. Later calls return only changes:

| SAP change | `/1DH/OPERATION` | Row content |
|---|---|---|
| INSERT | `U` | full after-image |
| UPDATE | `U` | full after-image |
| DELETE | `D` | **keys only**; non-key columns blank or zero |

Note that an insert is reported as `U`, not `I`: inserts and updates are both after-images. `D` is
the one that matters — deletes *are* reported, which is what ODP's `byElement` annotation cannot do.

Apply idempotently by deleting the keys present in the batch and re-inserting the non-`D` rows:

```sql
CREATE TEMP TABLE d AS SELECT * FROM sap_ape_read_delta('ZERPL_APE_D', 'NIGHTLY');
BEGIN;
  DELETE FROM tgt USING (SELECT DISTINCT Rid FROM d) x WHERE tgt.Rid = x.Rid;
  INSERT INTO tgt SELECT * EXCLUDE ("/1DH/OPERATION") FROM d WHERE "/1DH/OPERATION" <> 'D';
COMMIT;
```

#### Recovering an interrupted delta read

`recover => true` re-emits the packages of the most recent delta batch **from a local spill**, not
from SAP.

That indirection is forced by the engine: it commits each portion the moment it hands it over
(`commit_delta_data` runs immediately after the data is written to the port) and the protocol has no
client acknowledgement. Measured on a live system — abandoning a scan after consuming 5 of 180
changes left **0** for the next read; the other 175 were gone for good. So there is nothing on the
SAP side to re-stream, and the only copy that can survive is a local one.

`erpl_ape` therefore writes every delta package to **`erpl_ape.delta_spill`** before handing its rows
over, on its own transaction so that the rollback which loses your rows cannot take the spill with
it.

**The spill table holds your business data in the clear, and you should know its shape:**

| Column | Type | Meaning |
|---|---|---|
| `cds_name` | VARCHAR | The entity, as the engine names it (bare and upper-case, whatever spelling you passed) |
| `subscriber_process` | VARCHAR | The value you passed, unprefixed |
| `batch_id` | BIGINT | Increases per subscriber; the newest one is what `recover` replays |
| `sequence` | INTEGER | Package order within the batch. `-1` is not a package — it records the column names the interrupted read reported, so a recover reports the same ones |
| `captured_at` | TIMESTAMP | When the package was persisted |
| `payload` | BLOB | The engine's package, byte for byte — envelope and all rows. BLOB rather than VARCHAR because SAP text arrives in the system codepage, and a VARCHAR column would refuse a stray byte *after* the engine had already committed the portion |

It is an ordinary table, so:

- **Anyone who can open the database can read it.** On a persistent database the newest batch stays
  until another delta read on the same subscriber replaces it, which may be indefinitely. Treat the
  database file with the same care as the data it replicates, and `DELETE FROM erpl_ape.delta_spill`
  when a batch is no longer needed.
- Error messages from the decoder may quote a bounded fragment of a row — a couple of hundred
  characters — because a truncated package and a malformed one are otherwise indistinguishable.

```sql
-- something went wrong mid-load; replay what SAP already handed over
SELECT * FROM sap_ape_read_delta('ZERPL_APE_D', 'NIGHTLY', recover => true);
```

| Property | Behaviour |
|---|---|
| Granularity | Whole packages. A recover returns every row of each package that was handed over, including rows the failed read had already consumed — so apply idempotently |
| Repeatability | Safe to repeat; it touches no SAP state and does not advance the subscription |
| Scope | Only the **most recent** batch. An ordinary read starts a new batch and discards the previous spill |
| Durability | Survives process death **only if the DuckDB database is persistent**. In an in-memory session the spill still survives a rolled-back transaction, but not the process exiting |
| Combining | Cannot be used with `columns` or `filters` — the spilled packages were produced under the original ones, and replaying under different ones would quietly return something else |
| Parameters | `chunk_size` and `wireformat` are refused alongside `recover`, as `columns` and `filters` are: a replay re-emits packages exactly as the engine produced them, so none of them has anything left to influence |
| Connectivity | **Needs no SAP connection.** A recover opens no graph and resolves nothing against the catalogue: the schema comes from the spilled package plus the column names recorded with the batch. That is deliberate — SAP being unreachable is the situation `recover` exists for |

`erpl_ape_spill_enabled = false` turns the spill off, which makes delta **at-most-once**: an
interrupted read then loses whatever SAP had already committed. It exists for read-only databases,
not as a tuning knob.

**A query never waits for future changes.** A replication graph is long-lived and never announces an
end, so the scan returns what is available and stops; polling cadence is the caller's business.

**If a client is killed mid-scan** its graph is left running server-side, and the engine will then
refuse to erase the subscription it holds ("still in use by a running graph"), blocking later delta
calls on that subscriber. Recovery is the engine's own retention mechanism — see
`ape/test/fixtures/zcl_erpl_ape_gc.abap` and `ape/docs/protocol.md` §13.

```sql
SELECT * FROM sap_ape_read_delta('ZERPL_APE_FLIGHT', 'NIGHTLY_ETL');
SELECT * FROM sap_ape_read_delta('ZERPL_APE_FLIGHT', 'NIGHTLY_ETL')
WHERE "/1DH/OPERATION" <> '';
```

Do not run two delta reads with the same `subscriber_process` concurrently — they race the same
server-side subscription.

---

### Subscription lifecycle

The engine keeps a subscription after a graph ends, which is what makes delta resumable — and what
makes leaked subscriptions a real hygiene concern on a customer system.

`sap_ape_read_full` creates a subscription for the duration of its scan and **erases it when the
scan ends**, so a snapshot leaves nothing behind — including when the scan is abandoned early by a
`LIMIT` or an error. A delta subscription is the caller's and persists until dropped explicitly.

**Every subscription erpl_ape registers is named `ERPL_` + your `subscriber_process`.** The engine
records no creator, so the name is the only way this module can recognise its own — which is what
lets the listing default to "ours" without hiding the delta subscriptions you named yourself. You
never have to spell the prefix out: `sap_ape_read_delta` and `PRAGMA sap_ape_drop` both take the
plain `subscriber_process`, and the listing reports it unprefixed in `subscriber_process` alongside
the stored name in `subscription_name`. A Basis admin looking at `DHCDC_MON` sees the prefixed form.

The prefix is a naming convention, not a claim of ownership, and it is matched case-sensitively — a
third party's `erpl_something` is neither listed as ours nor droppable through it.

**Subscriptions registered before this convention existed** carry the bare `subscriber_process`.
`PRAGMA sap_ape_drop` falls back to the exact name, so they can always be removed. A delta read that
finds one refuses rather than quietly registering a second subscription beside it and re-running the
initial load — the message names the drop to run if you would rather discard it than drain it.

#### `sap_ape_check_authorizations([cds_name])`

What erpl_ape needs from SAP, and whether the connected user has it — the question worth
asking before a delivery rather than after a failure. Without a check, the first missing
authorisation surfaces as an ABAP message from whichever call happened to be first, which
says nothing about the others.

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `cds_name` | VARCHAR | — | Optional. Entity to check the per-entity objects against. `S_DHAMBCDS` is checked per CDS name, so without one those rows report `unknown` and say so rather than guessing a value |
| `secret` | VARCHAR | — | Named secret (named parameter only) |

**Returns:** `auth_object`, `fields` (VARCHAR[]), `checked_values` (VARCHAR[]),
`must_be_granted` (BOOLEAN), `present` (BOOLEAN), `verdict`, `purpose`, `note`

The requirement list is compiled in, and its *values* come from the ABAP classes that
perform the checks rather than from `TOBJ` — `TOBJ` says which fields exist and nothing
about what is passed to them. `present` is probed live with `AUTHORITY_CHECK`.

**Read `verdict`, not `present`.** One row (`S_DHAPEOP`) is a grant the role must *not*
hold — it is the fallback that overrides `S_DHAPEOPR` — so there `present = true` is the
failure. `must_be_granted` distinguishes the two kinds.

| `verdict` | Meaning |
|---|---|
| `ok` | A required grant is present, or the forbidden one is absent |
| `missing` | A required grant is not there |
| `granted, and must not be` | `S_DHAPEOP` is held and defeats the operator restriction |
| `unknown` | No verdict reached — never a pass. `note` says why |

```sql
-- the gaps
SELECT auth_object, checked_values, verdict, note
FROM sap_ape_check_authorizations('ZERPL_APE_FLIGHT')
WHERE verdict <> 'ok';
```

Probing happens when the scan starts, not at bind, so `DESCRIBE` and `EXPLAIN` neither
open a logon nor leave failed authority checks in the customer's security audit log. If the
connection cannot be opened at all, every row is returned with `verdict = 'unknown'` and
the reason in `note` rather than the statement failing — that being exactly the situation
the diagnostic exists for.

The requirement list is also the module's CDS-only posture in a form a customer's Basis
team can verify: `S_DHAPEOPR` is checked by `CL_DHAPE_OPERATOR_REGISTRY` per *operator
name*, so a role built from this list cannot drive an ODP or SLT operator, and the metadata
browser's `S_DHAMBSLT` / `S_DHAMBSAP` / `S_DHAMBBW` / `S_DHAMBTAB` / `S_DHAMBVW` objects are
absent by design. See `ape/docs/security.md` for the role definition and handout.

---

#### `sap_ape_show_subscriptions([erpl_only, cds_name, secret])`

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `erpl_only` | BOOLEAN | `true` | Only subscriptions whose stored name carries the `ERPL_` prefix, i.e. the ones this module registered. Default on, because a shared system accumulates other people's and listing them all invites accidental drops |
| `cds_name` | VARCHAR | — | Filter to one entity |
| `secret` | VARCHAR | — | Named secret |

**Returns:** `subscription_id`, `cds_name`, `transfer_mode`, `subscriber_process`,
`subscription_name`, `created_at`, `status`

`subscriber_process` is the value that round-trips into `PRAGMA sap_ape_drop`; `subscription_name` is
what the engine stores, prefix and all.

There is no RFC that answers this, so it runs a short-lived graph built from the engine's own
subscription-reader operator.

```sql
SELECT * FROM sap_ape_show_subscriptions();
SELECT * FROM sap_ape_show_subscriptions(erpl_only => false);
```

---

#### `PRAGMA sap_ape_drop(cds_name, subscriber_process [, secret=...])`

Erases a subscription, running the engine's subscription-eraser operator. **Reports rather than
raising** — it is a cleanup primitive and SQL has no try/catch:

| `msg` | Meaning |
|---|---|
| `DROPPED` | Erased, and verified gone from the inventory |
| `NOT_FOUND` | No such subscription; idempotent, so repeating a drop is safe |
| `STILL_PRESENT` | The eraser ran but the subscription is still listed |
| `REFUSED: …` | The call itself failed; the message carries why |

```sql
PRAGMA sap_ape_drop('ZERPL_APE_FLIGHT', 'NIGHTLY_ETL');
```

---

### Diagnostics

#### `PRAGMA sap_ape_ping([secret])`

Logs on **and** asks the pipeline engine for its version, so it fails when `DHAPE_*` is
unreachable for the RFC user rather than only when logon fails.

**Returns:** `msg` (`'PONG'`), `ape_version`

```sql
PRAGMA sap_ape_ping;
```

---

#### `sap_ape_system_info([secret])`

One row.

| Column | Type | Meaning |
|--------|------|---------|
| `system_kind` | VARCHAR | `ABAP_PLATFORM` or `UNKNOWN` |
| `release` | VARCHAR | The system's identification key |
| `ape_version` | VARCHAR | From `DHAPE_GRAPH_VERSION`, e.g. `2.7.0` |
| `ape_capabilities` | VARCHAR | Raw capabilities JSON from the engine |
| `api_version` | VARCHAR | Metadata-browser API version |
| `db_system` | VARCHAR | e.g. `HDB` |
| `transport` | VARCHAR | `RFC` |
| `supported` | BOOLEAN | True when the engine reported a version |
| `reason` | VARCHAR | Why not, when `supported = false` |

```sql
SELECT supported, ape_version, reason FROM sap_ape_system_info();
```

---

### Configuration options

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `erpl_ape_spill_enabled` | BOOLEAN | `true` | Persist every delta package to `erpl_ape.delta_spill` before its rows are handed over, so an interrupted read can be replayed with `recover => true`. On by default because the engine cannot re-send a committed portion; turning it off makes delta at-most-once |
| `erpl_ape_prepare_timeout` | UBIGINT | 900 | Seconds a read waits for SAP to prepare the extraction before failing. SAP runs a background job first, and a first delta additionally generates triggers and logging tables, which is much slower than an initial load. `0` waits indefinitely |
| `erpl_ape_delta_quiet_seconds` | UBIGINT | 60 | Seconds a delta read on an already-established subscription waits for its first package before reporting that there is nothing to replicate. Deliberately not the preparation timeout: the subscription is already prepared, so a long wait for "no changes" would be absurd — but too short a wait reports "no changes" when the honest answer is "not yet" |
| `erpl_ape_allow_unreleased` | BOOLEAN | `false` | Allow extraction from CDS entities with no release contract. Off by default because an unreleased entity may change without notice. Gates extraction, not discovery: `sap_ape_show` lists released and unreleased entities alike and flags each with `is_released`, so you can see what a system actually offers |

The set of pipeline operators erpl_ape will drive is **compiled in** and no option widens it. ODP
and SLT reader operators are excluded by design, not by omission, and the reader is restricted to
CDS containers.

---

## SSH tunnelling — moved to `erpl_tunnel`

The SSH tunnel that erpl used to bundle now lives in a dedicated extension,
[erpl_tunnel](https://github.com/DataZooDE/erpl-tunnel), which does more: reverse tunnels,
Tailscale and NetBird backends, and peer discovery.

```sql
INSTALL erpl_tunnel FROM 'https://get.erpl.io';
LOAD erpl_tunnel;
```

`tunnel_create`, `tunnel_close`, `tunnel_close_all` and `tunnels()` remain registered in
erpl as stubs that raise and point here, so an old script says where the function went
rather than failing with "does not exist". Loading `erpl_tunnel` replaces them.

Two differences from the version erpl bundled: `tunnels()` gained `backend` and
`direction` columns, so **column order changed** (queries naming columns are unaffected),
and `tunnel_create` is a deprecated alias for `tunnel_import`. The `ssh_tunnel` secret type
is unchanged, so existing secrets keep working.

---

## Reference

### Secret Types

#### `sap_rfc` — SAP RFC Connection

All parameters are VARCHAR. Choose either direct connection or load-balanced parameters.

| Parameter | Description | Direct | Load-Balanced |
|-----------|-------------|:------:|:-------------:|
| `ashost` | Application server host | required | — |
| `sysnr` | System number | required | — |
| `mshost` | Message server host | — | required |
| `msserv` | Message server service | — | optional |
| `sysid` | System ID | — | required |
| `group` | Logon group | — | required |
| `client` | SAP client number | required | required |
| `user` | Username | required | required |
| `passwd` | Password (redacted) | required¹ | required¹ |
| `lang` | Language (e.g. `'EN'`) | optional | optional |
| `snc_mode` | Activate SNC — `'1'` on, `'0'` off | optional | optional |
| `snc_sso` | Use the SNC identity for logon (`'1'`/`'0'`) | optional | optional |
| `snc_qop` | SNC quality of protection | optional | optional |
| `snc_myname` | SNC client name | optional | optional |
| `snc_partnername` | SNC server name | optional | optional |
| `snc_lib` | SNC library path | optional | optional |
| `mysapsso2` | SSO2 ticket (redacted) | optional | optional |
| `x509cert` | X.509 certificate for logon (redacted) | optional | optional |
| `saprouter` | SAProuter string, e.g. `'/H/routerhost/S/3299'` | optional | optional |
| `gwhost` | Gateway host | optional | optional |
| `gwserv` | Gateway service | optional | optional |
| `codepage` | Logon codepage, e.g. `'4103'` | optional | optional |
| `trace` | SAP RFC trace level `'0'`–`'3'` | optional | optional |
| `dest` | Destination in `sapnwrfc.ini` | optional | optional |
| `read_table_function` | Default RFC function module for table queries (e.g. `'RFC_READ_TABLE'`, `'/SAPDS/RFC_READ_TABLE2'`) | optional | optional |
| `read_table_delimiter` | Single printable non-whitespace ASCII character delimiter for table queries (e.g. `'~'`, `'|'`) | optional | optional |
| `wshost` | WebSocket RFC host. Selects wsRFC instead of a gateway connection | optional | optional |
| `wsport` | WebSocket RFC TLS port (443 on a tenant, the ICM's wss port on-premise) | optional | optional |
| `use_tls` | `'true'` selects wsRFC against `ashost` when no separate `wshost` is given | optional | optional |
| `tls_client_pse` | Client PSE holding the certificate and key — **nwrfc backend only** | optional | optional |
| `tls_trust_all` | `'true'` skips server certificate verification — **nwrfc backend only**, and never in production | optional | optional |
| `alias_user` | Communication-user alias the certificate maps to — **nwrfc backend only** | optional | optional |
| `ws_client_cert` | Client certificate file, PEM or DER — **proto backend only** | optional | optional |
| `ws_client_key` | PKCS#8 private key file matching it, PEM or DER — **proto backend only** | optional | optional |

¹ Not required when logging on via SNC or an SSO2 ticket.

**WebSocket RFC (wsRFC).** S/4HANA Public Cloud exposes no gateway, so the only transport
there is RFC tunnelled over a TLS WebSocket, addressed by host and port rather than by
`ashost`/`sysnr`. On-premise systems reach it too, on the ICM's wss port. Setting `wshost`
(or `use_tls`) selects it; everything above it in this table — clients, users, tickets —
works unchanged.

The two backends carry the client certificate differently, which is why both spellings
exist: `erpl_rfc_backend = 'nwrfc'` takes a SAP PSE (`tls_client_pse`), while
`erpl_rfc_backend = 'proto'` has no CommonCryptoLib and takes the certificate and key as
files. A setting the active backend cannot honour is **refused rather than ignored**, so a
connection never quietly reaches somewhere other than where it was pointed.

Credential precedence over wsRFC is ticket, then password, then certificate. A certificate
supplied alongside a password is used for the TLS layer only — which is what an ICM
configured for SSL client authentication requires while the password remains the
credential.

##### Secret fields used only by the proto backend

erpl-proto (`SET erpl_rfc_backend = 'proto'`) reads three logon fields of its own. They are not SAP SDK
parameters, and erpl passes each one on only when it is set.

| Parameter | Description |
|-----------|-------------|
| `erpl_mshost_override` | Host to dial instead of the application server the message server nominates. Use it with `mshost` when the nominee's host name does not resolve from where DuckDB runs: containers, NAT, the ABAP trial (which nominates `vhcala4hci`) |
| `erpl_connect_timeout` | Deadline in seconds for opening the connection. A positive whole number |
| `erpl_io_timeout` | Deadline in seconds for each socket read and write, also after logon. A positive whole number. Without it a call runs as long as ABAP takes, as with SAP's library |

A value that is not a positive whole number fails the connection with `erpl_io_timeout must be a positive number
of seconds` (or the field's name) before anything is sent to SAP.

Connection parameters are passed through to `RfcOpenConnection` (following the SAP NetWeaver RFC SDK documentation). Extension parameters (`read_table_function`, `read_table_delimiter`) configure erpl table query extraction defaults for the secret.

```sql
-- Direct connection
CREATE SECRET my_sap (
    TYPE sap_rfc,
    ASHOST 'sap.example.com', SYSNR '00', CLIENT '100',
    USER 'sapuser', PASSWD 'password', LANG 'EN'
);

-- Load-balanced connection
CREATE SECRET my_sap_lb (
    TYPE sap_rfc,
    MSHOST 'sapms.example.com', SYSID 'PRD', GROUP 'PUBLIC',
    CLIENT '100', USER 'sapuser', PASSWD 'password'
);

-- S/4HANA Public Cloud over WebSocket RFC, certificate under a communication user
CREATE SECRET my_sap_cloud (
    TYPE sap_rfc,
    WSHOST 'my-tenant.s4hana.cloud', WSPORT '443', USE_TLS 'true',
    TLS_CLIENT_PSE '/etc/erpl/client.pse', ALIAS_USER 'ERPL_COMM',
    CLIENT '100', LANG 'EN'
);

-- The same, on the erpl-proto backend, which takes the certificate as files
CREATE SECRET my_sap_ws_proto (
    TYPE sap_rfc,
    WSHOST 'sap.example.com', WSPORT '44300', USE_TLS 'true',
    WS_CLIENT_CERT '/etc/erpl/client_cert.pem',
    WS_CLIENT_KEY '/etc/erpl/client_key.pem',
    CLIENT '100', LANG 'EN'
);

-- SNC / Kerberos logon, without a password
CREATE SECRET my_sap_snc (
    TYPE sap_rfc,
    ASHOST 'sap.example.com', SYSNR '00', CLIENT '100', USER 'sapuser',
    SNC_MODE '1',
    SNC_PARTNERNAME 'p:CN=SAP/sap.example.com@EXAMPLE.LOCAL',
    SNC_LIB '/usr/lib/libgsskrb5.so'
);
```

A secret is selected by name via the `secret` argument, e.g.
`PRAGMA sap_rfc_ping(secret='my_sap_snc')` or
`SELECT * FROM sap_read_table('SFLIGHT', secret='my_sap_snc')`. Without it, the
best-matching `sap_rfc` secret in scope is used.

---

#### `ssh_tunnel` — SSH Tunnel Connection

| Parameter | Type | Default | Description |
|-----------|------|---------|-------------|
| `ssh_host` | VARCHAR | *required* | SSH jump host |
| `ssh_port` | INTEGER | 22 | SSH port |
| `ssh_user` | VARCHAR | *required* | SSH username |
| `password` | VARCHAR | — | SSH password (redacted) |
| `private_key_path` | VARCHAR | — | Path to SSH private key (redacted) |
| `passphrase` | VARCHAR | — | Private key passphrase (redacted) |
| `auth_method` | VARCHAR | auto | `'password'`, `'key'`, or `'agent'` (auto-detected if omitted) |

```sql
-- Password authentication
CREATE SECRET my_ssh (
    TYPE ssh_tunnel,
    ssh_host 'jumphost.example.com', ssh_user 'myuser',
    password 'secret'
);

-- Key-based authentication
CREATE SECRET my_ssh_key (
    TYPE ssh_tunnel,
    ssh_host 'jumphost.example.com', ssh_user 'myuser',
    private_key_path '/home/user/.ssh/id_rsa'
);
```

---

### Custom Types

| Type | Values | Used By |
|------|--------|---------|
| `BICS_RETURN` | `'DESCRIBE'`, `'RESULT'` | BICS query workflow functions |
| `BICS_OPERATION` | `'SET'`, `'ADD'`, `'REMOVE'` | BICS axis/filter configuration |
| `ODP_REPLICATION_MODE` | `'FULL'`, `'DELTA'`, `'RECOVER'` | ODP extraction mode |

The `return =>` and `op =>` parameters take plain text and accept any case (`op => 'set'`);
an unknown value is an error listing the allowed ones. Characteristic and query names are
matched case-insensitively too, and an unknown characteristic is an error listing the
query's characteristics. Axis and property mutations take a characteristic or a structure, by its
technical name or the name the query designer gave it; a structure member there is an error naming
its structure (select members with `sap_bics_filter`).

`sap_bics_begin` and every mutation change the stored session when the statement executes, so
`DESCRIBE`, `EXPLAIN` or `PREPARE` of them leave the session alone; each `EXECUTE` of a prepared
statement applies it again, to the session as it is then. With `return => 'RESULT'` the result
schema is the BW result's, so that form sends the state to BW already when the statement is
bound (a fetch that fails there, e.g. on the cell budget, still keeps the change). Every BICS
function returns its rows on each execution of a prepared statement; a result read again whose
columns changed since `PREPARE` is an error asking to prepare it again. A query with `LIMIT 0`
is answered by DuckDB without running the function, so it neither applies a mutation nor ends a
session. Clearing an axis (`op => 'SET'`) keeps the key-figure
structure on it; remove it explicitly with `op => 'REMOVE'`. A characteristic the query uses
only internally (on no axis and not free) cannot be moved onto an axis.

---

### SAP ↔ DuckDB Type Mapping

The DDIC name on the left is what `sap_describe_fields()` reports; the RFCTYPE
shown in parentheses is the internal RFC-SDK type the ERPL scanners use.

| DDIC type | RFCTYPE | DuckDB type | Notes |
|-----------|---------|-------------|-------|
| CHAR / CLNT / LANG / CUKY / UNIT | RFCTYPE_CHAR | VARCHAR | Fixed-length, right-trimmed |
| NUMC / ACCP | RFCTYPE_NUM | VARCHAR | Numeric characters; preserves leading zeros |
| INT4 | RFCTYPE_INT | BIGINT | 4-byte integer (signed) |
| INT1 | RFCTYPE_INT1 | TINYINT | 1-byte integer |
| INT2 / PREC | RFCTYPE_INT2 | SMALLINT | 2-byte integer (PREC is a DDIC alias) |
| INT8 | RFCTYPE_INT8 | BIGINT | 8-byte integer (signed) |
| FLTP | RFCTYPE_FLOAT | DOUBLE | IEEE 754 floating point |
| DEC / CURR / QUAN | RFCTYPE_BCD | DECIMAL(min(2N-1,38), S) | Packed-decimal; precision capped at DuckDB's max |
| DECF16 / D16D / D16N / D16R / D16S | RFCTYPE_DECF16 | DECIMAL(16, S) | IEEE 754-2008 decimal floating point; precision is the spec-defined 16, scale clamped to it |
| DECF34 / D34D / D34N / D34R / D34S | RFCTYPE_DECF34 | DECIMAL(34, S) | IEEE 754-2008 decimal floating point; precision is the spec-defined 34, scale clamped to it |
| STRING / STRG / SSTR / LCHR | RFCTYPE_STRING | VARCHAR | Variable-length character data |
| XMLDATA | RFCTYPE_XMLDATA | VARCHAR | XML payload (text) |
| RAW / LRAW | RFCTYPE_BYTE | BLOB | Fixed-length raw bytes (incl. RAW(16) UUIDs). See note below |
| RAWSTRING / RSTR | RFCTYPE_XSTRING | BLOB | Variable-length raw bytes. See note below |
| DATS / DATN | RFCTYPE_DATE | DATE | Format YYYYMMDD; the initial value is NULL |
| TIMS / TIMN | RFCTYPE_TIME | TIME | Format HHMMSS; 000000 is 00:00:00 |
| UTCLONG / UTCL | RFCTYPE_UTCLONG | TIMESTAMP | UTC timestamp, microsecond precision |
| UTCS | RFCTYPE_UTCSECOND | TIMESTAMP | UTC timestamp, second precision |
| UTCM | RFCTYPE_UTCMINUTE | TIMESTAMP | UTC timestamp, minute precision |
| (n/a — RFC parameter only) | RFCTYPE_DTDAY / DTWEEK / DTMONTH | INTEGER | Date durations (days / weeks / months) |
| (n/a — RFC parameter only) | RFCTYPE_TSECOND / TMINUTE | INTEGER | Time durations (seconds / minutes) |
| (n/a — RFC parameter only) | RFCTYPE_CDAY | INTEGER | Calendar day |
| (n/a — RFC parameter only) | RFCTYPE_STRUCTURE | STRUCT | Nested structure |
| (n/a — RFC parameter only) | RFCTYPE_TABLE | LIST | Table parameter (each row is a STRUCT) |
| (any unrecognized RFCTYPE, with `erpl_rfc_strict_type_check=false`) | — | VARCHAR | Lenient fallback (issue #53) |

Notes:
- The same mapping applies to `sap_read_table`, `sap_rfc_invoke`, and `sap_odp_*`
  scanners because they share `RfcType::CreateDuckDbType()`. BICS characteristic
  axes use the equivalent `bicstype2rfctype → rfctype2logicaltype` path.
- DDIC `CLNT`, `LANG`, `CUKY`, and `UNIT` are CHAR aliases — they surface as
  VARCHAR with a fixed width, not as a dedicated type.
- BCD precision is capped at DuckDB's `DECIMAL(38)` maximum; SAP fields wider
  than `DEC(20)` will be reported with `precision=38` and scale clamped to it.
- **Raw byte columns in `sap_read_table`**: `RFC_READ_TABLE` cannot carry binary
  data, so it spells `RAW` / `LRAW` / `RAWSTRING` / `RSTR` columns out as hex text.
  Its `DATA` line has room for only half of a `RAW` value, so ERPL reads these
  columns from `ET_DATA`, which has all of it. ERPL decodes that back into the bytes it stands
  for, so the BLOB holds the payload and `octet_length()` is the true byte count. `ET_DATA` cuts a
  `RAW` value of more than 127 bytes, so reading one is an error.
  An empty raw column arrives as the field delimiter and is reported as `NULL`.
  Before v2026.08.18 the hex text was stored verbatim, which doubled
  `octet_length()` and required a manual `unhex()`
  ([#109](https://github.com/DataZooDE/erpl/issues/109)).

---

### Configuration Options

#### erpl_rfc

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `erpl_telemetry_enabled` | BOOLEAN | `true` | Enable telemetry ([erpl.io/telemetry](https://erpl.io/telemetry)) |
| `erpl_telemetry_key` | VARCHAR | *(built-in)* | Telemetry API key |
| `erpl_trace_enabled` | BOOLEAN | `false` | Enable ERPL tracing |
| `erpl_trace_level` | VARCHAR | `'INFO'` | Trace level: TRACE, DEBUG, INFO, WARN, ERROR, NONE |
| `erpl_trace_output` | VARCHAR | `'console'` | Output: console, file, both |
| `erpl_trace_file_path` | VARCHAR | `'trace'` | Trace file directory |
| `erpl_trace_max_file_size` | BIGINT | 0 (unlimited) | Max trace file size in bytes |
| `erpl_trace_rotation` | BOOLEAN | `false` | Enable trace file rotation |
| `erpl_rfc_strict_type_check` | BOOLEAN | `false` | When true, throw an error on unsupported SAP RFC types instead of falling back to VARCHAR |
| `erpl_rfc_persistent_connections` | BOOLEAN | `true` | Cache one RFC connection + function descriptor per column for a `sap_read_table` scan instead of reopening per batch |
| `erpl_rfc_max_persistent_connections` | UINTEGER | 16 | Upper bound on RFC connections a scan caches concurrently (issue #67); columns past the cap use per-batch open/close |
| `erpl_rfc_read_table_batch_budget` | UINTEGER | 1310720 | Target max concurrent result rows (projected columns × per-column batch) for `sap_read_table`; bounds peak memory on wide tables (issue #69). Lower = less memory but more RFC round-trips; `0` disables the cap |
| `erpl_rfc_fetch_size` | UINTEGER | 1310720 | How much `sap_read_table` asks SAP for per round-trip, as concurrent result rows. Alias of `erpl_rfc_read_table_batch_budget`. See [Tuning large reads](#tuning-large-reads) |
| `erpl_rfc_max_threads` | UINTEGER | 4 | RFC calls one `sap_read_table` scan may have in flight, across its columns or partitions; `0` removes the limit. Default for the `threads` named parameter. See [Tuning large reads](#tuning-large-reads) |
| `erpl_rfc_partitions` | UBIGINT | 0 | Split a `sap_read_table` scan into this many row ranges read in parallel. `0` reads in one pass, parallelising across columns instead. See [Narrow tables](#narrow-tables-use-partitions-not-threads) |
| `erpl_rfc_partition_window_rows` | UBIGINT | 0 | Rows a partition worker claims at a time; `0` uses one RFC batch per window |
| `erpl_rfc_pushdown_filters` | BOOLEAN | `true` | Translate SQL `WHERE` predicates into `RFC_READ_TABLE`'s `OPTIONS` table so SAP filters the rows instead of sending them all. Turning it off never changes which rows come back, only how many cross the wire. See [Filter Pushdown](#filter-pushdown) |
| `erpl_rfc_read_table_function` | VARCHAR | `''` | Default RFC function module used by `sap_read_table`, `sap_show_tables`, `ATTACH (TYPE sap_rfc)`, BICS catalog query resolution (`sap_bics_begin`), and ODP subscription queries (`sap_odp_show_subscriptions`). Empty = `RFC_READ_TABLE` with auto-fallback to ET_DATA-capable functions on string columns. |
| `erpl_rfc_read_table_delimiter` | VARCHAR | `''` | Single printable non-whitespace ASCII character delimiter for RFC table reads. When set, passed to the `DELIMITER` parameter of the RFC read table function. |
| `erpl_rfc_backend` | VARCHAR | `'nwrfc'` | Which implementation serves RFC calls: `'nwrfc'` (SAP's NetWeaver RFC SDK) or `'proto'` (the pure-Rust erpl-proto implementation). Must be set **before the first SAP call**; frozen for the life of the process once resolved. Environment override: `ERPL_RFC_BACKEND` |
| `erpl_rfc_backend_path` | VARCHAR | `''` | Explicit path to the RFC backend shared library, overriding the search. Empty means: next to the extension, then the loader's library path. Environment override: `ERPL_RFC_BACKEND_PATH` |

```sql
SET erpl_trace_enabled = TRUE;
SET erpl_trace_level = 'DEBUG';
SET erpl_trace_output = 'both';
```

##### Selecting the RFC backend

erpl does not link the SAP SDK. It resolves the RFC entry points at runtime, so the
implementation behind them is a runtime choice:

```sql
-- Must come before any SAP call in this process.
SET erpl_rfc_backend = 'proto';
SELECT sap_rfc_backend();          -- 'proto'
```

The backend freezes at the first SAP call. Connections and function descriptors belong to
one implementation, so a later `SET` is refused rather than allowed to hand a handle from
one library to the other — start a new process to switch.

If `'proto'` is selected and its library cannot be found, the call fails. erpl never falls
back to the SDK, because a silent downgrade would leave you believing you had tested a
backend you had not.

---

#### erpl_bics

Every `erpl_bics_*` option applies to the whole DuckDB instance: a `SET` in one connection (one Python
cursor) reaches all of them, like `memory_limit`. `erpl_bics_state_database` is read from the instance's
value only, so a `SET SESSION` cannot give one connection a store of its own.

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `erpl_bics_trace` | BOOLEAN | `false` | Enable BICS trace logging |
| `erpl_bics_trace_dir` | VARCHAR | `'./trace'` | BICS trace directory |
| `erpl_bics_stream_result_tables` | BOOLEAN | `true` | Stream the large BICS response tables off the SAP SDK handle instead of materialising them |
| `erpl_bics_max_result_memory` | VARCHAR | `''` (DuckDB's `memory_limit`) | Memory a single BICS result set may use, e.g. `'8GB'` |
| `erpl_bics_max_data_cells` | BIGINT | `0` (derive from the memory budget) | Explicit cell budget (`I_MAX_DATA_CELLS`), for pinning exactly what BW receives |
| `erpl_bics_bytes_per_data_cell` | BIGINT | `128` | Cost per data cell the memory budget is divided by |
| `erpl_bics_fetch_fixed_overhead` | BIGINT | `0` | Fixed cost of a fetch, subtracted from the budget first; a budget that does not cover it yields one cell, so the query reports the budget it needs |
| `erpl_bics_state_database` | VARCHAR | `''` (the main database) | Attached database that stores BICS sessions |
| `erpl_bics_unapplied_conditions` | VARCHAR | `'error'` | `'ignore'` reads a result without the query conditions erpl cannot send |
| `erpl_bics_unapplied_calculations` | VARCHAR | `'error'` | `'ignore'` reads the plain values where a query has a calculation erpl does not compute, and NULL for a share of a total that is hidden |

`erpl_bics_stream_result_tables` controls how the response is read. With it on (the
default) the four tables that grow with the result — `E_T_DATA_CELLS`, `E_T_ROWS`,
`E_T_MEMBER`, `E_T_MEMBER_PRESENTATION` — are read row by row from the SDK handle and only
the fields actually needed are converted. Turning it off restores the pre-2026.08
behaviour of building the whole response as a value tree, which costs roughly 2.2 KB per
data cell and 0.8 KB per row-axis element. It exists as an escape hatch; there is no
reason to turn it off except to compare behaviour.

A BEx query is read in one piece: BW builds the whole result set or none of it, and there
is no windowing in the BICS RFC API to page it (neither `BICS_PROV_GET_RESULT_SET` nor
`BICS_PROV_GET_RESULTSET_DETAIL` accepts a row range). So the ceiling is a **memory**
budget.

`erpl_bics_max_result_memory` accepts anything DuckDB's own memory settings accept
(`'8GB'`, `'512MB'`, `'80%'`). Left empty it follows DuckDB's `memory_limit`, which
defaults to **80% of physical RAM** — so out of the box erpl sizes itself to the machine,
and `SET memory_limit` moves both together.

erpl converts the budget into the cell count BW needs (`I_MAX_DATA_CELLS`) by dividing by
~128 bytes per data cell — the width of one `BICS_PROV_RS_DATA_CELL` row in the SAP RFC
container. Set `erpl_bics_max_data_cells` to a non-zero value to bypass the conversion and
pin the cell count yourself (capped at 2,147,483,647, the width of the ABAP integer BW
receives it in).

When a query does not fit, it fails with the size it would have needed and a value you can
paste straight back:

```
This BEx query is too large to read in one go: it would return 63000 rows x 31 columns
= 1953000 data cells, which needs about 238.4 MB of memory. The limit is 4.0 MB. Either
raise it with SET erpl_bics_max_result_memory = '287MiB' (make sure the machine actually
has that much), or make the query smaller with sap_bics_filter(). BW reported result
state 4.
```

Note the budget counts **data cells** — the key-figure cells — not output columns. A result
with 60,000 rows and 31 output columns of which 6 are key figures is 360,000 data cells,
not 1,860,000.

#### erpl_odp

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `erpl_odp_fetch_size` | UBIGINT | `2097152` (2 MiB) | How much data SAP packs into one ODP package, in **bytes** (`I_MAXPACKAGESIZE`) — not rows. Larger packages mean fewer roundtrips but more memory held per worker; `0` restores the default. Override per query with `fetch_size` |
| `erpl_odp_max_threads` | UBIGINT | `0` (erpl chooses) | ODP packages fetched concurrently, each on its own RFC connection. How much parallelism helps depends on the SAP system's own capacity — work processes, application servers, database sessions — so raise it while watching throughput. Override per query with `threads` |

#### erpl_ape

| Option | Type | Default | Description |
|--------|------|---------|-------------|
| `erpl_ape_spill_enabled` | BOOLEAN | `true` | Write every handed-over delta package to `erpl_ape.delta_spill` before it is consumed. Turning it off makes delta extraction at-most-once |
| `erpl_ape_prepare_timeout` | UBIGINT | `900` | Seconds a read waits for SAP to prepare the extraction. SAP runs a background job first, and while it is pending the engine returns neither data nor an error. A first delta also generates triggers and logging tables and is much slower than an initial load. `0` waits indefinitely |
| `erpl_ape_delta_quiet_seconds` | UBIGINT | `60` | Seconds a delta read on an **already-established** subscription waits for its first package before reporting nothing to replicate. Deliberately not the preparation timeout: too short reports "no changes" when the answer is "not yet" |
| `erpl_ape_allow_unreleased` | BOOLEAN | `false` | Permit extraction from a CDS entity not released for consumption (no C1 contract). Such an entity may change without notice, so reading one is a deliberate choice; turning this on is logged at WARN |

`erpl_ape_spill_enabled` is the setting worth understanding before changing. SAP commits
each delta package as it hands it over and cannot re-send it, so there is nothing on the
SAP side to recover from after a crash — the local spill is the only copy. It is written
on its own transaction, so a rollback in the caller's transaction cannot discard it. See
the `recover` parameter of `sap_ape_read_delta` and `erpl_ape.delta_spill` below.

---

## Notes

### Filter Pushdown

This section is about `sap_read_table` and the RFC scanners. The other modules differ, and
the differences matter enough to state here rather than leaving a reader to assume:

| Module | Server-side filtering |
|---|---|
| `erpl_rfc` | Yes, as described below — SQL predicates are translated into `RFC_READ_TABLE`'s `OPTIONS` table |
| `erpl_odp` | Yes, but only as explicit `filters` — a `LIST<STRUCT(FIELDNAME, SIGN, OP, LOW, HIGH)>` mapped to ABAP range selections. SQL `WHERE` predicates are not translated |
| `erpl_bics` | Through the query model instead: `sap_bics_filter()` restricts members on the BW side |
| `erpl_ape` | **No.** `filters` is accepted by the signature and then *refused*, because the pipeline's CDS reader on this release reads no filter config key. Filter with an ordinary SQL `WHERE`; the scan streams, so DuckDB applies it as rows arrive |

`erpl_ape` refusing rather than ignoring is deliberate: emitting a filter the engine does
not read would return every row while the caller believed the engine had filtered, which
is worse than an error. See `sap_ape_read_full` above.

`sap_read_table` supports both SAP-side and DuckDB-side filter pushdown:

```sql
-- SAP-side filter (via FILTER parameter, pushed to RFC_READ_TABLE)
SELECT * FROM sap_read_table('SFLIGHT', FILTER='CARRID = ''LH''');

-- DuckDB-side filter pushdown (automatically pushed to SAP when possible)
SELECT * FROM sap_read_table('SFLIGHT') WHERE CARRID = 'LH';
```

On a large table this is the single biggest lever available: a predicate SAP can
evaluate turns a multi-million-row transfer into a few thousand rows. What reaches
the server:

| Predicate | Pushed |
|---|---|
| `=`, `<>`, `<`, `>`, `<=`, `>=` | yes |
| `AND` / `OR` over one column, including `BETWEEN` | yes, all arms or none |
| `IN (...)` | yes, until the generated clause exceeds ~4000 characters |
| `IS NULL` / `IS NOT NULL` | no — ABAP has no NULL |
| Predicates on the client field (`MANDT`, DDIC type `CLNT`) | no — RFC_READ_TABLE rejects a clause naming the client |
| Literals of type `TIMESTAMP`, `BLOB`, `FLOAT`, `DOUBLE` | no — no unambiguous ABAP spelling |

Literals are rendered the way the DDIC expects them: `DATE` as `YYYYMMDD`, `TIME`
as `HHMMSS`, character and numeric values quoted with embedded apostrophes
doubled. A type whose ABAP spelling is not established is not pushed rather than
guessed at.

**Anything not pushed is still applied** — erpl evaluates it after reading, so the
result set is identical either way. Only the volume transferred changes.

`erpl_rfc_pushdown_filters = false` disables the translation entirely and makes
erpl evaluate every predicate itself. It exists as an escape hatch for SAP
releases that reject the generated syntax, and as a way to check that a filter is
not the cause of a discrepancy: the same query must return the same rows with it
on and off.

### Tuning large reads

Paging and parallelism use the **same two names everywhere**, so what you learn on
one extension applies to the others:

| | Named parameter | Session setting | Meaning |
|---|---|---|---|
| Parallelism | `threads` | `erpl_<ext>_max_threads` | How many SAP calls run at once. Default for `erpl_rfc`: 4 |
| Fetch granule | `fetch_size` | `erpl_<ext>_fetch_size` | How much is asked for per round-trip, in the protocol's own unit |

```sql
-- per query
SELECT * FROM sap_read_table('LARGE_TABLE', threads = 8, fetch_size = 262144);

-- or as a session default
SET erpl_rfc_fetch_size = 262144;
SET erpl_rfc_max_threads = 8;
```

The unit of `fetch_size` follows the protocol: for `sap_read_table` it is
**concurrent result rows** (projected columns x per-column batch), which is what
bounds the SAP SDK's own buffer on wide tables.

**`sap_read_table` has at most 4 RFC calls in flight** unless `threads` or
`erpl_rfc_max_threads` say otherwise (the query wins; both can raise or lower it). Each call holds a
dialog work process of the SAP system while it runs, and reading every column of a wide table at
once takes all of them: a 31-column table has hung a system with 24. `0` removes the limit, one
call per column or per partition; use it only where you know the system has that many work
processes to spare. The limit is per scan: a query that joins two tables reads with up to 4 calls
for each. DuckDB's own `threads` setting caps it too. Inside an explicit transaction the calls are
serial.

**Both are transport settings only.** Every value returns exactly the same rows;
they trade memory against round-trips, nothing else. Lower `fetch_size` to cap
memory harder on a wide table, raise it for fewer round-trips on a narrow one.

How much `threads` helps depends on the SAP system's capacity — work processes,
application servers, database sessions — not on erpl. Raise it while watching
throughput rather than setting it blindly, and check with your Basis team before
running a large parallel extract against a production system.

`erpl_rfc_read_table_batch_budget` is the original spelling of
`erpl_rfc_fetch_size`. Both remain supported and write the same value — they are two
names for one knob, not two knobs.

#### Narrow tables: use `partitions`, not `threads`

`threads` parallelises across **columns** — one concurrent `RFC_READ_TABLE` call per
projected column, at most 4 at a time by default. That suits a wide extract and does nothing for a narrow one: a
single-column scan issues one call, and `threads` has nothing to spread.

`partitions` splits the **rows** instead. Each worker claims a window of the table and
reads it with `ROWSKIPS`/`ROWCOUNT`. A worker has one call in flight, so the limit above holds for
the workers too: `partitions = 8` runs 4 at a time unless `threads` is raised.

```sql
SELECT * FROM sap_read_table('DD02L', partitions = 8);

-- or as a session default
SET erpl_rfc_partitions = 8;
```

**What to expect.** Measured on a 164,664-row single-column extract, release build, with `threads` at
least as high as `partitions`:

| `partitions` | 1 | 2 | 4 | 8 | 16 |
|---|---|---|---|---|---|
| wall | 2.23s | 1.45s | 1.11s | 0.83s | 0.92s |

About **2.7x at eight workers**, with the knee clearly visible — past it, more workers
cost more than they return. Where the knee falls is a property of the SAP system's
capacity, not of erpl, so find it by raising the value and watching throughput.

**Rows come back unordered.** An unpartitioned scan calls `RFC_READ_TABLE` with
`GET_SORTED='X'` and returns rows in that order; partitioned workers finish in whatever
order they finish. That is why this is opt-in rather than the default. Add an
`ORDER BY` if you need one.

`erpl_rfc_partition_window_rows` sets how many rows a worker claims at a time. The
default is one RFC batch per window, which shares the table evenly across workers;
larger windows mean fewer, coarser hand-offs.

Two caveats worth knowing:

- `ROWSKIPS` is a 32-bit integer, so a partitioned scan cannot start a window beyond
  row 2,147,483,647. erpl refuses rather than wrapping, because a wrap would silently
  re-read an earlier range and duplicate rows. Narrow the read with a `WHERE` clause.
- Windows are offsets into a server-side sort, not a snapshot. If the table is written
  while you read it, rows can shift between windows. That is true of an unpartitioned
  scan too — it also pages by offset — but partitioning makes it easier to observe.
  The columns of one row always come from the same SAP row. A shift that makes the
  column reads disagree fails the query rather than mixing rows (see `sap_read_table`).

For a genuinely large extract, running several *processes* against SAP still scales
better than any in-process approach, because SAP-side concurrency limits apply per
client program. Check with your Basis team first.

### SSH Tunnel + SAP Connection

Reaching an SAP system behind a jump host, with the separate `erpl_tunnel` extension. The RFC gateway
port is `33<sysnr>`, so the local end of the tunnel must be `33<sysnr>` as well (or set `GWSERV` in the
secret):

```sql
INSTALL erpl_tunnel FROM 'https://get.erpl.io';
LOAD erpl_tunnel;

-- 1. SSH secret and tunnel: local 3300 -> sap.internal:3300 (system number 00)
CREATE SECRET my_ssh (TYPE ssh_tunnel, ssh_host 'jump.example.com', ssh_user 'user', password 'pw');
PRAGMA tunnel_import(secret = 'my_ssh', remote_host = 'sap.internal', remote_port = 3300, local_port = 3300);

-- 2. SAP connection through the local end
CREATE SECRET my_sap (TYPE sap_rfc, ASHOST '127.0.0.1', SYSNR '00', CLIENT '100', USER 'sap', PASSWD 'pw');
SELECT * FROM sap_read_table('SFLIGHT');

-- 3. Cleanup
PRAGMA tunnel_close_all;
```

See the [erpl_tunnel README](https://github.com/DataZooDE/erpl-tunnel) for key authentication, reverse
tunnels and Tailscale/NetBird.

---


