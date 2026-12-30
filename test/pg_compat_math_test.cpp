#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include <iostream>
#include <stdexcept>

using namespace duckdb;

static void Require(Connection &connection, const string &sql) {
	auto result = connection.Query(sql);
	if (result->HasError()) {
		throw std::runtime_error("Query failed: " + sql + " err=" + result->GetError());
	}
	auto chunk = result->Fetch();
	if (!chunk || chunk->size() != 1 || result->Fetch() || chunk->GetValue(0, 0).IsNull() ||
	    !chunk->GetValue(0, 0).GetValue<bool>()) {
		throw std::runtime_error("Assertion failed: " + sql);
	}
}

static void RequireErrorType(Connection &connection, const string &sql, ExceptionType expected_type) {
	auto result = connection.Query(sql);
	if (!result->HasError()) {
		throw std::runtime_error("Expected error but succeeded: " + sql);
	}
	if (result->GetErrorType() != expected_type) {
		throw std::runtime_error("Unexpected error type for " + sql +
		                         " got=" + Exception::ExceptionTypeToString(result->GetErrorType()) +
		                         " msg=" + result->GetError());
	}
}

int main() {
	try {
		DBConfig config;
		config.SetOptionByName("allow_unsigned_extensions", Value(true));
		config.SetOptionByName("autoload_known_extensions", Value(false));
		config.SetOptionByName("autoinstall_known_extensions", Value(false));
		DuckDB db(nullptr, &config);
		Connection conn(db);

		auto load_res = conn.Query(string("LOAD '") + PG_ADAPTER_EXTENSION_PATH + "'");
		if (load_res->HasError()) {
			throw std::runtime_error("Failed to load pg_adapter extension: " + load_res->GetError());
		}

		// Exact D203 production repros: pg_div on DECIMAL(38,1)/(38,0) keeps input scale.
		Require(conn,
		        "SELECT pg_mul(pg_div(CAST(936421.2 AS DECIMAL(38,1)), CAST(1 AS DECIMAL(1,0))),"
		        " pg_div(CAST(81502 AS DECIMAL(38,0)), CAST(1 AS DECIMAL(1,0))))::VARCHAR"
		        " = '76320200642.4'");
		Require(conn,
		        "SELECT pg_mul(pg_div(CAST(465664.6 AS DECIMAL(38,1)), CAST(1 AS DECIMAL(1,0))),"
		        " pg_div(CAST(1911 AS DECIMAL(38,0)), CAST(1 AS DECIMAL(1,0))))::VARCHAR"
		        " = '889885050.6'");

		// pg_div and pg_avg genuinely producing scale=16 where native '*' overflows DECIMAL(38,32).
		Require(conn,
		        "SELECT typeof(pg_div(CAST(936421.2 AS DECIMAL(18,1)), CAST(1 AS DECIMAL(1,0)))) = 'DECIMAL(33,16)'"
		        " AND typeof(pg_div(CAST(81502 AS DECIMAL(18,0)), CAST(1 AS DECIMAL(1,0)))) = 'DECIMAL(34,16)'"
		        " AND pg_mul(pg_div(CAST(936421.2 AS DECIMAL(18,1)), CAST(1 AS DECIMAL(1,0))),"
		        " pg_div(CAST(81502 AS DECIMAL(18,0)), CAST(1 AS DECIMAL(1,0))))::VARCHAR"
		        " = '76320200642.4000000000000000'");
		Require(conn,
		        "SELECT pg_mul(pg_div(CAST(465664.6 AS DECIMAL(18,1)), CAST(1 AS DECIMAL(1,0))),"
		        " pg_div(CAST(1911 AS DECIMAL(18,0)), CAST(1 AS DECIMAL(1,0))))::VARCHAR"
		        " = '889885050.6000000000000000'");
		Require(conn,
		        "SELECT pg_mul(pg_avg(x), pg_avg(y))::VARCHAR = '76320200642.4000000000000000'"
		        " FROM (VALUES (CAST(936421.2 AS DECIMAL(18,1)), CAST(81502 AS DECIMAL(18,0)))) t(x, y)");

		// Direct high-scale DECIMAL(38,16) and DECIMAL(38,18) multiplications.
		Require(conn,
		        "SELECT pg_mul(CAST(936421.2 AS DECIMAL(38,16)), CAST(81502 AS DECIMAL(38,16)))::VARCHAR"
		        " = '76320200642.4000000000000000'");
		Require(conn,
		        "SELECT pg_mul(CAST(9364.212 AS DECIMAL(38,18)), CAST(815.02 AS DECIMAL(38,18)))::VARCHAR"
		        " = '7632020.064240000000000000'");

		// Exact small-width DECIMAL preserves full exact width and scale.
		Require(conn,
		        "SELECT typeof(pg_mul(CAST(1.23 AS DECIMAL(10,2)), CAST(4.56 AS DECIMAL(10,2)))) = 'DECIMAL(20,4)'"
		        " AND pg_mul(CAST(1.23 AS DECIMAL(10,2)), CAST(4.56 AS DECIMAL(10,2)))::VARCHAR = '5.6088'");

		// Signs, zeros, NULLs.
		Require(conn,
		        "SELECT pg_mul(CAST(-2.5 AS DECIMAL(10,2)), CAST(4.0 AS DECIMAL(10,2)))::VARCHAR = '-10.0000'"
		        " AND pg_mul(CAST(2.5 AS DECIMAL(10,2)), CAST(-4.0 AS DECIMAL(10,2)))::VARCHAR = '-10.0000'"
		        " AND pg_mul(CAST(-2.5 AS DECIMAL(10,2)), CAST(-4.0 AS DECIMAL(10,2)))::VARCHAR = '10.0000'"
		        " AND pg_mul(CAST(-2.5 AS DECIMAL(10,2)), CAST(0 AS DECIMAL(10,2)))::VARCHAR = '0.0000'"
		        " AND pg_mul(CAST(NULL AS DECIMAL(10,2)), CAST(2.0 AS DECIMAL(10,2))) IS NULL"
		        " AND pg_mul(CAST(2.0 AS DECIMAL(10,2)), CAST(NULL AS DECIMAL(10,2))) IS NULL");

		// Half-away-from-zero rounding on high-scale truncation (exact_s=40 -> out_s=20, shift_down=20).
		// 0.00000000000000000001 * 0.5 = 0.000000000000000000005 -> rounds to 0.00000000000000000001 (and -0.00000000000000000001).
		Require(conn,
		        "SELECT pg_mul(CAST(0.00000000000000000001 AS DECIMAL(38,20)), CAST(0.5 AS DECIMAL(38,20)))::VARCHAR"
		        " = '0.00000000000000000001'"
		        " AND pg_mul(CAST(-0.00000000000000000001 AS DECIMAL(38,20)), CAST(0.5 AS DECIMAL(38,20)))::VARCHAR"
		        " = '-0.00000000000000000001'");

		// DECIMAL(38,38) * DECIMAL(38,38) preserves full 38 fractional digits without overflow.
		Require(conn,
		        "SELECT pg_mul(CAST(0.5 AS DECIMAL(38,38)), CAST(0.5 AS DECIMAL(38,38)))::VARCHAR"
		        " = '.25000000000000000000000000000000000000'");

		// Genuine DECIMAL overflow still raises OUT_OF_RANGE.
		RequireErrorType(conn,
		                 "SELECT pg_mul(CAST(10000000000000000000000000 AS DECIMAL(38,0)),"
		                 " CAST(10000000000000000000000000 AS DECIMAL(38,0)))",
		                 ExceptionType::OUT_OF_RANGE);

		// Integer multiply and overflow.
		Require(conn, "SELECT pg_mul(6::TINYINT, 7::TINYINT) = 42::TINYINT");
		Require(conn, "SELECT pg_mul(100::SMALLINT, 200::SMALLINT) = 20000::SMALLINT");
		Require(conn, "SELECT pg_mul(6::INTEGER, 7::INTEGER) = 42::INTEGER");
		Require(conn, "SELECT pg_mul(1000000000::BIGINT, 1000::BIGINT) = 1000000000000::BIGINT");
		Require(conn, "SELECT pg_mul(10::UTINYINT, 20::UTINYINT) = 200::UTINYINT");
		Require(conn, "SELECT pg_mul(1000::USMALLINT, 20::USMALLINT) = 20000::USMALLINT");
		Require(conn, "SELECT pg_mul(100000::UINTEGER, 2000::UINTEGER) = 200000000::UINTEGER");
		Require(conn, "SELECT pg_mul(1000000000::UBIGINT, 1000::UBIGINT) = 1000000000000::UBIGINT");
		Require(conn, "SELECT pg_mul(10::HUGEINT, 20::HUGEINT) = 200::HUGEINT");
		Require(conn, "SELECT pg_mul(10::UHUGEINT, 20::UHUGEINT) = 200::UHUGEINT");
		RequireErrorType(conn, "SELECT pg_mul(2147483647::INTEGER, 2::INTEGER)", ExceptionType::OUT_OF_RANGE);
		RequireErrorType(conn, "SELECT pg_mul(9223372036854775807::BIGINT, 2::BIGINT)", ExceptionType::OUT_OF_RANGE);

		// Float / double multiply and overflow.
		Require(conn, "SELECT pg_mul(2.5::FLOAT, 4.0::FLOAT) = 10.0::FLOAT");
		Require(conn, "SELECT pg_mul(2.5::DOUBLE, 4.0::DOUBLE) = 10.0::DOUBLE");
		RequireErrorType(conn, "SELECT pg_mul(1e308::DOUBLE, 10.0::DOUBLE)", ExceptionType::OUT_OF_RANGE);
		RequireErrorType(conn, "SELECT pg_mul(1e38::FLOAT, 10.0::FLOAT)", ExceptionType::OUT_OF_RANGE);

		// Mixed numeric types (INT * DECIMAL, DECIMAL * DOUBLE).
		Require(conn, "SELECT pg_mul(3::INTEGER, CAST(2.5 AS DECIMAL(10,2)))::VARCHAR = '7.50'");
		Require(conn, "SELECT pg_mul(CAST(2.5 AS DECIMAL(10,2)), 3.0::DOUBLE) = 7.5::DOUBLE");

		// Interval multiplications (both argument orders + overflow/NaN checks).
		Require(conn, "SELECT pg_mul(INTERVAL '2 days', 3::BIGINT) = INTERVAL '6 days'");
		Require(conn, "SELECT pg_mul(3::BIGINT, INTERVAL '2 days') = INTERVAL '6 days'");
		Require(conn, "SELECT pg_mul(INTERVAL '2 days', 1.5::DOUBLE) = INTERVAL '3 days'");
		Require(conn, "SELECT pg_mul(1.5::DOUBLE, INTERVAL '2 days') = INTERVAL '3 days'");
		RequireErrorType(conn, "SELECT pg_mul(INTERVAL '1 day', CAST('NaN' AS DOUBLE))", ExceptionType::OUT_OF_RANGE);
		RequireErrorType(conn, "SELECT pg_mul(INTERVAL '2000000000 months', 2::BIGINT)", ExceptionType::OUT_OF_RANGE);

		std::cout << "pg_compat_math_test PASSED\n";
		return 0;
	} catch (const std::exception &ex) {
		std::cerr << ex.what() << "\n";
		return 1;
	}
}
