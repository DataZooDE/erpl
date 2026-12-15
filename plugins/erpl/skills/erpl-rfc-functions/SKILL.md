---
name: erpl-rfc-functions
description: >
  Calling SAP RFC function modules and BAPIs from DuckDB with erpl_rfc: sap_rfc_invoke(function, {params}
  [, path, secret]) with scalar, structure (STRUCT) and table (LIST of STRUCT) arguments, unnesting one
  output table with path => '/TABLE', reading the BAPI RETURN messages, committing write BAPIs inside
  BEGIN ... COMMIT (the DuckDB transaction is the SAP LUW: BAPI_TRANSACTION_COMMIT / _ROLLBACK on one
  session), sending a call as a transactional unit executed exactly once (unit => 'trfc' | 'qrfc' | 'bgrfc',
  sap_rfc_invoke_units for one unit per row, sap_rfc_unit_confirm, sap_rfc_unit_state; e.g. IDocs to
  IDOC_INBOUND_ASYNCHRONOUS), and finding and describing function
  modules with sap_rfc_show_function, sap_rfc_show_groups and sap_rfc_describe_function (import, export,
  changing, tables parameters with their DuckDB types). Use when a user wants to call a BAPI or RFC function
  module (BAPI_*_GETLIST, BAPI_*_GETDETAIL, BAPI_*_CREATE/CHANGE, RFC_*, Z function modules), needs to
  write to SAP and commit, needs a call that must not run twice on retry (tRFC/qRFC/bgRFC, TID), needs to know a function's
  parameters, or gets a type or "parameter not found" error from sap_rfc_invoke.
user-invocable: false
---

# erpl — Calling Function Modules & BAPIs Cheat Sheet

`sap_rfc_invoke` calls one RFC-enabled function module and returns its exports as columns: scalars as
scalar columns, structures as STRUCT, tables as LIST of STRUCT. `path` turns one output table into rows.

## Critical gotchas

1. **The call happens when the query executes, once per execution.** `DESCRIBE`, `EXPLAIN` and `PREPARE`
   only read the function's metadata; every `EXECUTE` of a prepared statement calls the module again. A
   function with side effects still runs on every plain `SELECT`, so never use one in an exploratory query.
2. **A BAPI error is not an SQL error.** BAPIs report failure in their `RETURN` table (`TYPE` `E` or `A`)
   and the SQL statement still succeeds. Always read `RETURN`.
