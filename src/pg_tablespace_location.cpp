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

// pg_tablespace_location(tablespace_oid OID) RETURNS TEXT
static string defaultLocation = "";
void pgTablespaceLocationScalarFun(DataChunk &args, ExpressionState &state, Vector &result) {
    // 输入验证：检查是否有参数
    if (args.size() < 1) {
        throw std::runtime_error("Invalid input: No tablespace ID provided.");
    }

    // 获取输入参数
    auto &args0_vector = args.data[0];
    // 提取 tablespace ID
    auto val0 = args0_vector.GetValue(0).GetValue<int32_t>();

    // 查找 tablespace 的位置
    std::string tablespace_location = defaultLocation;

    // 设置结果向量
    auto result_data = FlatVector::GetData<string_t>(result);
    result_data[0] = StringVector::AddString(result, defaultLocation);
}

} // namespace duckdb