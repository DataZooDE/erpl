#pragma once

#include "duckdb.hpp"

namespace duckdb {

PragmaFunction CreateRfcWireCapturePragma();
PragmaFunction CreateRfcWireCaptureClearPragma();
TableFunction CreateRfcWireCaptureStatusFunction();
TableFunction CreateRfcWireTraceFunction();

} // namespace duckdb
