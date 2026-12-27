#pragma once

#include <set>

#include "duckdb.hpp"
#include "sap_rfc_api.hpp"

#include "sap_connection.hpp"
#include "sap_type_conversion.hpp"

namespace duckdb {

void SetRfcStrictTypeCheck(bool strict);
bool GetRfcStrictTypeCheck();

    class IConvertToSqlLiteral
    {
        public:
            virtual std::string ToSqlLiteral() = 0;
    };

    class RfcType; // forward declaration
    class RfcInvocation; // forward declaration
    class RfcFunction; // forward declaration
    class RfcResultSet; // forward declaration

    class RfcFieldDesc : public IConvertToSqlLiteral {
        public:
            RfcFieldDesc(const RFC_FIELD_DESC& handle);
            virtual ~RfcFieldDesc();

            std::string GetName() const;
            std::shared_ptr<RfcType> GetRfcType() const;
            std::string GetRfcTypeAsString() const;
            unsigned int GetLength() const;
            unsigned int GetDecimals() const;

            virtual std::string ToSqlLiteral();

        private:
            RFC_FIELD_DESC _desc_handle;
            std::shared_ptr<RfcType> _type;
    };

    /**
     * @brief A wrapper class for the RFC_TYPE_DESC_HANDLE structure.
     * 
     * This class wraps the RFC_TYPE_DESC_HANDLE structure used in the SAP NWRFC SDK.
     * It manages the lifetime of the typeDescHandle and provides convenient
     * member functions for accessing the type description data.
     */
    class RfcType : public IConvertToSqlLiteral
    {
        public:
            RfcType(const RFCTYPE rfc_type, const RFC_TYPE_DESC_HANDLE handle) : RfcType(rfc_type, handle, 0, 0) {};
            RfcType(const RFCTYPE rfc_type, const RFC_TYPE_DESC_HANDLE handle, const unsigned int length, const unsigned int decimals);
            virtual ~RfcType();

            bool IsComplexType() const;
            std::string GetName() const;
            unsigned int GetLength() const;
            unsigned int GetDecimals() const;
            std::vector<RfcFieldDesc> GetFieldInfos();
            RfcFieldDesc GetFieldInfo(std::string name);
            RfcFieldDesc GetFieldInfo(unsigned int index);
            LogicalTypeId GetCompatibleDuckDbType();
            LogicalType CreateDuckDbType();
            bool IsCompatibleType(const LogicalTypeId type);
            void AdaptValue(RfcInvocation &invocation, string &arg_name, Value &arg_value);
            void AdaptValue(DATA_CONTAINER_HANDLE &container_handle, string &arg_name, Value &arg_value);
            Value ConvertRfcValue(RfcInvocation &invocation, string &field_name);
            Value ConvertRfcValue(std::shared_ptr<RfcInvocation> invocation, string &field_name);
            // Reads `field_name` directly from an already-positioned SDK
            // container (a structure/row handle), reusing the exact same
            // per-type conversion as ConvertRfcValue.  Used by the read-table
            // column scanner to stream rows straight from the SDK result
            // table without materialising the whole batch as duckdb::Value.
            Value ConvertRfcValueFromContainer(DATA_CONTAINER_HANDLE container_handle, const std::string &field_name);
            Value ConvertCsvValue(const Value &csv_value) const;

            virtual std::string ToSqlLiteral();

        private:
            RFCTYPE _rfc_type;
            RFC_TYPE_DESC_HANDLE _handle;
            unsigned int _length;
            unsigned int _decimals;
            bool _conversion_exit = false;
            std::vector<RfcFieldDesc> _field_infos;

            child_list_t<LogicalType> CreateDuckDbTypesForRfcStruct();
            
            void AdaptStructure(RFC_STRUCTURE_HANDLE &structure_handle, string &arg_name, Value &arg_value);
            void AdaptTable(RFC_TABLE_HANDLE &table_handle, string &arg_name, Value &arg_value);

            Value ConvertRfcValue(RFC_FUNCTION_HANDLE &function_handle, string &field_name);
            Value ConvertRfcStruct(RFC_STRUCTURE_HANDLE &struct_handle);
            Value ConvertRfcTable(RFC_TABLE_HANDLE &table_handle);
            // Converts one row against a STRUCT LogicalType the caller built once for the
            // whole table, instead of deriving (and storing) a fresh one per row.
            Value ConvertRfcStruct(RFC_STRUCTURE_HANDLE &struct_handle, const LogicalType &struct_type);

