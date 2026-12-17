# 02 Read tables

Find a table, look at its fields, read it, and use it like any DuckDB table.

[`read_tables.sql`](read_tables.sql):

1. `sap_show_tables`: tables by name or description.
2. `sap_describe_fields`: fields, keys, DDIC types and texts.
3. `sap_read_table`: only the selected columns are read, and a `FILTER` or a `WHERE` on the result is applied in
   SAP. Both give the same rows as filtering in DuckDB. DDIC types arrive as DuckDB types (`DATS` as `DATE`, `CURR`
   as `DECIMAL`).
4. A join of `SFLIGHT` and `SPFLI` with [`WEATHER.csv`](WEATHER.csv), a local file of temperatures on the flight
   dates.
5. `ATTACH ... (TYPE sap_rfc)`: the SAP system as a DuckDB catalog, limited to two tables with `TABLES`.

Run it from this folder, because the join reads `WEATHER.csv`:

```bash
duckdb -unsigned -bail -cmd "LOAD erpl" < read_tables.sql
```

Partitioned and parallel reads, other read-table function modules and the type mapping are covered by the
`erpl-rfc-tables` and `erpl-performance` skills.
