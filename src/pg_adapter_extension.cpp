#define DUCKDB_BUILD_LOADABLE_EXTENSION
#include "pg_adapter_extension.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>
#include "duckdb/function/table_function.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/unique_ptr.hpp"

#include <string>

namespace duckdb {

// Shared local signature inspection is packaged here for all scanners.
extern void RegisterLocalExtensionContract(ExtensionLoader &loader);
extern void RegisterLocalCatalogInspector(ExtensionLoader &loader);
extern void RegisterPgCompatMath(ExtensionLoader &loader);
extern void RegisterPgCompatTemporal(ExtensionLoader &loader);

#ifdef PG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL
extern void RegisterMutationBindingProbe(ExtensionLoader &loader);
#endif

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

// PG octet_length(text/varchar) returns raw UTF-8 byte length, matching string_t::GetSize().
static void OctetLengthVarcharFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &input = args.data[0];
	UnaryExecutor::Execute<string_t, int64_t>(input, result, args.size(),
	                                          [&](string_t val) { return static_cast<int64_t>(val.GetSize()); });
}

static void LoadInternal(ExtensionLoader &loader) {
	RegisterLocalExtensionContract(loader);
	RegisterLocalCatalogInspector(loader);
	RegisterPgCompatMath(loader);
	RegisterPgCompatTemporal(loader);
#ifdef PG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL
	RegisterMutationBindingProbe(loader);
#endif
	auto pg_adapter_scalar_function =
	    ScalarFunction("pg_adapter", {LogicalType::VARCHAR}, LogicalType::VARCHAR, PGAdapterScalarFun);
	pg_adapter_scalar_function.stability = FunctionStability::CONSISTENT;
	loader.RegisterFunction(pg_adapter_scalar_function);

	auto set_config_scalar_function =
	    ScalarFunction("set_config", {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN},
	                   LogicalType::VARCHAR, setConfigScalarFun);
	set_config_scalar_function.stability = FunctionStability::CONSISTENT;
	loader.RegisterFunction(set_config_scalar_function);

	auto pg_encoding_to_char_scalar_function =
	ScalarFunction("pg_encoding_to_char", {LogicalType::INTEGER},
					LogicalType::VARCHAR, pgEncodingToCharScalarFun);
	pg_encoding_to_char_scalar_function.stability = FunctionStability::CONSISTENT;
	loader.RegisterFunction(pg_encoding_to_char_scalar_function);

	auto pg_tablespace_location_scalar_function =
	ScalarFunction("pg_tablespace_location", {LogicalType::INTEGER},
					LogicalType::VARCHAR, pgTablespaceLocationScalarFun);
	pg_tablespace_location_scalar_function.stability = FunctionStability::CONSISTENT;
	loader.RegisterFunction(pg_tablespace_location_scalar_function);

	auto pg_show_all_settings_table_function = TableFunction("pg_show_all_settings", {}, pgShowAllSettingsFunction, PgShowAllSettingsBind,
	                                    PgShowAllSettingsInit);
	//pg_show_all_settings_table_function.stability = FunctionStability::CONSISTENT;
	loader.RegisterFunction(pg_show_all_settings_table_function);

	auto octet_length_varchar =
	    ScalarFunction("octet_length", {LogicalType::VARCHAR}, LogicalType::BIGINT, OctetLengthVarcharFun);
	octet_length_varchar.stability = FunctionStability::CONSISTENT;
	loader.AddFunctionOverload(std::move(octet_length_varchar));
}

void PgAdapterExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string PgAdapterExtension::Name() {
	return "pg_adapter";
}

std::string PgAdapterExtension::Version() const {
#ifdef EXT_VERSION_pg_adapter
	return EXT_VERSION_pg_adapter;
#else
	return "v1.5.3";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(pg_adapter, loader) {
	LoadInternal(loader);
}

}