        public:
            bool IsStringType() const;
            RFCTYPE GetTypeId() const { return _rfc_type; }
            // Whether the column's domain has a conversion exit (SDURA, FLTPD, ...).
            // Known for table columns, from DFIES.
            void SetConversionExit() { _conversion_exit = true; }
            bool HasConversionExit() const { return _conversion_exit; }
            // The row type of a TABLES parameter -- public so a caller that defers the
            // conversion can still declare the right (empty) LIST type for it.
            LogicalType CreateDuckDbTypeForRfcTable();

            static RfcType FromTypeName(const std::string &type_name);
            static RfcType FromTypeName(const std::string &type_name, const unsigned int length, const unsigned int decimals);
            static bool IsKnownDataType(const std::string &type_name);
    };


    /**
     * @brief A wrapper class for the RFC_PARAMETER_DESC structure.
     * 
     * This class wraps the RFC_PARAMETER_DESC structure used in the SAP NWRFC SDK.
     * It manages the lifetime of the typeDescHandle and provides convenient
    * member functions for accessing the parameter description data.
    */
    class RfcFunctionParameterDesc
    {
        public:
            RfcFunctionParameterDesc(const RFC_PARAMETER_DESC& sap_desc);
            ~RfcFunctionParameterDesc();

            std::string GetName() const;
            std::shared_ptr<RfcType> GetRfcType() const;
            RFCTYPE GetRfcTypeAsEnum() const;
            std::string GetRfcTypeAsString() const;
            RFC_DIRECTION GetDirection() const;
            std::string GetDirectionAsString() const;
            std::string GetDefaultValue() const;
            std::string GetDescription() const;
            unsigned int GetLength() const;
            unsigned int GetDecimals() const;
            bool IsOptional() const;

        private:
            RFC_PARAMETER_DESC _desc_handle;
            std::shared_ptr<RfcType> _type;
    };

    /**
     * @brief A wrapper class for the RFC_FUNCTION_DESC_HANDLE structure.
    */
    class RfcFunction : public std::enable_shared_from_this<RfcFunction>
    {
        public:
            RfcFunction(std::shared_ptr<RfcConnection> &connection, std::string function_name);
            RfcFunction(std::string function_name, RFC_FUNCTION_DESC_HANDLE desc_handle,
                        std::shared_ptr<RfcConnection> connection = nullptr);
            ~RfcFunction() noexcept;

            RFC_FUNCTION_DESC_HANDLE GetDescriptionHandle() const;

            std::string GetName();
            std::vector<RfcFunctionParameterDesc> GetParameterInfos();
            RfcFunctionParameterDesc GetParameterInfo(std::string name);
            // Names of all parameters (any direction) the target system defines
            // for this function. Used to skip optional import parameters that a
            // given SAP release does not expose.
            std::set<std::string> GetParameterNames();
            std::vector<LogicalType> GetResultTypes();
            std::vector<string> GetResultNames();
            std::vector<RfcFunctionParameterDesc> GetResultInfos();
            RfcFunctionParameterDesc GetResultInfo(std::string name);
            RfcFunctionParameterDesc GetResultInfo(unsigned int col_idx);

            std::shared_ptr<RfcConnection> GetConnection() const;
            std::shared_ptr<RfcInvocation> BeginInvocation(std::vector<Value> &arguments);
            std::shared_ptr<RfcInvocation> BeginInvocation();

        private:
            std::string _function_name;
            std::vector<RfcFunctionParameterDesc> _param_infos;
            std::shared_ptr<RfcConnection> _connection;
            RFC_FUNCTION_DESC_HANDLE _desc_handle;

    };

    
    class RfcInvocationAdapter {
        public:
            RfcInvocationAdapter(RfcInvocation &invocation);
            virtual ~RfcInvocationAdapter();
            virtual void Adapt(std::vector<RfcFunctionParameterDesc> parameter_infos, std::vector<Value> &arguments) = 0;

        protected:
            RfcInvocation &_invocation;
    };

    class RfcInvocationPositionalAdapter : public RfcInvocationAdapter {
        public:
            RfcInvocationPositionalAdapter(RfcInvocation &invocation);
            void Adapt(std::vector<RfcFunctionParameterDesc> parameter_infos, std::vector<Value> &arguments) override;
    };

