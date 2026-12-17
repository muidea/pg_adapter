#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include <iostream>
#include <stdexcept>

namespace duckdb {
void setConfigScalarFun(DataChunk &, ExpressionState &, Vector &);
void pgTablespaceLocationScalarFun(DataChunk &, ExpressionState &, Vector &);
}

using namespace duckdb;

static void Require(Connection &connection, const string &sql) {
	auto result = connection.Query(sql);
	if (result->HasError()) {
		throw std::runtime_error(result->GetError());
	}
	auto chunk = result->Fetch();
	if (!chunk || chunk->size() != 1 || result->Fetch() || chunk->GetValue(0, 0).IsNull() ||
	    !chunk->GetValue(0, 0).GetValue<bool>()) {
		throw std::runtime_error("向量回归断言失败: " + sql);
	}
}

static void RequireErrorType(Connection &connection, const string &sql, ExceptionType expected_type) {
	auto result = connection.Query(sql);
	if (!result->HasError()) {
		throw std::runtime_error("预期应报错但成功: " + sql);
	}
	if (result->GetErrorType() != expected_type) {
		throw std::runtime_error("错误类型不匹配: " + sql + " got=" + Exception::ExceptionTypeToString(result->GetErrorType()) + " msg=" + result->GetError());
	}
}

