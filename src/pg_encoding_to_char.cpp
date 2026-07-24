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

// set_config(setting_name TEXT, new_value TEXT, is_local BOOLEAN) RETURNS TEXT
/*
void pgEncodingToCharScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &args0_vector = args.data[0];
	auto val0 = args0_vector.GetValue(0).GetValue<int8_t>();
	Vector val(LogicalType::VARCHAR, 1);
	auto data = FlatVector::GetData<string_t>(val);
	switch (val0) {
	case 0:
		data[0] = "SQL_ASCII";
		break;
	case 6:
		data[0] = "UTF8";
		break;
	case 8:
		data[0] = "LATIN1";
		break;
	default:
		data[0] = "UNKNOWN";
	}
	result.Reference(val);
}
*/

void pgEncodingToCharScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
	// The adapter only needs mock encoding names, but DuckDB scalar functions
	// execute over a vector of rows. Populate every result value so operators
	// such as ORDER BY never read uninitialized string_t entries.
	UnaryExecutor::Execute<int32_t, string_t>(args.data[0], result, args.size(),
	                                          [&](int32_t encoding) {
			const char *name = "UNKNOWN";
			switch (encoding) {
			case 0:
				name = "SQL_ASCII";
				break;
			case 6:
				name = "UTF8";
				break;
			case 8:
				name = "LATIN1";
				break;
			}
			return StringVector::AddString(result, name);
		});
}


} // namespace duckdb