    class RfcInvocationNamedAdapter : public RfcInvocationAdapter {
        public:
            RfcInvocationNamedAdapter(RfcInvocation &invocation);
            void Adapt(std::vector<RfcFunctionParameterDesc> parameter_infos, std::vector<Value> &arguments) override;

        private:
            void AdaptChildValue(std::vector<RfcFunctionParameterDesc> parameter_infos, std::string &arg_name, Value &arg_value);
    };


    /** 
     * @brief A class taking a `RfcFunction` and adapting a vector of duckdb as its arguments. Furtheron helping to stream results.
    */
    class RfcInvocation : public std::enable_shared_from_this<RfcInvocation> 
    {
        public:
            RfcInvocation(std::shared_ptr<RfcFunction> function, std::vector<Value> &arguments);
            ~RfcInvocation() noexcept;

            std::shared_ptr<RfcFunction> GetFunction() const;
            std::shared_ptr<RfcConnection> GetConnection() const;
            std::shared_ptr<RfcResultSet> Invoke(std::string path);
            std::shared_ptr<RfcResultSet> Invoke();
            // Executes the RFC call (RfcInvoke) without materialising a
            // RfcResultSet.  Callers that stream results straight from the
            // SDK handles use this together with GetFunctionHandle().
            void Execute();

            void DeactivateResult(std::string &param_name);
            void DeactivateResult(unsigned int col_idx);
            void DeactivateResult(RfcFunctionParameterDesc &param_desc);
            void DeactivateResult(std::vector<std::string> &param_names);
            void DeactivateResult(std::vector<unsigned int> &col_idxs);
            void SelectResultAndDeactivateOthers(std::string &param_name);
            void SelectResultAndDeactivateOthers(unsigned int col_idx);
            void SelectResultAndDeactivateOthers(RfcFunctionParameterDesc &param_desc);
            void SelectResultAndDeactivateOthers(std::vector<std::string> &param_names);
            void SelectResultAndDeactivateOthers(std::vector<unsigned int> &col_idxs);

            RFC_FUNCTION_HANDLE GetFunctionHandle() const;
            DATA_CONTAINER_HANDLE GetDataContainerHandle() const;

        private:
            bool IsAdaptByPosition(std::vector<Value> &arguments);
            RFC_FUNCTION_HANDLE CreateRfcFunctionHandle(std::shared_ptr<RfcFunction> function);
            std::unique_ptr<RfcInvocationAdapter> CreateRfcInvocationAdapter(std::vector<Value> &arguments);

            std::shared_ptr<RfcFunction> _function;
            std::vector<Value> _arguments;
            RFC_FUNCTION_HANDLE _handle;
    };


    /**
     * @brief A class taking a `RfcInvocation` and streaming its results back.
    */
    class RfcResultSet {
        public: 
            RfcResultSet(std::shared_ptr<RfcInvocation> invocation, std::string path);
            // `deferred_table_params` names TABLES parameters that must NOT be converted
            // into a duckdb::Value tree.  Their Value comes back as an empty LIST of the
            // right type; the caller reads the rows straight off the SDK handle with
            // GetResultTableHandle() instead.  This exists so a very large table can be
            // streamed rather than boxed -- see issue #120.
            RfcResultSet(std::shared_ptr<RfcInvocation> invocation, std::string path,
                         std::set<std::string> deferred_table_params);

            std::shared_ptr<RfcInvocation> GetInvocation() const;
            std::shared_ptr<RfcFunction> GetFunction() const;

            std::vector<LogicalType> GetResultTypes();
            std::vector<string> GetResultNames();

            unsigned int FetchNextResult(DataChunk &output);
            unsigned int FetchNextResult(DataChunk &output, std::vector<std::string> selected_fields);
            bool HasMoreResults();
            Value GetResultValue();
            Value GetResultValue(unsigned int col_idx);
            Value GetResultValue(std::string col_name);

            unsigned int TotalRows();
            bool IsTabularResult();

            // Raw SDK access to a deferred TABLES parameter.  Only valid for a parameter
            // named in `deferred_table_params`: for anything else the rows have already
            // been converted and the handle's lifetime is not something the caller can
            // reason about, so both throw rather than hand out a trap.  The returned
            // handle is owned by the invocation and stays valid exactly as long as this
            // RfcResultSet is alive.
            RFC_TABLE_HANDLE GetResultTableHandle(const std::string &param_name) const;
            unsigned int GetResultTableRowCount(const std::string &param_name) const;
            // Row type of a deferred TABLES parameter, so the caller can convert
            // individual fields off the row handle with ConvertRfcValueFromContainer().
            std::shared_ptr<RfcType> GetResultTableRowType(const std::string &param_name) const;

