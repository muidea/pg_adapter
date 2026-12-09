#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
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
	if (result->RowCount() != 1 || result->GetValue(0, 0).IsNull() ||
	    !result->GetValue(0, 0).GetValue<bool>()) {
		throw std::runtime_error("向量回归断言失败: " + sql);
	}
}

int main() {
	try {
		DBConfig config;
		config.SetOptionByName("autoload_known_extensions", Value(false));
		config.SetOptionByName("autoinstall_known_extensions", Value(false));
		DuckDB database(nullptr, &config);
		Connection connection(database);
		connection.CreateVectorizedFunction("resource_set_config",
		                                    {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
		                                    LogicalType::VARCHAR, setConfigScalarFun);
		connection.CreateVectorizedFunction("resource_tablespace_location", {LogicalType::INTEGER},
		                                    LogicalType::VARCHAR, pgTablespaceLocationScalarFun);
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
		}
#endif
		std::cout << "PASS: adapter 多 chunk、长 Unicode、常量、筛选、NULL、排序及聚合" << std::endl;
		return 0;
	} catch (const std::exception &error) {
		std::cerr << "FAIL: " << error.what() << std::endl;
		return 1;
	}
}
