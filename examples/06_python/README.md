# 06 Python

[`flights.py`](flights.py) uses the `duckdb` Python package:

- it installs and loads erpl (unsigned extensions are allowed in the connection config);
- it creates the `my_sap` secret from the `ERPL_SAP_*` environment variables, so no password is in the code;
- it reads `SFLIGHT` with a parameterised query;
- it calls `BAPI_FLIGHT_GETLIST`, and checks that both return the same Lufthansa flights.

```bash
export ERPL_SAP_ASHOST=localhost ERPL_SAP_SYSNR=00 ERPL_SAP_CLIENT=001 ERPL_SAP_USER=DEVELOPER ERPL_SAP_LANG=EN
read -rs ERPL_SAP_PASSWORD && export ERPL_SAP_PASSWORD
uv run --no-project --with duckdb==1.5.6 python flights.py
```

The package version must be a DuckDB version erpl is built for (v1.5.6 or v2.0.1, see *Binary Selection* in
the [README](../../README.md#binary-selection)). The script installs the latest erpl release from
get.erpl.io. `make examples_live` runs it with the same credentials as the SQL test suites.

R, Node.js and other clients work the same way: allow unsigned extensions in the connection config, then run
the same SQL.
