// Experimental v2 native binder probe, deliberately excluded from normal builds.
// It exports pre-optimizer bound expressions, never creates a physical DML plan
// or evaluates expressions. These facts are not a production capability stamp.
#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/expression/parameter_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/bound_statement.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include <atomic>
#include <cstdio>

namespace duckdb {

static string QuoteJSON(const string &value) {
	static const char hex[] = "0123456789abcdef";
	string result = "\"";
	for (unsigned char c : value) {
		if (c == '"' || c == '\\') { result += '\\'; result += c; }
		else if (c < 32) { result += "\\u00"; result += hex[c >> 4]; result += hex[c & 15]; }
		else { result += c; }
	}
	return result + "\"";
}

static string QuoteJSON(const Identifier &value) {
	return QuoteJSON(value.GetIdentifierName());
}

static string QuoteJSON(const char *value) {
	return QuoteJSON(value ? string(value) : string());
}

// Unexpected parser/catalog/binder failures must retain their native cause in
// server diagnostics without redacting the original message. The client
// rejection retains only the phase and correlation ID, not this extra payload.
static uint64_t LogMutationBindingException(const char *phase, const string &operation, const string &catalog, const string &schema,
                                           const string &table, TableCatalogEntry *target, const std::exception &error) {
	static std::atomic<uint64_t> sequence {0};
	auto id = sequence.fetch_add(1, std::memory_order_relaxed) + 1;
	string columns = "[";
	bool first = true;
	if (target) {
		for (auto &column : target->GetColumns().Logical()) {
			if (!first) { columns += ","; }
			first = false;
			columns += "{\"name\":" + QuoteJSON(column.Name()) + ",\"type\":" + QuoteJSON(column.Type().ToString()) + "}";
		}
	}
	columns += "]";
	auto line = "{\"event\":\"fedquery_native_mutation_bind_failed\",\"native_diagnostic_id\":" + std::to_string(id) +
	    ",\"phase\":" + QuoteJSON(phase) + ",\"operation\":" + QuoteJSON(operation) + ",\"catalog\":" + QuoteJSON(catalog) + ",\"schema\":" + QuoteJSON(schema) +
	    ",\"table\":" + QuoteJSON(table) + ",\"native_columns\":" + columns +
	    ",\"error_message\":" + QuoteJSON(error.what()) + "}\n";
	return std::fwrite(line.data(), 1, line.size(), stderr) == line.size() ? id : 0;
}

static bool MySQLWideDecimal(const LogicalType &type) {
	if (type.id() != LogicalTypeId::VARCHAR || !type.HasAlias() ||
	    StringType::GetCollation(type) != "mysql_exact_decimal") { return false; }
	const auto &name = type.GetAlias();
	if (name.find("MYSQL_DECIMAL(") != 0 || name.back() != ')') { return false; }
	auto parts = StringUtil::Split(name.substr(14, name.size() - 15), ',');
	if (parts.size() != 2 || parts[0].empty() || parts[1].empty() || parts[0].size() > 2 || parts[1].size() > 2 ||
	    parts[0].find_first_not_of("0123456789") != string::npos ||
	    parts[1].find_first_not_of("0123456789") != string::npos) { return false; }
	auto width = std::stoi(parts[0]), scale = std::stoi(parts[1]);
	return width > 38 && width <= 65 && scale <= 30 && scale <= width &&
	       name == "MYSQL_DECIMAL(" + std::to_string(width) + "," + std::to_string(scale) + ")";
}

// Unsigned source integers are exposed to the federation as exact canonical
// NUMERIC(p,0). The extension owns this identity conversion; the native plan
// must never leak DuckDB's UBIGINT/UINTEGER family into the PG mutation IR.
static LogicalType CanonicalType(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::UTINYINT: return LogicalType::DECIMAL(3, 0);
	case LogicalTypeId::USMALLINT: return LogicalType::DECIMAL(5, 0);
	case LogicalTypeId::UINTEGER: return LogicalType::DECIMAL(10, 0);
	case LogicalTypeId::UBIGINT: return LogicalType::DECIMAL(20, 0);
	// DuckDB binds some integer expressions (including unsigned comparisons)
	// as HUGEINT. MySQL unsigned values are at most 20 digits, so exact
	// NUMERIC(38,0) is a safe canonical carrier for this path.
	case LogicalTypeId::HUGEINT: return LogicalType::DECIMAL(38, 0);
	default: return type;
	}
}

static bool SupportedType(const LogicalType &type) {
	if (type.HasAlias()) { return MySQLWideDecimal(type); }
	switch (type.id()) {
	case LogicalTypeId::DECIMAL:
		return DecimalType::GetWidth(type) >= 1 && DecimalType::GetWidth(type) <= 38 &&
		       DecimalType::GetScale(type) <= DecimalType::GetWidth(type);
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::UUID:
	case LogicalTypeId::TIME:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::SQLNULL: return true;
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT:
		return SupportedType(CanonicalType(type));
	default: return false;
	}
}

struct MutationUnsupported : public std::exception {
	const char *rule, *family, *shape;
	MutationUnsupported(const char *rule, const char *family, const char *shape) : rule(rule), family(family), shape(shape) {}
};
static void Reject(const char *rule = "unsupported_node", const char *family = "unknown", const char *shape = "unknown") {
	throw MutationUnsupported(rule, family, shape);
}
static const char *TypeFamily(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN: return "boolean";
	case LogicalTypeId::TINYINT: case LogicalTypeId::SMALLINT: case LogicalTypeId::INTEGER: case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT: case LogicalTypeId::USMALLINT: case LogicalTypeId::UINTEGER: case LogicalTypeId::UBIGINT:
	case LogicalTypeId::HUGEINT: case LogicalTypeId::UHUGEINT: return "integer";
	case LogicalTypeId::DECIMAL: return "decimal";
	case LogicalTypeId::FLOAT: case LogicalTypeId::DOUBLE: return "float";
	case LogicalTypeId::VARCHAR: return MySQLWideDecimal(type) ? "decimal" : "text";
	case LogicalTypeId::BLOB: return "binary";
	case LogicalTypeId::DATE: case LogicalTypeId::TIME: case LogicalTypeId::TIME_TZ:
	case LogicalTypeId::TIMESTAMP: case LogicalTypeId::TIMESTAMP_TZ: case LogicalTypeId::INTERVAL: return "temporal";
	case LogicalTypeId::UUID: return "uuid";
	case LogicalTypeId::SQLNULL: return "unknown";
	default: return "complex";
	}
}

