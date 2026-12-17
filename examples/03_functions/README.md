# 03 Function modules and BAPIs

[`functions.sql`](functions.sql):

1. `sap_rfc_show_function`: function modules by name pattern.
2. `sap_rfc_describe_function`: the import, export, changing and table parameters.
3. `sap_rfc_invoke('STFC_CONNECTION', {...})`: parameters go in as a struct; the export parameters come back as
   one row.
4. `sap_rfc_invoke('BAPI_FLIGHT_GETLIST', ..., path = '/FLIGHT_LIST')`: `path` returns a table parameter as
   rows. The script checks that the BAPI returns the same Lufthansa flights as a read of `SFLIGHT`.
5. The BAPI's `RETURN` messages.

```bash
duckdb -unsigned -bail -cmd "LOAD erpl" < functions.sql
```

Only reading function modules are called. A writing BAPI and its commit belong in one DuckDB transaction
(`BEGIN … COMMIT`); the `erpl-rfc-functions` skill shows how, and how to send tRFC, qRFC and bgRFC units.
