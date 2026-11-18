#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/identifier.hpp"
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
                                                      vector<LogicalType> &types, vector<Identifier> &names) {
	types = {LogicalType::BOOLEAN, LogicalType::BOOLEAN};
	names = {Identifier("present"), Identifier("compatible")};
	for (auto &value : input.inputs) {
		if (value.IsNull()) {
			throw InvalidInputException("local table contract arguments must not be NULL");
		}
	}
	auto result = make_uniq<LocalTableContractData>();
	auto entry = Catalog::GetSystemCatalog(context).GetEntry<TableFunctionCatalogEntry>(
	    context, Identifier(DEFAULT_SCHEMA), Identifier(input.inputs[0].GetValue<string>()),
	    OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		return std::move(result);
	}
	result->present = true;
	auto &arguments = ListValue::GetChildren(input.inputs[1]);
	auto &named = ListValue::GetChildren(input.inputs[2]);
	for (auto &function_ptr : entry->functions.functions) {
		auto &sig = function_ptr->GetSignature();
		if (sig.GetArgs() || sig.GetPositionalParameterCount() != arguments.size()) {
			continue;
		}
		bool match = true;
		for (idx_t i = 0; i < arguments.size(); i++) {
			if (arguments[i].IsNull() ||
			    arguments[i].GetValue<string>() != sig.GetParameter(i).GetType().ToString()) {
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
			if (separator == string::npos) {
				match = false;
				continue;
			}
			auto param_name = Identifier(text.substr(0, separator));
			auto param_type = text.substr(separator + 1);
			auto idx = sig.GetParameterIndexByName(param_name);
			if (idx.IsValid()) {
				if (sig.GetParameter(idx.GetIndex()).GetType().ToString() != param_type) {
					match = false;
				}
				continue;
			}
			auto typed_kwargs = sig.GetTypedKwargs();
			auto option = typed_kwargs ? typed_kwargs->Find(param_name) : nullptr;
			if (!option || option->type.ToString() != param_type) {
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