// Normalize only proven pure literal forms. No expression is evaluated and no
// original SQL is sent to a source. Location checks distinguish X'AB' from the
// ordinary text value 'xAB', which DuckDB otherwise represents identically.
static bool HexBytes(const string &text, string &bytes) {
	if (text.size() % 2) { return false; }
	auto nibble = [](unsigned char c) -> int {
		if (c >= '0' && c <= '9') { return c - '0'; }
		if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
		if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
		return -1;
	};
	for (idx_t i = 0; i < text.size(); i += 2) {
		auto hi = nibble(text[i]), lo = nibble(text[i + 1]);
		if (hi < 0 || lo < 0) { return false; }
		bytes += char((hi << 4) | lo);
	}
	return true;
}

static void NormalizeBinaryLiterals(unique_ptr<ParsedExpression> &expr, const string &sql, idx_t &nodes, idx_t depth = 0, bool mysql_hex = false) {
	if (++nodes > 16384 || depth > 64) { Reject("budget"); }
	string encoded;
	bool binary = false;
	if (mysql_hex && expr->GetExpressionClass() == ExpressionClass::CONSTANT && expr->GetQueryLocation().IsValid()) {
		auto pos = expr->GetQueryLocation().GetOffset().GetIndex();
		auto value = expr->Cast<ConstantExpression>().GetLiteral().ToValue();
		if (!value.IsNull() && value.type().id() == LogicalTypeId::VARCHAR && pos + 2 <= sql.size() &&
		    (sql[pos] == 'x' || sql[pos] == 'X') && sql[pos + 1] == '\'') {
			auto end = sql.find('\'', pos + 2);
			if (end == string::npos) { Reject("expression", "binary", "expression"); }
			encoded = sql.substr(pos + 2, end - pos - 2);
			if (StringValue::Get(value) != "x" + encoded) { Reject("expression", "binary", "expression"); }
			binary = true;
		}
	} else if (expr->GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &fn = expr->Cast<FunctionExpression>();
		auto &args = fn.GetArguments();
		if (fn.FunctionName() == "decode" && fn.GetQualifiedName().Catalog().empty() &&
		    fn.GetQualifiedName().Schema().empty() && !fn.IsOperator() && !fn.Distinct() &&
		    !fn.Filter() && (!fn.OrderBy() || fn.OrderBy()->orders.empty()) && !fn.ExportState() &&
		    args.size() == 2 && !args[0].HasName() && !args[1].HasName() &&
		    args[0].GetExpression().GetExpressionClass() == ExpressionClass::CONSTANT &&
		    args[1].GetExpression().GetExpressionClass() == ExpressionClass::CONSTANT) {
			auto value = args[0].GetExpression().Cast<ConstantExpression>().GetLiteral().ToValue();
			auto format = args[1].GetExpression().Cast<ConstantExpression>().GetLiteral().ToValue();
			if (!value.IsNull() && !format.IsNull() && value.type().id() == LogicalTypeId::VARCHAR &&
			    format.type().id() == LogicalTypeId::VARCHAR && StringValue::Get(format) == "hex") {
				encoded = StringValue::Get(value);
				binary = true;
			}
		}
	}
	if (binary) {
		string bytes;
		if (!HexBytes(encoded, bytes)) { Reject("expression", "binary", "expression"); }
		auto replacement = ConstantExpression::FromValue(Value::BLOB_RAW(bytes));
		replacement->SetQueryLocation(expr->GetQueryLocation());
		expr = std::move(replacement);
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<ParsedExpression> &child) {
		NormalizeBinaryLiterals(child, sql, nodes, depth + 1, mysql_hex);
	});
}

// The parser uses DOUBLE for a bare decimal wider than 38 digits. Recover only
// the original numeric token associated with that constant AST node, before
// binding to the scanner-owned exact-decimal alias. Never stringify a rounded
// floating value or infer a parameter/expression from source text.
static void NormalizeWideDecimalLiteral(unique_ptr<ParsedExpression> &expr, const LogicalType &target, const string &sql) {
	if (!MySQLWideDecimal(target) || expr->GetExpressionClass() != ExpressionClass::CONSTANT || !expr->GetQueryLocation().IsValid()) { return; }
	auto value = expr->Cast<ConstantExpression>().GetLiteral().ToValue();
	if (value.IsNull() || value.type().id() != LogicalTypeId::DOUBLE) { return; }
	auto start = expr->GetQueryLocation().GetOffset().GetIndex(), end = start;
	if (end >= sql.size()) { Reject("expression", "decimal", "values"); }
	if (sql[end] == '-' || sql[end] == '+') { end++; }
	bool dot = false, digit = false;
	for (; end < sql.size(); end++) {
		auto c = sql[end];
		if (c >= '0' && c <= '9') { digit = true; continue; }
		if (c == '.' && !dot) { dot = true; continue; }
		break;
	}
	if (!digit || end - start > 76 || (end < sql.size() &&
	    ((sql[end] >= 'a' && sql[end] <= 'z') || (sql[end] >= 'A' && sql[end] <= 'Z') || sql[end] == '_' || sql[end] == '.'))) {
		Reject("expression", "decimal", "values");
	}
	auto text = sql.substr(start, end - start);
	// Keep the existing canonical exact-numeric codec's syntax. Exponent,
	// separators, unusual leading signs and rounding stay unsupported.
	if (text[0] == '+') { text = text.substr(1); }
	if (text[0] == '.') { text = "0" + text; }
	if (text.size() > 1 && text[0] == '-' && text[1] == '.') { text.insert(1, "0"); }
	if (text.back() == '.') { text += '0'; }
	auto literal = ConstantExpression::String(text);
	literal->SetQueryLocation(expr->GetQueryLocation());
	expr = make_uniq<CastExpression>(target, std::move(literal));
}

static bool SupportedParsedCast(const TypeExpression &expr) {
	if (!expr.GetCatalog().empty() || !expr.GetSchema().empty() || !expr.GetChildren().empty()) { return false; }
	auto name = StringUtil::Upper(expr.GetTypeName().GetIdentifierName());
	return name == "BOOLEAN" || name == "SMALLINT" || name == "INTEGER" || name == "BIGINT" || name == "VARCHAR" ||
	       name == "DATE" || name == "TIMESTAMP" || name == "UUID" || name == "TIME" ||
	       name == "FLOAT" || name == "REAL" || name == "FLOAT4" || name == "DOUBLE" || name == "FLOAT8" ||
	       name == "BLOB" || name == "BYTEA" || name == "TINYINT";
}

