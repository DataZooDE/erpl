# Changelog

All notable changes to ERPL are documented here. Versions follow `vYYYY.MM.DD`
(the date the binary set was cut). Same-day re-cuts append `.N`.

Each bullet is tagged with the affected sub-extension(s):

- **[rfc]** — `erpl_rfc`, the SAP RFC scan path
- **[bics]** — `erpl_bics`, BW BICS queries (lives in a git submodule)
- **[odp]** — `erpl_odp`, ODP data replication (lives in a git submodule)
- **[ape]** — `erpl_ape`, ABAP Pipeline Engine extraction (lives in a git submodule)
- **[trampoline]** — `erpl`, the umbrella extension that bundles the SAP SDK
- **[all]** — cross-cutting work that touches every sub-extension

Binaries are self-distributed via [get.erpl.io](https://get.erpl.io) for the
matrix `{linux_amd64, linux_amd64_musl, osx_amd64, osx_arm64, windows_amd64} ×
{DuckDB v1.5.6, DuckDB v2.0.1}`. Install with:

```sql
INSTALL erpl FROM 'https://get.erpl.io';
LOAD erpl;
```

---

## [Unreleased]

### Added

- **[bics]** **`sap_bics_begin` takes `display` and `totals`.** `display => 'KEY'|'TEXT'|'BOTH'` and
  `totals => 'SHOW'|'HIDE'` apply to every characteristic on rows and columns, so one statement with
  `return => 'RESULT'` returns plain keys without result rows. Before, that took one `sap_bics_set_char_prop`
  per characteristic and property.
- **[bics]** **`units => 'SHOW'` on `sap_bics_result` and `sap_bics_begin`** adds a column `<name>__UNIT` with the currency
  or unit of each value, and `*` where BW added up different ones. Before, such a sum looked like any other.
- **[rfc]** **`WHOLE_ROWS` on `sap_read_table`.** `true` reads all columns of a row in one RFC call instead of each
  column in its own, `false` never does. Unset, erpl does it where the key repeats or SAP cannot sort by it.

### Changed

- **[rfc]** **`sap_read_table` has at most 4 RFC calls in flight by default.** It started one per projected column, so
  a wide table could take every dialog work process of the SAP system and hang it. `erpl_rfc_max_threads` is now 4
  (was 0, "erpl decides") and also limits the workers of a `partitions` scan, which before ran as many calls as
  there were partitions. `THREADS` or the setting raise or lower it; `0` removes the limit. Rows are the same;
  a wide or partitioned read may take longer.
- **[bics]** **A calculation erpl does not compute is an error.** BW leaves "Calculate Single Values As" and "Calculate
  Results As" of a BEx query to the client. Where erpl does not compute one (for example the normalisation to the
  unrestricted overall result, or any of them with a hierarchy on the rows), the column held the plain value under a name
  that promises another; with `totals => 'HIDE'` a share of a total was NULL. Both now stop the read and name the
  calculation. `SET erpl_bics_unapplied_calculations = 'ignore'` gives the former values.

### Fixed

- **[rfc]** **`sap_rfc_invoke` with a path to a table of plain lines no longer crashes.** For example
  `path => '/NEW_SOURCE'` of `RPY_FUNCTIONMODULE_READ_NEW`. It returns one column named after the parameter.
- **[trampoline]** **A second process that loads ERPL no longer crashes the first.** Every load wrote the
  bundled SAP libraries over the files on disk, which other processes had mapped; they died with SIGSEGV or
  SIGBUS, often only at exit. A file that is already right is now left alone, any other is replaced atomically.
- **[rfc]** **`sap_read_table` no longer mixes the rows of a table whose key repeats.** The columns are read in
  separate RFC calls and put together by key. Where the declared key does not identify a row (the active table of
  a BW DataStore object with non-cumulative key figures, some views), values of different rows ended up in one
  row, and a single column lost some rows and repeated others, all without an error. Such a read now goes on with
  whole rows. With `ROWSKIPS` or `PARTITIONS` it is an error.
- **[rfc]** **`sap_read_table` reads views that SAP cannot sort:** those without a key, and those whose fields are all
  key fields, which many of SAP's own are. Every read failed with `ORDER BY PRIMARY KEY`, even of one column. They are
  now read in a single call.
- **[rfc]** **`sap_read_table` reads several columns of a table with a text in its key** (`SSTRING`, `STRING`). SAP
  leaves such a field out of its fixed-width output, so the rows could not be matched and the read failed.
- **[rfc]** **Reads with a `STRING` column, or one of more than 512 characters with the key, are matched by key** like
  all others, where SAP Note 2246160 is applied. They were put together by position.
- **[rfc]** **`sap_read_table` reads `CHAR` columns of more than 512 characters.** They failed with
  `DATA_BUFFER_EXCEEDED`.
- **[rfc]** **An empty `STRING` is empty.** It came back as `~`, the separator erpl passes to `RFC_READ_TABLE`.
- **[bics]** **Values that start or end in a letter above ASCII reach BW whole.** With DuckDB 1.5, a filter or variable
  value `Malmö` was sent as `Malm`, and `città` as `citt`. DuckDB 2.0 was not affected.
- **[rfc]** **`sap_read_table` reads the smallest integers.** An `INT4` of -1,000,000,000 or below failed with a cast
  error, as did `INT2` from -10000 and `INT8` from 19 digits down: `RFC_READ_TABLE`'s fixed-width output has no room
  for all the digits and the sign. Scans with such a column now use the function's second output (SAP Note 2246160).
  Next to a `DECFLOAT` or `UTCLONG` column, or without the note, these values still fail, now with a message that
  says so.
- **[rfc]** **`sap_read_table` returns `FLTP` with all its digits.** `RFC_READ_TABLE`'s fixed-width output rounds it
  to nine, without an error. Such scans now use the second output. Next to a `DECFLOAT` or `UTCLONG` column, or
  without the note, nine digits are still what arrives.
- **[rfc]** **Integer and `FLTP` columns with a conversion exit return the stored number** next to a `STRING` or
  `RAW` column: 361 minutes came back as 601 (`SDURA`, `6:01`). The second output holds such a number as the exit
  shows it, so it is now read from the fixed-width output. With two or more columns, where the key cannot match
  the two outputs (the key has the exit, or a number or `RAW` field), the query fails and names the column. Such
  a query on a table whose key repeats fails with "several rows have the same key" rather than continue in whole
  rows, which would round `FLTP` columns.
- **[rfc]** **A `RAW` column of more than 127 bytes is an error.** It came back as NULL in every row:
  `RFC_READ_TABLE` returns no more than 255 characters of its hex.
- **[rfc]** **`FLTP` keys are in numeric order.** They were ordered as text, so `MAX_ROWS` or `ROWSKIPS` could
  return other rows than SAP's first or next ones, and a full read came back out of order.
- **[rfc]** **Negative integer and packed (`DEC`) numbers in a key are in numeric order.** `sap_read_table` put a batch into the order of the
  keys' text, so -1 came before -10: with `MAX_ROWS` or `ROWSKIPS` a table with negative keys could return other
  rows than SAP's first or next ones.
- **[rfc]** **`sap_read_table` reads `DATN` and `TIMN` columns**, as `DATE` and `TIME`. They failed with
  "Unsupported SAP data type".
- **[rfc]** **`sap_read_table` returns whole GUIDs.** `RFC_READ_TABLE`'s fixed-width output holds only half of a `RAW`
  value, so a `RAW(16)` column came back with 8 of its 16 bytes, and joins on it could match the wrong rows. Reads that
  involve a `RAW` column or key now use the function's second output (SAP Note 2246160), where rows are matched by the
  whole key. Without the note a `RAW` column is an error that names the note, no longer half a value.
- **[bics]** **A formula of a BW query that divides by zero is NULL.** It was `0.0`, which BW sends along with the
  mark that there is no value; BW's own front ends show `X`.
- **[bics]** **A prepared `sap_bics_result` keeps its settings when the session was opened again.** The cell budget and
  `erpl_bics_unapplied_conditions` went back to their defaults for that execution.

## v2026.12.17 — Consistent table reads, execute-time RFC calls, proto logon parity

Two correctness fixes for the RFC scan path. `sap_read_table` no longer risks combining columns of different SAP
rows when a table changes during a read, and `sap_rfc_invoke` calls its function module exactly once per
execution, never at bind. The proto backend gains message-server logon and saprouter, and erpl can be embedded
without the SAP SDK.

### Fixed