            std::string ToSQLString();

            // The result schema (names, types) of a call of `function` whose result is
            // selected by `path`, read from the function's metadata alone: nothing is
            // invoked. It is exactly the schema of the RfcResultSet the call returns, so a
            // table function can bind without calling SAP (see scanner_invoke.cpp).
            static std::pair<std::vector<std::string>, std::vector<LogicalType>> InferResultSchema(
                RfcFunction &function, const std::string &path);

            static std::shared_ptr<RfcResultSet> InvokeFunction(
                std::shared_ptr<RfcFunction> func,
                std::vector<Value> &function_arguments,
                std::string result_path
            );

            static std::shared_ptr<RfcResultSet> InvokeFunction(
                std::shared_ptr<RfcConnection> connection,
                std::string function_name,
                std::vector<Value> &function_arguments,
                std::string result_path
            );

            static std::shared_ptr<RfcResultSet> InvokeFunction(
                std::shared_ptr<RfcConnection> connection,
                std::string function_name,
                std::vector<Value> &function_arguments,
                std::string result_path,
                std::set<std::string> deferred_table_params
            );

            static std::shared_ptr<RfcResultSet> InvokeFunction(
                std::shared_ptr<RfcConnection> connection,
                std::string function_name,
                std::vector<Value> &function_arguments
            );

            static std::shared_ptr<RfcResultSet> InvokeFunction(
                std::shared_ptr<RfcConnection> connection,
                std::string function_name
            );

            // The rows of a path-selected table as one list per column; a table whose
            // lines have no fields is one column, and no path leads into it.
            static std::vector<Value> PivotTable(const Value &table, const std::vector<std::string> &tokens);

        private:
            std::shared_ptr<RfcInvocation> _invocation;
            std::string _path;
            std::vector<std::string> _result_names;
            std::vector<LogicalType> _result_types;
            std::vector<Value> _result_data;
            std::set<std::string> _deferred_table_params;
            unsigned int _total_rows;
            unsigned int _current_row_idx;
            
            static std::vector<LogicalType> ExtractResultTypes(std::vector<RfcFunctionParameterDesc> &param_infos);
            static std::vector<LogicalType> ExtractResultTypes(std::vector<RfcFieldDesc> &field_infos);
            static std::vector<std::string> ExtractResultNames(std::vector<RfcFunctionParameterDesc> &param_infos);
            static std::vector<std::string> ExtractResultNames(std::vector<RfcFieldDesc> &field_infos);

            std::vector<Value> ConvertValuesAndSelectPath(std::string path);
            std::vector<Value> ConvertResultValues(std::vector<RfcFunctionParameterDesc> &param_infos);
            Value ConvertSingleResultValue(RfcFunctionParameterDesc &param_info);
            std::vector<Value> ConvertValuesFromStruct(Value &container_value, std::vector<std::string> tokens);
            std::vector<Value> ConvertValuesFromList(Value &container_value, std::vector<std::string> tokens);

            bool MapColumnsByFieldSelection(std::vector<std::string> &selected_fields, unsigned src_col_idx, unsigned int &tgt_col_idx);
            unsigned int FetchNextTabularResult(DataChunk &output, unsigned int src_col_idx, unsigned int tgt_col_idx);
    };

    struct RfcFunctionBindData : public TableFunctionData
    {
        RfcFunctionBindData();
        RfcFunctionBindData(std::vector<std::string> selected_fields);
        RfcFunctionBindData(std::vector<std::tuple<std::string, std::string>> selected_fields);

        std::shared_ptr<RfcInvocation> invocation;
        std::shared_ptr<RfcResultSet> result_set;

        std::vector<std::string> GetFieldNames();
        std::vector<std::string> GetResultNames();
        std::vector<LogicalType> GetResultTypes();

        bool HasMoreResults();
        unsigned int FetchNextResult(DataChunk &output);

        private:
            std::vector<std::tuple<std::string, std::string>> _selected_fields_with_alias;

            static std::vector<std::tuple<std::string, std::string>> WithDefaultAlias(std::vector<std::string> &selected_fields);
    };


} // namespace duckdb