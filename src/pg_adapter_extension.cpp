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
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog.hpp"

#include <string>

namespace duckdb {

// This lookup deliberately never visits attached catalogs or invokes a target
// function's bind callback. duckdb_functions() enumerates remote schemas even
// when its result is filtered to a single local extension function.
struct LocalTableContractData : public TableFunctionData {
	bool present = false;
	bool compatible = false;
};
struct LocalTableContractState : public GlobalTableFunctionState {
	bool finished = false;
};

static unique_ptr<GlobalTableFunctionState> LocalTableContractInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<LocalTableContractState>();
}

static unique_ptr<FunctionData> LocalTableContractBind(ClientContext &context, TableFunctionBindInput &input,
                                                      vector<LogicalType> &types, vector<string> &names) {
	types = {LogicalType::BOOLEAN, LogicalType::BOOLEAN, LogicalType::BIGINT, LogicalType::VARCHAR};
	names = {"present", "compatible", "contract_version", "engine_version"};
	for (auto &value : input.inputs) {
		if (value.IsNull()) {
			throw InvalidInputException("local table contract arguments must not be NULL");
		}
	}
	auto result = make_uniq<LocalTableContractData>();
	auto entry = Catalog::GetSystemCatalog(context).GetEntry<TableFunctionCatalogEntry>(
	    context, DEFAULT_SCHEMA, input.inputs[0].GetValue<string>(), OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		return std::move(result);
	}
	result->present = true;
	auto &arguments = ListValue::GetChildren(input.inputs[1]);
	auto &named = ListValue::GetChildren(input.inputs[2]);
	for (auto &function : entry->functions.functions) {
		if (function.arguments.size() != arguments.size() || function.varargs.id() != LogicalTypeId::INVALID) {
			continue;
		}
		bool match = true;
		for (idx_t i = 0; i < arguments.size(); i++) {
			if (arguments[i].IsNull() || arguments[i].GetValue<string>() != function.arguments[i].ToString()) {
				match = false;
			}
		}
		for (auto &required : named) {
			if (required.IsNull()) {
				match = false;
				continue;
			}
			auto text = required.GetValue<string>();
			auto separator = text.find(':');
			auto parameter = function.named_parameters.find(text.substr(0, separator));
			if (separator == string::npos || parameter == function.named_parameters.end() ||
			    parameter->second.ToString() != text.substr(separator + 1)) {
				match = false;
			}
		}
		result->compatible = result->compatible || match;
	}
	return std::move(result);
}

static void LocalTableContractScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LocalTableContractState>();
	if (state.finished) {
		return;
	}
	auto &data = input.bind_data->Cast<LocalTableContractData>();
	output.SetCardinality(1);
	output.SetValue(0, 0, Value::BOOLEAN(data.present));
	output.SetValue(1, 0, Value::BOOLEAN(data.compatible));
	output.SetValue(2, 0, Value::BIGINT(1));
	output.SetValue(3, 0, Value(DuckDB::LibraryVersion()));
	state.finished = true;
}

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

static void LoadInternal(ExtensionLoader &loader) {
	loader.RegisterFunction(TableFunction("pg_local_table_function_v1",
	                                     {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR),
	                                      LogicalType::LIST(LogicalType::VARCHAR)},
	                                     LocalTableContractScan, LocalTableContractBind, LocalTableContractInit));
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