- **[rfc]** **`sap_rfc_invoke` calls the function module when the query executes, not when it binds** (#270).
  `PREPARE`, `DESCRIBE` and `EXPLAIN` no longer call SAP, and every `EXECUTE` of a prepared statement calls it
  exactly once and returns its own rows. Before, anything that bound without executing, or bound twice (a
  prepared statement's rebind, the DuckDB 2.0 CLI's agent mode), called the function module, so a writing
  function or a `unit :=` call could run twice. A wrong argument still fails at bind.
- **[rfc]** **`sap_read_table` never builds a row from different SAP rows** (#271). Each projected column is read
  in its own `RFC_READ_TABLE` call; the results were joined by position. If the table changed between those
  calls, a row could combine columns of different SAP rows, silently. Now every column call also reads the key
  fields, and the columns are joined by key. If they do not match, the query fails with "the table changed while
  it was being read … Run the query again". Keyless tables, `STRING`/`XSTRING` columns and the
  `/SAPDS/RFC_READ_TABLE*` readers are still joined by position.

### Proto backend

- **[rfc]** erpl-proto maps message-server logon (`mshost`, `msserv`, `sysid`, `group`) and `saprouter` (#268).
- **[rfc]** The `sap_rfc` secret accepts erpl-proto's own logon fields `erpl_mshost_override`,
  `erpl_connect_timeout` and `erpl_io_timeout` (#268). See *Secret fields used only by the proto backend* in
  `API_REFERENCE.md`.
- **[rfc]** With the proto backend, every address of a host name is tried in turn (#269).

### Build & CI

- **[all]** Two build modes for embedding erpl without the SAP SDK: `ERPL_RFC_PROTO_LINKED` links erpl-proto
  statically into the sub-extensions (#265); `ERPL_RFC_PROTO_ONLY` builds loadable sub-extensions with the
  erpl-proto shim next to them (#266).
- **[ape]** a4h provisioning schedules the ACP daemon job that APE extractions need (#264).
- **[all]** The Claude Code plugin points IDoc tasks to the erpl-idoc plugin (#267).
- **[trampoline]** Telemetry and the feedback banner report the release version; they reported `2026.11.09`
  since that release.

### Docs & examples

- **[all]** `examples/` holds runnable SQL examples (connect, read tables, call function modules, BICS, ODP,
  Python) instead of the stale notebooks; `make examples_live` runs them against SAP (#273).
- **[all]** README: the `ATTACH` example and the binary-selection section are correct again; stale anchors in
  `API_REFERENCE.md` fixed; `make check_skill_names` also checks every relative Markdown link and that the plugin
  version is the newest release here (#272).

## v2026.12.06 — Transactional RFC units: tRFC, qRFC and bgRFC from SQL

SAP executes a **transactional unit** exactly once, so a resend after a timeout or a crash is safe. A synchronous
`sap_rfc_invoke` cannot offer that. Sending IDocs into SAP is the typical use: `IDOC_INBOUND_ASYNCHRONOUS` in a
tRFC or bgRFC unit, one unit per IDoc. All three unit types work on both RFC backends, SAP's NW RFC SDK and erpl-proto.

### Added

- **[rfc]** **`sap_rfc_invoke(fn, args, unit := 'trfc' | 'qrfc' | 'bgrfc')`** (#259, #260) ships the call as a
  transactional unit and returns one row: `tid, unit_type, queue, status`. The other options:
  - `queue` names a qRFC inbound queue, or makes a bgRFC unit type Q;
  - `tid` resends under an ID the caller kept;
  - `confirm := false` leaves the unit submitted, so its ID still guards a resend;
  - `no_commit_check := true` lets a bgRFC module run `COMMIT WORK` itself. `IDOC_INBOUND_ASYNCHRONOUS` needs it.
- **[rfc]** **`sap_rfc_invoke_units(TABLE rel, fn, unit := …)`** sends one unit per input row. Each row's columns
  are the function's parameters; optional `tid` and `queue` columns resend a unit or choose its queue. This is the
  bulk form, because `sap_rfc_invoke` only takes constant arguments.
- **[rfc]** **`sap_rfc_unit_confirm`** confirms units sent with `confirm := false`. **`sap_rfc_unit_state`**
  reports the SAP-side state of bgRFC units.

Unit calls are refused inside `BEGIN … COMMIT`: a unit commits on its own and would not follow the DuckDB
transaction's `COMMIT` or `ROLLBACK`. See *Transactional units* in `API_REFERENCE.md` and the
`erpl-rfc-functions` skill.

### Proto backend

- **[rfc]** erpl-proto, with `SET erpl_rfc_backend = 'proto'`, now matches SAP's library on transactional units:
  - a tRFC call larger than one `ARFC_DEST_SHIP` data row (about 1,800 bytes, so most IDocs) is split across
    rows as SAP's library splits it, and the caller's session travels with it;
  - qRFC units carry their inbound queue;
  - bgRFC units carry tables.

  Every transactional-unit test passes on both backends. On a4h, the FLIGHTBOOKING IDoc integration test sends
  real bookings via tRFC and via bgRFC on each backend, and SAP posts them (IDoc status 53).
- **[rfc]** **SNC logon works with any server SNC name.** erpl-proto assumed a fixed handshake header length,
  so a server whose SNC name had another length failed with `record does not begin with SNCFRAME`.

### Build & CI

- **[rfc]** The invoke fuzz test asserts invariants rather than fixed values, and its hidden cases pass (#258).
- **[all]** The `ape`, `bics` and `odp` submodule pins are those of v2026.11.25 again. A master-only commit had
  rolled them back, which would have undone #244, #247, #248 and #249 in a release (#261, #262). Nothing in this
  release changes them relative to v2026.11.25.

## v2026.11.25 — Packed fields of every length, unsigned INT1, UTCLONG, and a leaner proto backend

A packed field of even length no longer fails `sap_read_table` (#255), and an audit of every DDIC type that #255
prompted fixed four more silent errors: INT1 255 read as -1, every UTCLONG read as NULL, DECFLOAT lost its
fraction, and a real midnight read as NULL. A boundary-value fixture now reads every DDIC type erpl maps at its
extremes, on both backends. Text cells are cheaper on both backends, and the proto backend
(`SET erpl_rfc_backend = 'proto'`; SAP's NW RFC SDK is still the default) now reads large tables with less peak
memory, fewer instructions and less CPU than SAP's library.

### Changes visible to callers

- **INT1 columns are `UTINYINT`** (were `TINYINT`). 255 used to fail `sap_read_table` and came back as **-1** from
  `sap_rfc_invoke`.
- **Even-length DEC/CURR/QUAN columns are declared one digit wider**, e.g. DEC(4,1) is `DECIMAL(4,1)`, not
  `DECIMAL(3,1)`.
- **DECFLOAT16/34 columns are `DOUBLE`** (were `DECIMAL(16|34, 0)`, which cut every fraction off). A double holds
  about 15–17 significant digits: a full 16-digit DECFLOAT16 such as `9999999999999999` reads as `1e+16`, and a
  DECFLOAT34 keeps about 17 digits.
- **An initial TIMS (`000000`) reads as `00:00:00`**, so `TM IS NULL` no longer matches midnight. A blank TIMS and
  an initial DATS still read as NULL.
- **UTCLONG values are read** instead of turning into NULL, and erpl writes the spelling SAP's library accepts.

### Fixed

- **[rfc]** **A packed field of even length no longer fails the whole read
  (#255).** `sap_read_table` sized a DEC/CURR/QUAN field one digit short for
  every even DDIC length -- DEC(4,1) became `DECIMAL(3,1)` -- so a value using
  all its digits (`100.0`, `999.9`) aborted the scan with *Could not convert
  string ... to DECIMAL(3,1)*. The byte count is now `LENG / 2 + 1`, the rule the
  invoke path already used. The reporter's diagnosis was exact. Columns of even
  length are declared one digit wider than before; ODP columns of even length
  too (ODP reports a character width there, so they only widen).
- **[rfc]** **INT1 is unsigned.** ABAP's INT1 holds 0..255 and was mapped to the
  signed `TINYINT`: 255 failed `sap_read_table` and came back as **-1** from
  `sap_rfc_invoke`, silently, and 128..255 could not be sent. It is now
  `UTINYINT` on every path.
- **[rfc]** **UTCLONG values are read instead of turning into NULL.** Only the
  compact `YYYYMMDDHHMMSS,fffffff` spelling parsed; what SAP's library sends
  (`YYYY-MM-DDTHH:MM:SS,fffffff`) and what `RFC_READ_TABLE` sends
  (`YYYY-MM-DD HH:MM:SS.fffffff`) became NULL without an error, so every UTCLONG
  read as NULL on both paths. All three parse now (sub-microsecond digits are
  truncated, never rounded), text that is none of them is an error, and erpl
  writes the form SAP's library accepts -- it refused the compact one.
- **[rfc][odp][ape] DECFLOAT16/34 columns are now `DOUBLE` (was `DECIMAL(16|34, 0)`).**
  A decimal float has no fixed scale, and the zero scale cut every fraction
  off -- `1.234567890123456` read as `1`, on `sap_read_table` and on
  `sap_rfc_invoke` alike. Callers that compared a DECFLOAT column to a DECIMAL
  literal, or relied on exact decimal arithmetic on it, see a type change.
- **[rfc] An initial TIMS (`000000`) reads as `00:00:00`, not NULL.** Midnight
  is a real time; `TM IS NULL` no longer matches it. A blank TIMS still reads as
  NULL, and an initial DATS stays NULL.
- **[rfc]** Packed, DECFLOAT and UTCLONG values read through `sap_rfc_invoke`
  converted the reader's whole buffer instead of the value's length, so the
  units after the terminator -- uninitialised memory -- were part of the text.
- **[rfc]** A boundary-value fixture covers every DDIC type erpl maps:
  `scripts/sap/provision.d/26-types-boundary.sh` creates `ZERPL_TYPES_BV`
  (packed fields at every length up to DEC(31,14), CURR/QUAN, INT1..INT8, FLTP,
  DECFLOAT, DATS, TIMS, RAW, NUMC, CHAR, ACCP, PREC, LANG, UTCLONG at their
  largest, most negative, initial and smallest values, plus non-BMP text) and
  `Z_ERPL_TYPES_BV`, and `sap_read_table_packed_even_length.test` reads it
  through `sap_read_table` and `sap_rfc_invoke` on both backends.

- **[rfc]** `sap_read_table` reads text cells faster on both backends. Every
  cell arrives as a blank-padded `CHAR(512)` field; the trailing blanks were
  converted to UTF-8 and then trimmed again one byte at a time. They are now
  dropped on the UTF-16 units first, so only the text is converted. Results are
  identical (a row hash over DD04T matches); DD04T takes 46% fewer instructions
  through SAP's library and 19% fewer through the proto shim.

### Faster (proto backend)

- **[rfc]** **A text cell as wide as erpl's buffer is copied without scanning it.** The shim searched each
  512-character `RFC_READ_TABLE` field for its last non-blank only to refuse text that does not fit; erpl's buffer
  always fits. DD04T: 31% fewer instructions (erpl-proto #106).
- **[rfc]** **Large replies are mapped by the shim itself, and decompression copies in bulk.** Freeing a large
  reply let glibc raise its mmap threshold, after which later replies fragmented DuckDB's heap; the shim now maps
  and unmaps each large reply directly, without changing the host's allocator settings (Linux glibc; musl, macOS
  and Windows keep the plain buffer). On a 297,000-row `sap_read_table('DD04T')` the proto backend now peaks at
  664–827 MB against SAP's library's 975–1160 MB, with 53 G instructions against 109 G and 10.3–11.4 s of CPU
  against 17.5–18.5 s (erpl-proto #107).
- **[rfc]** The shim renders text as SAP's library does: CHAR read through `RfcGetString` drops trailing blanks,
  UTCLONG uses SAP's spelling, and narrow field descriptors carry SAP's byte offsets (erpl-proto #109).

erpl-proto `35be92c` → `020adea`.

## v2026.11.23 — The DuckDB transaction is the SAP LUW, and a faster proto backend

`BEGIN … COMMIT` now spans one SAP session per secret and ends in `BAPI_TRANSACTION_COMMIT`, so write BAPIs can be
committed from SQL. An ODP read no longer risks putting values in the wrong column when another read runs in the
same process. And the proto backend (`SET erpl_rfc_backend = 'proto'`; SAP's NW RFC SDK is still the default) reads
large tables as fast as SAP's library: on a 297,000-row `sap_read_table('DD04T')` it now takes no more wall time and
less CPU.

### Added

- **[rfc] [bics] [odp] [ape]** The DuckDB transaction is the SAP LUW (#244). Between `BEGIN` and `COMMIT`/`ROLLBACK`, every
  erpl call to SAP (`sap_rfc_invoke`, `sap_read_table`, the describe/show functions, `PRAGMA sap_rfc_ping`,
  `ATTACH`ed tables) runs on one RFC session per secret. `COMMIT` calls `BAPI_TRANSACTION_COMMIT` with
  `WAIT = 'X'` on it and fails with SAP's message if `RETURN` reports `E`/`A`; `ROLLBACK` — also after a failed
  statement, or when the connection closes with the transaction open — calls `BAPI_TRANSACTION_ROLLBACK`. Write
  BAPIs that post through the update task can now be committed from SQL. Autocommit statements are unchanged
  (a connection per call, no commit). Inside a transaction `sap_read_table` reads serially on that session.
  SAP commits before DuckDB does; a rejected SAP commit aborts the DuckDB transaction, but a DuckDB commit that
  fails after SAP committed cannot undo the SAP changes, so DuckDB writes and SAP writes are not atomic together.
  A commit whose call fails reports its outcome as unknown (check SM13 before retrying); a session lost to a
  communication failure or short dump fails the rest of the transaction; a statement prepared in a transaction
  and executed after it fails cleanly ("prepare the statement again"); a prepared `COMMIT` (a client's
  `commit()`) commits SAP first as well. A partial commit across several secrets names the sessions that stay
  committed; a DuckDB commit that fails after SAP committed is reported on the next erpl call.
  **[bics] [odp] [ape]** take part as well: every `sap_bics_*`, `sap_odp_*` and `sap_ape_*` function and pragma
  runs on the transaction's session, except the ODP extraction calls (`RODPS_REPL_ODP_OPEN`/`_FETCH`/`_CLOSE`),
  which stay on their own, parallel connections, and the APE read graphs of `sap_ape_read_full`/`_delta`, which
  stay on their own because the engine's commits would otherwise commit the transaction's pending writes
  (measured on A4H); ODP and APE still commit their own extraction progress on the SAP side.

### Fixed

- **[odp]** ODP reads in one process no longer share a tag dictionary (#249). A BXML document numbers its own
  tags, and the parser kept the id-to-name map process-wide, so a second read -- a parallel scan thread, or the
  next `sap_odp_read_*`, even with `threads = 1` -- could redefine an id, and the first read's later values went
  to the wrong column or to none, with no error. It was also a data race on that map across scan threads. Each
  document now has its own dictionary, carried across fetch chunks with the rest of the parser state.
- **[odp]** A full ODP read under load no longer fails intermittently with the XML parse error `Next char ffff`
  (#247): the inflate stream of a package could end early. **[ape]** `sap_ape_read_full`'s test no longer depends
  on the exact row count of the source (#248).

### Faster (proto backend)

- **[rfc]** **Parallel table reads no longer queue on one lock.** DuckDB reads a result with several threads, and
  every cell read took the same exclusive lock in the shim: 8 million acquisitions on a 297,000-row read, 2.6
  million of them waiting. Cell reads now share it. DD04T through erpl: 10.4 s → 8.1–8.4 s against SAP's library's
  7.7–8.0 s, system time 18.5 s → 4.2–4.7 s.
- **[rfc]** **Text cells are converted without allocating.** Each cell's conversion to UTF-8 grew its output one
  character at a time (2.8 million reallocations on that read, against 7 thousand in SAP's library); ASCII text is
  now copied in one pass. The same read then takes 6.4 s against SAP's library's 7.0 s, and 12.7 s of user CPU
  against 13.1 s.
- **[rfc]** Background RFC units (bgRFC) are accepted by the server and their states are read correctly; this
  does not change any erpl SQL function.

erpl-proto `6548f70` → `35be92c`.

---

## v2026.11.22 — DuckDB 2.0.1, and a sturdier proto backend

erpl is now built and published for **DuckDB v2.0.1** as well as v1.5.6: `INSTALL erpl FROM 'https://get.erpl.io'`
works on either, with the same binaries matrix. The proto backend, erpl's own RFC implementation selected with
`SET erpl_rfc_backend = 'proto'` (the default is still SAP's NW RFC SDK), picks up two months of fixes, every one
measured against SAP's library. The two below change what a running query sees.

### Added

- **[all]** DuckDB v2.0.1 binaries on get.erpl.io (`linux_amd64`, `linux_amd64_musl`, `osx_amd64`, `osx_arm64`,
  `windows_amd64`), next to v1.5.6. They replace the v2.0.0 build, which was compiled and tested in CI but never
  published.

### Fixed (proto backend)

- **[rfc]** **A call longer than 60 seconds no longer fails.** It came back as a communication error and the
  connection was dropped, while SAP's library completes it. Logon stays bounded at 60 s, as SAP's is.
- **[rfc]** **An application server with an instance number other than 00 is reached.** The handshake announced
  instance 00 whatever was configured, so the gateway refused the partner, or on a host that also runs an
  instance 00, logged on to the wrong system.
- **[rfc]** The connection lives exactly as long as with SAP's library. A `MESSAGE`-raised failure ends it at
  once, a declared exception leaves it usable, and a short dump is found on the next call. Short dumps are reported
  as runtime failures again, not as messages: kernel 816 changed the placeholder the server sends.
- **[rfc]** A signal arriving during a socket read no longer costs the connection.
- **[rfc]** NUMC values are right-aligned and zero-padded, and non-digits are refused. Unset parameters read
  as their initial values. Metadata is cached per system, not per connection.
- **[rfc]** `DESTINATION 'BACK'` callbacks: imports, exports, structures and tables travel both ways.

erpl-proto `908b4c0` → `6548f70`. Through the proto backend on a4h: DuckDB v1.5.6 rfc 34/34, bics 182/182;
DuckDB v2.0.1 rfc 34/34, bics 182/182, odp 26/26. `make check_skills`: 52 PASS, 0 FAIL on both lines.

### Fixed (build)

- **[all]** A DuckDB 2.0 build is stamped with its release version. 2.0's CMake no longer reads it from git,
  so without `OVERRIDE_GIT_DESCRIBE` the binary carried the commit hash and a stock DuckDB v2.0.1 refused to
  install it. Caught by the smoke test before anything was published.

---

## v2026.11.15 — A Claude Code plugin, and two silent-result fixes

erpl now ships a Claude Code plugin, so an assistant working with you on SAP data knows the SQL surface task by
task, from setup to operation. Checking the plugin's SQL against a live system turned up two bugs that returned
wrong or no results without an error; both are fixed.

### Added

- **[all]** A Claude Code plugin in `plugins/erpl/` (install: `/plugin marketplace add DataZooDE/erpl` →
  `/plugin install erpl@erpl`). Twelve skills cover setup, choosing an interface, RFC tables and function
  modules, ODP, APE, BICS queries and metadata, pipelines, deployment, operation and performance. Seven commands
  check a connection, diagnose a failure, write the Basis handout, and find, run, navigate and clean up BW
  queries. `make check_skill_names` (run by the Linux and macOS smoke tests in CI) checks every name the plugin and the reference
  docs use against the build; `make check_skills` runs the plugin's SQL against the trial system.

### Fixed

- **[docs]** API_REFERENCE.md: `sap_bics_show_hierarchies` columns, the read-table function scope
  (`sap_bics_begin`, not the removed `sap_bics_query`), the SSH tunnel example (`tunnel_import`, matching
  gateway port), `sap_odp_drop` semantics. README: telemetry section matches TELEMETRY.md. DEVELOPMENT.md
  rewritten for the current build.
- **[rfc]** `sap_describe_fields('T', LANGUAGE => 'D')` returns the field texts in the requested language.
  The parameter was documented and read, but never declared, so DuckDB rejected the call with
  `Invalid named parameter "LANGUAGE"`.
- **[odp]** A SQL projection no longer changes which records `sap_odp_read_full` and `sap_odp_read_delta`
  return. ODP aggregates key figures over the fields a request names, and erpl used to send DuckDB's
  projection along: on a BW provider `SELECT CALYEAR …` returned one row per year, `count(*)` counted the
  distinct values of one column, and selecting only `ODQ_*` columns returned no rows. erpl now always
  requests the bound fields (the `columns` argument, or every field) and projects locally. `columns` keeps
  its meaning: it asks SAP for fewer fields, and SAP aggregates over them.

---

## v2026.11.09 — BICS hardening: eight rounds of generated-SQL testing

About fifty BICS fixes, found by exploratory test rounds that drive erpl_bics the way a SQL generator does:
`sap_bics_describe` feeds `sap_bics_begin`, mutations and `sap_bics_result`, compared with BW's own runtime
(RRW3) on SAP_BW 816. The common causes are fixed once each: names resolve through one resolver, values erpl sends
are checked against what BW holds, values erpl writes are BW's own constants, and the session store is one per
instance and safe under concurrency. BEx conditions and local calculations are applied as BW's runtime applies
them. Hierarchy-node variables (#227) and value sorting on a hierarchy (#223) are documented BW-side limitations.

### Fixed

- **[bics]** Cross-tab results with two or more characteristics on the column axis put every value under its own
  column again; previously values shifted into the wrong columns. ([#183](https://github.com/DataZooDE/erpl/issues/183))
- **[bics]** `sap_bics_hierarchy` returns BW's node texts, dates and paths, and `version` means the hierarchy
  version; leaf texts of compounded characteristics (e.g. region `US NY`) are found. ([#184](https://github.com/DataZooDE/erpl/issues/184))
- **[bics]** BW's own messages reach the user in errors, including when a session opens with unfilled variables or
  BW rejects a variable value. ([#185](https://github.com/DataZooDE/erpl/issues/185))
- **[bics]** A result read that BW aborts raises an error instead of returning an empty result. ([#186](https://github.com/DataZooDE/erpl/issues/186))
- **[bics]** Several values for a single-value or parameter variable, and unknown variable names, are rejected
  instead of silently using the first value or being ignored. ([#187](https://github.com/DataZooDE/erpl/issues/187))
- **[bics]** `sap_bics_rows(..., op => 'SET')` keeps a key-figure structure on the row axis unless it is named,
  as `sap_bics_columns` does; every cell was NULL. ([#188](https://github.com/DataZooDE/erpl/issues/188))
- **[bics]** A query's display hierarchy survives `sap_bics_result` and state restores; `begin(return => 'RESULT')`
  handles negative node ids. ([#189](https://github.com/DataZooDE/erpl/issues/189))
- **[bics]** Non-English logons can open sessions, and quotes, backslashes and non-ASCII text in states round-trip
  byte-exact. ([#190](https://github.com/DataZooDE/erpl/issues/190))
- **[bics]** Release drift: filters keep BW's own selection-entry line type, state fields BW does not send are
  tolerated, and optional RFC parameters are only sent where the function has them. ([#191](https://github.com/DataZooDE/erpl/issues/191))
- **[bics]** `op`/`return` values and characteristic/query names are case-insensitive; wrong values list the valid
  ones; an unknown query name says so. ([#192](https://github.com/DataZooDE/erpl/issues/192))
- **[bics]** Mutations reject characteristics on no axis that BW cannot navigate, and explain sessions opened
  without characteristics (unfilled variables). ([#193](https://github.com/DataZooDE/erpl/issues/193))
- **[bics]** `DESCRIBE`, `EXPLAIN` and `PREPARE` of a mutation no longer apply it; `EXECUTE` does. ([#194](https://github.com/DataZooDE/erpl/issues/194))
- **[bics]** The cell-budget error names `erpl_bics_max_data_cells` when that is the limit. ([#195](https://github.com/DataZooDE/erpl/issues/195))
- **[bics]** BEx local calculations ("Calculate single values as", "Calculate results as") are computed: rank,
  olympic rank, min, max, counters, moving averages, normalisation to the group / overall result and hide on single
  values; sum, min, max, counts, averages, standard deviation, variance, first, last and hide on results, matching
  BW's runtime. The rest keep the plain values and the trace names them. ([#196](https://github.com/DataZooDE/erpl/issues/196))
- **[bics]** `sap_bics_describe(id => ...)` lists the session's variables; prepared metadata functions read the
  session as it is at each execution; `sap_bics_structure_members('<cube>')` lists the key-figure structure;
  `sap_bics_variables(id => ...)` needs no positional argument; out-of-range calendar periods in filters are refused.
  ([#231](https://github.com/DataZooDE/erpl/issues/231))
- **[rfc]** A NULL structure or table argument is sent as initial; BICS filters failed on SAP_BW 816 (the new
  `REPL_FILTER` table). ([#198](https://github.com/DataZooDE/erpl/issues/198))
- **[bics]** Structure, structure-member and display-attribute names resolve like characteristic names: exact
  first, then trimmed and case-insensitive. ([#199](https://github.com/DataZooDE/erpl/issues/199))
- **[bics]** Member labels follow BW's PRESENTATION type: short, medium and long texts are shown as text instead
  of the key, and BOTH is key + text. KEY stays the internal key. ([#200](https://github.com/DataZooDE/erpl/issues/200))
- **[bics]** A query that exists only as delivered BI Content says so instead of "giving up!";
  `sap_bics_describe('<query>')` resolves query names like `sap_bics_begin`. ([#201](https://github.com/DataZooDE/erpl/issues/201))
- **[bics]** Variables: ISO dates are sent as `YYYYMMDD`, a value BW rejects fails `sap_bics_begin` with BW's
  message, and conversion errors name the variables and values. ([#202](https://github.com/DataZooDE/erpl/issues/202))
- **[bics]** The catalog and lineage functions read only fields that exist on the connected release and report
  a missing one instead of returning empty or invented data; `sap_bics_query_lineage` no longer fabricates
  lineage. String fields are read through `ET_DATA`. ([#203](https://github.com/DataZooDE/erpl/issues/203))
- **[bics]** `sap_bics_describe` and `sap_bics_describe_infoobject` take `secret`; a NULL state id points at the
  failed `sap_bics_begin`; sessions with unfilled variables describe the query; filtering a non-navigable
  characteristic says so; `sap_bics_result_stats` reports the installed BW release. ([#204](https://github.com/DataZooDE/erpl/issues/204))
- **[bics]** With every structure on the row axis, `sap_bics_result` returns the values in a `VALUE` column;
  every data cell was dropped. ([#206](https://github.com/DataZooDE/erpl/issues/206))
- **[bics]** The active conditions of a BEx query (Top N, Bottom N, thresholds) are applied, as BW's own runtime
  does; they were silently ignored. ([#207](https://github.com/DataZooDE/erpl/issues/207))
- **[bics]** Variables: `variables` and `hierarchy_variables` can be combined (the hierarchy fields were cut off),
  `HIERARCHY_DUE_DATE` takes ISO, `YYYYMMDD` or empty, a `HIGH` with an operator other than `BT`/`NB` and an
  unknown `OP` are rejected, names are case-insensitive, and a failed open names the values sent. ([#208](https://github.com/DataZooDE/erpl/issues/208))
- **[bics]** Hierarchy nodes on rows follow their characteristic's display (texts in TEXT/BOTH);
  `sap_bics_hierarchy` shows text nodes in the logon language only, as BW does. ([#209](https://github.com/DataZooDE/erpl/issues/209))
- **[bics]** Catalog texts are in the logon language (English fallback); `sap_bics_meta_queries` lists only active
  queries; a release without the data cells' `HIDDEN` flag no longer fails describe. ([#210](https://github.com/DataZooDE/erpl/issues/210))
- **[bics]** `sap_bics_filter` on a structure resolves member values like other names and rejects a value that is
  no member instead of returning an empty result. ([#211](https://github.com/DataZooDE/erpl/issues/211))
- **[bics]** Prepared statements return their rows on every `EXECUTE`, and `DESCRIBE`/`EXPLAIN`/`PREPARE` of
  `sap_bics_begin` no longer replace a live session; begin and mutations store the session when the statement
  executes. ([#212](https://github.com/DataZooDE/erpl/issues/212))
- **[bics]** The session store lives in one fixed database (the main one, or `erpl_bics_state_database`), works with
  read-only databases (in-memory fallback), uses 64-bit ids, survives concurrent saves and no longer re-parses a
  cached state on every call. ([#213](https://github.com/DataZooDE/erpl/issues/213))
- **[bics]** Prepared `sap_bics_result` and `sap_bics_result_stats` read the session as it is at each `EXECUTE`;
  `sap_bics_query_lineage` returns its rows every time; a prepared `sap_bics_begin` without `id` starts a new
  session per execution. ([#214](https://github.com/DataZooDE/erpl/issues/214))
- **[bics]** Conditions keep the totals when a condition characteristic leaves the axes, Top/Bottom N rows come
  back ranked, and a condition that cannot be sent is an error (`erpl_bics_unapplied_conditions`). ([#215](https://github.com/DataZooDE/erpl/issues/215))
- **[bics]** `variant =>` survives session restores, and an unknown variant is an error. ([#216](https://github.com/DataZooDE/erpl/issues/216))
- **[bics]** Display attribute columns follow the characteristic's `DISPLAY`. ([#217](https://github.com/DataZooDE/erpl/issues/217))
- **[rfc]** A NULL struct member is left initial without looking the field up, so a release without the field no
  longer fails the call. ([#218](https://github.com/DataZooDE/erpl/issues/218))
- **[bics]** The cell-budget advice uses the configured cost model, and a smaller budget never lets more through.
  ([#219](https://github.com/DataZooDE/erpl/issues/219))
- **[bics]** Catalog errors keep their type and plain message; variable values are trimmed and rejections list
  the values sent. ([#220](https://github.com/DataZooDE/erpl/issues/220))
- **[bics]** The session store is located on every call: a re-attached or renamed store file, or a dropped
  schema, no longer serves another file's sessions or fails every call; concurrent mutations of one session all
  apply; read-only instances get their in-memory store; `saved_at` is UTC. ([#221](https://github.com/DataZooDE/erpl/issues/221))
- **[bics]** A rejected hierarchy-variable value fails `sap_bics_begin`; axis mutations take a structure's
  designer name; a mixed Top/Bottom N condition keeps the order; the `VALUE` column of an empty long layout;
  DISPLAY/SORT without the picker fields; a query whose conditions cannot be read (no view definition) fails
  like one whose conditions cannot be translated. ([#222](https://github.com/DataZooDE/erpl/issues/222))
- **[bics]** `erpl_bics_state_database` applies to every connection of the instance; concurrent
  `sap_bics_end`/`sap_bics_gc` and a mutation racing them no longer fail; the not-found error names the store.
  ([#225](https://github.com/DataZooDE/erpl/issues/225))
- **[bics]** A combination condition across both axes is not sent (BW drops the totals); `REMOVE` is scoped to
  its axis and refuses non-navigable characteristics; catalog functions match object names ignoring case and
  blanks; variable values BW silently replaced (`#`, a node without its hierarchy), invalid dates and an empty
  value where none is allowed fail `sap_bics_begin`; without a `HIDDEN` field visibility is `NULL`; nested RFC
  fields a release lacks are dropped instead of failing the call. ([#226](https://github.com/DataZooDE/erpl/issues/226))
- **[bics]** `sap_bics_filter` REMOVE excludes values instead of deleting ranges, and never empties a structure;
  `TOTALS` writes BW's own visibility values, so HIDE hides subtotals and the overall result; filter values are
  converted to BW's internal format; property and attribute mutations refuse non-navigable characteristics;
  a nested field a release lacks is dropped only when it carries nothing. ([#228](https://github.com/DataZooDE/erpl/issues/228))
- **[bics]** Formula variables take plain numbers; rejections in BW's external spelling and values BW changed fail
  `sap_bics_begin`; the store survives concurrent first use, end and re-begin; every `erpl_bics_*` setting is
  instance-wide; blank state ids are refused. ([#229](https://github.com/DataZooDE/erpl/issues/229))
- **[bics]** ADD undoes REMOVE; a prepared result follows a re-begin with other variables; external periods in
  filters are converted by BW; SORT ASC/DESC works on characteristics sorted by selection state; a not-assigned
  member's key is empty, not `'NULL'`; descriptive metadata a release lacks reads as empty.
  ([#230](https://github.com/DataZooDE/erpl/issues/230))

### Added

- **[bics]** `sap_bics_sessions()` and `sap_bics_gc(keep_versions, older_than)` list and clean up stored sessions;
  settings `erpl_bics_state_database` and `erpl_bics_unapplied_conditions`. ([#213](https://github.com/DataZooDE/erpl/issues/213), [#215](https://github.com/DataZooDE/erpl/issues/215))
- **[bics]** `sap_bics_end(state_id)` releases a session's stored state versions; `sap_bics_begin` on an existing
  id starts a new session. ([#205](https://github.com/DataZooDE/erpl/issues/205))

### Removed

- **[bics]** `sap_bics_show(fetch_levels => ...)`, which never did anything. (#203)

---

## v2026.11.05 — Display attributes in BICS results

### Added

- **[bics]** Display attributes of a characteristic come back from `sap_bics_result` as their own `VARCHAR`
  columns named `<char>__<attr>`, e.g. `0D_NW_PROD__0D_NW_PRDGP`, placed after the `_HIER_LEVEL` columns.
  Attributes the query definition activates appear without any extra call, as in RSRT; previously they were
  listed by `sap_bics_describe` but never returned. ([#179](https://github.com/DataZooDE/erpl/issues/179))
- **[bics]** `sap_bics_attributes(state, char, attr, ..., op => 'ADD'|'SET'|'REMOVE')` switches display
  attributes on or off in a session, for cubes and queries alike. (#179)

### Fixed

- **[bics]** With a display attribute active, the characteristic's own column no longer picks up attribute
  values: in `DISPLAY = 'TEXT'` it showed the last attribute value instead of the member text, and in
  `'BOTH'` every attribute value was appended to key and text. (#179)

---

## v2026.10.28 — BEx variables on BW 7.50

### Fixed

- **[bics]** `sap_bics_describe(cube, query)` and `sap_bics_variables` work on classic BW 7.x again for queries
  with variables. BW 7.50's BICS does not report `IS_EXIT_VARIABLE`, and the variable mapping added in
  v2026.10.01 failed the whole call with `Field 'IS_EXIT_VARIABLE' not found in struct`. A variable field the
  connected release does not have now reads as NULL; only the name is required.
  ([#176](https://github.com/DataZooDE/erpl/issues/176))

### Changed

- **[all]** DuckDB 1.4.x LTS is no longer supported. Binaries on get.erpl.io are built for DuckDB v1.5.6;
  2.0 binaries are built and smoke-tested in CI. (#175)

---

## v2026.10.21 — DuckDB 2.0

ERPL now builds on **DuckDB 2.0.0** as well as v1.5.6 and v1.4.5 LTS, from one source tree. API differences
between the lines go through the header-only [duckdb-compat](https://github.com/DataZooDE/duckdb-compat) helpers.
Verified against a live SAP system (ABAP trial) on all three lines: rfc, odp, bics and ape suites.

### Changed

- **[all]** Builds on DuckDB 2.0.0. The self-distributed set on get.erpl.io stays v1.5.6 and v1.4.5; 2.0
  binaries are built and smoke-tested in CI.
- **[rfc]** On DuckDB 2.0, pushed-down predicates arrive as expression filters. They are now translated into
  `RFC_READ_TABLE` options; predicates SAP cannot express are evaluated locally. Before this, a 2.0 build would
  have returned unfiltered rows.
- **[rfc]** Unknown required filter kinds are rejected when the scan starts instead of being ignored; optional
  filter hints (for example join Bloom filters) never drop rows.
- **[rfc]** `ATTACH` on DuckDB 1.4.5: the lazy SAP catalog is re-read correctly after `information_schema`
  scans; `AT (VERSION => …)` on an attached SAP catalog is rejected.
- **[bics]** `duckdb_functions()` reports the correct parameter names for every overload of
  `sap_bics_describe` on DuckDB 2.0.

### Internal

- **[all]** The C++ test targets (`make cpp_tests_*`) run again; three of the four never executed their tests.
- **[all]** Versioned binaries on get.erpl.io are now published from release tags only (pull requests publish
  nothing; `master` updates `latest`).

### Known limitations

- **[trampoline]** The `linux_amd64_musl` binaries cannot load the SAP NetWeaver RFC SDK, which is glibc-only;
  the musl smoke test skips on every DuckDB line. This predates this release.

---

## v2026.10.09 — structure members, flat and addressable

The follow-ups to the hidden-members work of v2026.10.08, verified against a live BW system on the SAP
NetWeaver SDK and the erpl-proto backend.

### Added

- **[bics]** `sap_bics_structure_members(query | cube, query | id => state)`: one row per structure member of a
  BEx query (`structure`, `structure_technical_name`, `structure_text`, `structure_kind`, `element_uid`, `text`,
  `technical_name`, `position`, `visibility`, `in_selection`), the flat form of the `structures` lists in
  `sap_bics_describe` (#164).
- **[bics]** Structure members in `sap_bics_describe` and in the DESCRIBE return of the session functions carry
  `in_selection`: whether an include/equal entry of the structure's current selection selects the member, so the
  effect of `sap_bics_hidden_members` and `sap_bics_filter` is visible without a result fetch. `true` for every
  member of a selection without entries (BW shows all then); a selection holding only exclusions or ranges
  selects nothing; `NULL` in the design-time `(cube, query)` form (#163).

### Fixed

- **[bics]** A structure given by the technical name the query designer assigned to it is accepted by
  `sap_bics_hidden_members` and `sap_bics_filter` alike; BW reports that name as the structure's alternative name
  while its selection state keeps the element uid. Covered by the `ZERPL_Q154_KF` fixture (#165).

## v2026.10.08 — hidden structure members, and hierarchy variables labelled right

Two BICS fixes reported by users of BEx queries, both verified against a live BW system on the SAP NetWeaver
SDK and the erpl-proto backend.

### Added

- **[bics]** `sap_bics_hidden_members(state_id, structure, 'SHOW' | 'HIDE')` shows, or hides again, the
  structure members a BEx query hides with "Hide (can be shown)", as Analysis for Office's "Show hidden
  members" does. BW hides such a member by leaving it out of the structure's initial selection; the function
  touches only those members, so a filter on the visible ones survives, and `HIDE` never leaves the selection
  empty (BW would show everything). `sap_bics_filter(state, structure, '<element_uid>')` shows one member at a
  time. Members defined as "Hide" are never reported by BW and stay hidden (#159).
- **[bics]** `sap_bics_describe` reports each structure member's `element_uid` (the handle for the above) and
  its design-time `visibility` (`VISIBLE` / `HIDDEN`), from the query's meta data cells (#159).
- **[bics]** A query state BW rejects (`BICS_PROV_SET_STATE` message type E or A, for example while a mandatory
  variable is unfilled) is reported with the state id, BW's messages and a way out, instead of silently
  producing the previous result. A mutation BW rejects is not persisted; a mutation BW accepted is, even when
  the fetch that follows fails (#159).
- **[build]** `make cpp_tests_<extension>` builds and runs a sub-extension's Catch2 binary; they are not part of
  `test/unittest` and had no documented command.

### Fixed

- **[bics]** `sap_bics_describe` and `sap_bics_variables` reported hierarchy-node variables as `HIERARCHY` and
  hierarchy variables as `HIERARCHY_NODE`: the two labels were swapped (BW domain `RSZVARTYP`: 2 = hierarchy
  nodes, 5 = hierarchy). They also returned an empty `reference_char` for node variables, which BICS does not
  fill; it is now completed from `RSZGLOBV-IOBJNM`, read in batches that fit the `RFC_READ_TABLE` option row
  (#160).
- **[bics]** A filter `ADD` next to a range or exclusion entry on the same value is no longer swallowed (#166).

## v2026.10.02 — DuckDB v1.5.6

The "latest" binary leg moves from DuckDB v1.5.5 to **v1.5.6**, the bugfix release of 2026-09-28. The
LTS leg stays on **v1.4.5**; upstream has no newer 1.4 release. No ERPL source changes were needed.

### Changed

- **[all]** Binaries for DuckDB **v1.5.6** replace the v1.5.5 set on get.erpl.io. The download path is
  keyed by DuckDB version, so a DuckDB v1.5.5 install can no longer fetch this release or any later
  one. Upgrade DuckDB to v1.5.6, or stay on v2026.10.01, which was the last release built for v1.5.5.
- **[all]** Verified on v1.5.6 before release: the four C++ suites, and the SAP-backed SQL suites of
  `erpl_rfc`, `erpl_odp`, `erpl_ape` and `erpl_bics` on both RFC backends, the SAP NetWeaver SDK and
  erpl-proto. The five platforms of both DuckDB versions build in CI.

## v2026.10.01 — query sessions that behave like cube sessions

A BEx query that has variables used to open into a session BW had already given up on:
`BICS_PROV_GET_INITIAL_STATE` answers with an abort and every table empty until the variable
container is submitted, and ERPL never submitted it. Everything that works from the session
state failed on such a query, though the same call worked on its cube. Reported in #154.

### Fixed

- **[bics]** **`sap_bics_rows`, `sap_bics_columns` and `sap_bics_filter` work on a query that has
  variables.** They failed with `Characteristic with name 'X' not found` although
  `sap_bics_describe` listed the characteristic. The variable container is now submitted when the
  session opens, so the state carries the query's characteristics, key figures and axes. This
  applies to any query with a variable container, including ones whose variables are all exit
  variables. Opening a query without its mandatory values still succeeds, and `sap_bics_result`
  still names the missing variable.
- **[bics]** **Structures can be moved between axes** on those queries, for the same reason.
- **[bics]** **Row labels of a key figure structure are its member texts, not `dyn_kf_N`.** Member
  ids repeat across structures, so a query with a key figure structure on rows and a
  characteristic structure on columns could label a row with a member of the other structure
  (`Selection 2` instead of `Billed Quantity`). A member is now looked up inside its own structure.
- **[bics]** **`sap_bics_describe(cube, query).variables` returns the query's variables.** It was a
  VARCHAR that was always NULL. It is now a `LIST<STRUCT>` with the fields of `sap_bics_variables`,
  and an empty list for a query without variables.
- **[bics]** Sessions persisted by an earlier build for such a query are rebuilt on restore instead
  of carrying their empty state forward.

### Changed

- **[bics]** **Row labels of queries with variables follow the display setting of the query**, as
  they already did for cubes. `0D_FC_AE_CONDITION_Q0015` returned the keys `FC001, FC010` and now
  returns the texts `Anchor Inn, Pen`. Anything that filters or joins on those keys needs
  `sap_bics_set_char_prop(id, '<char>', 'DISPLAY', 'KEY')`, which now works on a query state.

### Added

- **[bics]** **`sap_bics_result_stats(state_id)`**: executes the result and returns one row of
  counts and labels, never a cell value or member text: BW's state and messages, the shape it
  returned, where every data cell went, and the environment (SAP release, BICS version, RFC
  user, backend, DuckDB version). It is what a bug report should carry; the new
  `TROUBLESHOOTING.md` and the issue template ask for it.
- **[bics]** **A failed OLAP read is reported, not returned as NULLs.** `BICS_PROV_GET_RESULT_SET`
  has no message table: when the read fails, BW only sets a severity and parks the messages on
  the server, and the result came back with every measure NULL. The messages are now fetched
  (`RSBOLAP_BICS_GET_MESSAGES`); an error with no data cells raises with BW's text, an error
  alongside cells is a warning in the trace.
- **[bics]** Data cells that cannot be placed, cells placed with a NULL value, and rows that
  arrive without any cells are counted and logged with `SET erpl_trace_enabled = true;
  SET erpl_trace_level = 'WARN'`. Previously they vanished, which made a mapping problem look
  like a query with no data. The all-NULL result reported in #154 is **not** reproduced: on the
  trial system a key figure structure on rows and a characteristic structure with hidden
  members on columns returns correct cells (`ZERPL_Q154_KF`, a new committed BW query fixture,
  `bics/test/fixtures/setup_q154_query.sh`). A trace of the failing run would settle it.
- **[rfc]** **[bics]** Every erpl function is discoverable from `duckdb_functions()` with a
  description, example and category, including the tunnel deprecation stubs and the 31 `bw_*`
  metadata views.

---

## v2026.09.23 — CDS delta with deletes, through SAP's own pipeline engine

SAP Note 3255746 prohibits third-party use of the ODP-RFC modules, a security patch has enforced
that since 9 June 2026, and the temporary opt-out expires at the end of the year. The note names
CDS view extraction among the paths that remain permitted. This release is that path: `erpl_ape`
reads CDS entities through the ABAP Pipeline Engine — the runtime SAP Datasphere itself uses for
ABAP sources — and its delta reports **deletes**, which a change-timestamp delta structurally
cannot, because a deleted row has no timestamp left to move.

`erpl_ape` is now part of the `erpl` bundle, so `LOAD erpl` loads it beside `erpl_rfc`,
`erpl_bics` and `erpl_odp`. Nothing is installed in SAP: no transport, no Z objects, no ABAP.
Extraction on a customer system needs a role granted on the SAP side; `ape/docs/security.md` is
the handout and `sap_ape_check_authorizations()` verifies the result rather than asking anyone to
trust it.

### Added

- **[trampoline]** **`erpl_ape` is now part of the bundle**, so `LOAD erpl` extracts, installs
  and loads it alongside `erpl_rfc`, `erpl_bics` and `erpl_odp`. It built correctly before this
  and was simply never embedded: the trampoline hard-codes each sub-extension name in eleven
  places, and a module missing from those lists compiles, passes its own suite, and does not
  exist for anyone who types `LOAD erpl`. `scripts/smoke-test.sh` now asserts one function per
  bundled extension — it previously checked three, all from `erpl_rfc`, so it could not have
  caught this.
- **[rfc]** `sap_rfc_authorizations()` gains the `erpl_ape` rows. Worth reading for one fact
  they make plain: the extraction functions reach SAP through only `DHAPE_GRAPH_MANAGER` and
  `DHAPE_GRAPH_ROUNDTRIP` no matter what the pipeline does, because the graph is driven by JSON
  rather than by distinct function modules. So `S_RFC` says nothing about which operators a user
  may run — that is per-operator via `S_DHAPEOPR`, which `sap_ape_check_authorizations()` probes.

- **[ape]** **New sub-extension `erpl_ape`** — CDS entity extraction through SAP's own ABAP
  Pipeline Engine (`DHAPE_*`) and its metadata browser (`DHAMB_*`), with no ABAP footprint.
  Its source lives in the `DataZooDE/erpl-ape` submodule at `ape/`; the binary is bundled in
  the `erpl` trampoline, so `LOAD erpl` loads it like the other sub-extensions. Extraction
  against a customer system needs a role granted on the SAP side, which is normally agreed per
  engagement — `ape/docs/security.md` is the handout, and `sap_ape_check_authorizations()`
  verifies the result.
  - `PRAGMA sap_ape_ping` — logs on *and* asks the engine for its version, so it fails when the
    `DHAPE_*` function group is unreachable rather than only when logon fails.
  - `sap_ape_system_info()` — engine version, raw capabilities JSON, and a `supported` flag with a
    `reason` when false.
  - `sap_ape_show()` — CDS entities with release flag, base table and package. Browses only the
    `/CDS` subtree; the metadata browser's root also exposes `/ODP_BW` and `/ODP_SAPI`, and
    erpl_ape never reads those.
  - `sap_ape_describe()` — field list whose DuckDB types come from the same DDIC mapper
    `sap_read_table` uses, so the two agree cell for cell. Carries the currency/unit reference.
  - `sap_ape_preview()` — typed sample rows that start no graph and create no subscription.
  - `erpl_ape_allow_unreleased` setting (default off) for entities with no release contract.
  - `sap_ape_read_delta()` delta **including deletes** — verified end to end: insert and update
    arrive as after-images (`/1DH/OPERATION = 'U'`), a delete as `'D'` carrying only its keys. That
    is the capability ODP's `byElement` annotation cannot provide.
  - `sap_ape_read_full()` / `sap_ape_read_delta()` — extraction through the pipeline engine, with
    projection and server-side filters pushed into the reader. `filters` uses the same
    `{FIELDNAME, SIGN, OP, LOW, HIGH}` struct as `erpl_odp`. Delta surfaces the engine's own
    per-row change indicator, `/1DH/OPERATION`, under that name rather than an invented one.
  - `sap_ape_show_subscriptions()` and `PRAGMA sap_ape_drop(cds_name, subscriber_process)` — the
    engine keeps subscriptions after a graph ends, so they need listing and erasing. There is no RFC
    for either; both run short-lived graphs built from the engine's own subscription-reader and
    subscription-eraser operators. `sap_ape_read_full` erases its own subscription when the scan
    ends, so a snapshot leaves nothing behind.
  - `recover => true` on `sap_ape_read_delta`, backed by a local spill in
    `erpl_ape.delta_spill`. The engine commits each portion as it hands it over and has no client
    acknowledgement — measured, abandoning a scan after 5 of 180 changes lost the other 175 — so
    there is nothing on the SAP side to re-stream and durability has to be local. The spill is
    written on its own transaction, so the rollback that loses your rows cannot discard it too.
    `erpl_ape_spill_enabled = false` opts out, at the cost of making delta at-most-once.
  - `sap_ape_check_authorizations([cds_name])` — what SAP must grant and whether the
    connected user has it, probed live with `AUTHORITY_CHECK`. The requirement list is read
    off the system, and its values come from the ABAP classes that perform the checks rather
    than from `TOBJ`, which says which fields exist and nothing about what is passed to
    them. Read `verdict`: one row (`S_DHAPEOP`) is a grant the role must *not* hold, because
    it is the fallback that overrides `S_DHAPEOPR` and silently defeats the operator
    restriction. The list doubles as the module's CDS-only posture in a form a Basis team can
    verify — `S_DHAPEOPR` is checked per operator name by `CL_DHAPE_OPERATOR_REGISTRY`, and
    the browser's SLT / ODP_SAPI / ODP_BW / table / view objects are absent by design.
    `ape/docs/security.md` carries the `ZERPL_APE` role definition and handout, and
    `ape/docs/protocol.md` records the class and call site behind every row.
  - `erpl_ape_prepare_timeout` bounds the wait for SAP's asynchronous preparation, and
    `erpl_ape_delta_quiet_seconds` bounds how long an already-established delta subscription waits
    for a first package before reporting that there is nothing to replicate. They are separate on
    purpose: a resumed subscription is already prepared, so minutes of waiting for "no changes"
    would be absurd, while a couple of seconds reports "no changes" when the answer is "not yet".
  - The set of pipeline operators the module will drive is compiled in; no setting widens it, and
    the reader is restricted to CDS containers.

### Changed

- **[rfc]** **`SAP_*` environment variables no longer seed extension settings.**
  `RfcEnvironmentCredentialsProvider` set six `sap_*` options that were never registered and never
  read — credentials come from secrets — so merely having `SAP_PASSWORD` exported crashed extension
  load with `INTERNAL Error: Unrecognized option sap_password`. The provider is removed rather than
  registered. If you relied on `SAP_ASHOST`/`SAP_USER`/`SAP_PASSWORD` being picked up implicitly,
  create a secret instead. The suites never caught this because they use `ERPL_SAP_*` names.

- **[ape]** **Subscriptions erpl_ape registers are named `ERPL_` + your `subscriber_process`.** The
  engine records no usable creator, so the name is the only way the module can recognise its own —
  which is what lets `sap_ape_show_subscriptions()` default to "ours" without hiding the durable
  delta subscriptions a caller named itself (previously the default listing showed only the
  ephemeral snapshot ones). You never spell the prefix out: `sap_ape_read_delta` and
  `PRAGMA sap_ape_drop` take the plain value, and the listing reports it unprefixed alongside the
  new `subscription_name` column carrying the stored form. The prefix is matched case-sensitively, so
  a third party's `erpl_x` is not treated as ours. **Subscriptions from an earlier build carry the
  bare name:** drop falls back to it, and a delta read that finds one refuses rather than silently
  registering a second subscription and re-running the initial load.
- **[ape]** **`recover => true` no longer contacts SAP at all.** It used to resolve the entity
  against the catalogue at bind time, so it failed exactly when SAP was unreachable — the situation
  it exists for. The schema now comes from the spilled package plus the column names recorded with
  the batch, so a replay reports the same columns as the read it replaces.
- **[ape]** **The spill's `payload` column is now BLOB.** A package whose bytes are not valid UTF-8
  — ordinary for SAP text in a non-UTF-8 codepage — used to abort the scan *after* the engine had
  committed the portion, and the error carried the whole package. An existing spill table with a
  VARCHAR payload is reported with the `DROP TABLE` to run rather than silently misused.
- **[ape]** **A value that will not convert raises instead of becoming NULL.** The documented wire
  sentinels (`9999-99-99`, `NaN`, …) map to NULL deliberately, but only where the column cannot hold
  them — in a text column `?` and `NaN` are data. Anything else names the package, row, column and a
  bounded fragment of the text. A silent NULL is a wrong answer the caller cannot see. Likewise a
  column the catalogue reports but the package does not carry is an error, not a column of NULLs.
- **[ape]** An entity named by its metadata-browser path (`/CDS/TMP/ZERPL_APE_D`) now resolves to
  the bare name the engine stores, so a delta read spelled that way resumes instead of failing on
  its second call with "subscription already exists".
- **[ape]** `wireformat` is validated against the four profiles the reader declares, and
  `recover => false` on a full read no longer raises (only a true value is refused).

### Notes

- **[ape]** **Server-side filters are refused, not ignored, and projection is applied on the
  client.** The pipeline reader available on current releases declares seven configuration
  properties and reads seven configuration paths — none of them a filter or a schema — so pushing
  either down would return every row while the query looked like it asked for a subset. `filters`
  therefore raises with the remedy (an ordinary SQL `WHERE`, which the streaming scan applies as
  rows arrive), and `columns` is honoured by mapping the package's self-describing fields. Pushdown
  returns with the next-generation reader.
- **[ape]** **The engine's CSV writer quotes RFC 4180 style**, verified live by seeding hostile
  values: a value carrying the separator or a double quote is wrapped in quotes and an inner quote
  is doubled, while a backslash is data. The decoder parses quoted fields and additionally checks
  each row's cell count against the declared field count, because the scan assigns cells to columns
  by index and a shifted row would otherwise be plausible nonsense rather than an error.
- **[ape]** **Reads are slow to start, and that is the SAP side, not the client.** SAP prepares an
  initial load with a background job (DHCDC "ACD"); while it is pending the engine returns neither
  data nor an error. The scan polls and, if the job never finishes, fails with a message naming the
  application log to check (object `DHCDC`, subobject `ACP_JOB`) rather than hanging.
- **[ape]** `com.sap.abap.cds.reader.v3` — the operator the design was originally built around — is
  **not registered** on the releases tested, so the module drives `com.sap.abap.cds.reader.v2`.

### Known limitations
- **[ape]** A client killed mid-scan leaves its graph running server-side, which blocks erasing the
  subscription and therefore later delta calls on that subscriber. Recovery uses the engine's own
  retention mechanism; the delta harness runs it first. Doing this automatically is not yet wired in.
- **[ape]** The gen2 reader (`com.sap.abap.reader`, protocol v7) is unusable without driving SAP's
  agent message protocol to establish `DHAPE_GRAPH-STATE_UUID`. Parked; it is likely required for
  S/4HANA Public Cloud. See the submodule's `docs/protocol.md`.

---

## v2026.09.16 — Custom RFC_READ_TABLE support, configurable delimiters, and bind-time secret validation

### Added

- **[rfc]** **Custom `RFC_READ_TABLE` replacement function support (issue #145).**
  Users can now configure an alternate SAP read table function module (e.g. `/SAPDS/RFC_READ_TABLE2`, `/BODS/RFC_READ_TABLE2`, or custom customer `Z_*`/`/MYNS/*` modules) to read tables and CDS views.
  Resolution follows a 5-tier independent precedence hierarchy: query named parameter > ATTACH option > DuckDB secret option > session setting > built-in default (`RFC_READ_TABLE`).
  Includes function signature introspection validating input/output table contracts at bind time. Reading string/xstring columns requires an `ET_DATA`-capable reader (such as standard `RFC_READ_TABLE` with SAP Note 2246160 or a custom module declaring `ET_DATA`).
- **[rfc]** **Configurable delimiter for read table functions.**
  Configurable via `READ_TABLE_DELIMITER` independently across all configuration tiers, validated as a single printable non-whitespace ASCII character (defaulting to `~` on `ET_DATA` reads when empty). Per-query explicit empty string (`READ_TABLE_DELIMITER=''`) clears lower-tier delimiters.
- **[bics]** **Custom read table function and delimiter support for BICS query execution.**
  `sap_bics_query` and `sap_bics_query_cube` consume session and secret reader function settings with interface validation, failing fast if the configured reader lacks `DELIMITER` parameter support. (Note: BICS catalog scanners `sap_bics_meta_*` currently retain standard `RFC_READ_TABLE`).
- **[odp]** **Shared read table function and delimiter resolution.**

### Changed

- **[rfc]** **Named secret validation moved to bind time.**
  When specifying `secret = 'secret_name'` in `sap_read_table`, `sap_show_tables`, or related functions, secret existence and type compatibility (`TYPE sap_rfc` or `TYPE sap`) are now validated at bind time instead of deferring to connection open.
- **[rfc]** **String/Xstring reader requirements clarified.**
  Standard SAP Data Services readers (`/SAPDS/RFC_READ_TABLE2`, `/BODS/RFC_READ_TABLE2`) provide wide table buffers (`TBLOUT30000`) rather than deep `ET_DATA` string support. Unreachable string fallback candidates have been removed. Systems reading ABAP deep strings require `RFC_READ_TABLE` with SAP Note 2246160 or a custom reader declaring `ET_DATA`.
- **[bics]** **Default delimiter alignment.**
  BICS DDIC metadata extraction now defaults to `~` (matching `sap_read_table`) when no delimiter is explicitly configured.

## v2026.09.04 — scans that can be run twice, and a backend with no known gaps

`sap_read_table` gains row-range partitioning, and the three extensions gain one tuning
vocabulary. The reason this is one release rather than two is the second half of the list:
**four separate silent wrong-results defects**, all in released erpl, all returning data
rather than failing.

The sharpest is that a re-scanned `sap_read_table` returned nothing at all — a prepared
statement, a nested-loop join or an un-materialised CTE referenced twice would silently
answer zero rows on the second scan. If you use erpl from a prepared statement or in a
join, upgrade.

The `erpl-proto` backend also passes every suite with no recorded gaps for the first time.

### Added

- **[rfc]** **`sap_read_table` can now split a scan by rows.** Parallelism was per
  *column* — one concurrent `RFC_READ_TABLE` call per projected column — so a narrow
  extract got none at all, and raising `threads` did nothing. `partitions` hands each
  worker a row window read with `ROWSKIPS`/`ROWCOUNT`. Measured on a 164,664-row
  single-column extract: 2.23s unpartitioned, 0.83s at eight partitions (**2.7x**),
  with the knee visible at eight. Opt-in, because partitioned workers finish in
  whatever order they finish while an unpartitioned scan returns rows sorted.

- **[rfc]** `erpl_rfc_partitions` and `erpl_rfc_partition_window_rows`, plus a
  `partitions` named parameter.

- **[rfc]** **One tuning vocabulary across the extensions.** Paging and parallelism were
  spelled differently everywhere: RFC had `THREADS` plus `erpl_rfc_read_table_batch_budget`,
  ODP had `threads` and no settings at all, BICS had neither. `threads` /
  `erpl_rfc_max_threads` and `fetch_size` / `erpl_rfc_fetch_size` now mean the same thing
  wherever they appear, and `fetch_size` is settable per query rather than per session.
  No breaking renames — `erpl_rfc_read_table_batch_budget` still works and writes the same
  value.

- **[odp]** `erpl_odp_fetch_size` and `erpl_odp_max_threads`, ODP's first settings.
  `I_MAXPACKAGESIZE` was compiled in at 2 MiB and reachable from nowhere, so round-trips
  could not be traded against per-packet memory.

- **[bics]** `sap_bics_begin` honours its `rows`, `columns` and `filters` parameters.
  They were declared and never read — accepted with no error and no effect. Building a
  query this way also costs three fewer full session round-trips.

- **[rfc]** `sap_rfc_live_connections()`, `sap_rfc_connections_opened()` and
  `sap_rfc_connections_closed()` report how many SAP RFC connections erpl has opened,
  closed and still holds. Between queries the live count should be 0 — a non-zero value
  means SAP sessions are still reserved, which client-side timing cannot reveal.

### Fixed

- **[odp]** **`PRAGMA sap_odp_close_delta_cursor` never closed anything.** It matched the
  cursor on `(SUBSCRIBER_PROC, QUEUENAME)` and took the first row, but SAP retains every
  closed cursor as history, so that pair routinely has a dozen rows — the open one was
  found at position 7 behind six closed rows from previous days. The pragma reported
  `'CLOSED'` without ever calling `RODPS_REPL_ODP_CLOSE`, so delta cursors accumulated
  server-side while cleanup looked like it was working.

  Two more defects sat in the branch that made unreachable: every exception was reported
  as `'CLOSED'`, and the call's `ET_RETURN` was never read — `RODPS_REPL_ODP_CLOSE` returns
  `RFC_OK` even when it refuses, so a rejected close was indistinguishable from a
  successful one. **Behaviour change:** two new results, neither of which raises —
  `'REFUSED: <SAP message>'` when SAP rejects the close (typically
  `ILLEGAL_REQ_STATE_FOR_CONFIRM`, meaning the request was left mid-fetch and only
  `sap_odp_drop` will clear it) and `'STILL_OPEN'` when the cursor survives a call that
  reported no error.

- **[odp]** `sap_odp_read_full` crashed at `threads := 8` on a source with fewer packages
  than workers — a null local state, dereferenced unconditionally.

- **[bics]** The result-size refusal message stated what a query would really cost. BICS
  memory scales with result **rows**, not data cells, so the cell-derived figure it used
  to quote understated a 46,755-row result by 19x — and suggested raising a setting that
  would have let the query through and then run the process out of memory.

- **[rfc]** **`sap_rfc_invoke` failed on any module whose result parameters are all
  tables.** `RFC_READ_TABLE` is the canonical case — its results are `DATA`, `FIELDS`
  and `OPTIONS`, with no scalar export — and invoking it raised
  `Unimplemented type for cast (STRUCT(WA VARCHAR) -> STRUCT(WA VARCHAR)[])`.

  The result was treated as *pivoted* whenever every value happened to be list-shaped,
  so rows were unnested into columns still declared `LIST(STRUCT)`. Detection now also
  requires each element type to match its declared column type, which distinguishes
  genuinely pivoted (path-selected) data from a bare invoke. Selecting a table through
  `path :=` still pivots to the row's fields, as before.

- **[rfc]** `MAX_ROWS` combined with `partitions` hung. The unpartitioned path trims
  `ROWCOUNT` to land exactly on the limit, which a partitioned window cannot do because
  `ROWCOUNT` must stay batch-aligned; it over-fetches the final batch, and the clip then
  left the read spinning with rows it would never emit.

- **[rfc]** The runtime `RFC_READ_TABLE` fallback reassigned a `std::string` on the
  bind data from execute time. Column-parallel reads already made that reachable from
  two tasks at once; it is now serialised.

- **[rfc]** **`fetch_size` and `partitions` did nothing to the batch size of a
  single-column scan.** `MaxBatchSizeForColumnCount` returned the full 32768-row cap
  whenever a scan projected one column, discarding the budget that
  `ResolveEffectiveMaxBatchSize` had just divided across the partition workers — so every
  worker asked SAP for `ROWCOUNT=32768` however `erpl_rfc_fetch_size` and `partitions`
  were set. The exemption was deliberate, on the reasoning that a narrow scan is already
  under any sane budget; that reasoning ignored the division, and a narrow scan is
  precisely what partitioning exists for.

  Measured on a 300,000-row single-column read at `partitions = 8`: peak RSS **405 MB →
  307 MB (−24%)** with no loss of throughput (2.17s → 2.07s). The budget now binds for
  every column count; only a zero budget or a scan with no projected column bypasses it.

- **[rfc]** A partitioned scan never returned its allocator arenas to the OS. The serial
  path calls `malloc_trim(0)` when the scan finishes, but each partition worker retires on
  a different code path that did not, so every worker thread's glibc arena kept its
  high-water mark — which is what `getrusage` reports.

- **[rfc]** **A partitioned scan past the `ROWSKIPS` ceiling returned a truncated result
  instead of refusing.** The row-window scheduler signalled the ABAP `INT4` limit by
  returning "no more windows", which is the same answer it gives at the end of a table —
  and a worker retires on an empty chunk, which DuckDB reads as end-of-scan. A scan beyond
  2,147,483,647 rows therefore produced a silently short answer, while `API_REFERENCE`
  states that erpl refuses rather than wrapping. It now raises, naming the limit.

  The same guard was off by one and refused the **last legal window** (start
  2,147,450,880 at a 32768-row window). Both are covered by new boundary tests.

- **[rfc]** **The `RFC_READ_TABLE` fallback could retry without limit.** After the runtime
  fallback had switched functions, the selection call returns a cached success, and the
  retry branch neither counted the attempt nor slept — so a second `TABLE_WITHOUT_DATA`
  from the fallback function became a tight loop against the SAP system, once per
  partition worker. It now retries only when the selected function actually changed, and
  otherwise reports the original error.

- **[rfc]** **A re-scanned `sap_read_table` silently returned nothing.** The column state
  machines lived in *bind* data, which DuckDB reuses across executions of one bound plan,
  so the second scan resumed from an exhausted cursor:

  ```sql
  PREPARE q AS SELECT count(*) FROM sap_read_table('SFLIGHT');
  EXECUTE q;   -- 94
  EXECUTE q;   --  0   <- no error
  ```

  Any re-scanned plan hit it: a prepared statement, a nested-loop join, an
  un-materialised CTE referenced twice. Serial scans now build their machines in the
  *global* state, which DuckDB rebuilds per execution — the pattern the partitioned path
  already used, which is why `PARTITIONS` was never affected.

  The same defect was present in `sap_show_tables`, `sap_odp_show_subscriptions` and the
  internal table lister behind `ATTACH`; all three are fixed.

- **[rfc]** **The persistent-connection budget was spent permanently.**
  `erpl_rfc_max_persistent_connections` was a monotonic counter on bind data that never
  released a slot, so a second execution of a bound plan began with the budget already
  exhausted and every scan fell back to per-batch open/close. Slots are now leased:
  released when the connection is dropped, reset per execution.

- **[rfc]** **A long scan could follow a secret replaced underneath it.** The DuckDB
  secret was re-resolved on *every* connection open, so replacing it mid-query could send
  later windows of the same scan to a different SAP system, with no error. Credentials are
  now resolved once per execution.

- **[rfc]** **Setting a trace option while tracing was enabled deadlocked the process.**
  `erpl_trace_level`, `erpl_trace_output` and the other setters logged their own change
  while holding the tracer mutex, which the writer re-locks. The sequence documented for
  diagnosing SAP communication was itself the trigger; it presents as a hung query.

### Changed

- **[all]** **The `erpl-proto` backend is pinned to `v2026.9.2.1`, and its known-failure
  list is now empty.** The previous pin carried a table-delta padding gap
  (`sap_rfc_struct_layout`), and the releases that fixed it regressed BICS from 45/45 to
  23/45 on a nested-`TTYP` basXML defect. Both are now fixed upstream, so every suite
  passes on the proto backend with no recorded gaps for the first time: RFC 34/34,
  ODP 25/25, BICS 45/45.

### Build

- **[all]** The `erpl-proto` backend is pinned to the `v2026.8.29.1` release rather than
  an untagged commit.

---

## v2026.08.31 — every predicate applied, and most of them pushed to SAP

Two of the entries below are **silent wrong-results bugs in released erpl**, not
regressions: `sap_read_table` has been returning unfiltered rows for ranges,
conjunctions and wide `IN` lists. If you filter SAP tables from SQL, upgrade.

### Fixed

- **[rfc]** **`sap_read_table` returned unfiltered rows for any predicate it could not
  push to SAP.** `filter_pushdown = true` tells DuckDB the scan applies every filter it
  is handed, and DuckDB removes the filter from the plan accordingly — `EXPLAIN` shows no
  `FILTER` operator above `SAP_READ_TABLE`. erpl translated what `RFC_READ_TABLE` could
  express and silently ignored the rest, so ranges, conjunctions and wide `IN` lists were
  dropped: `WHERE SEATS_MAX > 350` on `/DMO/FLIGHT` returned all 40 rows instead of 14.
  Predicates that cannot go to the server are now evaluated by erpl instead, so the result
  is the same whether or not one reaches SAP.

- **[rfc]** Comparison literals were built without escaping, so a value containing an
  apostrophe closed the ABAP literal early and changed the predicate's meaning. Inequality
  was emitted as `!=`, which ABAP's dynamic `WHERE` does not accept.

- **[rfc]** The `OPTIONS` line splitter broke inside quoted literals whenever one contained
  a space, leaving an unbalanced apostrophe on both lines.

- **[rfc]** **A scan could stop early and truncate its result.** A table function signals
  end-of-scan by returning a chunk with no rows, and client-side filtering can legitimately
  reject every row of a batch — returning that empty chunk ended the scan and discarded
  everything still unread. On `DD03L` this returned 25,578 rows instead of 114,566. Only
  reachable on tables large enough to span several batches, which is why it survived a
  suite that tests against a 40-row table.

- **[rfc]** A `TIME` literal with a fractional second was pushed truncated. SAP `TIMS` is
  second-precision, so `t < TIME '09:05:03.500'` became `t < '090503'` and wrongly rejected
  rows stored as `09:05:03`. Such values are no longer pushed; erpl applies them exactly.

### Added

- **[rfc]** **Range predicates, `AND`/`OR` combinations and `IN` lists wider than five
  values are now pushed to SAP.** Previously only `=` and `IN` with at most five values
  reached the server, so a date-window predicate transferred the whole table and filtered
  it locally. `BETWEEN` in particular pushed nothing at all, because DuckDB expresses it as
  a conjunction. Literals are rendered as the DDIC expects them (`DATE` → `YYYYMMDD`,
  `TIME` → `HHMMSS`); types with no unambiguous ABAP spelling are left to erpl rather than
  guessed at. Predicates on the client field are never pushed — `RFC_READ_TABLE` rejects
  any clause naming it.

- **[rfc]** `erpl_rfc_pushdown_filters` (default `true`) to disable the translation. It
  changes only where a predicate is evaluated, never which rows come back, which makes it
  both an escape hatch for SAP releases that reject the generated syntax and a way to rule
  a filter out as the cause of a discrepancy.

---

## v2026.08.29 — BEx result sets that fit in memory

### Fixed

- **[bics]** **BEx query results were silently capped at a compiled-in 1,000,000 data
  cells** ([#120](https://github.com/DataZooDE/erpl/issues/120)). `BICS_PROV_GET_RESULT_SET`
  takes an `I_MAX_DATA_CELLS` budget and erpl passed a hard-coded million. Above it BW
  builds nothing and answers with empty axis tables and no message at all, which erpl
  reported as *"The BW server returned no result structure for this query"* — an error that
  named neither the cause nor a way out. The budget counts **data cells** (key-figure
  cells), not output columns, which is why a 63,000 × 31 query fit while a 2M-cell one did
  not.

- **[bics]** The member table was copied **once per result row**. `GenericTable::Rows()`
  returns its vector by value, and `RowReferenceIterator::NextPresentationValues` bound it
  to a reference on every row — O(rows × members) `Value` copies. Likely a large part of
  the long-standing "BICS burns CPU even on small result sets" behaviour.

- **[rfc]** A `StringUtil::Format` call had three placeholders and two arguments, so the
  throw itself threw and buried the real RFC error behind
  *"Expected 3 parameters, received 2"*.

### Added

- **[bics]** `erpl_bics_max_result_memory` — the result-set ceiling is now a **memory**
  budget, not a cell count. It accepts what DuckDB's own memory settings accept (`'8GB'`,
  `'80%'`), and when unset it follows DuckDB's `memory_limit`, which defaults to 80% of
  physical RAM. erpl converts it to the cell count BW needs.

  A query that does not fit now fails with something actionable:

  ```
  This BEx query is too large to read in one go: it would return 63000 rows x 31 columns
  = 1953000 data cells, which needs about 238.4 MB of memory. The limit is 4.0 MB. Either
  raise it with SET erpl_bics_max_result_memory = '287MiB' (make sure the machine actually
  has that much), or make the query smaller with sap_bics_filter().
  ```

  `erpl_bics_max_data_cells` remains as an explicit override for callers who want to pin
  exactly what BW receives.

- **[bics]** `erpl_bics_stream_result_tables` (default on) — an escape hatch that restores
  the previous materialising read path.

### Changed

- **[bics]** **The response is no longer materialised before the first row is produced.**
  The four tables that grow with the result — `E_T_DATA_CELLS`, `E_T_ROWS`, `E_T_MEMBER`,
  `E_T_MEMBER_PRESENTATION` — are read row by row off the SAP SDK handle, converting only
  the fields actually needed (the fetch loop reads three of a data cell's fourteen).
  `E_T_COLUMNS` stays materialised; it is bounded by the column count, not the result size.

  Measured on a 20,000,000-row BW fixture, same binary with the toggle flipped:

  | result rows | before | after | reduction |
  |---|---|---|---|
  | 106,729 | 2,386 MB | 1,327 MB | 44% |
  | 1,280,841 | 14,795 MB | 3,496 MB | **76%** |

  Row counts are identical either way, and the streamed path is marginally *faster*.

- **[rfc]** `RfcType::ConvertRfcTable` builds one STRUCT `LogicalType` per table instead of
  deriving and storing a fresh one per row — one copy of every field name and type, per
  row. Measured at 2,160 → 1,120 bytes per row on a 14-field BICS data cell, and 784 → 400
  on a 4-field axis element. This benefits every scan path, not just BICS.

- **[rfc]** `RfcResultSet` can now **defer** a TABLES parameter: its rows are not converted
  and the raw `RFC_TABLE_HANDLE` is exposed instead, so a caller can stream a very large
  table rather than box it.

### Notes

- There is no pagination to reach for in BICS: neither `BICS_PROV_GET_RESULT_SET` nor
  `BICS_PROV_GET_RESULTSET_DETAIL` accepts a row range, so BW builds the whole result set
  or none of it. Sizing the budget, or filtering with `sap_bics_filter()`, is the route.
- **[bics]** Adds `bics/test/fixtures`, an idempotent BW fixture (a Z aDSO created from the
  demo cube and loaded through `RSDSO_WRITE_API`) large enough to measure result-set
  behaviour on; the demo cube is left untouched.

---

## v2026.08.22 — A pure-Rust RFC backend, and the SSH tunnel moves out

### Added

- **[rfc]** **erpl can now run on either SAP's NetWeaver RFC SDK or
  [erpl-proto](https://github.com/DataZooDE/erpl-proto), a pure-Rust implementation of the
  classic RFC protocol — chosen at runtime.** `nwrfc` remains the default; nothing changes
  unless you ask for it:

  ```sql
  SET erpl_rfc_backend = 'proto';   -- or 'nwrfc' (default), or ERPL_RFC_BACKEND
  SELECT sap_rfc_backend();         -- which one is actually serving calls
  ```

  erpl no longer links `libsapnwrfc` at all. The 55 SDK entry points that `erpl_rfc`,
  `erpl_bics` and `erpl_odp` call between them are resolved through a dispatch table
  filled by `dlopen` + `dlsym` on first use. Both libraries export the same symbols, so
  only one could ever be linked — whichever the loader reached first would silently serve
  everything, which is why the indirection exists. The library is opened `RTLD_LOCAL` so
  the two can never interpose on each other.

  The backend freezes at the first SAP call: connections and function descriptors belong
  to one implementation, so a later `SET` is refused rather than allowed to hand a handle
  across. A missing proto library is a hard error, never a silent fallback to the SDK.

  Both backends pass the full suites against an ABAP Platform Trial — `rfc` 28/28,
  `bics` 43/43, `odp` 24/24, and 121 C++ test cases — including with the SDK removed from
  the library path entirely. `libsapucum` also left the link line; `strlenU16` was the
  only symbol erpl needed from it.

- **[rfc]** `sap_rfc_backend()` reports which implementation is serving RFC calls.

### Fixed

- **[rfc]** The `sap_rfc_invoke` example advertised in `duckdb_functions()` was wrong —
  `REQUTEXT='Hello'` is rejected by the binder, since the only named parameters that
  function takes are `path` and `secret`. RFC parameters travel as a STRUCT.

### Breaking

- **The bundled SSH tunnel has been removed.** It moved to the dedicated
  [erpl_tunnel](https://github.com/DataZooDE/erpl-tunnel) extension, which supports reverse
  tunnels and Tailscale/NetBird in addition to SSH:

  ```sql
  INSTALL erpl_tunnel FROM 'http://get.erpl.io';
  LOAD erpl_tunnel;
  ```

  `tunnel_create`, `tunnel_close`, `tunnel_close_all` and `tunnels()` remain registered as
  stubs that raise and point there, so an existing script says where the function went
  instead of failing with "does not exist". Loading `erpl_tunnel` replaces them.

  This also fixes a bug: while erpl bundled its own tunnel it **silently shadowed** the
  dedicated extension. `INSTALL erpl_tunnel; LOAD erpl_tunnel;` appeared to succeed and left
  you on the bundled implementation, so nobody with erpl installed could migrate.

  Two differences to be aware of: `tunnels()` gained `backend` and `direction` columns, so
  **column order changed** (queries naming columns are unaffected), and `tunnel_create` is a
  deprecated alias for `tunnel_import`. The `ssh_tunnel` secret type is unchanged.

  Requires erpl_tunnel with the replace-on-conflict registration fix; older builds abort
  the LOAD when erpl's stubs are present.

- The released `erpl` bundle is ~48 MB smaller, and `libssh2` is no longer a dependency.

## v2026.08.19 — Non-ASCII text, raw byte columns, and a ten-day release outage

**If you are on the 2026-08-08 build, upgrade.** Three separate defects could abort
a query outright, and a CI break meant none of the fixes reached `get.erpl.io` for
ten days.

### SAP scan path

- **[bics]** *Fix:* any BW object text containing a non-ASCII character could abort
  the query with `Invalid byte encountered in STRING -> BLOB conversion of string
  "..."` ([#107](https://github.com/DataZooDE/erpl/issues/107)). DuckDB's
  `Value::CreateValue` has an easy-to-miss overload split — `const char *` yields a
  VARCHAR while `std::string` yields a **BLOB** — so text was being routed through
  `Blob::ToBlob`, which rejects every byte above `0x7F`. Pure-ASCII input round-trips
  invisibly, which is why this survived both the test suite and the SAP demo content
  until the first accented character arrived. Fixed at 13 call sites;
  `sap_bics_describe_infoobject` hit it on every call.
- **[rfc]** *Fix:* reading a `UTCLONG` / `UTCL` / `UTCS` / `UTCM` column with
  `sap_read_table` **aborted the whole scan** with `Failed to cast value: invalid
  timestamp field format`. SAP's compact `YYYYMMDDHHMMSS,sssssss` is not an ISO
  timestamp and a blank cell is not castable at all, but the read-table path left
  both to an implicit cast instead of the parsing the direct RFC path already used.
  Reproduced on `ADRC`, a table present on every system.
- **[rfc]** *Fix:* an all-blank numeric cell aborted the whole scan — `Could not
  convert string "  " to DECIMAL(p,s)` for packed decimals, and the equivalent for
  `INT1` / `INT2` / `INT4` / `INT8` / `FLTP`. A blank cell is SAP's "no value" and
  now reads as `NULL`.

### Type system

- **[rfc]** *Fix:* `sap_read_table` returned `RAW` / `LRAW` / `RAWSTRING` / `RSTR`
  columns as their **hex spelling** instead of the bytes
  ([#109](https://github.com/DataZooDE/erpl/issues/109)). `RFC_READ_TABLE` cannot
  carry binary data, so it renders raw columns as hex text in the character `DATA`
  line, and that text was written straight into the BLOB. `octet_length()` was
  double the real size and the payload needed a manual `unhex()`. **Behaviour
  change:** drop any `unhex()` workaround. An empty raw column — which SAP renders
  as the field delimiter, previously stored as a one-byte `~` — is now `NULL`.
- **[rfc]** *Fix:* `DECFLOAT16` / `DECFLOAT34` columns were left as VARCHAR and
  implicitly cast per cell into their `DECIMAL` column; they are now parsed
  directly. The `DEC` / `CURR` / `QUAN` path applies the same `min(precision, 38)`
  cap as the column type it feeds.
- **[rfc]** `RfcType::ConvertCsvValue` now has an explicit branch for every DDIC type
  that maps to a non-VARCHAR column, so no read-table cell relies on an implicit
  per-cell cast. A test iterates the whole DDIC type map, so a mapping added without
  a matching branch fails the build — the absence of that check is what allowed the
  UTCLONG and blank-numeric aborts to sit unnoticed.

### Stability

- **[rfc]** *Fix:* the SAP NW RFC SDK faults inside its own static destructor at
  process exit, aborting an already-successful process with `pure virtual method
  called` on roughly 10% of runs ([#112](https://github.com/DataZooDE/erpl/issues/112)).
  A terminate handler now intercepts it and exits with the status the process had
  already chosen, so exit codes are trustworthy again. glibc Linux only. The SDK's
  own fault is unchanged — `RfcCleanup`, its documented teardown entry point, is
  declared in `sapnwrfc.h` but not exported by `libsapnwrfc.so`.

### Build & CI

- **[all]** *Fix:* **no binaries reached `get.erpl.io` between 2026-08-08 and
  2026-08-18** ([#115](https://github.com/DataZooDE/erpl/issues/115)). msys2 purged
  `msys2-runtime-3.5.4-2` from every mirror, which our pinned vcpkg commit fetches,
  so every Windows build failed deterministically — and the deploy jobs require the
  full matrix, so Linux and macOS stopped publishing too. Windows now uses a newer
  vcpkg pin (`vcpkg_commit_windows`); Linux and macOS stay on the proven pin, whose
  successor ships an openssl that will not build in `manylinux_2_28`.
  Reported and diagnosed by [@rafael-tesseralabs](https://github.com/rafael-tesseralabs).
- **[all]** Deploy jobs now run with `if: !cancelled()`, so one broken platform can
  no longer halt publishing for the others. The deploy matrix is per-architecture,
  so working platforms publish while a failed one stays visibly red.
- **[all]** *Fix:* `RUN_SQL_TESTS` never checked exit statuses — `make sql_tests_*`
  returned only the **last** file's result, so five failing ODP tests were invisible.
  Failures are now aggregated and reported.
- **[bics]/[odp]** SQL suites no longer pin absolute counts of SAP-shipped catalog
  content, which drift with system configuration rather than with our code. BICS is
  43/43 and ODP 24/24; both were failing before.

## v2026.07.30.1 — SNC logon and the full RfcOpenConnection parameter set

Connecting through **SNC (Kerberos, X.509, SAP Single Sign-On) is now possible**:
`SNC_MODE` could not be set on a `sap_rfc` secret, so the SAP RFC SDK never
activated SNC and a password was effectively mandatory.

- **[rfc]** The `sap_rfc` secret accepts the remaining documented
  `RfcOpenConnection` parameters ([#98](https://github.com/DataZooDE/erpl/issues/98)):
  `SNC_MODE`, `SNC_SSO`, `X509CERT`, `SAPROUTER`, `GWHOST`, `GWSERV`, `CODEPAGE`,
  `TRACE` and `DEST`, alongside the existing `SNC_QOP` / `SNC_MYNAME` /
  `SNC_PARTNERNAME` / `SNC_LIB`. A secret without `PASSWD` is valid — an
  SNC or SSO2 logon needs none. Names are passed to the SDK unchanged.
- **[rfc]** *Fix:* the `secret => '<name>'` argument selected a secret by **scope
  instead of by name**. It was passed to DuckDB's `LookupSecret()` as a path, so
  with more than one `sap_rfc` secret defined, ERPL could silently connect to a
  different system than the one named — and a misspelled name resolved to some
  other secret rather than erroring. Naming a secret now selects exactly that
  secret, and an unknown name is reported.
- **[rfc]** *Fix:* the password was **not redacted** in `duckdb_secrets()`. The
  redact list named `password` while the stored key is `passwd`, so the plaintext
  password was printed. `passwd`, `mysapsso2` and `x509cert` are now redacted.
- **[rfc]** The connection parameters are defined once in a single table instead
  of being repeated across four hand-maintained lists, which also removes a
  fixed-size `RFC_CONNECTION_PARAMETER params[15]` stack array that exactly
  matched the old parameter count. Telemetry's `auth_kind` recognises an
  SNC logon that sets only `SNC_MODE` (previously reported as `basic`).

Not verified end to end: the SNC handshake itself needs an SNC-enabled SAP
system, which the ABAP trial used for CI is not. What is verified live is that
`SNC_MODE '1'` makes the SDK initialize SNC and load the configured `SNC_LIB`.

---

## v2026.07.30 — BEx query variables

The headline is that **BEx queries with a variable prompt can finally be executed**.
Getting there uncovered a result-materialization bug that made several BEx queries
unreadable regardless of variables, so both are fixed here.

- **[bics]** Support **BEx query variable submission** ([#96](https://github.com/DataZooDE/erpl/issues/96)).
  `sap_bics_begin` gains `variables => LIST<STRUCT(NAME, SIGN, OP, LOW, HIGH)>`,
  `hierarchy_variables => …` and `variant => …`. Values are submitted with
  `BICS_PROV_OPEN` through `I_T_VIEW_VARIABLE_VALUES`, so a BEx query with a
  mandatory variable prompt can be initialized and executed. Single values,
  intervals, multiple values (repeat `NAME`) and hierarchy nodes are supported.
  The shape mirrors the existing ODP `filters` select-option convention.
- **[bics]** New `sap_bics_variables(info_provider [, query])` lists a query's
  variables with their `mandatory` / `input_enabled` flags, so callers can
  discover what has to be filled.
- **[bics]** A query whose mandatory variables are unfilled used to surface as
  a DuckDB internal error ("Table function must return at least one column").
  It now reports which variables are missing. A variable name the query does
  not expose as input-ready is rejected instead of being silently ignored by BW.
- **[bics]** Fix `sap_bics_result` for BEx queries whose row axis the state does not
  describe ([#99](https://github.com/DataZooDE/erpl/issues/99)). The result schema was
  sized from the persisted state's axis tables while the data was written using the
  result's own row-element count, so the schema collapsed to the column-axis leaves
  (all `DOUBLE`) and materialization failed with e.g. `Could not convert string
  'FC008' to DOUBLE`; data cells were targeted past the end of the chunk and silently
  dropped. The schema now follows the result set, which is the only source that always
  knows the axis width; a result with no rows at all falls back to the state, so a
  query's schema does not narrow just because it returned nothing. State-derived column
  names are unchanged whenever the state agrees on the count; otherwise names come from
  the result's own members, falling back to `ROW_<n>`.
- **[bics]** Name the row axis from the query's design-time metadata when the session
  state carries none, instead of falling back to `ROW_1`, `ROW_2`, …. The extra
  `BICS_PROV_GET_DESIGN_TIME_INFO` call is made only when the state cannot name the
  axis, and both sources are matched on the characteristic id rather than by position,
  so a column is never labelled with an unrelated characteristic.
- **[bics]** Name measure columns from the query's design-time metadata
  ([#101](https://github.com/DataZooDE/erpl/issues/101)). Measures came back as
  `dyn_kf_1`, `dyn_kf_2`, … for BEx queries whose session state carries no
  characteristic metadata — the same root cause as the row axis, one layer down.
  Naming order is technical name, then description, then the synthetic name; the
  middle step matters because these BEx structure members carry a description but an
  empty technical name. Descriptions may contain spaces, so such columns need quoting:
  `SELECT "Net Sales" FROM sap_bics_result('q1')`.
- **[odp]** `test_odp_com` hardcoded SAP credentials with a password that no longer
  matched the trial system, so every run performed a failed logon — enough repeats lock
  the SAP user globally and break every other suite. It now reads the standard
  `ERPL_SAP_*` variables and skips when they are unset.
- **[bics]** Revive the C++ tests that had gone dark: the test binaries link
  `dummy_static_extension_loader`, whose `LoadAllExtensions` is a no-op, so nothing
  registered `core_functions` and every test that evaluates a serialized `Value`
  (the captured-response fixtures, the state repository round trip) failed on a missing
  `list_value`. Test databases are now built through `MakeTestDatabase()`, which
  registers the statically linked extension directly. Seven test cases, including the
  `GetColumnNames` / `GetResultTypes` coverage over captured BW responses, run again.
- **[bics]** Fix session restore for query-based sessions: the InfoProvider and
  query names are now persisted with the state. `BICS_PROV_GET_INITIAL_STATE`
  does not carry them for queries, so any second statement against a session
  opened by query name previously failed with "Failed to open data provider …
  for info provider ''". This affected every chained `begin → rows → result`
  workflow on a BEx query, not just variable-driven ones.

## v2026.07.12 — Cross-product telemetry (schema 2)

- **[all]** Adopt the shared cross-product **posthog-telemetry schema-2**
  telemetry. The library is bumped to its analysis-first API (`e41682b`), which
  supersedes the prior shutdown-race pin (an ancestor commit) so the teardown
  SIGSEGV fix is retained while the new envelope + APIs are added. Every
  sub-extension now identifies the product at load
  (`SetProduct("erpl", …, "oss")`) and associates a pseudonymous `deployment`
  group; `extension_loaded` is unchanged. Opt-out is unchanged and still fully
  short-circuiting (`SET erpl_telemetry_enabled = false`, or
  `DATAZOO_DISABLE_TELEMETRY=1`).
- **[rfc]** Emit `feature_used` at the real entry points — `connection_opened`
  (`auth_kind` ∈ `basic|sso|snc`), `sap_rfc`/`bapi_call` (`duration_ms`, split by
  the `BAPI_` module-name prefix), and `rfc_table_read` (`duration_ms`). Caught
  failures on the connect/invoke/read paths emit an enumerated `$exception`
  (`error_class` mapped from `RFC_RC`, plus `feature`/`phase`) — never a SAP
  message, host, user, table, or SQL.
- **[odp]** Emit `odp_extract` `feature_used` with `mode` ∈ `full|delta` and
  `duration_ms` at the full/delta read binds.
- **[bics]** / **[tunnel]** Route all DuckDB function calls through
  `RecordFunctionCall(...)`, aggregated into one `function_executed` per function
  per session instead of a per-call event.
- **[all]** New header-only helper `rfc/src/include/erpl_telemetry.hpp` (bounded
  `feature`/`auth_kind`/`error_class`/`phase` enums + a success-only
  `ScopedFeature` timer), a `TELEMETRY.md` describing exactly what is collected,
  and a `[telemetry_verify]` regression test. Only enumerated/numeric property
  values ever leave the machine.

## v2026.07.02 — BICS transformation field mappings

- **[bics]** Fix: `sap_bics_meta_transform_fields` returned **0 rows on every
  system** (reported on BW/4HANA in #89). It queried `RSTRANFIELD` with column
  names that do not exist (`FIELDNAME`, `IOBJNM`, `ROLE`, `ROUTINE`, `RULE_*`);
  both the "enhanced" and "basic" reads threw and a catch-all swallowed the
  error into an empty result. The scanner now reads the real `RSTRANFIELD`
  schema (`TRANID, OBJVERS, RULEID, PARAMTYPE, PARAMNM, FIELDNM, FIELDTYPE,
  KEYFLAG`) and pairs source/target rows by `RULEID` via `PARAMTYPE`
  (`0` = source, `1` = target), preferring the active object version (`A`) over
  delivered (`D`). The swallow-to-empty path is replaced by a traced fallback so
  a genuinely missing table still degrades gracefully on non-BW systems. The
  `bw_transformation_mappings` view, which builds on this function, was broken
  the same way and is fixed by the same change.

## v2026.06.28 — ODP delta hardening

- **[odp]** Fix: make `OdpFetchSession::CloseSession()` exception-safe on the
  destructor path. It runs from `~OdpFetchSession` on the FULL read path; the
  v2026.06.27 trace-logging addition could throw (string allocation / trace
  macro) and escape the destructor as `std::terminate`. The trace call is now
  wrapped in its own guard with a final `catch(...)`. Found by a post-release
  Codex review of the shipped delta-replication diff.

## v2026.06.27 — SAP ODP delta replication

- **[odp]** ODP **delta replication**. New `sap_odp_read_delta(odp_context,
  odp_name, subscriber_process [, columns, filters, recover, threads, secret])`:
  the first call with a `subscriber_process` performs SAP's auto-DELTAINIT
  (full snapshot + registers a delta pointer); subsequent calls return only
  changes since the pointer. `recover=true` re-streams the last unconfirmed
  packet. Delta fetch is serialized (single-threaded) for correct multi-package
  ordering. Validated end-to-end against an ABAP_CDS byElement source on the
  trial system (insert/update/delete/mixed/bulk/recover/filters).
- **[odp]** New `PRAGMA sap_odp_close_delta_cursor(odp_context,
  subscriber_process, odp_name)` — graceful, idempotent cursor close that leaves
  the subscription resumable (counterpart to `sap_odp_drop`/`RODPS_REPL_ODP_RESET`).
- **[odp]** New `sap_odp_get_last_modified(odp_context, odp_name)` (cheap
  delta probe) and `sap_odp_get_subscriptions(odp_context, odp_name [, …])`
  (per-object subscription list).
- **[odp]** `sap_odp_drop` is now a `PragmaCall` with an explicit 4-argument
  signature (the previous zero-arg registration failed to bind the documented
  call).

## v2026.06.17 — DuckDB v1.4.5 (LTS) + v1.5.4 (latest)

Tracks DuckDB's latest patch releases on both supported lines. No SAP-facing behavior
changes — this is a build/toolchain refresh. Existing `DUCKDB_MINOR_VERSION` guards
(e.g. in `rfc/src/sap_storage.cpp`) already cover the 1.4 ↔ 1.5 storage API split, so no
extension source changes were required.

### Build & CI

- **[all]** The self-distributed binary matrix now targets **DuckDB v1.4.5** (LTS) and
  **v1.5.4** (latest), up from v1.4.4 / v1.5.3. Both legs build across
  `{linux_amd64, linux_amd64_musl, osx_amd64, osx_arm64, windows_amd64}`.
- **[all]** `extension-ci-tools` advanced to the rolling `v1.5-variegata` branch.
- **[all]** The bundled `duckdb` submodule used for local debug builds is pinned to v1.5.4.
- **[all]** Pinned the `linux_amd64_musl` build image to `alpine:3.21`. The rolling
  `alpine:3` tag had advanced to 3.22, whose repos dropped the `clang19` package, breaking
  the musl Docker image build for every leg.

---

## v2026.06.05 — BICS result: key figures no longer crash on DOUBLE → DATE

Fixes [#84](https://github.com/DataZooDE/erpl/issues/84): `sap_bics_result` aborted while
materializing some BW queries with `Invalid Input Error: Failed to cast value: Unimplemented type
for cast (DOUBLE -> DATE)`. The schema bound fine (`DESCRIBE` worked), but fetching values failed
because a numeric key-figure column had been declared `DATE`.

### SAP scan path

- **[bics]** Result column types are now derived from the **value domain the scanner actually
  writes**, not from the InfoObject's DDIC/ABAP type. The previous logic ran every column through
  the characteristic / key-figure metadata, so a key figure or characteristic whose ABAP type was
  `'D'` (date), `'T'` (time) or `'I'` (int) produced a `DATE`/`TIME`/`INTEGER` column — but the
  cells written into it are fixed by position: row-axis characteristics carry formatted member
  key/text **strings** (`VARCHAR`), the synthetic `HIER_LEVEL` columns are `INTEGER`, and
  column-axis (key-figure / data-cell) columns carry the `DOUBLE` `E_T_DATA_CELLS.VALUE`. The
  mismatch (e.g. a `DOUBLE` cell value into a `DATE` column) aborted materialization. It surfaced
  only now because the common CHAR/NUMC characteristics already map to `VARCHAR`; a key figure with
  a date/time/int DDIC type is the case that breaks.
- **[bics]** The same class of bug on the **row axis** (a date/time characteristic placed on rows
  would have failed identically) is fixed by the same change. The now-dead per-column typing
  machinery (`Characteristic::GetResultType()`, the `FindReturnType` chain, `bicstype2rfctype()`)
  was removed so result columns can no longer be typed from metadata again.

### Build & CI

- **[bics]** Added offline regression tests (`test/cpp/test_bics_result_types.cpp`) covering the
  column-axis key-figure and row-axis date-characteristic variants plus the CHAR/NUMC/key-figure
  baseline; verified the column-axis case fails on the pre-fix behaviour.

## v2026.06.04 — BICS: actionable open errors and cross-release result fetch

Two SAP BW (BICS) reliability fixes, both reported against live customer systems.

### Clearer errors when opening a BW data provider

Fixes [#80](https://github.com/DataZooDE/erpl/issues/80): `sap_bics_describe` / `sap_bics_begin`
occasionally failed with the opaque `Failed to open data provider on the BW server, giving up!`,
which gave no way to tell *why* the open was rejected (authorization, query not active in the
requested version, a transient server condition, …).

- **[bics]** BICS RFC modules report failures through `E_MAX_MESSAGE_TYPE` (the highest message
  severity) and an `E_T_MESSAGE` table (the individual `BICS_PROV_MESSAGE` rows). ERPL ignored both
  and only noticed the sentinel handle `0000`. `BICS_PROV_OPEN` and `BICS_CONS_CREATE_DATA_AREA`
  now surface the info provider, the query name, the message severity and the actual SAP message
  text in the thrown error, e.g. `… for info provider '0D_NW_C01' (query '0D_FC_NW_C01_Q0008'),
  giving up! (max message type 'E'): [E BRAIN 299] Query … is not available in version A`. A new
  `FormatBicsMessages()` helper renders the message table and is covered by offline unit tests.
  Diagnostics gathering is best-effort and never throws while building the exception.

### Result fetch works across BW releases

Fixes [#81](https://github.com/DataZooDE/erpl/issues/81): `sap_bics_result` failed on some BW
systems with `Failed to adapt value for invocation argument 'I_CONFIRM_AUTORETRY': Parameter
'I_CONFIRM_AUTORETRY' not found`. ERPL passed the optional import parameter `I_CONFIRM_AUTORETRY`
to `BICS_PROV_GET_RESULT_SET` unconditionally, but it only exists on newer BW releases — older
systems reject the call during argument adaptation.

- **[bics]** `FetchResultSet` now looks up the target function's actual parameter set and drops
  `I_CONFIRM_AUTORETRY` only when the release does not define it (the dropped argument is traced).
  Systems that do define it are unaffected.
- **[rfc]** New reusable, version-tolerant primitives backing the fix: `SelectSupportedNamedArgs()`
  removes version-specific optional fields from a named-argument struct — a field is dropped only
  when it is **both** absent from the target signature **and** in an explicit droppable allowlist,
  so a genuinely misspelled required parameter still raises a clear `Parameter not found` error
  rather than being silently swallowed. `RfcFunction::GetParameterNames()` introspects the target
  system's signature. Both are covered by offline unit tests (`[select_supported_args]`).

### Build & CI

- **[bics]** Relaxed three `GenericTable::Rows()` bindings in `bics_result.cpp` from `auto&` to
  `const auto&` (`Rows()` returns by value; binding the temporary to a non-const reference is
  rejected by newer compilers).

## v2026.06.01 — RFC connection teardown no longer crashes the host process

Fixes [#78](https://github.com/DataZooDE/erpl/issues/78): a long-running process (reported in a
container) crashed with `terminate called after throwing an instance of 'duckdb::IOException'` and
`Error during SAP RFC connection closing: RFC_INVALID_HANDLE`. This is a hard `std::terminate`
abort — not an out-of-memory kill — so it takes down the **entire host process**, not just the
query.

### SAP scan path

- **[rfc]** `RfcConnection`'s destructor no longer throws. Root cause: `RfcConnection::Close()`
  raised a `duckdb::IOException` whenever `RfcCloseConnection` returned anything other than
  `RFC_OK`, and the destructor called it with no guard. A C++ destructor is implicitly `noexcept`,
  so an escaping exception goes straight to `std::terminate`. On **long-running sessions** the
  cached connection handle can become invalid — the SAP gateway drops an idle/long-lived
  connection, or a failed first close left the handle non-NULL and the destructor closed it a
  second time — and the resulting `RFC_INVALID_HANDLE` aborted the process.
- **[rfc]** `Close()` now clears the handle immediately after `RfcCloseConnection` regardless of
  outcome (eliminating the double-close path) and treats `RFC_INVALID_HANDLE` as benign — the
  handle is already gone, so there is nothing left to close. Genuinely unexpected RFC return codes
  still raise for explicit callers.
- **[rfc]** The same hardening was applied to the `RfcInvocation` / `RfcFunction` destructors,
  which carried the identical latent `std::terminate` risk (`RfcDestroyFunction` failures are now
  traced via `ERPL_TRACE_ERROR` instead of thrown), and both are now correctly marked `noexcept`.
- Note: this stops the crash, but the underlying connection drop (most often an idle gateway
  timeout) still occurs — it is now handled gracefully instead of aborting. Keepalive/reconnect on
  cached connections is a possible follow-up.

### Build & CI

- **[rfc]** Added a regression test (`rfc/test/cpp/test_connection_close.cpp`) that reproduces the
  exact precondition against the live trial system — open a connection, invalidate its handle
  out-of-band, then assert close/teardown no longer throw.

## v2026.05.30 — RFC authorization reference: `sap_rfc_authorizations()`

Addresses [#71](https://github.com/DataZooDE/erpl/issues/71): there was no documentation of which
SAP RFC function modules ERPL invokes, which an admin needs to grant least-privilege `S_RFC`
authorizations to the ERPL service user.

### Discovery & metadata

- **[rfc]** New table function `sap_rfc_authorizations()` — a static, **connection-free** reference
  (no secret required, makes no RFC calls) listing which RFC function modules each ERPL function
  invokes, across `erpl_rfc`, `erpl_bics` and `erpl_odp`. Columns: `extension`, `duckdb_function`,
  `rfc_function_module`, `invocation` (`always` / `fallback` / `optional` / `metadata` /
  `user-specified`), and `purpose`. Use it to scope `S_RFC`, e.g.
  `SELECT DISTINCT rfc_function_module FROM sap_rfc_authorizations() WHERE rfc_function_module NOT LIKE '<%>'`.
  The mapping accounts for the runtime nuances — `sap_read_table`'s capability-dependent
  `RFC_READ_TABLE` fallback chain, the optional `RPY_FUNCTIONMODULE_READ`, shared
  `DDIF_FIELDINFO_GET`, and `sap_rfc_invoke`'s caller-supplied module. (DuckDB's function `comment`
  and `tags` fields can't be set for C++ functions in v1.5.3, so a queryable table is used — which
  also documents pragmas uniformly.)

## v2026.05.29 — BICS result: NULL date marshalling fix

Fixes [#72](https://github.com/DataZooDE/erpl/issues/72): `sap_bics_result` failed with
`Failed to adapt field 'HIERARCHY_DUEDATE' in structure 'I_TH_CHARACTERISTICS': Calling
GetValueInternal on a value that is NULL`. A recent SAP BW addition put a `HIERARCHY_DUEDATE`
(DATE) field into the characteristics structure that `sap_bics_result` round-trips back to SAP via
`BICS_PROV_SET_STATE`; it is NULL for non-hierarchy characteristics.

### SAP scan path

- **[rfc]** Harden the RFC argument marshaller (`RfcType::AdaptValue`): a NULL DuckDB value for a
  scalar field is now left at the SDK's initial value, instead of crashing. The `DATE`, `TIME`,
  `NUM`, `INT`/`INT1`/`INT2`/`INT8`, `BCD`/`DECF16`/`DECF34` and `FLOAT` branches previously called
  the value converter on the NULL without a guard (throwing `Calling GetValueInternal on a value
  that is NULL`), whereas `CHAR`/`STRING`/`XSTRING`/`BYTE`/`UTCLONG` already skipped NULLs — this
  closes that gap with a single guard. Because the fix is in the shared `erpl_rfc` marshalling
  layer, it also hardens **[bics]** `sap_bics_result` (the reported case) and any `sap_rfc_invoke`
  / **[odp]** call that passes a NULL date/time/number inside a structure or table parameter.
  Covered by an offline regression test (no live SAP needed) plus the full RFC and BICS SQL suites.

## v2026.05.28 — Wide-scan memory: stream RFC results, bound the SDK buffer

Continuation of [#63](https://github.com/DataZooDE/erpl/issues/63), addressing
[#69](https://github.com/DataZooDE/erpl/issues/69): a full `SELECT *` over a wide
table (BSEG, ACDOCA — hundreds of columns, ~75k+ rows) climbed to **>8 GB**, ran
slowly, and the memory was never released after the connection closed. This is
**not** a regression of the #63 `LIMIT`-path fix — that work (warm-up batching,
`ROWCOUNT` cap, persistent connections, LOAD copy-elision) stays intact. #69 was a
distinct, never-addressed layer. heaptrack on a 100k-row × 153-column scan
attributed the 8.2 GB peak to two separate causes, each fixed below.

### SAP scan path

- **[rfc]** The `sap_read_table` scan now **streams rows straight from the SAP SDK
  result-table handle into the output vector**, instead of first materializing each
  batch as a tree of `duckdb::Value` objects. That intermediate representation was
  responsible for ~95% of all heap allocations (285 M allocations on the test scan)
  — the real driver of the high CPU and of the heap fragmentation that kept RSS
  elevated after the query. The conversion reuses the exact same per-cell logic as
  before, so results are byte-for-byte identical; `sap_rfc_invoke` and other callers
  of the materializing path are unchanged. A `malloc_trim` at scan teardown returns
  freed arenas to the OS on glibc.

- **[rfc]** New `erpl_rfc_read_table_batch_budget` extension option (UINTEGER,
  default `1310720`) bounds the **SAP SDK's own result buffer**, which dominated the
  remaining peak (~6.7 GB): RFC_READ_TABLE materializes every row's fixed-width work
  area inside `libsapnwrfc`, and every projected column reads in parallel. The option
  is a *concurrent-row* budget — a cap on `columns × per-column batch size` — so it
  self-adapts to table width: wider tables automatically use smaller batches, while
  narrow tables keep the full batch for throughput. Lower it to cap memory harder (at
  the cost of more RFC round-trips); raise it for fewer round-trips; `0` disables the
  cap. The `ROWSKIPS % ROWCOUNT == 0` invariant from #63 is preserved (power-of-two
  cap). On the 100k × 153-col scan, peak RSS dropped **8.2 GB → 1.78 GB** at the
  default (≈0.9 GB on a 340-column BSEG; 0.55 GB at a 256k budget), with the memory
  ↔ round-trip tradeoff now under user control.

## v2026.05.27 — `SHOW TABLES` on attached catalogs

Fixes [#70](https://github.com/DataZooDE/erpl/issues/70): `SHOW TABLES FROM <attached
sap catalog>` returned no rows. A SAP system exposes tens of thousands of tables
(~55k on the ABAP trial), and each catalog entry needs a per-table dictionary
roundtrip to discover its schema, so the catalog cannot eagerly enumerate everything.

### SAP scan path

- **[rfc]** The `TABLES` ATTACH option now accepts glob patterns (`*`, `?`) in
  addition to exact names, e.g. `ATTACH '' AS sap (TYPE sap_rfc, TABLES '/DMO/*,Z*')`.
  Patterns are resolved once, at ATTACH time, against `DD02V` (the same dictionary
  view `sap_show_tables()` uses). `SHOW TABLES` and `information_schema.tables` then
  list the resolved, bounded set, and tables outside it are not exposed through the
  catalog. A safety cap (5000 tables) rejects unbounded patterns with an actionable
  hint. Without `TABLES`, tables remain resolvable on demand by name and `SHOW TABLES`
  stays empty by design — use `sap_show_tables()` to browse the full catalog.

## v2026.05.24 — Wide-table CPIC exhaustion fix

Targeted follow-up to [#67](https://github.com/DataZooDE/erpl/issues/67), reported
two days after v2026.05.22 against BSEG (~401 cols) and ACDOCA (~511 cols) on a
real S/4 system. `SELECT * FROM <attached> LIMIT 10` hung ~5 min then failed with
`Could not complete read task after 5 attempts`.

### SAP scan path

- **[rfc]** Cap the persistent-connection pool to 16 per scan (configurable
  via the new `erpl_rfc_max_persistent_connections` extension option, default
  16, set to 0 to disable persistent caching entirely). Wide-table scans
  previously opened one persistent RFC connection per column state machine
  and exhausted the SAP SDK's `MAX_CPIC_CONVERSATIONS=200` ceiling; the SDK
  then returned `RFC_COMMUNICATION_FAILURE "max no of 200 conversations
  exceeded"` and ERPL's retry loop (5×, exponential backoff) bailed out.
  State machines beyond the cap now fall back to per-batch open/close —
  slower than caching but never starves the CPIC budget. 16 leaves ~4×
  headroom over the ~3-4 effective intra-process concurrency the SAP gateway
  can sustain, while staying well clear of any plausible SAP-side limit
  (gateway `max_conn` ~500, DWP pool, HANA worker limits). Verified on a
  400-col × 100k-row synthetic wide table on the `a4h` trial: full
  `COPY (SELECT *) TO '/dev/null'` went from a 5-min hang to 111s clean.

### Errors and diagnostics

- **[rfc]** Cleaner error message when an `ATTACH ... TYPE sap_rfc` reference
  cannot be resolved — actionable hints for the four most common causes
  (no secret, bad secret, table missing from DDIC, server-side timeout) in
  place of the previous bare INTERNAL Error stack.

### Tooling

- **[rfc]** New reproduction harness under `tools/issue-67-repro/` (CDS DDL
  generator, populator ABAP class, end-to-end recipe via `erpl-adt`). 400
  columns × 23 type families × 100 000 rows on the `a4h` trial. Reusable for
  any future wide-table regression coverage.

---

## v2026.05.22 — DuckDB 1.5.3 support, wide-table memory fix, NULL date handling

First tagged release. Aggregates work landed on `master` over the past month,
including the DuckDB 1.5.3 build matrix bump and two reported correctness
fixes against the SAP RFC scan path.

### Scan path

- **[rfc]** **Memory regression on wide-table `LIMIT N` queries fixed (issue
  #63, PR #65).** `SELECT * FROM <attached>.<wide_table> LIMIT 10` against a
  350-column SAP table previously consumed > 16 GB of RAM and OOMed; it now
  lands in a few hundred MB. Three layers:
  - `RfcReadColumnStateMachine` now uses **divisibility-preserving warm-up
    batching**: each scan starts at `STANDARD_VECTOR_SIZE = 2048` rows and
    doubles only at moments when the running offset is divisible by the new
    size, preserving the ABAP server's `ROWSKIPS % ROWCOUNT == 0` invariant
    while keeping the first batch tiny so `LIMIT N` queries terminate cheaply.
  - **Persistent per-state-machine RFC connection + `RfcGetFunctionDesc`
    cache**, behind the new `erpl_rfc_persistent_connections` toggle
    (default `true`). Cuts the number of `RfcOpenConnection` round-trips per
    scan by ~80 %. Thread-affine so the SAP NW RFC SDK's "one connection
    per thread" rule stays satisfied when DuckDB's task scheduler routes a
    later batch to a different worker.
  - **LOAD-path data-copy elimination.** The hot loop that hands batches to
    DuckDB used to duplicate the full `LIST<VARCHAR>` children vector on
    every chunk delivery. Allocations in `LoadNextBatchToDuckDBColumn`
    dropped 95.6 % and temporary allocations 99 % (heaptrack).
- **[rfc]** **NULL DATS / TIMS values now round-trip as SQL NULL (issue #64,
  PR #66).** Empty / all-zero / all-spaces SAP date and time fields
  previously surfaced as `1970-01-01` or as wild values like
  `1439716-08-13`; they now produce proper NULL with type `DATE` / `TIME`.
- **[rfc]** **`MAX_ROWS = N` no longer rejects with `OPTION_NOT_VALID`** when
  N is between `STANDARD_VECTOR_SIZE` and `MAX_BATCH_SIZE` (Codex review
  follow-up to #65).
- **[rfc]** **SAP tables exposed as real `TableCatalogEntry` instead of
  view-wrapping** (PR #65). Unlocks projection pushdown into the underlying
  RFC scan when using ATTACH; earlier the view body hid the table function
  from the optimizer.

### Configuration

- **[rfc]** New option `erpl_rfc_persistent_connections` (default `true`) —
  toggle the RFC connection + function descriptor cache.

### Tests

- C++ unit suite: 297 assertions across 81 cases (full `erpl_rfc_tests` run).
- SQL suite against the ABAP Platform Trial: `sap_read_table.test` 55/55,
  `sap_rfc_attach.test` 37/37, `sap_rfc_attach_limit.test` 6/6 (new — covers
  the ATTACH + `LIMIT N` path end-to-end), `sap_rfc_invoke.test` 87/87.

### Known residuals

- Inside `libsapnwrfc.so`, `RfcTable::resetWithCapacity` still allocates the
  per-call SDK row buffer sized to `ROWCOUNT`. The warm-up keeps `ROWCOUNT`
  small for `LIMIT N`; for bulk scans this cost is unavoidable from the
  client side.
- `RfcResultSet` still materialises every cell as `duckdb::Value`. Writing
  directly into `FlatVector` would shave another ~30 % off the conversion
  path. Tracked as follow-up.

---

## v2026.05.20 — DuckDB v1.5.3 support

- **[all]** **DuckDB v1.5.3 added to the build matrix** (PR #61). Every
  subsequent tagged release ships binaries for both DuckDB v1.4.4 (LTS) and
  v1.5.3.
- `extension-ci-tools` submodule intentionally not bumped — same precedent
  as the v1.5.0 → v1.5.2 bump.

---

## v2026.05.17 — `sap_read_table` parallelism, `sap_rfc_invoke` hardening, and BICS AfO-style char properties

A big week — RFC robustness improvements landed alongside a meaty BICS
release pulled in via submodule bumps.

### RFC

- **[rfc]** **Five-round fuzz/verification pass against the ABAP Cloud
  Developer Trial** (PR #60). Twelve distinct bugs surfaced and fixed
  across the RFC scanner and `sap_rfc_invoke` marshalling, plus two
  previously-stubbed code paths implemented and one missing fallback added.
- **[rfc]** **`/SAPDS/RFC_READ_TABLE2` TBLOUT auto-discovery**: the scan
  now walks `/TBLOUT128 → /TBLOUT512 → /TBLOUT2048 → /TBLOUT8192 →
  /TBLOUT30000` on the same RFC invocation when the bind-time-chosen output
  table is empty for the projected row width.
- **[rfc]** **`sap_rfc_invoke` correctness**: empty function signatures,
  NULL, BLOB, path-to-scalar, positional arguments, and missing BYTE /
  UTCLONG I/O all handled correctly.
- **[rfc]** **`sap_rfc_describe_function` SDK-only fallback** when RPY
  trips an FL180 short-dump on older ABAP stacks.
- **[rfc]** 95 new test assertions across new and existing test files
  (57 fuzz + 14 + 7 + 17).

### BICS

- **[bics]** **`sap_bics_set_char_prop(state, char, prop, value)`** — new
  function for AfO-style characteristic properties: display KEY / TEXT /
  BOTH, sort ASC / DESC / NONE, totals SHOW / HIDE.
- **[bics]** **AfO-style hierarchy workflow** test coverage (query Q0010).
- **[bics]** **DisplayMode-aware result rendering** — TEXT for `0CALMONTH`,
  BOTH for `0D_NW_DIV` and similar pre-configured InfoObject properties
  are now honoured by the result parser.
- **[bics]** **Variable-less queries supported** — `E_VARIABLE_CONTAINER_HANDLE
  = '0000'` is now treated as legitimate rather than an error.
- **[bics]** **Multi-structure characteristic lookup** + **dynamic
  key-figure fallback** in result rendering.
- **[bics]** **`/E_T_COLUMNS` column-index map fixed** after
  `sap_bics_filter` injects structural header entries.
- **[bics]** **`bics-tui`** — Terminal UI example with Background Filter +
  Properties panel + SQL recorder, plus screenshots, capture script, and
  `__main__.py` entrypoint.
- **[bics]** New AfO workflow + property-regression test coverage.

### Docs

- `API_REFERENCE.md` updated with the new `sap_bics_set_char_prop` function,
  its prop/value matrix, and a sample end-to-end workflow combining filter
  + set_char_prop + result.

---

## v2026.05.14 — Type-system robustness, catalog-qualified function calls, ODP signature fix

### RFC

- **[rfc]** **VARCHAR fallback for unsupported SAP RFC types (issue #53,
  PR #59)**. Fields whose RFC type ERPL cannot natively map are surfaced as
  `VARCHAR` instead of failing the bind. Strict behaviour available via
  `SET erpl_rfc_strict_type_check = true`.
- **[rfc]** **`RFCTYPE_INT8` mapping fixed**: previously mapped to
  `LogicalType::INTEGER` (32-bit), now correctly `LogicalType::BIGINT`
  (64-bit) — matching `rfc2duck(RFC_INT8)` which already returned
  `Value::BIGINT()`.
- **[rfc]** 15 missing `ConvertRfcValue` cases filled in the schema switch.
- **[rfc]** **Catalog-qualified SAP function calls (issue #55, PR #58)**.
  After `ATTACH '' AS sap_s4 (TYPE sap_rfc, SECRET 'my_secret')` the seven
  SAP table functions become accessible as `sap_s4.sap_rfc_invoke(...)`,
  `sap_s4.sap_read_table(...)`, etc. The attachment secret is injected
  automatically. Multiple ATTACHes to different SAP systems coexist in one
  session, each routing through its own secret.

### BICS

- **[bics]** Submodule bumped — BICS metadata scanners now use real RFC
  table schemas; `RfcReadTableHelper` fixes from the rfc-side type work
  cascade through.

### ODP

- **[odp]** Consistent `SECRET` named parameter across `sap_odp_*`
  functions.
- **[odp]** Named parameters enumerated in function descriptions.
- **[odp]** `sap_odp_drop` documented with its real signature —
  `PRAGMA sap_odp_drop(odp_context, subscriber_name, subscriber_process,
  odp_name)`. The stale `PRAGMA odp_drop(subscription_id)` placeholder is
  removed from `API_REFERENCE.md`.

### Configuration

- **[rfc]** New option `erpl_rfc_strict_type_check` (default `false`).

---

## v2026.05.10 — Process stability fixes

- **[all]** **No more SIGSEGV when ERPL is loaded twice in the same
  process (issue #52, PR #56)**. Touches the trampoline plus every
  sub-extension. Three root causes addressed: trampoline self-pinning via
  `dlopen(RTLD_NODELETE)` so `dlclose` cannot drop the SAP SDK's
  `RTLD_GLOBAL` entries; ordering fixes around sub-extension teardown;
  protection against double initialisation of the telemetry singleton.
- **[all]** **`SapDefaultGenerator` no longer disabled after the first
  scan (issue #54, PR #57)**. Subsequent SAP table lookups in the same
  session keep working when other extensions (e.g. Ducklake) are also
  attached. Root cause was DuckDB's `CatalogSet::CreateDefaultEntries()`
  setting `created_all_entries = true` on the empty loop, after which our
  generator was never consulted again. Fix touches `sap_storage` in all
  sub-extensions that register a generator.

---

## v2026.05.02 — Build pipeline hardening, OpenSSL/Windows fixes

- **[rfc]** **`erpl_rfc` function metadata** (PR #51). `description`,
  `examples`, `categories`, and `parameter_names` registered on all
  `erpl_rfc` table functions so they appear in `duckdb_functions()` with
  rich documentation. (The same metadata for `erpl_bics`, `erpl_odp`, and
  `erpl_tunnel` landed earlier in v2026.04.09.)
- **[all]** **Post-build smoke tests across the full matrix**
  (`scripts/smoke-test.sh`, `smoke-test-musl.sh`, `smoke-test.ps1`).
  Download the matching DuckDB CLI, install the built artifact, and verify
  the SAP functions register correctly. Integrated into CI for all 5
  platforms × 3 DuckDB versions.
- **[all]** **OpenSSL `atexit` shutdown crash fixed** in *every*
  sub-extension. `openssl/ssl.h` registers an `atexit` cleanup hook on
  first use; combined with the SAP SDK's `RTLD_GLOBAL` symbol layout it
  triggered a SIGSEGV on extension unload. Suppression applied in
  `erpl_rfc`, `erpl_bics`, `erpl_odp`, `erpl_tunnel`, and the trampoline.
- **[all]** **Windows macros (`ERROR`, `WARN`, `INFO`, …) undef'd after
  the openssl include** in all sub-extensions — wingdi/windows.h macros
  were shadowing log-level identifiers.
- **[bics, odp]** **`parameter_types` removed from `FunctionDescription`**
  (root-cause fix) and then **restored** after the removal introduced a
  new v1.5.1 crash. Net result: both `erpl_bics` and `erpl_odp` keep the
  field, with the right type matrix.

---

## v2026.04.16 — DuckDB v1.5.2

- **[all]** **DuckDB v1.5.2 added** (PR #50). v1.4.4 LTS build unchanged.

---

## v2026.04.09 — `duckdb_functions()` metadata across all sub-extensions

- **[bics, odp, tunnel, trampoline]** **All 47 public table functions
  wrapped with `CreateTableFunctionInfo`** (PR #48). `description`,
  `examples`, `categories`, and `parameter_types` now populated in
  `duckdb_functions()`. `loader.SetDescription()` wired into each
  `LoadInternal()` so `duckdb_extensions()` output is complete too.
  (The corresponding `erpl_rfc` metadata work landed in v2026.05.02.)
- **[all]** Removes the deprecated `beads/bd` issue tracker, the
  pre-commit / post-merge hooks, and tracked `.beads/` files. `CLAUDE.md`
  updated to forbid AI attribution in commit messages.

---

## v2026.03.28 — DuckDB v1.5.1

- **[all]** **DuckDB v1.5.1 added** to the build matrix. v1.4.4 LTS and
  v1.5.0 builds unchanged at this point. (DuckDB v1.5.1 introduced a
  parameter-type-validation crash that was later worked around in
  v2026.05.02; v1.5.0 was dropped some weeks later when v1.5.2 landed.)

---

## v2026.03.11 — DuckDB v1.5.0 support

- **[all]** **DuckDB v1.5.0 added** (PR #47); v1.4.3 dropped; v1.4.4
  retained as LTS.
- **[all]** `extension-ci-tools` submodule moved to its v1.5.0 branch.
- **[rfc]** `rfc/src/sap_storage.cpp`: uses new
  `StorageExtension::Register()` static method — `config.storage_extensions[]`
  map was removed in v1.5.
- **[rfc, bics, odp]** Test CMakes link `dummy_static_extension_loader` —
  required by v1.5 because `LoadAllExtensions` moved out of
  `libduckdb_static`.

---

## v2026.02.11 — ATTACH syntax for SAP RFC, CDS view fix, BICS/ODP hardening

### RFC

- **[rfc]** **`ATTACH '' AS sap (TYPE sap_rfc, SECRET 'my_secret')` syntax
  (PR #45)**. Implements `StorageExtension` for the `sap_rfc` type so SAP
  systems can be ATTACHed as catalogs. A `DefaultGenerator` lazily creates
  views wrapping `sap_read_table()` for on-demand table resolution.
  - `SECRET` named parameter on `sap_read_table` for explicit secret
    selection.
  - Optional `TABLES` option (comma-separated) to whitelist accessible
    tables.
- **[rfc]** **CDS view scan no longer crashes (issue #42, PR #43)**.
  `sap_read_table` previously errored with `"Unsupported SAP table type
  name: NODE"` when reading CDS views like `/DMO/R_Booking_D`. New
  `RfcType::IsKnownDataType()` whitelist filters non-data DFIES entries
  (NODE, STRU, etc.) in `GetTableFieldMetas()` before they reach type
  mapping. `sap_describe_fields()` continues to surface NODE entries — it
  is metadata-only.

### BICS

- **[bics]** **Four unguarded `std::stoi` calls in metadata scanners
  hardened** — they no longer crash the process when SAP returns a
  non-numeric value where ERPL expected a digit string.
- **[bics]** 17 new test assertions across 6 test files cover the
  crash-prone metadata-scanner paths.

### ODP

- **[odp]** **Crash fixes and expanded test coverage** in the ODP scanner
  (submodule bump).

---

## v2026.01.28 — DuckDB v1.4.4 support (modern build matrix baseline)

- **[all]** **DuckDB v1.4.4 added** (PR #41). Marks the start of the
  current release/build matrix used by ERPL.
- **[all]** v1.4.2 and v1.4.3 support retained at this point (later
  removed in successive releases).

---

## Earlier history (pre-2026, not tagged)

Older work lives in the git log and is not retroactively tagged. Highlights:

- **2025-03**: maintenance update to DuckDB v0.10.3 build (#39). [all]
- **2024-06**: DuckDB v1.0.0 build (#34); OSX Apple Silicon support (#37).
  [all]
- **2024-04**: DuckDB v0.10.2 build (#26 – #29). [all]
- **2024-03**: DuckDB v0.10.1 build, Docker integration, ABAP trial
  update, initial DECIMAL parsing fix (#17, #19, #20, #23). [rfc]
- **2024-02**: project bootstrap — DuckDB v0.10.0 support (#10),
  BCD/decimal type conversion (#8, #14), first working
  `sap_odp_read_full` (#4). [rfc, odp]

For commit-level history, run `git log --oneline --no-merges` in the
repository.