// Restrict the parsed source BEFORE invoking any bind callbacks. No functions,
// macros, SELECT sources, CTEs, DEFAULT, subqueries or RETURNING.
static bool SupportedComparison(ExpressionType type) {
	return type == ExpressionType::COMPARE_EQUAL || type == ExpressionType::COMPARE_NOTEQUAL ||
	       type == ExpressionType::COMPARE_LESSTHAN || type == ExpressionType::COMPARE_GREATERTHAN ||
	       type == ExpressionType::COMPARE_LESSTHANOREQUALTO || type == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
}

static bool SupportedUnary(ExpressionType type) {
	return type == ExpressionType::OPERATOR_NOT || type == ExpressionType::OPERATOR_IS_NULL ||
	       type == ExpressionType::OPERATOR_IS_NOT_NULL;
}

static bool SupportedMembership(ExpressionType type) {
	return type == ExpressionType::COMPARE_IN || type == ExpressionType::COMPARE_NOT_IN;
}

static string UnaryName(ExpressionType type) {
	if (type == ExpressionType::OPERATOR_NOT) { return "NOT"; }
	if (type == ExpressionType::OPERATOR_IS_NULL) { return "IS NULL"; }
	if (type == ExpressionType::OPERATOR_IS_NOT_NULL) { return "IS NOT NULL"; }
	Reject(); return "";
}

static void CheckParsedValue(const ParsedExpression &expr, idx_t &nodes, bool columns = false,
                             bool predicate = false, idx_t depth = 0) {
	if (++nodes > 16384 || depth > 64) { Reject("budget"); }
	if (expr.GetExpressionClass() == ExpressionClass::CONSTANT) { return; }
	if (expr.GetExpressionClass() == ExpressionClass::PARAMETER) { return; }
	if (columns && expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) { return; }
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &fn = expr.Cast<FunctionExpression>();
		auto &args = fn.GetArguments();
		if (!fn.IsOperator() || !fn.GetQualifiedName().Catalog().empty() || !fn.GetQualifiedName().Schema().empty() ||
		    fn.Distinct() || fn.Filter() || (fn.OrderBy() && !fn.OrderBy()->orders.empty()) || fn.ExportState() ||
		    args.size() != 2 || (fn.FunctionName() != "+" && fn.FunctionName() != "-" && fn.FunctionName() != "*")) { Reject(); }
		for (auto &arg : args) {
			if (arg.HasName()) { Reject(); }
			CheckParsedValue(arg.GetExpression(), nodes, columns, predicate, depth + 1);
		}
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::OPERATOR &&
	    expr.GetExpressionType() == ExpressionType::OPERATOR_COALESCE) {
		auto &op = expr.Cast<OperatorExpression>();
		auto &children = op.GetChildren();
		if (children.size() < 2 || children.size() > 64) { Reject(); }
		for (auto &child : children) { CheckParsedValue(*child, nodes, columns, predicate, depth + 1); }
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::CASE) {
		auto &c = expr.Cast<CaseExpression>();
		auto &checks = c.CaseChecks();
		if (checks.empty() || checks.size() > 64 || !const_cast<CaseExpression &>(c).ElseMutable()) { Reject(); }
		for (auto &check : checks) {
			CheckParsedValue(*check.when_expr, nodes, columns, true, depth + 1);
			CheckParsedValue(*check.then_expr, nodes, columns, predicate, depth + 1);
		}
		CheckParsedValue(c.Else(), nodes, columns, predicate, depth + 1);
		return;
	}
	if (expr.GetExpressionClass() == ExpressionClass::CAST) {
		auto &cast = expr.Cast<CastExpression>();
		if (cast.IsTryCast() || !SupportedParsedCast(cast.TargetType())) {
			Reject("cast", TypeFamily(UnboundType::TryDefaultBind(cast.TargetType())), "expression");
		}
		CheckParsedValue(cast.Child(), nodes, columns, predicate, depth + 1);
		return;
	}
	if (predicate && expr.GetExpressionClass() == ExpressionClass::COMPARISON) {
		auto &comparison = expr.Cast<ComparisonExpression>();
		if (!SupportedComparison(comparison.GetExpressionType())) { Reject(); }
		CheckParsedValue(comparison.Left(), nodes, true, true, depth + 1);
		CheckParsedValue(comparison.Right(), nodes, true, true, depth + 1);
		return;
	}
	if (predicate && expr.GetExpressionClass() == ExpressionClass::CONJUNCTION) {
		auto &conjunction = expr.Cast<ConjunctionExpression>();
		if (conjunction.GetExpressionType() != ExpressionType::CONJUNCTION_AND &&
		    conjunction.GetExpressionType() != ExpressionType::CONJUNCTION_OR) { Reject(); }
		for (auto &child : conjunction.GetChildren()) { CheckParsedValue(*child, nodes, true, true, depth + 1); }
		return;
	}
	if (predicate && expr.GetExpressionClass() == ExpressionClass::OPERATOR) {
		auto &op = expr.Cast<OperatorExpression>();
		auto &children = op.GetChildren();
		if (SupportedMembership(op.GetExpressionType())) {
			if (children.size() < 2 || children.size() > 257) { Reject(); }
			for (auto &child : children) { CheckParsedValue(*child, nodes, true, false, depth + 1); }
		} else {
			if (!SupportedUnary(op.GetExpressionType()) || children.size() != 1) { Reject(); }
			CheckParsedValue(*children[0], nodes, true, true, depth + 1);
		}
		return;
	}
	if (predicate && expr.GetExpressionClass() == ExpressionClass::BETWEEN) {
		auto &between = expr.Cast<BetweenExpression>();
		CheckParsedValue(between.Input(), nodes, true, false, depth + 1);
		CheckParsedValue(between.LowerBound(), nodes, true, false, depth + 1);
		CheckParsedValue(between.UpperBound(), nodes, true, false, depth + 1);
		return;
	}
	Reject();
}

struct ExportBudget {
	idx_t nodes = 0;
	void Check(idx_t depth) {
		if (++nodes > 16384 || depth > 64) { Reject("budget"); }
	}
};

