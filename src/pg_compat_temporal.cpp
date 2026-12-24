#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/vector_operations/binary_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

#include <cctype>
#include <cstdint>
#include <string>

namespace duckdb {

namespace {

enum class TemporalFormatKind : uint8_t {
	UNSUPPORTED = 0,
	YYYYMMDD,
	YYYY_MM_DD,
	YYYY_SLASH_MM_DD,
	YYYYMMDDHH24MISS,
	YYYY_MM_DD_HH24_MI_SS,
};

struct TemporalComponents {
	int32_t year = 0;
	int32_t month = 0;
	int32_t day = 0;
	int32_t hour = 0;
	int32_t minute = 0;
	int32_t second = 0;
	bool is_empty_bc = false;
	bool has_time = false;
};

static TemporalFormatKind ClassifyFormat(const string &raw_fmt) {
	auto upper = StringUtil::Upper(raw_fmt);
	if (upper == "YYYYMMDD") {
		return TemporalFormatKind::YYYYMMDD;
	}
	if (upper == "YYYY-MM-DD") {
		return TemporalFormatKind::YYYY_MM_DD;
	}
	if (upper == "YYYY/MM/DD") {
		return TemporalFormatKind::YYYY_SLASH_MM_DD;
	}
	if (upper == "YYYYMMDDHH24MISS") {
		return TemporalFormatKind::YYYYMMDDHH24MISS;
	}
	if (upper == "YYYY-MM-DD HH24:MI:SS") {
		return TemporalFormatKind::YYYY_MM_DD_HH24_MI_SS;
	}
	return TemporalFormatKind::UNSUPPORTED;
}

static bool IsAsciiDigit(char ch) {
	return ch >= '0' && ch <= '9';
}

static bool IsAsciiSpace(char ch) {
	return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

static void SkipSpaces(const char *buf, idx_t len, idx_t &pos) {
	while (pos < len && IsAsciiSpace(buf[pos])) {
		pos++;
	}
}

// Parse up to max_digits consecutive ASCII digits (PostgreSQL non-FX semantics).
static bool ParseDigits(const char *buf, idx_t len, idx_t &pos, idx_t max_digits, int32_t &out,
                        const char *field_name, const string &input_str) {
	idx_t start = pos;
	int64_t val = 0;
	while (pos < len && (pos - start) < max_digits && IsAsciiDigit(buf[pos])) {
		val = val * 10 + (buf[pos] - '0');
		pos++;
	}
	if (pos == start) {
		throw ConversionException("FQE_PG_TEMPORAL_INVALID_DATETIME: invalid value \"%s\" for %s", input_str,
		                          field_name);
	}
	out = static_cast<int32_t>(val);
	return true;
}

// In PostgreSQL non-FX mode, a literal separator character in the format
// consumes one non-digit separator character (or runs of whitespace when
// matching space).
static void SkipNonFXSeparator(const char *buf, idx_t len, idx_t &pos, char fmt_sep, const string &input_str) {
	if (pos >= len) {
		throw ConversionException("FQE_PG_TEMPORAL_INVALID_DATETIME: invalid value \"%s\": missing separator",
		                          input_str);
	}
	if (IsAsciiSpace(fmt_sep)) {
		if (IsAsciiSpace(buf[pos])) {
			SkipSpaces(buf, len, pos);
			return;
		}
		if (!IsAsciiDigit(buf[pos])) {
			pos++;
			SkipSpaces(buf, len, pos);
			return;
		}
		return;
	}
	if (IsAsciiDigit(buf[pos])) {
		return;
	}
	pos++;
}

static void ValidateCalendarDate(int32_t year, int32_t month, int32_t day, const string &input_str) {
	if (month < 1 || month > 12) {
		throw OutOfRangeException("FQE_PG_TEMPORAL_OUT_OF_RANGE: date/time field value out of range: \"%s\"",
		                          input_str);
	}
	if (year == 0) {
		// PostgreSQL proleptic Gregorian has no year 0 (0001 BC is stored as year 0 in DuckDB ISO).
		throw OutOfRangeException("FQE_PG_TEMPORAL_OUT_OF_RANGE: date/time field value out of range: \"%s\"",
		                          input_str);
	}
	int32_t max_day = Date::MonthDays(year, month);
	if (day < 1 || day > max_day) {
		throw OutOfRangeException("FQE_PG_TEMPORAL_OUT_OF_RANGE: date/time field value out of range: \"%s\"",
		                          input_str);
	}
	if (!Date::IsValid(year, month, day)) {
		throw OutOfRangeException("FQE_PG_TEMPORAL_OUT_OF_RANGE: date/time field value out of range: \"%s\"",
		                          input_str);
	}
}

static void ValidateClockTime(int32_t hour, int32_t minute, int32_t second, const string &input_str) {
	if (hour < 0 || hour >= 24 || minute < 0 || minute >= 60 || second < 0 || second >= 60) {
		throw OutOfRangeException("FQE_PG_TEMPORAL_OUT_OF_RANGE: date/time field value out of range: \"%s\"",
		                          input_str);
	}
}

static TemporalComponents ParseTemporalValue(string_t input_t, string_t fmt_t, bool allow_time_formats) {
	auto fmt_str = fmt_t.GetString();
	auto kind = ClassifyFormat(fmt_str);
	if (kind == TemporalFormatKind::UNSUPPORTED) {
		throw NotImplementedException("FQE_PG_TEMPORAL_UNSUPPORTED_FORMAT: unsupported format \"%s\"", fmt_str);
	}
	if (!allow_time_formats &&
	    (kind == TemporalFormatKind::YYYYMMDDHH24MISS || kind == TemporalFormatKind::YYYY_MM_DD_HH24_MI_SS)) {
		// PG to_date accepts timestamp formats and simply ignores time fields, so we parse them and discard time.
	}

	auto buf = input_t.GetData();
	auto len = input_t.GetSize();
	auto input_str = input_t.GetString();

	TemporalComponents comp;
	// PostgreSQL 17: to_date('', 'YYYY-MM-DD') / to_date('', 'YYYYMMDD') -> 0001-01-01 BC (DuckDB ISO year 0).
	if (len == 0) {
		comp.is_empty_bc = true;
		comp.year = 0;
		comp.month = 1;
		comp.day = 1;
		comp.hour = 0;
		comp.minute = 0;
		comp.second = 0;
		return comp;
	}

	idx_t pos = 0;
	SkipSpaces(buf, len, pos);
	if (pos == len) {
		// Whitespace-only behaves like empty input in PostgreSQL non-FX mode.
		comp.is_empty_bc = true;
		comp.year = 0;
		comp.month = 1;
		comp.day = 1;
		return comp;
	}

	switch (kind) {
	case TemporalFormatKind::YYYYMMDD:
		ParseDigits(buf, len, pos, 4, comp.year, "YYYY", input_str);
		ParseDigits(buf, len, pos, 2, comp.month, "MM", input_str);
		ParseDigits(buf, len, pos, 2, comp.day, "DD", input_str);
		break;
	case TemporalFormatKind::YYYY_MM_DD:
		ParseDigits(buf, len, pos, 4, comp.year, "YYYY", input_str);
		SkipNonFXSeparator(buf, len, pos, '-', input_str);
		ParseDigits(buf, len, pos, 2, comp.month, "MM", input_str);
		SkipNonFXSeparator(buf, len, pos, '-', input_str);
		ParseDigits(buf, len, pos, 2, comp.day, "DD", input_str);
		break;
	case TemporalFormatKind::YYYY_SLASH_MM_DD:
		ParseDigits(buf, len, pos, 4, comp.year, "YYYY", input_str);
		SkipNonFXSeparator(buf, len, pos, '/', input_str);
		ParseDigits(buf, len, pos, 2, comp.month, "MM", input_str);
		SkipNonFXSeparator(buf, len, pos, '/', input_str);
		ParseDigits(buf, len, pos, 2, comp.day, "DD", input_str);
		break;
	case TemporalFormatKind::YYYYMMDDHH24MISS:
		ParseDigits(buf, len, pos, 4, comp.year, "YYYY", input_str);
		ParseDigits(buf, len, pos, 2, comp.month, "MM", input_str);
		ParseDigits(buf, len, pos, 2, comp.day, "DD", input_str);
		ParseDigits(buf, len, pos, 2, comp.hour, "HH24", input_str);
		ParseDigits(buf, len, pos, 2, comp.minute, "MI", input_str);
		ParseDigits(buf, len, pos, 2, comp.second, "SS", input_str);
		comp.has_time = true;
		break;
	case TemporalFormatKind::YYYY_MM_DD_HH24_MI_SS:
		ParseDigits(buf, len, pos, 4, comp.year, "YYYY", input_str);
		SkipNonFXSeparator(buf, len, pos, '-', input_str);
		ParseDigits(buf, len, pos, 2, comp.month, "MM", input_str);
		SkipNonFXSeparator(buf, len, pos, '-', input_str);
		ParseDigits(buf, len, pos, 2, comp.day, "DD", input_str);
		SkipNonFXSeparator(buf, len, pos, ' ', input_str);
		ParseDigits(buf, len, pos, 2, comp.hour, "HH24", input_str);
		SkipNonFXSeparator(buf, len, pos, ':', input_str);
		ParseDigits(buf, len, pos, 2, comp.minute, "MI", input_str);
		SkipNonFXSeparator(buf, len, pos, ':', input_str);
		ParseDigits(buf, len, pos, 2, comp.second, "SS", input_str);
		comp.has_time = true;
		break;
	default:
		throw NotImplementedException("FQE_PG_TEMPORAL_UNSUPPORTED_FORMAT: unsupported format \"%s\"", fmt_str);
	}

	ValidateCalendarDate(comp.year, comp.month, comp.day, input_str);
	if (comp.has_time) {
		ValidateClockTime(comp.hour, comp.minute, comp.second, input_str);
	}
	return comp;
}

static void PgToDateFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, date_t>(
	    args.data[0], args.data[1], result, args.size(), [&](string_t val, string_t fmt) -> date_t {
		    auto comp = ParseTemporalValue(val, fmt, false);
		    if (comp.is_empty_bc) {
			    // DuckDB ISO year 0 corresponds to 0001-01-01 BC in PostgreSQL.
			    return Date::FromDate(0, 1, 1);
		    }
		    date_t out;
		    if (!Date::TryFromDate(comp.year, comp.month, comp.day, out)) {
			    throw OutOfRangeException("FQE_PG_TEMPORAL_OUT_OF_RANGE: date out of range: \"%s\"",
			                              val.GetString());
		    }
		    return out;
	    });
}

static void PgToNaiveTimestampFun(DataChunk &args, ExpressionState &, Vector &result) {
	BinaryExecutor::Execute<string_t, string_t, timestamp_t>(
	    args.data[0], args.data[1], result, args.size(), [&](string_t val, string_t fmt) -> timestamp_t {
		    auto comp = ParseTemporalValue(val, fmt, true);
		    date_t d;
		    if (comp.is_empty_bc) {
			    d = Date::FromDate(0, 1, 1);
		    } else if (!Date::TryFromDate(comp.year, comp.month, comp.day, d)) {
			    throw OutOfRangeException("FQE_PG_TEMPORAL_OUT_OF_RANGE: date out of range: \"%s\"",
			                              val.GetString());
		    }
		    dtime_t t = Time::FromTime(comp.hour, comp.minute, comp.second, 0);
		    timestamp_t out;
		    if (!Timestamp::TryFromDatetime(d, t, out)) {
			    throw OutOfRangeException("FQE_PG_TEMPORAL_OUT_OF_RANGE: timestamp out of range: \"%s\"",
			                              val.GetString());
		    }
		    return out;
	    });
}

static bool IsCanonicalUTCTimeZone(const string &tz) {
	auto upper = StringUtil::Upper(tz);
	return upper.empty() || upper == "UTC" || upper == "GMT" || upper == "Z" || upper == "ETC/UTC" ||
	       upper == "ETC/GMT" || upper == "ETC/GMT+0" || upper == "ETC/GMT-0";
}

static unique_ptr<Expression> BindPgToTimestampExpression(FunctionBindExpressionInput &input) {
	string tz_str = "UTC";
	Value tz_val;
	if (input.context.TryGetCurrentSetting("TimeZone", tz_val) && !tz_val.IsNull()) {
		tz_str = tz_val.ToString();
		StringUtil::Trim(tz_str);
		if (tz_str.empty()) {
			tz_str = "UTC";
		}
	}

	vector<unique_ptr<Expression>> naive_args;
	naive_args.reserve(input.children.size());
	for (auto &child : input.children) {
		naive_args.push_back(std::move(child));
	}

	FunctionBinder binder(input.context);
	ErrorData naive_err;
	auto naive_expr = binder.BindScalarFunction(Identifier(DEFAULT_SCHEMA), Identifier("pg_to_naive_timestamp"),
	                                            std::move(naive_args), naive_err);
	if (!naive_expr) {
		throw InternalException("Failed to bind pg_to_naive_timestamp: %s", naive_err.Message());
	}

	// Avoid triggering DuckDB extension autoload errors when ICU is not loaded
	// in minimal/offline environments.
	if (!input.context.db || !input.context.db->ExtensionIsLoaded("icu")) {
		if (IsCanonicalUTCTimeZone(tz_str)) {
			return BoundCastExpression::AddCastToType(input.context, std::move(naive_expr), LogicalType::TIMESTAMP_TZ);
		}
		throw NotImplementedException(
		    "FQE_PG_TEMPORAL_UNSUPPORTED_FORMAT: ICU extension required for TimeZone \"%s\"", tz_str);
	}

	auto &sys_catalog = Catalog::GetSystemCatalog(input.context);
	auto tz_entry = Catalog::GetEntry<ScalarFunctionCatalogEntry>(
	    input.context, QualifiedName(sys_catalog.GetName(), Identifier(DEFAULT_SCHEMA), Identifier("timezone")),
	    OnEntryNotFound::RETURN_NULL);
	if (!tz_entry) {
		if (IsCanonicalUTCTimeZone(tz_str)) {
			return BoundCastExpression::AddCastToType(input.context, std::move(naive_expr), LogicalType::TIMESTAMP_TZ);
		}
		throw NotImplementedException(
		    "FQE_PG_TEMPORAL_UNSUPPORTED_FORMAT: timezone function unavailable for TimeZone \"%s\"", tz_str);
	}

	vector<unique_ptr<Expression>> tz_args;
	tz_args.push_back(make_uniq<BoundConstantExpression>(Value(tz_str)));
	tz_args.push_back(std::move(naive_expr));

	ErrorData tz_err;
	auto tz_expr = binder.BindScalarFunction(*tz_entry, std::move(tz_args), tz_err);
	if (!tz_expr) {
		throw ConversionException("FQE_PG_TEMPORAL_INVALID_DATETIME: failed to apply TimeZone \"%s\": %s", tz_str,
		                          tz_err.Message());
	}
	return tz_expr;
}

static ScalarFunction MakePgToDateFunction(const Identifier &name) {
	ScalarFunction fun(name, {LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::DATE, PgToDateFun);
	fun.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
	fun.SetFallible();
	return fun;
}

static ScalarFunction MakePgToNaiveTimestampFunction(const Identifier &name) {
	ScalarFunction fun(name, {LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::TIMESTAMP,
	                   PgToNaiveTimestampFun);
	fun.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
	fun.SetFallible();
	return fun;
}

static ScalarFunction MakePgToTimestampFunction(const Identifier &name) {
	ScalarFunction fun(name, {LogicalType::VARCHAR, LogicalType::VARCHAR}, LogicalType::TIMESTAMP_TZ,
	                   nullptr);
	fun.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
	fun.SetFallible();
	fun.SetBindExpressionCallback(BindPgToTimestampExpression);
	return fun;
}

} // namespace

void RegisterPgCompatTemporal(ExtensionLoader &loader) {
	loader.RegisterFunction(MakePgToDateFunction("pg_to_date"));
	loader.RegisterFunction(MakePgToNaiveTimestampFunction("pg_to_naive_timestamp"));
	loader.RegisterFunction(MakePgToTimestampFunction("pg_to_timestamp"));

	// Register direct PG-compatible 2-arg overloads without replacing core_functions'
	// 1-arg to_timestamp(DOUBLE).
	loader.RegisterFunction(MakePgToDateFunction("to_date"));
	loader.AddFunctionOverload(MakePgToTimestampFunction("to_timestamp"));
}

} // namespace duckdb
