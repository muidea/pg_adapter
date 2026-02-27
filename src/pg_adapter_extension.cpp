#define DUCKDB_EXTENSION_MAIN

#include "pg_adapter_extension.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension_util.hpp"
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>
#include "duckdb/function/table_function.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"

#include <string>

namespace duckdb {

extern unique_ptr<FunctionData> PgShowAllSettingsBind(ClientContext &context, TableFunctionBindInput &input,
                                                      vector<LogicalType> &return_types, vector<string> &names);

extern unique_ptr<GlobalTableFunctionState> PgShowAllSettingsInit(ClientContext &context,
                                                                  TableFunctionInitInput &input);

extern void pgShowAllSettingsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output);

extern void setConfigScalarFun(DataChunk &args, ExpressionState &state, Vector &result);

extern void pgEncodingToCharScalarFun(DataChunk &args, ExpressionState &state, Vector &result);

extern void pgTablespaceLocationScalarFun(DataChunk &args, ExpressionState &state, Vector &result);

inline void PGAdapterScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &name_vector = args.data[0];
	UnaryExecutor::Execute<string_t, string_t>(name_vector, result, args.size(), [&](string_t name) {
		return StringVector::AddString(result, "PGAdapter " + name.GetString() + " 🐥");
	});
}

static void LoadInternal(DatabaseInstance &instance) {
	auto pg_adapter_scalar_function =
	    ScalarFunction("pg_adapter", {LogicalType::VARCHAR}, LogicalType::VARCHAR, PGAdapterScalarFun);
	pg_adapter_scalar_function.stability = FunctionStability::CONSISTENT;
	ExtensionUtil::RegisterFunction(instance, pg_adapter_scalar_function);

	auto set_config_scalar_function =
	    ScalarFunction("set_config", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
	                   LogicalType::VARCHAR, setConfigScalarFun);
	set_config_scalar_function.stability = FunctionStability::CONSISTENT;
	ExtensionUtil::RegisterFunction(instance, set_config_scalar_function);

	auto pg_encoding_to_char_scalar_function =
	ScalarFunction("pg_encoding_to_char", {LogicalType::INTEGER},
					LogicalType::VARCHAR, pgEncodingToCharScalarFun);
	pg_encoding_to_char_scalar_function.stability = FunctionStability::CONSISTENT;
	ExtensionUtil::RegisterFunction(instance, pg_encoding_to_char_scalar_function);

	auto pg_tablespace_location_scalar_function =
	ScalarFunction("pg_tablespace_location", {LogicalType::INTEGER},
					LogicalType::VARCHAR, pgTablespaceLocationScalarFun);
	pg_tablespace_location_scalar_function.stability = FunctionStability::CONSISTENT;
	ExtensionUtil::RegisterFunction(instance, pg_tablespace_location_scalar_function);

	auto pg_show_all_settings_table_function = TableFunction("pg_show_all_settings", {}, pgShowAllSettingsFunction, PgShowAllSettingsBind,
	                                    PgShowAllSettingsInit);
	//pg_show_all_settings_table_function.stability = FunctionStability::CONSISTENT;
	ExtensionUtil::RegisterFunction(instance, pg_show_all_settings_table_function);
}

void PgAdapterExtension::Load(DuckDB &db) {
	LoadInternal(*db.instance);
}

std::string PgAdapterExtension::Name() {
	return "pg_adapter";
}

std::string PgAdapterExtension::Version() const {
#ifdef EXT_VERSION_pg_adapter
	return EXT_VERSION_pg_adapter;
#else
	return "v1.3.1";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_EXTENSION_API void pg_adapter_init(duckdb::DatabaseInstance &db) {
	duckdb::DuckDB db_wrapper(db);
	db_wrapper.LoadExtension<duckdb::PgAdapterExtension>();
}

DUCKDB_EXTENSION_API const char *pg_adapter_version() {
	return duckdb::DuckDB::LibraryVersion();
}
}

#ifndef DUCKDB_EXTENSION_MAIN
#error DUCKDB_EXTENSION_MAIN not defined
#endif