// Do not repair unresolved native parameter facts from syntax or values.
// Each occurrence and its shared native parameter specification must agree.
static LogicalType ExportType(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_PARAMETER) {
		auto &parameter = expr.Cast<BoundParameterExpression>();
		if (!parameter.ParameterData() || expr.GetReturnType() != parameter.ParameterData()->return_type ||
		    expr.GetReturnType().id() == LogicalTypeId::SQLNULL) { Reject(); }
	}
	if (!SupportedType(expr.GetReturnType())) { Reject("type", TypeFamily(expr.GetReturnType()), "expression"); }
	return CanonicalType(expr.GetReturnType());
}

// The scanner's exact decimal collation injects a key function into bound
// comparisons. Export its numeric input, never its physical VARCHAR key. Only
// a scanner-owned wide-decimal input may use this normalization; parsed calls
// to arbitrary functions remain rejected before binding.
static const Expression &ComparisonOperand(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) { return expr; }
	auto &fn = expr.Cast<BoundFunctionExpression>();
	auto &children = fn.GetChildren();
	if (fn.Function().GetName() != "mysql_exact_decimal" || children.size() != 1 ||
	    expr.GetReturnType().id() != LogicalTypeId::VARCHAR) { return expr; }
	const Expression *input = children[0].get();
	if (BoundCastExpression::IsCast(*input)) {
		auto &cast = input->Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsTryCast(cast) || cast.GetReturnType().id() != LogicalTypeId::VARCHAR || cast.GetReturnType().HasAlias()) { Reject(); }
		input = &BoundCastExpression::Child(cast);
	}
	if (!MySQLWideDecimal(input->GetReturnType())) { Reject(); }
	return *input;
}

static string ExportExpression(const Expression &expr, ExportBudget &budget, idx_t depth) {
	budget.Check(depth);
	auto effective_type = ExportType(expr);
	string result = "{\"type\":" + QuoteJSON(effective_type.ToString());
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_FUNCTION: {
		auto &fn = expr.Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsCast(expr)) {
			if (BoundCastExpression::IsTryCast(fn)) { Reject(); }
			auto &child = BoundCastExpression::Child(fn);
			result += ",\"kind\":\"cast\",\"source_type\":" + QuoteJSON(ExportType(child).ToString());
			result += ",\"child\":" + ExportExpression(child, budget, depth + 1);
			break;
		}
		if (BoundComparisonExpression::IsComparison(expr)) {
			if (!SupportedComparison(fn.GetExpressionType())) { Reject(); }
			result += ",\"kind\":\"comparison\",\"operator\":" + QuoteJSON(ExpressionTypeToOperator(fn.GetExpressionType()));
			result += ",\"arguments\":[" + ExportExpression(ComparisonOperand(BoundComparisonExpression::Left(fn)), budget, depth + 1) + "," +
			          ExportExpression(ComparisonOperand(BoundComparisonExpression::Right(fn)), budget, depth + 1) + "]";
			break;
		}
		if (expr.GetExpressionType() == ExpressionType::COMPARE_BETWEEN) {
			if (!BoundBetweenExpression::HasValidBindData(fn) ||
			    !BoundBetweenExpression::LowerInclusive(fn) || !BoundBetweenExpression::UpperInclusive(fn)) { Reject(); }
			result += ",\"kind\":\"between\",\"operator\":\"BETWEEN\",\"arguments\":[";
			result += ExportExpression(ComparisonOperand(BoundBetweenExpression::Input(fn)), budget, depth + 1) + ",";
			result += ExportExpression(ComparisonOperand(BoundBetweenExpression::LowerBound(fn)), budget, depth + 1) + ",";
			result += ExportExpression(ComparisonOperand(BoundBetweenExpression::UpperBound(fn)), budget, depth + 1) + "]";
			break;
		}
		auto id = effective_type.id();
		auto &children = fn.GetChildren();
		auto &fn_name = fn.Function().GetName();
		if ((fn_name != "+" && fn_name != "-" && fn_name != "*") || children.size() != 2 ||
		    (id != LogicalTypeId::SMALLINT && id != LogicalTypeId::INTEGER && id != LogicalTypeId::BIGINT) ||
		    ExportType(*children[0]) != effective_type || ExportType(*children[1]) != effective_type) { Reject(); }
		result += ",\"kind\":\"arithmetic\",\"operator\":" + QuoteJSON(fn_name) + ",\"arguments\":[";
		result += ExportExpression(*children[0], budget, depth + 1) + "," + ExportExpression(*children[1], budget, depth + 1) + "]";
		break;
	}
	case ExpressionClass::BOUND_CASE: {
		auto &c = expr.Cast<BoundCaseExpression>();
		auto &checks = c.CaseChecks();
		if (checks.empty() || checks.size() > 64 || !c.ElseExpression() || ExportType(c.Else()) != effective_type) { Reject(); }
		result += ",\"kind\":\"case\",\"arguments\":[";
		for (auto &check : checks) {
			if (ExportType(*check.when_expr).id() != LogicalTypeId::BOOLEAN || ExportType(*check.then_expr) != effective_type) { Reject(); }
			result += ExportExpression(*check.when_expr, budget, depth + 1) + "," + ExportExpression(*check.then_expr, budget, depth + 1) + ",";
		}
		result += ExportExpression(c.Else(), budget, depth + 1) + "]";
		break;
	}
	case ExpressionClass::BOUND_CONSTANT: {
		auto &value = expr.Cast<BoundConstantExpression>().GetValue();
		result += ",\"kind\":\"constant\",\"is_null\":" + string(value.IsNull() ? "true" : "false");
		// Typed scalar text, including shortest round-trip float text, remains
		// payload, never logged or interpreted as generated SQL.
		if (!value.IsNull()) {
			if (effective_type.id() == LogicalTypeId::BLOB) {
				// BLOB's DuckDB display escapes are not PostgreSQL BYTEA text.
				// Export the actual bytes in canonical PG hex for the Go codec.
				static const char hex[] = "0123456789abcdef";
				string encoded = "\\x";
				for (unsigned char c : StringValue::Get(value)) { encoded += hex[c >> 4]; encoded += hex[c & 15]; }
				result += ",\"value\":" + QuoteJSON(encoded);
			} else { result += ",\"value\":" + QuoteJSON(value.ToString()); }
		}
		break;
	}
	case ExpressionClass::BOUND_COLUMN_REF: {
		auto &column = expr.Cast<BoundColumnRefExpression>();
		if (column.Depth() != 0) { Reject(); }
		result += ",\"kind\":\"column_binding\",\"table_index\":" + std::to_string(column.Binding().table_index.index);
		result += ",\"column_index\":" + std::to_string(column.Binding().column_index.GetIndexUnsafe());
		break;
	}
	case ExpressionClass::BOUND_PARAMETER: {
		result += ",\"kind\":\"parameter\",\"identifier\":" + QuoteJSON(expr.Cast<BoundParameterExpression>().Identifier());
		break;
	}
	case ExpressionClass::BOUND_CONJUNCTION: {
		auto &conjunction = expr.Cast<BoundConjunctionExpression>();
		result += ",\"kind\":\"conjunction\",\"operator\":" + QuoteJSON(ExpressionTypeToOperator(conjunction.GetExpressionType())) + ",\"arguments\":[";
		bool first = true;
		for (auto &child : conjunction.GetChildren()) {
			if (!first) { result += ","; } first = false;
			result += ExportExpression(*child, budget, depth + 1);
		}
		result += "]";
		break;
	}
	case ExpressionClass::BOUND_OPERATOR: {
		auto &op = expr.Cast<BoundOperatorExpression>();
		auto &children = op.GetChildren();
		if (op.GetExpressionType() == ExpressionType::OPERATOR_COALESCE) {
			if (children.size() < 2 || children.size() > 64) { Reject(); }
			result += ",\"kind\":\"coalesce\",\"arguments\":[";
			bool first = true;
			for (auto &child : children) {
				if (ExportType(*child) != effective_type) { Reject(); }
				if (!first) { result += ","; } first = false;
				result += ExportExpression(*child, budget, depth + 1);
			}
			result += "]";
		} else if (SupportedMembership(op.GetExpressionType())) {
			if (children.size() < 2 || children.size() > 257) { Reject(); }
			result += ",\"kind\":\"membership\",\"operator\":";
			result += QuoteJSON(op.GetExpressionType() == ExpressionType::COMPARE_IN ? "IN" : "NOT IN");
			result += ",\"arguments\":[";
			bool first = true;
			for (auto &child : children) {
				if (!first) { result += ","; } first = false;
				result += ExportExpression(ComparisonOperand(*child), budget, depth + 1);
			}
			result += "]";
		} else {
			if (!SupportedUnary(op.GetExpressionType()) || children.size() != 1) { Reject(); }
			result += ",\"kind\":\"unary\",\"operator\":" + QuoteJSON(UnaryName(op.GetExpressionType()));
			result += ",\"arguments\":[" + ExportExpression(*children[0], budget, depth + 1) + "]";
		}
		break;
	}
	default: Reject();
	}
	return result + "}";
}

