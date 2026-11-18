#include "pg_adapter_extension.hpp"
#include "duckdb.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/function/scalar_function.hpp"
#include <duckdb/parser/parsed_data/create_scalar_function_info.hpp>
#include "duckdb/function/table_function.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"

#include <string>

namespace duckdb {

struct PgShowAllSettingsBindData : public FunctionData {
	vector<Value> inputs;
	virtual ~PgShowAllSettingsBindData() {};

	virtual unique_ptr<FunctionData> Copy() const override {
		auto result = make_uniq<PgShowAllSettingsBindData>();
		result->inputs = inputs;
		return std::move(result);
	}

	virtual bool Equals(const FunctionData &other) const override {
		auto &other_data = (const PgShowAllSettingsBindData &)other;
		if (inputs.size() != other_data.inputs.size()) {
			return false;
		}
		for (size_t i = 0; i < inputs.size(); i++) {
			if (inputs[i] != other_data.inputs[i]) {
				return false;
			}
		}
		return true;
	}
};

struct PgShowAllSettingsGlobalState : public GlobalTableFunctionState {
public:
	PgShowAllSettingsGlobalState() : current(0) {
	}
	static unique_ptr<GlobalTableFunctionState> Create() {
		return make_uniq<PgShowAllSettingsGlobalState>();
	}

	idx_t MaxThreads() const override {
		return 1;
	}
	int64_t current;
};

unique_ptr<FunctionData> PgShowAllSettingsBind(ClientContext &context, TableFunctionBindInput &input,
                                                      vector<LogicalType> &return_types, vector<Identifier> &names) {
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("name");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("setting");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("unit");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("category");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("short_desc");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("extra_desc");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("context");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("vartype");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("source");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("min_val");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("max_val");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("enumvals");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("boot_val");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("reset_val");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("sourcefile");
	return_types.emplace_back(LogicalType::INTEGER);
	names.emplace_back("sourceline");
	return_types.emplace_back(LogicalType::VARCHAR);
	names.emplace_back("pending_restart");

	unique_ptr<PgShowAllSettingsBindData> bindData = make_uniq<PgShowAllSettingsBindData>();
	bindData->inputs = input.inputs;

	unique_ptr<FunctionData> result = std::move(bindData);
	return result;
}

unique_ptr<GlobalTableFunctionState> PgShowAllSettingsInit(ClientContext &context,
                                                                  TableFunctionInitInput &input) {
	auto result = PgShowAllSettingsGlobalState::Create();
	auto &state = (PgShowAllSettingsGlobalState &)*result;

	// Initialize current value
	state.current = 0;
	return result;
}

void pgShowAllSettingsFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = (PgShowAllSettingsGlobalState &)*input.global_state;
	int64_t end = 1;

	if (state.current >= end) {
		output.SetCardinality(0);
		return;
	}

	output.SetCardinality(1);
	auto name_vector = FlatVector::GetDataMutable<string_t>(output.data[0]);
	auto setting_vector = FlatVector::GetDataMutable<string_t>(output.data[1]);
	auto unit_vector = FlatVector::GetDataMutable<string_t>(output.data[2]);
	auto category_vector = FlatVector::GetDataMutable<string_t>(output.data[3]);
	auto short_desc_vector = FlatVector::GetDataMutable<string_t>(output.data[4]);
	auto extra_desc_vector = FlatVector::GetDataMutable<string_t>(output.data[5]);
	auto context_vector = FlatVector::GetDataMutable<string_t>(output.data[6]);
	auto vartype_vector = FlatVector::GetDataMutable<string_t>(output.data[7]);
	auto source_vector = FlatVector::GetDataMutable<string_t>(output.data[8]);
	auto min_val_vector = FlatVector::GetDataMutable<string_t>(output.data[9]);
	auto max_val_vector = FlatVector::GetDataMutable<string_t>(output.data[10]);
	auto enumvals_vector = FlatVector::GetDataMutable<string_t>(output.data[11]);
	auto boot_val_vector = FlatVector::GetDataMutable<string_t>(output.data[12]);
	auto reset_val_vector = FlatVector::GetDataMutable<string_t>(output.data[13]);
	auto sourcefile_vector = FlatVector::GetDataMutable<string_t>(output.data[14]);
	auto sourceline_vector = FlatVector::GetDataMutable<int32_t>(output.data[15]);
	auto pending_restart_vector = FlatVector::GetDataMutable<string_t>(output.data[16]);

	name_vector[0] = "bytea_output";
	setting_vector[0] = "hex";
	unit_vector[0] = "";
	category_vector[0] = "Client Connection Defaults / Statement Behavior";
	short_desc_vector[0] = "Sets the output format for bytea.";
	extra_desc_vector[0] = "";
	context_vector[0] = "user";
	vartype_vector[0] = "enum";
	source_vector[0] = "session";
	min_val_vector[0] = "";
	max_val_vector[0] = "";
	enumvals_vector[0] = "text,hex";
	boot_val_vector[0] = "hex";
	reset_val_vector[0] = "";
	sourcefile_vector[0] = "";
	sourceline_vector[0] = 0;
	pending_restart_vector[0] = "off";
	state.current += 1;
}

}
