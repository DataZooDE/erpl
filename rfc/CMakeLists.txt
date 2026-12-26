option(BUILD_UNITTESTS "Build ERPL C++ Unit Tests." OFF)

# Set extension name here
set(TARGET_NAME erpl_rfc)
set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

project(${TARGET_NAME})

include(../scripts/functions.cmake)
add_duckdb_version_definition()

if(WIN32)
      default_win32_libraries()
endif()

if(UNIX AND NOT APPLE)
      default_linux_libraries()
endif()

if(UNIX AND APPLE)
      default_osx_libraries()
endif()

find_package(OpenSSL REQUIRED)

# The alternative pure-Rust RFC backend, when the private erpl-proto submodule is present.
# Phase 1: built and staged only -- nothing links or loads it yet.
add_erpl_proto_backend()

# Add posthog-telemetry submodule
# Disable posthog-telemetry's own tests - we use erpl's tests instead
set(POSTHOG_BUILD_UNITTESTS_SAVED ${BUILD_UNITTESTS})
set(BUILD_UNITTESTS OFF CACHE BOOL "" FORCE)
# Guarded: when several extensions are linked into one binary (erpl-gateway), the first
# one to add this shared subproject wins; adding it twice would be a CMake error.
if(NOT TARGET posthog_telemetry)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../third_party/posthog-telemetry ${CMAKE_BINARY_DIR}/posthog-telemetry)
endif()
set(BUILD_UNITTESTS ${POSTHOG_BUILD_UNITTESTS_SAVED} CACHE BOOL "" FORCE)

# Add DuckDB httplib includes to posthog_telemetry target (it needs httplib.hpp for HTTP requests)
target_include_directories(posthog_telemetry PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../duckdb/third_party/
    ${CMAKE_CURRENT_SOURCE_DIR}/../duckdb/third_party/httplib
)

include_directories(src/include
                    ../duckdb-compat/include
                    ../duckdb/third_party/
                    ../duckdb/third_party/httplib
                    ../duckdb/third_party/miniz
                    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/posthog-telemetry/include
                    ${SAPNWRFC_HOME}/include
                    ${OPENSSL_INCLUDE_DIR}
)

add_yyjson_from_duckdb()

set(EXTENSION_SOURCES
      src/erpl_rfc_extension.cpp
      src/pragma_ping.cpp
      src/pragma_set_trace.cpp
      src/pragma_ini.cpp
      src/pragma_tunnel_deprecated.cpp
      src/sap_secret.cpp
      src/erpl_tracing.cpp
      src/sap_connection.cpp
      src/sap_luw.cpp
      src/sap_metadata_cache.cpp
      src/sap_rfc_unit.cpp
      src/sap_rfc_api.cpp
      src/sap_function.cpp
      src/sap_type_conversion.cpp
      src/sap_rfc.cpp
      src/sap_whole_rows.cpp
      src/duckdb_argument_helper.cpp
      src/duckdb_serialization_helper.cpp
      src/scanner_invoke.cpp
      src/scanner_unit.cpp
      src/scanner_show_groups.cpp
      src/scanner_show_functions.cpp
      src/scanner_describe_function.cpp
      src/scanner_show_tables.cpp
      src/scanner_describe_fields.cpp
      src/scanner_describe_references.cpp
      src/scanner_rfc_authorizations.cpp
      src/scanner_wire_trace.cpp
      src/scanner_read_table.cpp
      src/sap_storage.cpp
      src/sap_table_entry.cpp
      ${YYJSON_OBJECT_FILES}
      ${SAPNWRFC_LIB_OBJECTS}
)

# Build loadable extension
build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
set(PARAMETERS "-warnings")
build_loadable_extension(${TARGET_NAME} ${PARAMETERS} ${EXTENSION_SOURCES})

if(ERPL_PROTO_AVAILABLE)
      # So that building the extension -- or the unittest binary, which links it -- also
      # stages the shim. Without this only the `all` target would build it, and the SQL
      # suites build a narrower target than that.
      add_dependencies(${EXTENSION_NAME} erpl_proto_backend)
      add_dependencies(${LOADABLE_EXTENSION_NAME} erpl_proto_backend)
endif()

if(WIN32)
      default_win32_definitions(${EXTENSION_NAME})
      default_win32_definitions(${LOADABLE_EXTENSION_NAME})
endif()

if(UNIX AND NOT APPLE)
      default_linux_definitions(${EXTENSION_NAME})
      default_linux_definitions(${LOADABLE_EXTENSION_NAME})
endif()

if(UNIX AND APPLE)
      default_osx_definitions(${EXTENSION_NAME})
      default_osx_definitions(${LOADABLE_EXTENSION_NAME})
endif()

# The SAP SDK is deliberately NOT linked: both it and the erpl-proto shim export the same
# symbols, so the backend is opened with dlopen/RTLD_LOCAL at runtime instead. Only the
# headers are used at compile time. See src/sap_rfc_api.hpp.
target_link_libraries(${EXTENSION_NAME} ${OPENSSL_LIBRARIES} posthog_telemetry ${CMAKE_DL_LIBS})
target_link_libraries(${LOADABLE_EXTENSION_NAME} ${OPENSSL_LIBRARIES} posthog_telemetry ${CMAKE_DL_LIBS})

if(ERPL_RFC_PROTO_LINKED)
      # erpl-proto serves every Rfc* call from inside the binary; see sap_rfc_api.cpp.
      foreach(erpl_target ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
            target_compile_definitions(${erpl_target} PUBLIC ERPL_RFC_PROTO_LINKED)
            target_link_libraries(${erpl_target} ${ERPL_PROTO_LINKED_TARGET})
      endforeach()
endif()

if(ERPL_RFC_PROTO_ONLY)
      # erpl-proto's shim, loaded at runtime, is the only backend; see sap_rfc_api.cpp.
      foreach(erpl_target ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
            target_compile_definitions(${erpl_target} PUBLIC ERPL_RFC_PROTO_ONLY)
      endforeach()
endif()

if(APPLE)
      # DuckDB 2.0's httplib reads the macOS keychain (CoreFoundation + Security).
      # posthog_telemetry is linked with the keyword signature in its own CMakeLists,
      # and CMake forbids mixing signatures on one target, so it gets PUBLIC here;
      # the extension targets use the plain signature like the lines above.
      target_link_libraries(posthog_telemetry PUBLIC "-framework CoreFoundation" "-framework Security")
      foreach(erpl_target ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
            target_link_libraries(${erpl_target} "-framework CoreFoundation" "-framework Security")
      endforeach()
endif()

if(MINGW)
   target_link_libraries(${EXTENSION_NAME} -lcrypt32)
   target_link_libraries(${LOADABLE_EXTENSION_NAME} -lcrypt32)
endif()

if(${BUILD_UNITTESTS})
      add_subdirectory(test)
endif()

install(
  TARGETS ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