static string ExportPlan(const LogicalOperator &op, TableCatalogEntry &target, ExportBudget &budget, idx_t depth) {
	budget.Check(depth);
	if (op.type != LogicalOperatorType::LOGICAL_INSERT && op.type != LogicalOperatorType::LOGICAL_PROJECTION &&
	    op.type != LogicalOperatorType::LOGICAL_EXPRESSION_GET && op.type != LogicalOperatorType::LOGICAL_DUMMY_SCAN &&
	    op.type != LogicalOperatorType::LOGICAL_UPDATE && op.type != LogicalOperatorType::LOGICAL_DELETE &&
	    op.type != LogicalOperatorType::LOGICAL_GET && op.type != LogicalOperatorType::LOGICAL_FILTER) {
		Reject();
	}
	string result = "{\"operator\":" + QuoteJSON(LogicalOperatorToString(op.type)) + ",\"expressions\":[";
	bool first = true;
	for (auto &expr : op.expressions) {
		if (!first) { result += ","; } first = false;
		result += ExportExpression(*expr, budget, depth + 1);
	}
	result += "]";
	if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
		result += ",\"table_index\":" + std::to_string(op.Cast<LogicalProjection>().table_index.index);
	}
	if (op.type == LogicalOperatorType::LOGICAL_UPDATE) {
		auto &update = op.Cast<LogicalUpdate>();
		if (&update.table != &target || update.return_chunk) { Reject(); }
		result += ",\"table_index\":" + std::to_string(update.table_index.index) + ",\"update_is_del_and_insert\":" + string(update.update_is_del_and_insert ? "true" : "false") + ",\"write_columns\":[";
		first = true;
		for (auto column : update.columns) {
			if (!first) { result += ","; } first = false;
			result += std::to_string(column.index);
		}
		result += "]";
	}
	if (op.type == LogicalOperatorType::LOGICAL_DELETE) {
		auto &del = op.Cast<LogicalDelete>();
		if (&del.table != &target || del.return_chunk) { Reject(); }
		result += ",\"table_index\":" + std::to_string(del.table_index.index);
	}
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = op.Cast<LogicalGet>();
		if (get.GetTable().get() != &target || !get.children.empty()) { Reject(); }
		result += ",\"table_index\":" + std::to_string(get.table_index.index) + ",\"scan_columns\":[";
		first = true;
		for (auto &column : get.GetColumnIds()) {
			auto column_type = CanonicalType(get.GetColumnType(column));
			if (column.HasChildren() || !SupportedType(column_type)) { Reject(); }
			if (!first) { result += ","; } first = false;
			result += "{\"physical_index\":" + std::to_string(column.GetPrimaryIndex()) + ",\"name\":" + QuoteJSON(get.GetColumnName(column)) + ",\"type\":" + QuoteJSON(column_type.ToString()) + "}";
		}
		result += "]";
	}
	if (op.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
		auto &get = op.Cast<LogicalExpressionGet>();
		result += ",\"table_index\":" + std::to_string(get.table_index.index) + ",\"rows\":[";
		first = true;
		for (auto &row : get.expressions) {
			if (!first) { result += ","; } first = false;
			result += "[";
			bool first_value = true;
			for (auto &expr : row) {
				if (!first_value) { result += ","; } first_value = false;
				result += ExportExpression(*expr, budget, depth + 1);
			}
			result += "]";
		}
		result += "]";
	}
	result += ",\"children\":[";
	first = true;
	for (auto &child : op.children) {
		if (!first) { result += ","; } first = false;
		result += ExportPlan(*child, target, budget, depth + 1);
	}
	return result + "]}";
}

struct MutationProbeData : public TableFunctionData {
	string document;
	unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<MutationProbeData>(); result->document = document; return std::move(result);
	}
	bool Equals(const FunctionData &other) const override {
		return document == other.Cast<MutationProbeData>().document;
	}
};

