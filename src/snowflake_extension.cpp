#include "duckdb/common/helper.hpp"
#define DUCKDB_EXTENSION_MAIN

#include "snowflake_extension.hpp"
// #include "snowflake_attach.hpp"
#include "storage/snowflake_storage.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>
#include <duckdb/parser/parsed_data/create_table_function_info.hpp>
#include "duckdb/function/table_function.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/common/vector_operations/ternary_executor.hpp"
#include "snowflake_secret_provider.hpp"
#include "snowflake_query_builder.hpp"
#include "snowflake_client_manager.hpp"
#include "snowflake_settings.hpp"

namespace duckdb {

// Forward declarations
TableFunction GetSnowflakeScanFunction();
void RegisterSnowflakeSecretType(DatabaseInstance &instance);

inline void SnowflakeVersionScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	auto val = Value("Snowflake Extension v0.7.0");
	result.SetValue(0, val);
}

//! Test-only: exposes SnowflakeQueryBuilder::BuildQuery as a scalar so
//! query_builder.test can assert Snowflake-correct identifier quoting on the
//! rendered SQL without needing a Snowflake table with lowercase columns.
inline void SnowflakeRenderPushdownQueryFun(DataChunk &args, ExpressionState &state, Vector &result) {
	TernaryExecutor::Execute<string_t, string_t, string_t, string_t>(
	    args.data[0], args.data[1], args.data[2], result,
	    [&](string_t table, string_t projection_csv, string_t filter_eq_column) {
		    auto rendered = snowflake::RenderPushdownQueryForTest(table.GetString(), projection_csv.GetString(),
		                                                          filter_eq_column.GetString());
		    return StringVector::AddString(result, rendered);
	    });
}

//! Test-only: as SnowflakeRenderPushdownQueryFun, with the filter constant as a
//! fourth argument, so query_builder.test can check how each type is written as a
//! Snowflake literal (issue #80). A LIST argument is an IN filter on its elements.
//! Errors as a pushed scan would if the constant cannot be pushed.
inline void SnowflakeRenderPushdownFilterFun(DataChunk &args, ExpressionState &state, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		auto table = args.data[0].GetValue(row);
		auto projection_csv = args.data[1].GetValue(row);
		auto filter_column = args.data[2].GetValue(row);
		if (table.IsNull() || projection_csv.IsNull() || filter_column.IsNull()) {
			result.SetValue(row, Value(LogicalType::VARCHAR));
			continue;
		}
		result.SetValue(
		    row, Value(snowflake::RenderPushdownQueryForTest(table.ToString(), projection_csv.ToString(),
		                                                     filter_column.ToString(), args.data[3].GetValue(row))));
	}
}

//! Test-only: several conditions on one filter column. `operators` and
//! `filter_values` are lists of the same length, at most 64 elements each.
inline void SnowflakeRenderPushdownFiltersFun(DataChunk &args, ExpressionState &state, Vector &result) {
	for (idx_t row = 0; row < args.size(); row++) {
		auto table = args.data[0].GetValue(row);
		auto projection_csv = args.data[1].GetValue(row);
		auto filter_column = args.data[2].GetValue(row);
		auto combine = args.data[3].GetValue(row);
		auto operators = args.data[4].GetValue(row);
		auto values = args.data[5].GetValue(row);
		if (table.IsNull() || projection_csv.IsNull() || filter_column.IsNull() || combine.IsNull() ||
		    operators.IsNull() || values.IsNull()) {
			result.SetValue(row, Value(LogicalType::VARCHAR));
			continue;
		}
		if (values.type().id() != LogicalTypeId::LIST) {
			throw InvalidInputException("snowflake_render_pushdown_filters: filter_values must be a LIST, not %s",
			                            values.type().ToString());
		}
		vector<string> operator_list;
		for (auto &op : ListValue::GetChildren(operators)) {
			operator_list.push_back(op.ToString());
		}
		result.SetValue(row, Value(snowflake::RenderPushdownFiltersForTest(
		                         table.ToString(), projection_csv.ToString(), filter_column.ToString(),
		                         combine.ToString(), operator_list, ListValue::GetChildren(values))));
	}
}

