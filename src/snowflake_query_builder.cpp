#include "snowflake_query_builder.hpp"
#include "snowflake_debug.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/table_filter_set.hpp"

namespace duckdb {
namespace snowflake {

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
	bool needs_quotes = !is_first_ok(name[0]);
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

//! Write a filter constant as SQL. Returns false if it has no Snowflake form.
static bool RenderConstant(const Value &value, string &out) {
	out = value.ToSQLString();
	return true;
}

//! "(column op constant)", or an empty string if the constant has no Snowflake form
static string MakeComparison(const string &column_sql, ExpressionType type, const Value &value) {
	string literal;
	if (!RenderConstant(value, literal)) {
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

	TableFilterSet filter_set;
	TableFilterSet *filter_ptr = nullptr;
	if (!filter_eq_column.empty()) {
		if (projection_columns.empty()) {
			throw InvalidInputException(
			    "RenderPushdownQueryForTest: filter_eq_column requires a non-empty projection_csv");
		}
		idx_t found = projection_columns.size();
		for (idx_t i = 0; i < projection_columns.size(); ++i) {
			if (projection_columns[i] == filter_eq_column) {
				found = i;
				break;
			}
		}
		if (found == projection_columns.size()) {
			throw InvalidInputException("RenderPushdownQueryForTest: filter_eq_column '%s' not in projection list",
			                            filter_eq_column);
		}
		filter_set.PushFilter(ProjectionIndex(found), ExpressionFilter::CreateComparisonFilter(
		                                                  ExpressionType::COMPARE_EQUAL, Value("test_value")));
		filter_ptr = &filter_set;
	}

	return SnowflakeQueryBuilder::BuildQuery(table_name, projection_columns, filter_ptr, projection_columns);
}

} // namespace snowflake
} // namespace duckdb
