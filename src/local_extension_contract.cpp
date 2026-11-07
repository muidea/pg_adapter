#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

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
	types = {LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	names = {"present", "compatible"};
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
	state.finished = true;
}

void RegisterLocalExtensionContract(ExtensionLoader &loader) {
	loader.RegisterFunction(TableFunction("local_table_function_contract",
	                                     {LogicalType::VARCHAR, LogicalType::LIST(LogicalType::VARCHAR),
	                                      LogicalType::LIST(LogicalType::VARCHAR)},
	                                     LocalTableContractScan, LocalTableContractBind, LocalTableContractInit));
}

} // namespace duckdb