//! Builds the duckdb_functions() metadata for one of our functions (issue #67).
//! The bare RegisterFunction(ScalarFunction/TableFunction) overloads have nowhere
//! to put this, so each function is registered through its CreateXFunctionInfo
//! instead. `examples` follow DuckDB's convention: a bare expression for a scalar,
//! a full statement for a table function (a bare table-function call is a binder
//! error).
static FunctionDescription SnowflakeFunctionDescription(vector<string> parameter_names, string description,
                                                        string example) {
	FunctionDescription desc;
	desc.parameter_names = std::move(parameter_names);
	desc.description = std::move(description);
	desc.examples = {std::move(example)};
	desc.categories = {"snowflake"};
	return desc;
}

//! Registers through the info form. ALTER_ON_CONFLICT is what the bare overloads
//! set internally (extension_loader.cpp); the CreateInfo default is
//! ERROR_ON_CONFLICT, so leaving it out would change behavior on re-load.
template <class INFO, class FUNCTION>
static void RegisterWithDescription(ExtensionLoader &loader, FUNCTION function, FunctionDescription desc) {
	// duckdb_functions() reads parameter names from the signature first and
	// falls back to the description only when the signature has none.
	auto &signature = function.GetSignature();
	for (idx_t i = 0; i < desc.parameter_names.size() && i < signature.GetParameterCount(); i++) {
		signature.GetParameter(i).SetName(Identifier(desc.parameter_names[i]));
	}
	INFO info(std::move(function));
	info.descriptions.push_back(std::move(desc));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	loader.RegisterFunction(std::move(info));
}

// Compatibility layer for different DuckDB versions
static void LoadInternal(ExtensionLoader &loader) {
	// Register the custom Snowflake secret type
	RegisterSnowflakeSecretType(loader.GetDatabaseInstance());

	// Drain pooled ADBC connections when this database closes, not at process
	// exit (issue #69). Keyed per database: each DatabaseInstance has its own
	// object cache, and re-loading into the same database just replaces it.
	loader.GetDatabaseInstance().GetObjectCache().Put(snowflake::SnowflakePoolCloseGuard::ObjectType(),
	                                                  make_shared_ptr<snowflake::SnowflakePoolCloseGuard>());

	// Register SET-able session settings. Deliberately outside the ADBC_AVAILABLE
	// block below: the settings describe driver behavior, but they must exist (and
	// be inspectable via duckdb_settings()) on every build.
	snowflake::RegisterSnowflakeSettings(DBConfig::GetConfig(loader.GetDatabaseInstance()));

	// Register snowflake_version function using DuckDB 1.4 API
	auto snowflake_version_function =
	    ScalarFunction("snowflake_version", {}, LogicalType::VARCHAR, SnowflakeVersionScalarFun);
	RegisterWithDescription<CreateScalarFunctionInfo>(
	    loader, std::move(snowflake_version_function),
	    SnowflakeFunctionDescription({}, "Returns the version string of the Snowflake extension.",
	                                 "snowflake_version()"));

	// Test-only: render the SQL that pushdown would emit for a given table +
	// projection + (optional) single equality filter. Used by query_builder.test.
	auto snowflake_render_pushdown_query_function = ScalarFunction(
	    "snowflake_render_pushdown_query", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR},
	    LogicalType::VARCHAR, SnowflakeRenderPushdownQueryFun);
	RegisterWithDescription<CreateScalarFunctionInfo>(
	    loader, std::move(snowflake_render_pushdown_query_function),
	    SnowflakeFunctionDescription(
	        {"table_name", "projection_csv", "filter_eq_column"},
	        "Test helper: returns the SQL the pushdown planner would send to Snowflake for a table, a "
	        "comma-separated projection list and an optional single equality-filter column. Runs no query.",
	        "snowflake_render_pushdown_query('DB.SCHEMA.ORDERS', 'C_CUSTKEY,C_MKTSEGMENT', '')"));

	// Test-only: as snowflake_render_pushdown_query, with the filter constant as an
	// argument. Used by query_builder.test to check literal rendering offline.
	auto snowflake_render_pushdown_filter_function =
	    ScalarFunction("snowflake_render_pushdown_filter",
	                   {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::ANY},
	                   LogicalType::VARCHAR, SnowflakeRenderPushdownFilterFun);
	snowflake_render_pushdown_filter_function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	RegisterWithDescription<CreateScalarFunctionInfo>(
	    loader, std::move(snowflake_render_pushdown_filter_function),
	    SnowflakeFunctionDescription(
	        {"table_name", "projection_csv", "filter_column", "filter_value"},
	        "Test helper: returns the SQL the pushdown planner would send to Snowflake for an equality filter on "
	        "filter_column with filter_value as the constant (a list value is an IN filter). Errors if the filter "
	        "cannot be pushed. Runs no query.",
	        "snowflake_render_pushdown_filter('DB.SCHEMA.T', 'TS', 'TS', TIMESTAMPTZ '2026-01-01 00:00:00+00')"));

	// Test-only: several conditions on one column, combined as DuckDB's optimizer
	// pushes them (AND: separate filters, as for a LIKE prefix range; OR: one
	// optional filter, as for an OR clause). Used by query_builder.test.
	auto snowflake_render_pushdown_filters_function =
	    ScalarFunction("snowflake_render_pushdown_filters",
	                   {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR,
	                    LogicalType::LIST(LogicalType::VARCHAR), LogicalType::ANY},
	                   LogicalType::VARCHAR, SnowflakeRenderPushdownFiltersFun);
	snowflake_render_pushdown_filters_function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	// Invalid arguments raise an InvalidInputException, which DuckDB turns into an
	// internal error unless the function is marked as fallible
	snowflake_render_pushdown_filters_function.SetFallible();
	RegisterWithDescription<CreateScalarFunctionInfo>(
	    loader, std::move(snowflake_render_pushdown_filters_function),
	    SnowflakeFunctionDescription(
	        {"table_name", "projection_csv", "filter_column", "combine", "operators", "filter_values"},
	        "Test helper: returns the SQL the pushdown planner would send to Snowflake for several conditions on "
	        "filter_column. combine is 'AND' (one filter per condition) or 'OR' (one optional filter). Errors if "
	        "a required filter cannot be pushed. Runs no query.",
	        "snowflake_render_pushdown_filters('DB.SCHEMA.T', 'S', 'S', 'AND', ['>=', '<'], ['abc', 'abd'])"));