static unique_ptr<FunctionData> BindFacts(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &types, vector<Identifier> &names, bool coordinated,
                                         bool relational = false, bool diagnostics = false) {
	if (input.inputs[0].IsNull()) { Reject(); }
	auto sql = input.inputs[0].GetValue<string>();
	if (sql.size() > 1024 * 1024) { Reject(); }
	Parser parser(context);
	const char *phase = "parse";
	string catalog, schema, table_name, operation;
	TableCatalogEntry *diagnostic_table = nullptr;
	try {
		parser.ParseQuery(sql);
		phase = "shape";
		if (parser.statements.size() != 1) { Reject("statement_shape", "unknown", "statements"); }
		auto &stmt = *parser.statements[0];
		if (stmt.named_param_map.size() > 65535) { Reject(); }
		for (auto &parameter : stmt.named_param_map) {
			const auto &id = parameter.first.GetIdentifierName();
			if (id.empty() || id.size() > 5 || id[0] == '0' || id.find_first_not_of("0123456789") != string::npos ||
			    std::stoul(id) > stmt.named_param_map.size()) { Reject(); }
		}
		Identifier returning_column;
		vector<Identifier> input_columns;
		vector<pair<idx_t, idx_t>> default_cells;
		idx_t parsed_nodes = 0, normalized_nodes = 0;
		LogicalOperatorType expected_root;
		if (stmt.type == StatementType::INSERT_STATEMENT) {
			auto &insert = stmt.Cast<InsertStatement>();
			if (!insert.node) { Reject(); }
			auto &insert_node = *insert.node;
			if (!insert_node.cte_map.map.empty()) { Reject("statement_shape", "unknown", "cte"); }
			if (!insert_node.returning_list.empty()) {
                if (!coordinated || insert_node.returning_list.size() != 1 ||
                    insert_node.returning_list[0]->GetExpressionClass() != ExpressionClass::COLUMN_REF ||
                    !insert_node.returning_list[0]->GetAlias().empty()) { Reject("statement_shape", "unknown", "returning"); }
                auto &column = insert_node.returning_list[0]->Cast<ColumnRefExpression>();
                if (column.ColumnNames().size() != 1) { Reject("statement_shape", "unknown", "returning"); }
                returning_column = column.GetColumnName();
                insert_node.returning_list.clear(); // Export target-column facts separately; bind the original VALUES once.
            }
			if (insert_node.on_conflict_info) { Reject("statement_shape", "unknown", "upsert"); }
			auto values = insert.GetValuesList();
			if (!values && !insert_node.default_values) { Reject("statement_shape", "unknown", "insert_select"); }
			if (!values || values->values.empty() || values->values.size() > 4096 || insert_node.columns.empty() ||
			    insert_node.on_conflict_info || insert_node.default_values || !insert_node.returning_list.empty() ||
			    !insert_node.cte_map.map.empty() ||
			    insert_node.column_order != InsertColumnOrder::INSERT_BY_POSITION) { Reject(); }
			for (idx_t row_index = 0; row_index < values->values.size(); row_index++) {
				auto &row = values->values[row_index];
				if (context.IsInterrupted()) { Reject(); }
				for (idx_t input_index = 0; input_index < row.size(); input_index++) {
					auto &expr = row[input_index];
					if (expr->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
						if (!coordinated || ++parsed_nodes > 16384) { Reject(); }
						default_cells.emplace_back(row_index, input_index);
					} else { NormalizeBinaryLiterals(expr, sql, normalized_nodes); CheckParsedValue(*expr, parsed_nodes); }
				}
			}
			catalog = insert_node.qualified_name.Catalog().GetIdentifierName();
			schema = insert_node.qualified_name.Schema().GetIdentifierName();
			table_name = insert_node.qualified_name.Name().GetIdentifierName();
			input_columns = insert_node.columns; operation = "INSERT"; expected_root = LogicalOperatorType::LOGICAL_INSERT;
		} else {
			TableRef *ref = nullptr;
			if (stmt.type == StatementType::UPDATE_STATEMENT) {
				auto &update = stmt.Cast<UpdateStatement>();
				if (!update.node) { Reject(); }
				auto &update_node = *update.node;
				if (!update_node.cte_map.map.empty()) { Reject("statement_shape", "unknown", "cte"); }
				if (!update_node.returning_list.empty()) { Reject("statement_shape", "unknown", "returning"); }
				if (update_node.from_table) { Reject("statement_shape", "unknown", "update_from"); }
				if (update_node.from_table || !update_node.returning_list.empty() || !update_node.cte_map.map.empty() || !update_node.set_info ||
				    update_node.set_info->columns.empty()) { Reject(); }
				for (auto &expr : update_node.set_info->expressions) { NormalizeBinaryLiterals(expr, sql, normalized_nodes); CheckParsedValue(*expr, parsed_nodes, true); }
				if (update_node.set_info->condition) { NormalizeBinaryLiterals(update_node.set_info->condition, sql, normalized_nodes); CheckParsedValue(*update_node.set_info->condition, parsed_nodes, true, true); }
				ref = update_node.table.get(); input_columns = update_node.set_info->columns;
				operation = "UPDATE"; expected_root = LogicalOperatorType::LOGICAL_UPDATE;
			} else if (stmt.type == StatementType::DELETE_STATEMENT) {
				auto &del = stmt.Cast<DeleteStatement>();
				if (!del.node) { Reject(); }
				auto &del_node = *del.node;
				if (!del_node.cte_map.map.empty()) { Reject("statement_shape", "unknown", "cte"); }
				if (!del_node.returning_list.empty()) { Reject("statement_shape", "unknown", "returning"); }
				if (!del_node.using_clauses.empty()) { Reject("statement_shape", "unknown", "delete_using"); }
				if (!del_node.using_clauses.empty() || !del_node.returning_list.empty() || !del_node.cte_map.map.empty()) { Reject(); }
				if (del_node.condition) { NormalizeBinaryLiterals(del_node.condition, sql, normalized_nodes); CheckParsedValue(*del_node.condition, parsed_nodes, true, true); }
				ref = del_node.table.get(); operation = "DELETE"; expected_root = LogicalOperatorType::LOGICAL_DELETE;
			} else { Reject(); }
			if (!ref || ref->type != TableReferenceType::BASE_TABLE) { Reject(); }
			auto &base = ref->Cast<BaseTableRef>();
			if (base.at_clause) { Reject(); }
			auto &qname = base.GetQualifiedName();
			catalog = qname.Catalog().GetIdentifierName();
			schema = qname.Schema().GetIdentifierName();
			table_name = qname.Name().GetIdentifierName();
		}
		// Resolve the target through DuckDB's current catalog/search_path before
		// binding defaults/constraints. Extra dependencies are deliberately not
		// accepted by this first diagnostic version.
		phase = "target";
		if (coordinated && (catalog.empty() || schema.empty())) { Reject(); }
		auto &table = Catalog::GetEntry<TableCatalogEntry>(
		    context, QualifiedName(Identifier(catalog), Identifier(schema), Identifier(table_name)));
		diagnostic_table = &table;
		auto product = table.ParentCatalog().GetCatalogType();
		if (coordinated && product != "postgres" && (!relational || (product != "mysql" && product != "sqlserver" && product != "oracle" && product != "odbc_catalog"))) { Reject(); }
        if (!returning_column.empty()) {
            if (product != "postgres" && product != "mysql") { Reject("statement_shape", "unknown", "returning"); }
            auto &column = table.GetColumns().GetColumn(returning_column);
            if (!SupportedType(column.Type())) { Reject("type", TypeFamily(column.Type())); }
            returning_column = column.Name();
        }
		if (table.temporary || table.HasGeneratedColumns() ||
		    (operation == "INSERT" && !coordinated && table.GetColumns().PhysicalColumnCount() != input_columns.size())) { Reject(); }
		for (auto &constraint : table.GetConstraints()) {
			// v2 diagnostic admission stays unchanged. For coordinated v3, the
			// source snapshot separately certifies ordinary immediate PK/UNIQUE
			// indexes. Native constraints are bound, never executed or removed.
			// MySQL FK/CHECK are source-enforced; the guarded statement must not
			// bypass them, but they no longer reject the whole table.
			bool source_enforced_mysql = coordinated && product == "mysql" &&
				(constraint->type == ConstraintType::FOREIGN_KEY || constraint->type == ConstraintType::CHECK);
			if (!coordinated || ((constraint->type != ConstraintType::NOT_NULL &&
			                     constraint->type != ConstraintType::UNIQUE) && !source_enforced_mysql)) { Reject(); }
		}
		// Untouched types do not participate in UPDATE/DELETE expression
		// conversion, nor in new-relational/MySQL INSERTs when omitted from target columns.
		// Keep all columns in the descriptor; every actual scan, assignment and
		// expression is validated by ExportPlan and by the source association.
		bool is_new_relational = coordinated && (product == "sqlserver" || product == "oracle" || product == "odbc_catalog");
		bool supports_omitted_opaque_insert = is_new_relational || (coordinated && product == "mysql");
		auto opaque_columns = coordinated && (product == "postgres" || product == "mysql" || is_new_relational) && operation != "INSERT";
		identifier_set_t insert_inputs;
		if (supports_omitted_opaque_insert && operation == "INSERT") {
			for (auto &col_name : input_columns) {
				insert_inputs.insert(col_name);
			}
		}
		for (auto &column : table.GetColumns().Logical()) {
			if (column.HasDefaultValue()) { Reject("default", TypeFamily(column.Type())); }
			bool omitted_opaque = supports_omitted_opaque_insert && operation == "INSERT" && insert_inputs.find(column.Name()) == insert_inputs.end();
			if (!opaque_columns && !omitted_opaque && !SupportedType(column.Type())) { Reject("type", TypeFamily(column.Type())); }
		}
		if (coordinated && product == "mysql") {
			if (operation == "INSERT") {
				auto &insert = stmt.Cast<InsertStatement>();
				for (auto &row : insert.GetValuesList()->values) {
					if (row.size() != input_columns.size()) { Reject("statement_shape", "unknown", "values"); }
					for (idx_t i = 0; i < row.size(); i++) {
						NormalizeBinaryLiterals(row[i], sql, normalized_nodes, 0, true);
						NormalizeWideDecimalLiteral(row[i], table.GetColumns().GetColumn(input_columns[i]).Type(), sql);
					}
				}
			} else if (operation == "UPDATE") {
				auto &update_node = *stmt.Cast<UpdateStatement>().node;
				if (update_node.set_info->expressions.size() != input_columns.size()) { Reject("statement_shape"); }
				if (update_node.set_info->condition) { NormalizeBinaryLiterals(update_node.set_info->condition, sql, normalized_nodes, 0, true); }
				for (idx_t i = 0; i < input_columns.size(); i++) {
					NormalizeBinaryLiterals(update_node.set_info->expressions[i], sql, normalized_nodes, 0, true);
					NormalizeWideDecimalLiteral(update_node.set_info->expressions[i], table.GetColumns().GetColumn(input_columns[i]).Type(), sql);
				}
			} else if (operation == "DELETE") {
				auto &del_node = *stmt.Cast<DeleteStatement>().node;
				if (del_node.condition) { NormalizeBinaryLiterals(del_node.condition, sql, normalized_nodes, 0, true); }
			}
		}
		phase = "bind";
		auto binder = Binder::CreateBinder(context);
		identifier_map_t<BoundParameterData> parameter_data;
		BoundParameterMap parameters(parameter_data);
		binder->SetParameters(parameters);
		auto bound = binder->Bind(stmt);
		if (context.IsInterrupted()) { Reject(); }
		if (!bound.plan || bound.plan->type != expected_root) { Reject(); }
		if (operation == "INSERT") {
			auto &insert = bound.plan->Cast<LogicalInsert>();
			if (&insert.table != &table || insert.return_chunk) { Reject(); }
		}
		phase = "parameters";
		if (parameters.GetParameters().size() != stmt.named_param_map.size()) { Reject(); }
		for (auto &parameter : parameters.GetParameters()) {
			if (!parameter.second || !SupportedType(parameter.second->return_type) ||
			    parameter.second->return_type.id() == LogicalTypeId::SQLNULL) { Reject(); }
		}
		phase = "export";
		ExportBudget budget;
		auto result = make_uniq<MutationProbeData>();
		result->document = coordinated
            ? "{\"contract_version\":" + string(returning_column.empty() ? "3" : "4") + ",\"purpose\":" + QuoteJSON(product + "_mutation_binding") + ",\"execution_eligible\":true,\"qualified_target\":true,\"catalog_type\":" + QuoteJSON(product) + ","
            : "{\"contract_version\":2,\"purpose\":\"binding_probe\",\"execution_eligible\":false,";
        if (!returning_column.empty()) { result->document += "\"returning_column\":" + QuoteJSON(returning_column) + ","; }
		result->document += "\"duckdb_version\":" + QuoteJSON(DuckDB::LibraryVersion()) + ",\"operation\":" + QuoteJSON(operation) + ",\"target\":{";
		result->document += "\"catalog\":" + QuoteJSON(table.ParentCatalog().GetName()) + ",\"schema\":" + QuoteJSON(table.ParentSchema().name);
		result->document += ",\"table\":" + QuoteJSON(table.name) + ",\"duckdb_oid\":" + std::to_string(table.oid) + "},\"input_columns\":[";
		bool first = true;
		for (auto &column : input_columns) {
			if (!first) { result->document += ","; } first = false; result->document += QuoteJSON(column);
		}
		result->document += "],\"table_columns\":[";
		first = true;
		for (auto &column : table.GetColumns().Logical()) {
			if (!first) { result->document += ","; } first = false;
			result->document += "{\"name\":" + QuoteJSON(column.Name()) + ",\"type\":" + QuoteJSON(CanonicalType(column.Type()).ToString()) + "}";
		}
		result->document += "]";
		if (operation == "INSERT") {
			auto &insert = bound.plan->Cast<LogicalInsert>();
			result->document += ",\"expected_types\":[";
			first = true;
			for (auto &type : insert.expected_types) {
				if (!first) { result->document += ","; } first = false;
				result->document += QuoteJSON(CanonicalType(type).ToString());
			}
			result->document += "],\"column_index_map\":[";
			first = true;
			for (auto index : insert.column_index_map) {
				if (!first) { result->document += ","; } first = false;
				result->document += std::to_string(index);
			}
			result->document += "]";
		}
		if (!default_cells.empty()) {
			result->document += ",\"default_cells\":[";
			first = true;
			for (auto &cell : default_cells) {
				if (!first) { result->document += ","; } first = false;
				result->document += "{\"row\":" + std::to_string(cell.first + 1) + ",\"input\":" + std::to_string(cell.second + 1) + "}";
			}
			result->document += "]";
		}
		result->document += ",\"parameters\":[";
		first = true;
		for (auto &parameter : parameters.GetParameters()) {
			if (!SupportedType(parameter.second->return_type)) { Reject(); }
			if (!first) { result->document += ","; } first = false;
			result->document += "{\"index\":" + parameter.first.GetIdentifierName() + ",\"type\":" + QuoteJSON(parameter.second->return_type.ToString()) + "}";
		}
		result->document += "],\"bound_plan\":" + ExportPlan(*bound.plan, table, budget, 0) + "}";
		if (result->document.size() > 4 * 1024 * 1024) { Reject(); }
		types.emplace_back(LogicalType::VARCHAR); names.emplace_back("binding");
		return std::move(result);
	} catch (const MutationUnsupported &rejection) {
        if (coordinated || diagnostics) {
            auto result = make_uniq<MutationProbeData>();
            result->document = R"({"contract_version":2,"purpose":"mutation_capability_rejection","reason":"dialect_not_supported","stage":)" + QuoteJSON(phase) +
                ",\"rule\":" + QuoteJSON(rejection.rule) + ",\"type_family\":" + QuoteJSON(rejection.family) + ",\"shape\":" + QuoteJSON(rejection.shape) + "}";
            types.emplace_back(LogicalType::VARCHAR); names.emplace_back("binding");
            return std::move(result);
        }
        throw BinderException(string("mutation binding probe rejected the statement; phase=") + phase);
	} catch (const std::exception &error) {
		// Unexpected failures need the same diagnostics on every entry point.
		// Coordinated entry points return a non-executable, structured rejection.
		// The diagnostic probe retains its exception-only contract.
		uint64_t id = 0;
		try {
			id = LogMutationBindingException(phase, operation, catalog, schema, table_name, diagnostic_table, error);
		} catch (...) {
			// Diagnostic allocation/formatting must not replace the rejection.
		}
        if (coordinated) {
            auto result = make_uniq<MutationProbeData>();
            result->document = R"({"purpose":"mutation_binding_rejection","stage":)" + QuoteJSON(phase) +
                ",\"native_diagnostic_id\":" + std::to_string(id) + "}";
            types.emplace_back(LogicalType::VARCHAR); names.emplace_back("binding");
            return std::move(result);
        }
		throw BinderException(string("mutation binding probe rejected the statement; phase=") + phase +
		                      (id ? "; native_diagnostic_id=" + std::to_string(id) : ""));
	}
}