int main() {
	try {
		DBConfig config;
		config.SetOptionByName("autoload_known_extensions", Value(false));
		config.SetOptionByName("autoinstall_known_extensions", Value(false));
		DuckDB database(nullptr, &config);
		Connection connection(database);
		ExtensionLoader loader(*database.instance, "resource_test");
		loader.RegisterFunction(ScalarFunction(
		    "resource_set_config", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
		    LogicalType::VARCHAR, setConfigScalarFun));
		loader.RegisterFunction(ScalarFunction("resource_tablespace_location", {LogicalType::INTEGER},
		                                       LogicalType::VARCHAR, pgTablespaceLocationScalarFun));
		// 跨多个 chunk，结果离开函数后仍参与排序、聚合和字符串比较。
		Require(connection,
		        "SELECT count(*)=10000 AND bool_and(actual=expected) FROM ("
		        "SELECT expected, resource_set_config('ignored', expected, i%2=0) actual FROM ("
		        "SELECT i, repeat('长字符串生命周期-🙂', 20)||i::VARCHAR expected FROM range(10000) r(i)) "
		        "ORDER BY actual DESC)");
		Require(connection,
		        "SELECT count(*)=10000 AND bool_and(length(actual)=0) FROM ("
		        "SELECT resource_tablespace_location(i::INTEGER) actual FROM range(10000) r(i) ORDER BY actual)");
		Require(connection,
		        "SELECT resource_set_config('setting', repeat('常量值🙂', 40), true)=repeat('常量值🙂', 40) "
		        "AND resource_tablespace_location(42)=''");
		Require(connection,
		        "SELECT resource_set_config(NULL, 'value', true) IS NULL "
		        "AND resource_set_config('setting', NULL, true) IS NULL "
		        "AND resource_set_config('setting', 'value', NULL) IS NULL "
		        "AND resource_tablespace_location(NULL) IS NULL");
		Require(connection,
		        "SELECT bool_and(actual IS NOT DISTINCT FROM expected) FROM ("
		        "SELECT resource_set_config(CASE WHEN i%5=0 THEN NULL ELSE 'setting' END, "
		        "CASE WHEN i%7=0 THEN NULL ELSE repeat('筛选长值', 12)||i::VARCHAR END, "
		        "CASE WHEN i%11=0 THEN NULL ELSE true END) actual, "
		        "CASE WHEN i%5=0 OR i%7=0 OR i%11=0 THEN NULL "
		        "ELSE repeat('筛选长值', 12)||i::VARCHAR END expected FROM range(12000) r(i) WHERE i%3<>0)");
#ifdef PG_ADAPTER_EXTENSION_PATH
		{
			DBConfig ext_config;
			ext_config.SetOptionByName("allow_unsigned_extensions", Value(true));
			ext_config.SetOptionByName("autoload_known_extensions", Value(false));
			ext_config.SetOptionByName("autoinstall_known_extensions", Value(false));
			DuckDB ext_db(nullptr, &ext_config);
			Connection ext_conn(ext_db);
			auto load_res = ext_conn.Query(string("LOAD '") + PG_ADAPTER_EXTENSION_PATH + "'");
			if (load_res->HasError()) {
				throw std::runtime_error("加载 pg_adapter 扩展失败: " + load_res->GetError());
			}
			Require(ext_conn, "SELECT octet_length('日班开班前点检与料筒清理') = 36");
			Require(ext_conn, "SELECT octet_length(CAST('日班开班前点检与料筒清理' AS VARCHAR)) = 36");
			Require(ext_conn, "SELECT octet_length(CAST('abc' AS VARCHAR)) = 3");
			Require(ext_conn, "SELECT octet_length(CAST('' AS VARCHAR)) = 0");
			Require(ext_conn, "SELECT octet_length(CAST(NULL AS VARCHAR)) IS NULL");
			Require(ext_conn, "SELECT octet_length(chr(1)) = 1");
			Require(ext_conn, "SELECT octet_length(chr(1) || '\\x01') = 5");
			Require(ext_conn, "SELECT octet_length('\\x01\\x02'::BLOB) = 2");
			Require(ext_conn,
			        "SELECT count(*)=5000 AND bool_and(octet_length(v)=expected_bytes) FROM ("
			        "SELECT repeat('中文A', 5)||i::VARCHAR v, 35 + length(i::VARCHAR) expected_bytes "
			        "FROM range(5000) r(i))");

			// pg_div: PG integer division, exact DECIMAL division, fallible short-circuit, and DIVIDE_BY_ZERO / OUT_OF_RANGE.
			Require(ext_conn, "SELECT pg_div(5, 2) = 2 AND typeof(pg_div(5, 2)) = 'INTEGER'");
			Require(ext_conn, "SELECT pg_div(-5, 2) = -2 AND pg_div(500, 3) = 166");
			Require(ext_conn, "SELECT pg_div(CAST('6880.00' AS DECIMAL(18,2)), 7)::VARCHAR = '982.8571428571428571'");
			Require(ext_conn, "SELECT pg_div(1.0, 3)::VARCHAR = '0.3333333333333333'");
			Require(ext_conn, "SELECT pg_div(10.0, 4)::VARCHAR = '2.5000000000000000'");
			Require(ext_conn, "SELECT pg_div(-1.0, 4)::VARCHAR = '-0.2500000000000000'");
			Require(ext_conn, "SELECT pg_div(INTERVAL '1 hour', 2) = INTERVAL '30 minutes'");
			Require(ext_conn, "SELECT pg_div(CAST(NULL AS INTEGER), 0) IS NULL");
			Require(ext_conn, "SELECT pg_div(CAST(NULL AS DECIMAL(10,2)), 0) IS NULL");
			Require(ext_conn, "SELECT CASE WHEN 0 = 0 THEN 99 ELSE pg_div(1, 0) END = 99");
			Require(ext_conn, "SELECT CASE WHEN i = 0 THEN 0 ELSE pg_div(10, i) END IS NOT NULL FROM range(1) r(i)");
			RequireErrorType(ext_conn, "SELECT pg_div(1, 0)", ExceptionType::DIVIDE_BY_ZERO);
			RequireErrorType(ext_conn, "SELECT pg_div(1.0, 0)", ExceptionType::DIVIDE_BY_ZERO);
			RequireErrorType(ext_conn, "SELECT pg_div(1.0::DOUBLE, 0.0::DOUBLE)", ExceptionType::DIVIDE_BY_ZERO);
			RequireErrorType(ext_conn, "SELECT pg_div(INTERVAL '1 hour', 0)", ExceptionType::DIVIDE_BY_ZERO);
			RequireErrorType(ext_conn, "SELECT pg_div(CAST('-2147483648' AS INTEGER), -1::INTEGER)", ExceptionType::OUT_OF_RANGE);
			RequireErrorType(ext_conn, "SELECT pg_div(CAST('-9223372036854775808' AS BIGINT), -1::BIGINT)", ExceptionType::OUT_OF_RANGE);
			Require(ext_conn, "SELECT pg_div(pg_div(1.0, 4), pg_div(1.0, 2))::VARCHAR = '0.5000000000000000'");
			Require(ext_conn, "SELECT pg_div(pg_div(1.0, 3), pg_div(2.0, 3))::VARCHAR = '0.4999999999999999'");
			Require(ext_conn, "SELECT pg_div(pg_div(1.0, 3), pg_div(1.0, 7))::VARCHAR = '2.3333333333333324'");
			Require(ext_conn, "SELECT pg_div(pg_div(pg_div(1.0, 3), pg_div(2.0, 3)), pg_div(1.0, 3))::VARCHAR = '1.4999999999999998'");
			Require(ext_conn, "SELECT pg_div(CAST('1.0' AS DECIMAL(38,16)), CAST('2.0' AS DECIMAL(38,16)))::VARCHAR = '0.5000000000000000'");
			Require(ext_conn, "SELECT pg_div(pg_round(2.5), 2)::VARCHAR = '1.5000000000000000'");
			Require(ext_conn, "SELECT pg_div(CAST('10000000000000000000000000000000000000' AS DECIMAL(38,0)), 2)::VARCHAR = '5000000000000000000000000000000000000'");
			Require(ext_conn,
			        "SELECT count(*)=5000 AND bool_and(pg_div(i::INTEGER + 5, 2) = (i::INTEGER + 5) // 2) "
			        "FROM range(5000) r(i)");

			// pg_round: half-to-even for FLOAT/DOUBLE, half-away-from-zero for DECIMAL.
			Require(ext_conn, "SELECT pg_round(2.5::DOUBLE) = 2.0 AND pg_round(3.5::DOUBLE) = 4.0");
			Require(ext_conn, "SELECT pg_round(-2.5::DOUBLE) = -2.0 AND pg_round(-3.5::DOUBLE) = -4.0");
			Require(ext_conn, "SELECT pg_round(2.5) = 3 AND pg_round(-2.5) = -3");
			Require(ext_conn, "SELECT pg_round(CAST('9.9' AS DECIMAL(2,1)))::VARCHAR = '10' AND pg_round(CAST('-9.9' AS DECIMAL(2,1)))::VARCHAR = '-10'");
			Require(ext_conn, "SELECT pg_round(42::INTEGER) = 42 AND pg_round(CAST(NULL AS DOUBLE)) IS NULL");
			Require(ext_conn,
			        "SELECT count(*)=5000 AND bool_and(pg_round(i::DOUBLE + 0.5) = CASE WHEN i % 2 = 0 THEN i::DOUBLE ELSE (i + 1)::DOUBLE END) "
			        "FROM range(5000) r(i)");

			// pg_compat_typeof: DECIMAL -> numeric, other types stay lower(typeof()).
			Require(ext_conn, "SELECT pg_compat_typeof(1.5) = 'numeric' AND pg_compat_typeof(pg_div(1.0, 3)) = 'numeric'");
			Require(ext_conn, "SELECT pg_compat_typeof('abc') = 'varchar' AND pg_compat_typeof(true) = 'boolean' AND pg_compat_typeof(1) = 'integer'");
		}
#endif
		std::cout << "PASS: adapter 多 chunk、长 Unicode、常量、筛选、NULL、排序及聚合" << std::endl;
		return 0;
	} catch (const std::exception &error) {
		std::cerr << "FAIL: " << error.what() << std::endl;
		return 1;
	}
}
