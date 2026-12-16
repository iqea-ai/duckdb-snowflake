#include "snowflake_query_builder.hpp"

#include <cmath>
#include "snowflake_debug.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/table_filter_set.hpp"

namespace duckdb {
namespace snowflake {

//! Snowflake's reserved and limited keywords
//! (https://docs.snowflake.com/en/sql-reference/reserved-keywords), without the
//! eight whose only restriction is in SHOW commands (ACCOUNT, CONNECTION,
//! DATABASE, GSCLUSTER, ISSUE, ORGANIZATION, SCHEMA, VIEW). A bare keyword in a
//! query is a syntax error (ORDER, SELECT, ...) or a value (NULL, TRUE, FALSE)
//! instead of a column reference.
static bool IsSnowflakeReservedKeyword(const string &name) {
	static const case_insensitive_set_t KEYWORDS = {"ALL",
	                                                "ALTER",
	                                                "AND",
	                                                "ANY",
	                                                "AS",
	                                                "BETWEEN",
	                                                "BY",
	                                                "CASE",
	                                                "CAST",
	                                                "CHECK",
	                                                "COLUMN",
	                                                "CONNECT",
	                                                "CONSTRAINT",
	                                                "CREATE",
	                                                "CROSS",
	                                                "CURRENT",
	                                                "CURRENT_DATE",
	                                                "CURRENT_TIME",
	                                                "CURRENT_TIMESTAMP",
	                                                "CURRENT_USER",
	                                                "DELETE",
	                                                "DISTINCT",
	                                                "DROP",
	                                                "ELSE",
	                                                "EXISTS",
	                                                "FALSE",
	                                                "FOLLOWING",
	                                                "FOR",
	                                                "FROM",
	                                                "FULL",
	                                                "GRANT",
	                                                "GROUP",
	                                                "HAVING",
	                                                "ILIKE",
	                                                "IN",
	                                                "INCREMENT",
	                                                "INNER",
	                                                "INSERT",
	                                                "INTERSECT",
	                                                "INTO",
	                                                "IS",
	                                                "JOIN",
	                                                "LATERAL",
	                                                "LEFT",
	                                                "LIKE",
	                                                "LOCALTIME",
	                                                "LOCALTIMESTAMP",
	                                                "MINUS",
	                                                "NATURAL",
	                                                "NOT",
	                                                "NULL",
	                                                "OF",
	                                                "ON",
	                                                "OR",
	                                                "ORDER",
	                                                "QUALIFY",
	                                                "REGEXP",
	                                                "REVOKE",
	                                                "RIGHT",
	                                                "RLIKE",
	                                                "ROW",
	                                                "ROWS",
	                                                "SAMPLE",
	                                                "SELECT",
	                                                "SET",
	                                                "SOME",
	                                                "START",
	                                                "TABLE",
	                                                "TABLESAMPLE",
	                                                "THEN",
	                                                "TO",
	                                                "TRIGGER",
	                                                "TRUE",
	                                                "TRY_CAST",
	                                                "UNION",
	                                                "UNIQUE",
	                                                "UPDATE",
	                                                "USING",
	                                                "VALUES",
	                                                "WHEN",
	                                                "WHENEVER",
	                                                "WHERE",
	                                                "WINDOW",
	                                                "WITH"};
	return KEYWORDS.find(name) != KEYWORDS.end();
}

string QuoteSnowflakeIdentifier(const string &name) {
	if (name.empty()) {
		return name;
	}
	auto is_first_ok = [](char c) {
		return (c >= 'A' && c <= 'Z') || c == '_';
	};
	auto is_rest_ok = [](char c) {
		return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
	};
	bool needs_quotes = !is_first_ok(name[0]) || IsSnowflakeReservedKeyword(name);
	for (size_t i = 1; !needs_quotes && i < name.size(); ++i) {
		if (!is_rest_ok(name[i])) {
			needs_quotes = true;
		}
	}
	if (!needs_quotes) {
		return name;
	}
	string out;
	out.reserve(name.size() + 2);
	out += '"';
	for (char ch : name) {
		if (ch == '"') {
			out += '"';
		}
		out += ch;
	}
	out += '"';
	return out;
}

//! Split a dotted identifier path on '.' boundaries while keeping quoted
//! identifiers ("a.b.c") intact.
static vector<string> SplitDottedIdentifier(const string &name) {
	vector<string> out;
	string current;
	bool in_quotes = false;
	for (size_t i = 0; i < name.size(); ++i) {
		char ch = name[i];
		if (ch == '"') {
			// Doubled quote inside a quoted identifier is an escaped quote.
			if (in_quotes && i + 1 < name.size() && name[i + 1] == '"') {
				current += ch;
				current += name[i + 1];
				++i;
				continue;
			}
			in_quotes = !in_quotes;
			current += ch;
		} else if (ch == '.' && !in_quotes) {
			out.push_back(current);
			current.clear();
		} else {
			current += ch;
		}
	}
	out.push_back(current);
	return out;
}

//! If the part is wrapped in double quotes, strip the outer quotes and
//! collapse doubled internal "" back to a single ". Otherwise return as-is.
static string UnquoteSnowflakeIdentifier(const string &part) {
	if (part.size() < 2 || part.front() != '"' || part.back() != '"') {
		return part;
	}
	string out;
	out.reserve(part.size() - 2);
	for (size_t i = 1; i + 1 < part.size(); ++i) {
		if (part[i] == '"' && i + 2 < part.size() && part[i + 1] == '"') {
			out += '"';
			++i;
		} else {
			out += part[i];
		}
	}
	return out;
}

//! Re-quote each dotted segment of a (possibly already-quoted) identifier
//! path per Snowflake's rules.
static string RequoteDottedIdentifier(const string &name) {
	auto parts = SplitDottedIdentifier(name);
	for (auto &p : parts) {
		p = QuoteSnowflakeIdentifier(UnquoteSnowflakeIdentifier(p));
	}
	return StringUtil::Join(parts, ".");
}

string SnowflakeQueryBuilder::BuildQuery(const string &table_name, const vector<string> &projection_columns,
                                         TableFilterSet *filter_set, const vector<string> &column_names) {
	// Every identifier goes through QuoteSnowflakeIdentifier: Snowflake folds
	// unquoted identifiers to uppercase, so a lowercase or mixed-case name must be
	// quoted to keep its exact case (issue #38).
	auto split_parts = SplitDottedIdentifier(table_name);
	if (split_parts.empty() || (split_parts.size() == 1 && split_parts[0].empty())) {
		throw InvalidInputException("Invalid table name format: %s", table_name);
	}

	string sql = "SELECT ";
	if (projection_columns.empty()) {
		sql += "*";
	} else {
		for (idx_t i = 0; i < projection_columns.size(); i++) {
			if (i > 0) {
				sql += ", ";
			}
			sql += QuoteSnowflakeIdentifier(projection_columns[i]);
		}
	}
	sql += " FROM " + RequoteDottedIdentifier(table_name);

	auto where_condition = BuildWhereCondition(filter_set, column_names);
	if (!where_condition.empty()) {
		sql += " WHERE " + where_condition;
	}
	return sql;
}

//! Join conditions as "(a AND b AND c)"; a single condition is returned as is.
static string CombineConditions(const string &op, const vector<string> &conditions) {
	if (conditions.size() == 1) {
		return conditions[0];
	}
	return "(" + StringUtil::Join(conditions, " " + op + " ") + ")";
}

string SnowflakeQueryBuilder::BuildWhereCondition(TableFilterSet *filter_set, const vector<string> &column_names) {
	if (!filter_set || !filter_set->HasFilters()) {
		return string();
	}

	vector<string> conditions;
	for (const auto &entry : *filter_set) {
		idx_t column_idx = entry.GetIndex().GetIndex();
		const auto &filter = entry.Filter();

		if (column_idx >= column_names.size()) {
			throw InternalException("Filter column index %llu out of range (have %llu columns)", column_idx,
			                        column_names.size());
		}

		const string &column_name = column_names[column_idx];
		auto &expr = ExpressionFilter::GetExpressionFilter(filter, "SnowflakeQueryBuilder::BuildWhereCondition").expr;
		auto condition = TransformFilterExpression(*expr, QuoteSnowflakeIdentifier(column_name));
		if (!condition.empty()) {
			conditions.push_back(std::move(condition));
			continue;
		}
		// DuckDB removes a pushed filter from the plan and does not apply it again.
		// Only internal filters (optional, dynamic) may be dropped: they only prune rows.
		if (!IsInternalOnly(*expr)) {
			throw NotImplementedException("Filter '%s' on column '%s' is not supported for Snowflake pushdown. "
			                              "To use this query, disable pushdown with: ATTACH '' AS name (TYPE "
			                              "snowflake, ..., enable_pushdown false)",
			                              expr->ToString(), column_name);
		}
		DPRINT("Skipping internal filter on column '%s'\n", column_name.c_str());
	}

	if (conditions.empty()) {
		return string();
	}
	return CombineConditions("AND", conditions);
}

static bool IsInternalFilterFunction(const Expression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	       TableFilterFunctions::IsTableFilterFunction(expr.Cast<BoundFunctionExpression>().Function());
}

bool SnowflakeQueryBuilder::IsInternalOnly(const Expression &expr) {
	if (IsInternalFilterFunction(expr)) {
		return true;
	}
	if (expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND) {
		return false;
	}
	for (auto &child : expr.Cast<BoundConjunctionExpression>().GetChildren()) {
		if (!IsInternalOnly(*child)) {
			return false;
		}
	}
	return true;
}

//! The filter subject is the scanned column itself
static bool IsColumnSubject(const Expression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::BOUND_REF ||
	       expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
}

bool SnowflakeLiteralTypeSupported(const LogicalType &type) {
	if (type.IsJSONType()) {
		// Snowflake has no JSON type, and it compares VARIANT values, not their text
		return false;
	}
	switch (type.id()) {
	case LogicalTypeId::SQLNULL:
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return true;
	default:
		// TIME_TZ, INTERVAL, UUID, GEOMETRY, nested types, ...: no Snowflake
		// literal with the same comparison semantics
		return false;
	}
}

//! Quote a string as a Snowflake single-quoted literal. Returns false for a
//! string with a NUL character: the query text is passed to the driver as a
//! C string.
static bool QuoteSnowflakeString(const string &str, string &out) {
	out = "'";
	for (char ch : str) {
		if (ch == '\0') {
			return false;
		}
		if (ch == '\'' || ch == '\\') {
			out += ch;
		}
		out += ch;
	}
	out += "'";
	return true;
}

//! Snowflake's DATE, TIME and TIMESTAMP types accept years 1 to 9999
static bool SnowflakeYearInRange(int32_t year) {
	return year >= 1 && year <= 9999;
}

//! "YYYY-MM-DD", or false if the date has no Snowflake form (infinity, BC, year > 9999)
static bool FormatDate(date_t date, string &out) {
	if (!Value::IsFinite(date)) {
		return false;
	}
	int32_t year, month, day;
	Date::Convert(date, year, month, day);
	if (!SnowflakeYearInRange(year)) {
		return false;
	}
	out = StringUtil::Format("%04d-%02d-%02d", year, month, day);
	return true;
}

//! "HH:MI:SS.nnnnnnnnn" for a time of day in nanoseconds. False for 24:00:00,
//! which DuckDB accepts and Snowflake does not.
static bool FormatTimeOfDay(int64_t nanos, string &out) {
	static constexpr int64_t NANOS_PER_SEC = 1000000000LL;
	if (nanos < 0 || nanos >= 24LL * 60 * 60 * NANOS_PER_SEC) {
		return false;
	}
	auto secs = nanos / NANOS_PER_SEC;
	out = StringUtil::Format("%02d:%02d:%02d.%09d", int32_t(secs / 3600), int32_t(secs / 60 % 60), int32_t(secs % 60),
	                         int32_t(nanos % NANOS_PER_SEC));
	return true;
}

//! "YYYY-MM-DD HH:MI:SS.nnnnnnnnn" for a timestamp of any DuckDB precision.
//! TIMESTAMPTZ values are UTC instants, so this is the UTC time.
static bool FormatTimestamp(const Value &value, string &out) {
	date_t date;
	dtime_t time;
	int32_t extra_nanos = 0;
	switch (value.type().id()) {
	case LogicalTypeId::TIMESTAMP_NS: {
		auto ts = TimestampNSValue::Get(value);
		if (!Value::IsFinite(ts)) {
			return false;
		}
		Timestamp::Convert(ts, date, time, extra_nanos);
		break;
	}
	case LogicalTypeId::TIMESTAMP_TZ_NS: {
		auto ts = TimestampTZNSValue::Get(value);
		if (!Value::IsFinite(ts)) {
			return false;
		}
		timestamp_ns_t utc;
		utc.value = ts.value;
		Timestamp::Convert(utc, date, time, extra_nanos);
		break;
	}
	default: {
		// TIMESTAMP_SEC and TIMESTAMP_MS widen to microseconds without loss
		timestamp_t ts(value.type().id() == LogicalTypeId::TIMESTAMP_TZ
		                   ? TimestampTZValue::Get(value).value
		                   : TimestampValue::Get(value.DefaultCastAs(LogicalType::TIMESTAMP)).value);
		if (!Value::IsFinite(ts)) {
			return false;
		}
		Timestamp::Convert(ts, date, time);
		break;
	}
	}
	string date_text, time_text;
	if (!FormatDate(date, date_text) ||
	    !FormatTimeOfDay(time.value * Interval::NANOS_PER_MICRO + extra_nanos, time_text)) {
		return false;
	}
	out = date_text + " " + time_text;
	return true;
}

bool RenderSnowflakeLiteral(const Value &value, string &out) {
	auto &type = value.type();
	if (!SnowflakeLiteralTypeSupported(type)) {
		return false;
	}
	if (value.IsNull()) {
		out = "NULL";
		return true;
	}
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
		out = BooleanValue::Get(value) ? "TRUE" : "FALSE";
		return true;
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::DECIMAL:
		// A bare numeric literal: Snowflake types it as an exact NUMBER(p,s).
		// DuckDB's DECIMAL width is at most 38, the NUMBER maximum.
		out = value.ToString();
		return true;
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT: {
		// NUMBER holds at most 38 digits; Snowflake rejects a longer literal
		out = value.ToString();
		auto digits = out.size() - (out[0] == '-' ? 1 : 0);
		return digits <= 38;
	}
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE: {
		auto dbl = value.GetValue<double>();
		if (!std::isfinite(dbl)) {
			return false;
		}
		// 17 significant digits round-trip a double exactly
		out = StringUtil::Format("CAST('%.17g' AS DOUBLE)", dbl);
		return true;
	}
	case LogicalTypeId::VARCHAR:
		return QuoteSnowflakeString(StringValue::Get(value), out);
	case LogicalTypeId::BLOB: {
		// Hex with an explicit format, so BINARY_INPUT_FORMAT does not apply
		auto &blob = StringValue::Get(value);
		static const char *HEX = "0123456789ABCDEF";
		string hex;
		hex.reserve(blob.size() * 2);
		for (auto ch : blob) {
			auto byte = static_cast<uint8_t>(ch);
			hex += HEX[byte >> 4];
			hex += HEX[byte & 0x0F];
		}
		out = "TO_BINARY('" + hex + "', 'HEX')";
		return true;
	}
	// Dates, times and timestamps use a conversion function with an explicit
	// format: a CAST would parse with the session's *_INPUT_FORMAT parameters.
	// Every time has 9 fractional digits, so nanoseconds are kept.
	case LogicalTypeId::DATE: {
		string text;
		if (!FormatDate(DateValue::Get(value), text)) {
			return false;
		}
		out = "TO_DATE('" + text + "', 'YYYY-MM-DD')";
		return true;
	}
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS: {
		int64_t nanos = type.id() == LogicalTypeId::TIME_NS ? value.GetValueUnsafe<dtime_ns_t>().value
		                                                    : TimeValue::Get(value).value * Interval::NANOS_PER_MICRO;
		string text;
		if (!FormatTimeOfDay(nanos, text)) {
			return false;
		}
		out = "TO_TIME('" + text + "', 'HH24:MI:SS.FF9')";
		return true;
	}
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS: {
		// A wall-clock time: TIMESTAMP_NTZ, not plain TIMESTAMP, whose meaning
		// depends on TIMESTAMP_TYPE_MAPPING
		string text;
		if (!FormatTimestamp(value, text)) {
			return false;
		}
		out = "TO_TIMESTAMP_NTZ('" + text + "', 'YYYY-MM-DD HH24:MI:SS.FF9')";
		return true;
	}
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS: {
		// An instant: the UTC time with an explicit +00:00 offset. Snowflake
		// compares TIMESTAMP_TZ and TIMESTAMP_LTZ values as instants, so the
		// result does not depend on the session TIMEZONE.
		string text;
		if (!FormatTimestamp(value, text)) {
			return false;
		}
		out = "TO_TIMESTAMP_TZ('" + text + " +00:00', 'YYYY-MM-DD HH24:MI:SS.FF9 TZH:TZM')";
		return true;
	}
	default:
		return false;
	}
}

//! "(column op constant)", or an empty string if the constant has no Snowflake form
static string MakeComparison(const string &column_sql, ExpressionType type, const Value &value) {
	string literal;
	if (!RenderSnowflakeLiteral(value, literal)) {
		return string();
	}
	return "(" + column_sql + " " + ExpressionTypeToOperator(type) + " " + literal + ")";
}

string SnowflakeQueryBuilder::TransformFilterExpression(const Expression &expr, const string &column_sql) {
	if (BoundComparisonExpression::IsComparison(expr)) {
		auto &comparison = expr.Cast<BoundFunctionExpression>();
		auto comparison_type = comparison.GetExpressionType();
		switch (comparison_type) {
		case ExpressionType::COMPARE_EQUAL:
		case ExpressionType::COMPARE_NOTEQUAL:
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		case ExpressionType::COMPARE_GREATERTHAN:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			break;
		default:
			return string();
		}
		auto &left = BoundComparisonExpression::Left(comparison);
		auto &right = BoundComparisonExpression::Right(comparison);
		optional_ptr<const BoundConstantExpression> constant;
		if (IsColumnSubject(left) && right.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			constant = right.Cast<BoundConstantExpression>();
		} else if (IsColumnSubject(right) && left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			constant = left.Cast<BoundConstantExpression>();
			comparison_type = FlipComparisonExpression(comparison_type);
		} else {
			return string();
		}
		return MakeComparison(column_sql, comparison_type, constant->GetValue());
	}

	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONJUNCTION: {
		auto &conjunction = expr.Cast<BoundConjunctionExpression>();
		bool is_and = conjunction.GetExpressionType() == ExpressionType::CONJUNCTION_AND;
		vector<string> conditions;
		for (auto &child : conjunction.GetChildren()) {
			auto condition = TransformFilterExpression(*child, column_sql);
			if (!condition.empty()) {
				conditions.push_back(std::move(condition));
			} else if (!is_and || !IsInternalOnly(*child)) {
				// Without this child the conjunction would select other rows
				return string();
			}
		}
		if (conditions.empty()) {
			return string();
		}
		return CombineConditions(is_and ? "AND" : "OR", conditions);
	}
	case ExpressionClass::BOUND_OPERATOR: {
		auto &op = expr.Cast<BoundOperatorExpression>();
		auto &children = op.GetChildren();
		if (children.empty() || !IsColumnSubject(*children[0])) {
			return string();
		}
		switch (op.GetExpressionType()) {
		case ExpressionType::OPERATOR_IS_NULL:
			return "(" + column_sql + " IS NULL)";
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			return "(" + column_sql + " IS NOT NULL)";
		case ExpressionType::COMPARE_IN: {
			// Written as: (column = val1) OR (column = val2) OR ...
			vector<string> conditions;
			for (idx_t i = 1; i < children.size(); i++) {
				if (children[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
					return string();
				}
				auto &value = children[i]->Cast<BoundConstantExpression>().GetValue();
				auto condition = MakeComparison(column_sql, ExpressionType::COMPARE_EQUAL, value);
				if (condition.empty()) {
					return string();
				}
				conditions.push_back(std::move(condition));
			}
			if (conditions.empty()) {
				return string();
			}
			return CombineConditions("OR", conditions);
		}
		default:
			return string();
		}
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &func = expr.Cast<BoundFunctionExpression>();
		auto &function_name = func.Function().GetName();
		if (function_name == OptionalFilterScalarFun::NAME && func.BindInfo()) {
			auto &data = func.BindInfo()->Cast<OptionalFilterFunctionData>();
			return data.child_filter_expr ? TransformFilterExpression(*data.child_filter_expr, column_sql) : string();
		}
		if (function_name == SelectivityOptionalFilterScalarFun::NAME && func.BindInfo()) {
			auto &data = func.BindInfo()->Cast<SelectivityOptionalFilterFunctionData>();
			return data.child_filter_expr ? TransformFilterExpression(*data.child_filter_expr, column_sql) : string();
		}
		if (function_name == DynamicFilterScalarFun::NAME && func.BindInfo() && !func.GetChildren().empty()) {
			// Runtime filter from a join: push its value once the join has set it
			auto &data = func.BindInfo()->Cast<DynamicFilterFunctionData>();
			if (!data.filter_data || !data.filter_data->initialized) {
				return string();
			}
			auto comparison = data.filter_data->ToExpression(*func.GetChildren()[0]);
			return TransformFilterExpression(*comparison, column_sql);
		}
		return string();
	}
	default:
		return string();
	}
}

string RenderPushdownQueryForTest(const string &table_name, const string &projection_csv,
                                  const string &filter_eq_column) {
	return RenderPushdownQueryForTest(table_name, projection_csv, filter_eq_column, Value("test_value"));
}

static vector<string> SplitTestProjection(const string &projection_csv) {
	vector<string> projection_columns;
	if (!projection_csv.empty()) {
		auto parts = StringUtil::Split(projection_csv, ",");
		for (auto &part : parts) {
			StringUtil::Trim(part);
			if (!part.empty()) {
				projection_columns.push_back(part);
			}
		}
	}
	return projection_columns;
}

//! Position of the filter column in the projection list. `caller` and
//! `argument` name the test helper and its filter-column argument in errors.
static idx_t FindTestFilterColumn(const vector<string> &projection_columns, const string &filter_column,
                                  const string &caller, const string &argument) {
	if (projection_columns.empty()) {
		throw InvalidInputException("%s: %s requires a non-empty projection_csv", caller, argument);
	}
	for (idx_t i = 0; i < projection_columns.size(); ++i) {
		if (projection_columns[i] == filter_column) {
			return i;
		}
	}
	throw InvalidInputException("%s: %s '%s' not in projection list", caller, argument, filter_column);
}

string RenderPushdownQueryForTest(const string &table_name, const string &projection_csv,
                                  const string &filter_eq_column, const Value &filter_value) {
	auto projection_columns = SplitTestProjection(projection_csv);

	TableFilterSet filter_set;
	TableFilterSet *filter_ptr = nullptr;
	if (!filter_eq_column.empty()) {
		idx_t found = FindTestFilterColumn(projection_columns, filter_eq_column, "RenderPushdownQueryForTest",
		                                   "filter_eq_column");
		if (filter_value.type().id() == LogicalTypeId::LIST && !filter_value.IsNull()) {
			auto &child_type = ListType::GetChildType(filter_value.type());
			auto column = make_uniq<BoundReferenceExpression>(child_type, 0ULL);
			auto in_expr =
			    ExpressionFilter::CreateInExpression(std::move(column), ListValue::GetChildren(filter_value));
			filter_set.PushFilter(ProjectionIndex(found), make_uniq<ExpressionFilter>(std::move(in_expr)));
		} else {
			filter_set.PushFilter(ProjectionIndex(found), ExpressionFilter::CreateComparisonFilter(
			                                                  ExpressionType::COMPARE_EQUAL, filter_value));
		}
		filter_ptr = &filter_set;
	}

	return SnowflakeQueryBuilder::BuildQuery(table_name, projection_columns, filter_ptr, projection_columns);
}

//! One condition on the filter column, as the optimizer builds it
static unique_ptr<Expression> MakeTestCondition(const string &op, const Value &value) {
	if (StringUtil::CIEquals(op, "IS NULL") || StringUtil::CIEquals(op, "IS NOT NULL")) {
		auto type = StringUtil::CIEquals(op, "IS NULL") ? ExpressionType::OPERATOR_IS_NULL
		                                                : ExpressionType::OPERATOR_IS_NOT_NULL;
		return ExpressionFilter::CreateNullCheckExpression(make_uniq<BoundReferenceExpression>(value.type(), 0ULL),
		                                                   type);
	}
	ExpressionType type;
	if (op == "=") {
		type = ExpressionType::COMPARE_EQUAL;
	} else if (op == "<>" || op == "!=") {
		type = ExpressionType::COMPARE_NOTEQUAL;
	} else if (op == "<") {
		type = ExpressionType::COMPARE_LESSTHAN;
	} else if (op == "<=") {
		type = ExpressionType::COMPARE_LESSTHANOREQUALTO;
	} else if (op == ">") {
		type = ExpressionType::COMPARE_GREATERTHAN;
	} else if (op == ">=") {
		type = ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	} else {
		throw InvalidInputException("RenderPushdownFiltersForTest: unknown operator '%s'", op);
	}
	return std::move(ExpressionFilter::CreateComparisonFilter(type, value)->expr);
}

string RenderPushdownFiltersForTest(const string &table_name, const string &projection_csv, const string &filter_column,
                                    const string &combine, const vector<string> &operators,
                                    const vector<Value> &values) {
	// PushFilter nests each further filter on the same column one AND level deeper,
	// and the query builder walks that tree recursively. Limit the list length so a
	// long list cannot exhaust the stack.
	static constexpr idx_t MAX_TEST_CONDITIONS = 64;
	if (operators.size() > MAX_TEST_CONDITIONS || values.size() > MAX_TEST_CONDITIONS) {
		throw InvalidInputException("RenderPushdownFiltersForTest: at most %llu conditions are supported, got %llu",
		                            MAX_TEST_CONDITIONS, MaxValue(operators.size(), values.size()));
	}
	if (operators.empty() || operators.size() != values.size()) {
		throw InvalidInputException(
		    "RenderPushdownFiltersForTest: operators and values must be non-empty lists of the same length");
	}
	bool is_or = StringUtil::CIEquals(combine, "OR");
	if (!is_or && !StringUtil::CIEquals(combine, "AND")) {
		throw InvalidInputException("RenderPushdownFiltersForTest: combine must be 'AND' or 'OR', not '%s'", combine);
	}
	auto projection_columns = SplitTestProjection(projection_csv);
	auto column = ProjectionIndex(
	    FindTestFilterColumn(projection_columns, filter_column, "RenderPushdownFiltersForTest", "filter_column"));

	TableFilterSet filter_set;
	if (is_or) {
		auto disjunction = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR);
		for (idx_t i = 0; i < operators.size(); i++) {
			disjunction->GetChildrenMutable().push_back(MakeTestCondition(operators[i], values[i]));
		}
		filter_set.PushFilter(column, make_uniq<ExpressionFilter>(
		                                  CreateOptionalFilterExpression(std::move(disjunction), values[0].type())));
	} else {
		for (idx_t i = 0; i < operators.size(); i++) {
			filter_set.PushFilter(column, make_uniq<ExpressionFilter>(MakeTestCondition(operators[i], values[i])));
		}
	}
	return SnowflakeQueryBuilder::BuildQuery(table_name, projection_columns, &filter_set, projection_columns);
}

} // namespace snowflake
} // namespace duckdb