static unique_ptr<FunctionData> BindProbe(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &types, vector<Identifier> &names) {
    return BindFacts(context, input, types, names, false);
}

static unique_ptr<FunctionData> BindPostgresMutation(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &types, vector<Identifier> &names) {
    return BindFacts(context, input, types, names, true);
}

static unique_ptr<FunctionData> BindRelationalMutation(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &types, vector<Identifier> &names) {
    return BindFacts(context, input, types, names, true, true);
}

static unique_ptr<FunctionData> BindRelationalMutationWithDiagnostics(ClientContext &context, TableFunctionBindInput &input,
                                         vector<LogicalType> &types, vector<Identifier> &names) {
    return BindFacts(context, input, types, names, true, true, true);
}

struct MutationProbeState : public GlobalTableFunctionState { bool emitted = false; };

static unique_ptr<GlobalTableFunctionState> InitProbe(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<MutationProbeState>();
}

static void ExecuteProbe(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<MutationProbeState>();
	if (state.emitted) { return; }
	state.emitted = true;
	output.data[0].SetValue(0, Value(input.bind_data->Cast<MutationProbeData>().document));
	output.SetCardinality(1);
}

void RegisterMutationBindingProbe(ExtensionLoader &loader) {
	loader.RegisterFunction(TableFunction("pg_bind_mutation_probe", {LogicalType::VARCHAR}, ExecuteProbe, BindProbe, InitProbe));
	loader.RegisterFunction(TableFunction("pg_bind_postgres_mutation", {LogicalType::VARCHAR}, ExecuteProbe, BindPostgresMutation, InitProbe));
	// Versioned entry point lets the guarded-crud-v2 runtime reject old modules
	// at initialization, before admitting a request against an indexed table.
	loader.RegisterFunction(TableFunction("pg_bind_postgres_mutation_v2", {LogicalType::VARCHAR}, ExecuteProbe, BindPostgresMutation, InitProbe));
	loader.RegisterFunction(TableFunction("pg_bind_relational_mutation_v1", {LogicalType::VARCHAR}, ExecuteProbe, BindRelationalMutation, InitProbe));
	loader.RegisterFunction(TableFunction("pg_bind_relational_mutation_v2", {LogicalType::VARCHAR}, ExecuteProbe, BindRelationalMutationWithDiagnostics, InitProbe));
}

} // namespace duckdb