#ifdef ADBC_AVAILABLE
	// Register snowflake_scan table function (only available when ADBC is
	// available)
	auto snowflake_scan_function = GetSnowflakeScanFunction();
	RegisterWithDescription<CreateTableFunctionInfo>(
	    loader, std::move(snowflake_scan_function),
	    SnowflakeFunctionDescription(
	        {"query", "profile"},
	        "Runs a SQL statement on Snowflake exactly as written and returns its result as a table. "
	        "profile is the name of a Snowflake secret created with CREATE SECRET (TYPE snowflake).",
	        "SELECT * FROM snowflake_query('SELECT 1', 'my_snowflake_secret');"));

	// Register storage extension (only available when ADBC is available)
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	StorageExtension::Register(config, "snowflake", make_shared_ptr<snowflake::SnowflakeStorageExtension>());
#else
	// ADBC not available - register a placeholder function that throws an error
	auto snowflake_scan_function =
	    TableFunction("snowflake_scan", {}, [](ClientContext &context, TableFunctionInput &data, DataChunk &output) {
		    throw NotImplementedException("snowflake_scan is not available on this "
		                                  "platform (ADBC driver not supported)");
	    });
	loader.RegisterFunction(std::move(snowflake_scan_function));
#endif
}

void SnowflakeExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}
std::string SnowflakeExtension::Name() {
	return "snowflake";
}

std::string SnowflakeExtension::Version() const {
#ifdef EXT_VERSION_SNOWFLAKE
	return EXT_VERSION_SNOWFLAKE;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_EXTENSION_API void snowflake_init(duckdb::DatabaseInstance &db) {
	duckdb::ExtensionLoader loader(db, "snowflake");
	duckdb::LoadInternal(loader);
}

DUCKDB_EXTENSION_API const char *snowflake_version() {
	return duckdb::DuckDB::LibraryVersion();
}

// C++ extension entry point, used by both the loadable and the static build
DUCKDB_CPP_EXTENSION_ENTRY(snowflake, loader) {
	duckdb::LoadInternal(loader);
}
}

#ifndef DUCKDB_EXTENSION_MAIN
#error DUCKDB_EXTENSION_MAIN not defined
#endif