3. **Write BAPIs need a transaction.** Outside `BEGIN … COMMIT` each call is its own RFC session, so a
   later `sap_rfc_invoke('BAPI_TRANSACTION_COMMIT')` commits nothing from an earlier call. Inside a
   transaction all calls share one session and `COMMIT` commits them (see "Writing: the transaction is the
   SAP LUW" below).
4. **Parameter and field names are SAP's, in upper case** (`'AIRLINE'`, `'DATE_RANGE'`, `'SIGN'`). Look them
   up with `sap_rfc_describe_function`. Optional parameters can be omitted.
5. **Types follow the DDIC:** a `DATS` parameter takes a `DATE` (`DATE '2024-01-31'`), `NUMC` a string with
   leading zeros (`'0400'`), packed numbers a `DECIMAL`/number.
6. **`S_RFC` must allow the function group** of every module you call (`sap_rfc_authorizations()` lists
   erpl's own needs; user-called modules show as `<user-specified>`).

## `sap_rfc_invoke(function_name, {params} [, path, secret])`

```sql
-- Scalar import → scalar exports
SELECT * FROM sap_rfc_invoke('STFC_CONNECTION', {'REQUTEXT': 'Hello SAP'});

-- One output table as rows
SELECT * FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'LH'}, path => '/FLIGHT_LIST');

-- A table parameter (ranges) as a LIST of STRUCT
SELECT count(*) FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST',
    {'AIRLINE': 'LH',
     'DATE_RANGE': [{'SIGN': 'I', 'OPTION': 'BT', 'LOW': DATE '2017-01-01', 'HIGH': DATE '2017-12-31'}]},
    path => '/FLIGHT_LIST');

-- An export structure
SELECT * FROM sap_rfc_invoke('BAPI_FLIGHT_GETDETAIL',
    {'AIRLINEID': 'LH', 'CONNECTIONID': '0400', 'FLIGHTDATE': DATE '2017-02-06'},
    path => '/FLIGHT_DATA');
```

Without `path`, every export, changing and table parameter is a column; nested values come back as STRUCT
or LIST and can be unnested in SQL:

```sql
SELECT r.type, r.message
FROM (SELECT unnest("RETURN") AS r
      FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'XX'}));
```

### Checking the BAPI `RETURN`

```sql
-- Rows with TYPE 'E' (error) or 'A' (abort) mean the call failed
SELECT TYPE, ID, NUMBER, MESSAGE
FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'XX'}, path => '/RETURN')
WHERE TYPE IN ('E', 'A');
```

## Writing: the transaction is the SAP LUW

Between `BEGIN` and `COMMIT`/`ROLLBACK`, every erpl call to SAP (`sap_rfc_invoke`, `sap_read_table`, `sap_bics_*`,
`sap_odp_*`, `sap_ape_*`, …) runs on
one SAP session per secret. `COMMIT` calls `BAPI_TRANSACTION_COMMIT` with `WAIT = 'X'` on it and fails if SAP
reports an error; `ROLLBACK` — also after a failed statement — calls `BAPI_TRANSACTION_ROLLBACK`.

```sql
-- check:skip-live (writes to SAP)
BEGIN;
SELECT TYPE, MESSAGE FROM sap_rfc_invoke('BAPI_FLCUST_CHANGE', {
    'CUSTOMERNUMBER': '00004687',
    'CUSTOMER_DATA':   {'EMAIL': 'new@example.com'},
    'CUSTOMER_DATA_X': {'EMAIL': 'X'}
}, path => '/RETURN');
COMMIT;   -- BAPI_TRANSACTION_COMMIT (WAIT='X') on the same session; ROLLBACK discards it
```

- Read `RETURN` before `COMMIT`: a `TYPE` `E`/`A` row does not fail the statement and erpl does not roll back
  on its own — issue `ROLLBACK` yourself.
- Never call a write BAPI in autocommit mode (no `BEGIN`): it runs, reports success, and is discarded.
- `PREPARE` calls the BAPI immediately (gotcha 1) — inside the transaction only if `PREPARE` itself is inside
  `BEGIN`. Prepared erpl statements belong to the transaction they were prepared in; after `COMMIT`/`ROLLBACK`
  prepare them again.
- Keep transactions short: the BAPIs' SAP locks are held until `COMMIT`/`ROLLBACK`, and `sap_read_table` reads
  serially inside `BEGIN`.
- A `COMMIT` error saying the outcome is **unknown** means SAP may have committed: check SM13 or the object
  before running the write again.
- SAP commits first, then DuckDB — for a plain `COMMIT` and for a prepared one (a client's `commit()`) alike; a
  rejected SAP commit fails `COMMIT` and leaves only `ROLLBACK`. DuckDB writes and SAP writes are still not
  atomic — keep DuckDB writes that must match SAP in a later transaction. If DuckDB's own commit fails after SAP
  committed, the next erpl call says so.
- With several secrets, an error saying "N of M SAP sessions were already committed" means those stay committed:
  do not rerun the whole transaction.
- `sap_bics_*`, `sap_odp_*` and `sap_ape_*` calls share the transaction's session too, except the ODP extraction
  calls (open/fetch/close of `sap_odp_read_full` / `_delta`) and the APE read graphs (`sap_ape_read_full` /
  `_delta`), which keep their own connections — the APE engine commits as it goes and would otherwise commit
  your pending writes. ODP and APE commit their own extraction progress, so `ROLLBACK` does not undo it.

## Exactly once: transactional units (tRFC, qRFC, bgRFC)

`unit => 'trfc' | 'qrfc' | 'bgrfc'` runs the call as a unit SAP executes exactly once. It returns one row
`tid, unit_type, queue, status` instead of exports. SAP remembers the TID until it is confirmed, so a resend with
the same TID is a duplicate and does not run again.

```sql
-- check:skip-live (writes to SAP)
-- one unit per row; keep the TIDs; confirm only after they are persisted
CREATE TABLE sent AS
SELECT * FROM sap_rfc_invoke_units((SELECT job_id, payload AS TCPICDAT FROM jobs),
                                   'STFC_WRITE_TO_TCPIC', unit => 'bgrfc', confirm => false);
-- after a crash: resend with the persisted TIDs (a tid column); SAP does not run them twice
SELECT * FROM sap_rfc_invoke_units((SELECT j.job_id, j.payload AS TCPICDAT, s.tid FROM jobs j JOIN sent s USING (job_id)),
                                   'STFC_WRITE_TO_TCPIC', unit => 'bgrfc', confirm => false);
SELECT * FROM sap_rfc_unit_confirm((SELECT tid, unit_type, queue FROM sent));
```

- **Use `sap_rfc_invoke_units` for more than one call.** `sap_rfc_invoke`'s arguments must be constants
  (gotcha 1), so it cannot take payloads from a table; `sap_rfc_invoke_units` sends one unit per row. Columns
  named after parameters are arguments, `tid`/`queue` columns set the unit, other columns pass through.
- **A confirmed TID is forgotten**: a resend with it runs again. Resend only what you have not confirmed.
- **`no_commit_check => true` for function modules that commit themselves** (bgRFC only).
  `IDOC_INBOUND_ASYNCHRONOUS` does: without it the unit fails with `SYSTEM_ILLEGAL_STATEMENT`.
  For IDocs, the erpl_idoc extension builds the payload, sends it and reads the status back; its plugin's
  `erpl-idoc-send-and-monitor` covers that (`/plugin marketplace add DataZooDE/erpl-idoc` →
  `/plugin install erpl-idoc@erpl-idoc`).
- **Queued units need the SAP side configured.** qRFC runs when the queue is registered in SMQR; bgRFC with
  `queue` (type Q) needs an inbound destination owning the queue prefix in SBGRFCCONF. `trfc` and bgRFC
  without a queue (type T) run on submit and need nothing.
- `sap_rfc_unit_state` reports a bgRFC unit's state (`committed`, `confirmed`, `rolled_back`, ...).
- Not inside `BEGIN … COMMIT`: a unit commits on its own.

## Finding and describing function modules

```sql
SELECT FUNCNAME, GROUPNAME, STEXT FROM sap_rfc_show_function(FUNCNAME => 'BAPI_FLIGHT*');
SELECT * FROM sap_rfc_show_function(GROUPNAME => 'SAPBC_BAPI_SFLIGHT');
SELECT name, text FROM sap_rfc_show_groups(GROUPNAME => 'SAPBC*');

-- Signature: one row with import / export / changing / tables lists
SELECT name, text, function_group, remote_callable FROM sap_rfc_describe_function('BAPI_FLIGHT_GETLIST');

-- One row per import parameter, with the DuckDB type to pass
SELECT p.name, p.duckdb_type, p.optional, p.text
FROM (SELECT unnest(import) AS p FROM sap_rfc_describe_function('BAPI_FLIGHT_GETLIST'));
```

`sap_rfc_describe_function` returns `name`, `text`, `function_group`, `remote_callable` (`R` = callable via
RFC), the lists `import`, `export`, `changing`, `tables` (each element: `name`, `text`, `abap_type`,
`duckdb_type`, `direction`, `length`, `decimals`, `default_value`, `optional`) and `source`. Only remote-
enabled modules can be called.

## Decision table

| Need | Use |
|---|---|
| Rows of a table | `sap_read_table` (`erpl-rfc-tables`) — faster and pushes filters |
| A business object with its logic, texts, derived fields (`BAPI_*_GETDETAIL`) | `sap_rfc_invoke` |
| One output table as rows | `path => '/TABLE_NAME'` |
| Several output tables | call once without `path` and `unnest` each column, or call once per table |
| Find which BAPI exists | `sap_rfc_show_function(FUNCNAME => 'BAPI_<OBJECT>*')` |
| Function with side effects | Do not call it from exploratory SQL (gotcha 1) |
| Write BAPI that needs a commit | `BEGIN; SELECT … FROM sap_rfc_invoke('BAPI_…', …); COMMIT;` |
| A call that must run exactly once, even on retry (IDocs, queued postings) | `unit => 'bgrfc'` (or `'trfc'`), `sap_rfc_invoke_units` for many |

## Canonical pattern

```sql
-- 1. find and inspect
SELECT FUNCNAME, STEXT FROM sap_rfc_show_function(FUNCNAME => 'BAPI_FLIGHT*');
SELECT p.name, p.duckdb_type, p.optional
FROM (SELECT unnest(import) AS p FROM sap_rfc_describe_function('BAPI_FLIGHT_GETLIST'));
-- 2. call and keep the rows
CREATE OR REPLACE TABLE lh_flights AS
SELECT * FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'LH'}, path => '/FLIGHT_LIST');
-- 3. confirm SAP reported no error
SELECT TYPE, MESSAGE FROM sap_rfc_invoke('BAPI_FLIGHT_GETLIST', {'AIRLINE': 'LH'}, path => '/RETURN')
WHERE TYPE IN ('E', 'A');
```

See also: `erpl-rfc-tables` (raw tables), `erpl-choose-interface`, `erpl-setup` (authorizations).
