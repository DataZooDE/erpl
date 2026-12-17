# 05 BW queries with BICS

[`bics.sql`](bics.sql) navigates `0D_NW_C01`, the NetWeaver demo cube on the trial, the way a BW report does:

1. `sap_bics_show_cubes`: find the cube.
2. `sap_bics_describe`: its characteristics and key figures.
3. `sap_bics_begin`: open it with countries on the rows, then `sap_bics_set_char_prop` shows keys and
   `sap_bics_result` reads the result. The last row is the overall result.
4. `sap_bics_filter`: keep two countries.
5. `sap_bics_end`: close the session.

```bash
duckdb -unsigned -bail -cmd "LOAD erpl" < bics.sql
```

Each navigation step returns the session's new version. Sessions are kept in the main database, so a file
database keeps them across restarts. Variables, hierarchies, BEx queries and session housekeeping are covered by
the `erpl-bics-queries` skill.
