# erpl examples

Runnable SQL examples, one folder per task. Each script ends every section with an assertion, so a wrong
result stops it with an error instead of scrolling past. They run against the
[ABAP Platform Trial](https://hub.docker.com/r/sapse/abap-platform-trial) and use only what it ships
with: the flight data model (`SFLIGHT`, `SPFLI`, `/DMO/FLIGHT`, `/DMO/CARRIER`), the BW demo content
(`0D_FC_C01`, `0D_NW_C01`) and standard function modules.

| Folder | Shows | Functions |
|---|---|---|
| [01_connect](01_connect/) | Secret, logon check, system info, required authorizations | `sap_rfc_backend`, `sap_rfc_ping`, `sap_rfc_invoke`, `sap_rfc_authorizations` |
| [02_read_tables](02_read_tables/) | Find, describe and read tables; filter pushdown; a join with a CSV file; `ATTACH` | `sap_show_tables`, `sap_describe_fields`, `sap_read_table` |
| [03_functions](03_functions/) | Find a function module, read its signature, call it and a BAPI | `sap_rfc_show_function`, `sap_rfc_describe_function`, `sap_rfc_invoke` |
| [04_odp](04_odp/) | ODP contexts and providers, preview, full read with a SAP-side filter | `sap_odp_show_contexts`, `sap_odp_show`, `sap_odp_describe`, `sap_odp_preview`, `sap_odp_read_full` |
| [05_bics](05_bics/) | A BW cube: open, rows, filter, result, close | `sap_bics_show_cubes`, `sap_bics_describe`, `sap_bics_begin`, `sap_bics_filter`, `sap_bics_result`, `sap_bics_end` |
| [06_python](06_python/) | The same from Python with the `duckdb` package | `sap_read_table`, `sap_rfc_invoke` |

## Running them

Every script uses a `sap_rfc` secret named `my_sap`. Create it once as a persistent secret
([01_connect](01_connect/) shows how), then run a script from its folder:

```bash
cd examples/02_read_tables
duckdb -unsigned -bail -cmd "LOAD erpl" < read_tables.sql
```

`-bail` stops at the first failed assertion. Delta extraction (ODP and APE) and writing BAPIs are left out on
purpose: they create subscriptions or change data on SAP. The `erpl-odp-replication`, `erpl-ape-cds` and
`erpl-rfc-functions` skills of the [Claude Code plugin](../plugins/erpl/) cover them.

## How they are checked

`make examples_live` runs every script against the trial, with the secret created from the same `ERPL_SAP_*`
variables the SQL test suites use, and then the Python example. `make check_skills` runs the SQL scripts too,
next to the plugin's SQL; `make check_skill_names` checks offline that every function they name exists.
