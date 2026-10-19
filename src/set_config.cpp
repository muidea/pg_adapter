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

// set_config(setting_name TEXT, new_value TEXT, is_local BOOLEAN) RETURNS TEXT
void setConfigScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	TernaryExecutor::Execute<string_t, string_t, bool, string_t>(
	    args.data[0], args.data[1], args.data[2], result, args.size(),
	    [&](string_t, string_t value, bool) { return StringVector::AddString(result, value); });
}


}