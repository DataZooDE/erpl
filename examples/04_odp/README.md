# 04 ODP

Operational Data Provisioning (ODP) gives access to extractors, CDS views, BW providers and SLT through one
interface. [`odp.sql`](odp.sql) reads `0D_FC_C01$F`, the facts of a BW demo cube on the trial:

1. `sap_odp_show_contexts`: the ODP contexts (`BW`, `ABAP_CDS`, `SAPI`, …).
2. `sap_odp_show`: providers of a context. The suffix of a name is its semantics: `$F` facts, `$P` attributes,
   `$T` texts, `$H` hierarchies.
3. `sap_odp_describe`: whether a provider supports full and delta extraction.
4. `sap_odp_preview`: a sample without a subscription.
5. `sap_odp_read_full`: the whole provider into a DuckDB table.
6. `filters`: a selection applied in SAP. The script checks it against the same filter applied in DuckDB.

```bash
duckdb -unsigned -bail -cmd "LOAD erpl" < odp.sql
```

A full read leaves nothing behind on SAP. `sap_odp_read_delta` registers a subscription that stays until it is
dropped, so it is not run here. The `erpl-odp-replication` skill covers delta, recovery and cleanup.
