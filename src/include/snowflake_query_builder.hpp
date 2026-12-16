#pragma once

#include "duckdb.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/storage/table/scan_state.hpp"

namespace duckdb {
namespace snowflake {

//! SnowflakeQueryBuilder: writes the Snowflake SELECT for an ATTACH scan with
//! filter and projection pushdown.
//!
//!   DuckDB optimizer → TableFilterSet (bound filters) + projected column names
//!                                     ↓
//!   SELECT <columns> FROM <table> WHERE <filter> AND <filter> ...
//!
//! The text is written directly as Snowflake SQL. DuckDB's own SQL serializer is
//! not used: it writes identifiers and constants with DuckDB rules (case, type
//! names, escapes), and Snowflake reads those differently.
class SnowflakeQueryBuilder {
public:
	//! Build a complete SELECT query
	//! Input:
	//!   - table_name: Qualified table name (e.g., "database.schema.table")
	//!   - projection_columns: Columns to select (empty = SELECT *)
	//!   - filter_set: DuckDB's pre-parsed filters
	//!   - column_names: Maps column indices to names
	//! Output: Snowflake SQL text
	static string BuildQuery(const string &table_name, const vector<string> &projection_columns,
	                         TableFilterSet *filter_set, const vector<string> &column_names);

private:
	//! Build the WHERE condition from DuckDB filters.
	//! Returns an empty string if there is no filter to push.
	static string BuildWhereCondition(TableFilterSet *filter_set, const vector<string> &column_names);

	//! Write a bound filter expression on one column as a Snowflake condition.
	//! `column_sql` is the column's quoted Snowflake identifier. Returns an empty
	//! string if the expression cannot be written as Snowflake SQL.
	static string TransformFilterExpression(const Expression &expr, const string &column_sql);

	//! True if the filter is an internal filter (optional, dynamic, ...), or an
	//! AND of only internal filters. Internal filters only prune rows, so they
	//! can be dropped without a change to the result.
	static bool IsInternalOnly(const Expression &expr);
};

//! Quote a Snowflake identifier when its characters or case would otherwise
//! make Snowflake's parser fold it to uppercase or reject it. Snowflake's
//! unquoted-identifier rules: first char A-Z or _, subsequent A-Z, 0-9, _, $.
//! Anything else (including lowercase), and any Snowflake reserved keyword,
//! gets wrapped in double quotes with internal quotes escaped by doubling.
string QuoteSnowflakeIdentifier(const string &name);

//! True if a filter constant of this type has a Snowflake literal form that
//! RenderSnowflakeLiteral can write.
bool SnowflakeLiteralTypeSupported(const LogicalType &type);

//! Write a filter constant as a Snowflake SQL literal. DuckDB's own SQL text
//! uses DuckDB type names (TIMESTAMPTZ_NS, TIMESTAMP_NS, BLOB) that Snowflake
//! rejects (issue #80). Returns false if the value has no Snowflake form with
//! the same meaning (for example infinity, NaN, or a BC date): the filter is
//! then not pushed.
bool RenderSnowflakeLiteral(const Value &value, string &out);

//! Test-only: render the SQL that SnowflakeQueryBuilder::BuildQuery would emit
//! for a given table, projection list (comma-separated), and optional single
//! equality filter on one of the projected columns. Lets query_builder.test
//! assert Snowflake-correct identifier quoting without a live Snowflake table
//! that has lowercase column names.
string RenderPushdownQueryForTest(const string &table_name, const string &projection_csv,
                                  const string &filter_eq_column);

//! Test-only: as above, with `filter_value` as the filter constant. A LIST value
//! is an IN filter on its elements. Throws as BuildQuery does if the filter
//! cannot be pushed.
string RenderPushdownQueryForTest(const string &table_name, const string &projection_csv,
                                  const string &filter_eq_column, const Value &filter_value);

//! Test-only: as above, with several conditions on the one filter column.
//! `operators[i]` is "=", "<>", "<", "<=", ">", ">=", "IS NULL" or "IS NOT NULL",
//! and `values[i]` is its constant. The filters have the shapes DuckDB's optimizer
//! pushes into a scan:
//! - combine "AND": each condition is a separate table filter on the column, as
//!   for the range that DuckDB derives from LIKE 'abc%' or starts_with.
//! - combine "OR": one optional filter over an OR of the conditions, as for an OR
//!   clause on one column. DuckDB keeps the OR filter above the scan.
string RenderPushdownFiltersForTest(const string &table_name, const string &projection_csv, const string &filter_column,
                                    const string &combine, const vector<string> &operators,
                                    const vector<Value> &values);

} // namespace snowflake
} // namespace duckdb
