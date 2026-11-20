#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/constraints/not_null_constraint.hpp"
#include "duckdb/parser/constraints/unique_constraint.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"

#include <set>

namespace duckdb {

// Local catalog inspection deliberately resolves only the local default DuckDB
// catalog (and TEMP_CATALOG for session-local dependents). It never enumerates
// DatabaseManager::GetDatabases() or touches attached external catalogs.

struct LocalTableTargetData : public TableFunctionData {
	string schema_name;
	string table_name;
};

struct LocalRowListState : public GlobalTableFunctionState {
	vector<vector<Value>> rows;
	idx_t offset = 0;
};

static pair<string, string> ParseLocalTableInputs(const TableFunctionBindInput &input, const char *fn_name) {
	if (input.inputs.size() != 2 || input.inputs[0].IsNull() || input.inputs[1].IsNull()) {
		throw InvalidInputException("%s arguments must not be NULL", fn_name);
	}
	return {input.inputs[0].GetValue<string>(), input.inputs[1].GetValue<string>()};
}

static Catalog &GetLocalDuckCatalog(ClientContext &context, const char *fn_name) {
	auto &catalog = Catalog::GetCatalog(context, INVALID_CATALOG);
	if (!catalog.IsDuckCatalog()) {
		throw InvalidInputException("%s requires a local DuckDB catalog", fn_name);
	}
	return catalog;
}

static optional_ptr<TableCatalogEntry> LookupLocalTable(ClientContext &context, const char *fn_name,
                                                        const string &schema_name, const string &table_name) {
	auto &catalog = GetLocalDuckCatalog(context, fn_name);
	auto entry = catalog.GetEntry(context, CatalogType::TABLE_ENTRY, schema_name, table_name,
	                              OnEntryNotFound::RETURN_NULL);
	if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
		return nullptr;
	}
	return &entry->Cast<TableCatalogEntry>();
}

static void EmitRowListScan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<LocalRowListState>();
	if (state.offset >= state.rows.size()) {
		return;
	}
	idx_t count = 0;
	while (state.offset < state.rows.size() && count < STANDARD_VECTOR_SIZE) {
		const auto &row = state.rows[state.offset++];
		for (idx_t col = 0; col < row.size(); col++) {
			output.SetValue(col, count, row[col]);
		}
		count++;
	}
	output.SetCardinality(count);
}

static unique_ptr<FunctionData> LocalTableColumnsBind(ClientContext &, TableFunctionBindInput &input,
                                                      vector<LogicalType> &types, vector<string> &names) {
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::BOOLEAN, LogicalType::VARCHAR};
	names = {"column_name", "data_type", "is_nullable", "column_default"};
	auto parsed = ParseLocalTableInputs(input, "local_table_columns");
	auto data = make_uniq<LocalTableTargetData>();
	data->schema_name = std::move(parsed.first);
	data->table_name = std::move(parsed.second);
	return std::move(data);
}

static unique_ptr<GlobalTableFunctionState> LocalTableColumnsInit(ClientContext &context,
                                                                  TableFunctionInitInput &input) {
	auto state = make_uniq<LocalRowListState>();
	const auto &data = input.bind_data->Cast<LocalTableTargetData>();
	auto table = LookupLocalTable(context, "local_table_columns", data.schema_name, data.table_name);
	if (!table) {
		return std::move(state);
	}
	std::set<idx_t> not_null_cols;
	for (const auto &constraint : table->GetConstraints()) {
		if (constraint->type == ConstraintType::NOT_NULL) {
			const auto &not_null = constraint->Cast<NotNullConstraint>();
			not_null_cols.insert(not_null.index.index);
		}
	}
	const auto col_count = table->GetColumns().LogicalColumnCount();
	state->rows.reserve(col_count);
	for (idx_t col = 0; col < col_count; col++) {
		const auto &column = table->GetColumn(LogicalIndex(col));
		Value default_val;
		if (column.Generated()) {
			default_val = Value(column.GeneratedExpression().ToString());
		} else if (column.HasDefaultValue()) {
			default_val = Value(column.DefaultValue().ToString());
		}
		const auto &type = column.Type();
		Value type_val = type.id() == LogicalTypeId::INVALID ? Value() : Value(type.ToString());
		state->rows.push_back(
		    {Value(column.Name()), std::move(type_val), Value::BOOLEAN(not_null_cols.find(col) == not_null_cols.end()),
		     std::move(default_val)});
	}
	return std::move(state);
}

static unique_ptr<FunctionData> LocalTableConstraintsBind(ClientContext &, TableFunctionBindInput &input,
                                                          vector<LogicalType> &types, vector<string> &names) {
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::VARCHAR};
	names = {"constraint_type", "constraint_columns", "referenced_table", "referenced_columns"};
	auto parsed = ParseLocalTableInputs(input, "local_table_constraints");
	auto data = make_uniq<LocalTableTargetData>();
	data->schema_name = std::move(parsed.first);
	data->table_name = std::move(parsed.second);
	return std::move(data);
}

static unique_ptr<GlobalTableFunctionState> LocalTableConstraintsInit(ClientContext &context,
                                                                      TableFunctionInitInput &input) {
	auto state = make_uniq<LocalRowListState>();
	const auto &data = input.bind_data->Cast<LocalTableTargetData>();
	auto table = LookupLocalTable(context, "local_table_constraints", data.schema_name, data.table_name);
	if (!table) {
		return std::move(state);
	}
	for (const auto &constraint : table->GetConstraints()) {
		string constraint_type;
		vector<string> col_names;
		string referenced_table;
		vector<string> referenced_columns;
		switch (constraint->type) {
		case ConstraintType::CHECK: {
			constraint_type = "CHECK";
			const auto &check = constraint->Cast<CheckConstraint>();
			ParsedExpressionIterator::VisitExpression<ColumnRefExpression>(
			    *check.expression, [&](const ColumnRefExpression &colref) { col_names.push_back(colref.GetColumnName()); });
			break;
		}
		case ConstraintType::NOT_NULL: {
			constraint_type = "NOT NULL";
			const auto &not_null = constraint->Cast<NotNullConstraint>();
			col_names.push_back(table->GetColumn(not_null.index).GetName());
			break;
		}
		case ConstraintType::UNIQUE: {
			const auto &unique = constraint->Cast<UniqueConstraint>();
			constraint_type = unique.IsPrimaryKey() ? "PRIMARY KEY" : "UNIQUE";
			if (unique.HasIndex()) {
				col_names.push_back(table->GetColumn(unique.GetIndex()).GetName());
			} else {
				col_names = unique.GetColumnNames();
			}
			break;
		}
		case ConstraintType::FOREIGN_KEY: {
			const auto &fk = constraint->Cast<ForeignKeyConstraint>();
			if (fk.info.type == ForeignKeyType::FK_TYPE_PRIMARY_KEY_TABLE) {
				continue;
			}
			constraint_type = "FOREIGN KEY";
			col_names = fk.fk_columns;
			referenced_table = fk.info.table;
			referenced_columns = fk.pk_columns;
			break;
		}
		default:
			throw NotImplementedException("Unimplemented constraint for local_table_constraints");
		}
		state->rows.push_back({Value(std::move(constraint_type)), Value(StringUtil::Join(col_names, ",")),
		                       Value(std::move(referenced_table)),
		                       Value(StringUtil::Join(referenced_columns, ","))});
	}
	return std::move(state);
}

static unique_ptr<FunctionData> LocalTableIndexesBind(ClientContext &, TableFunctionBindInput &input,
                                                      vector<LogicalType> &types, vector<string> &names) {
	types = {LogicalType::VARCHAR, LogicalType::VARCHAR};
	names = {"index_name", "sql"};
	auto parsed = ParseLocalTableInputs(input, "local_table_indexes");
	auto data = make_uniq<LocalTableTargetData>();
	data->schema_name = std::move(parsed.first);
	data->table_name = std::move(parsed.second);
	return std::move(data);
}

static unique_ptr<GlobalTableFunctionState> LocalTableIndexesInit(ClientContext &context,
                                                                  TableFunctionInitInput &input) {
	auto state = make_uniq<LocalRowListState>();
	const auto &data = input.bind_data->Cast<LocalTableTargetData>();
	auto &catalog = GetLocalDuckCatalog(context, "local_table_indexes");
	auto schema_entry = catalog.GetSchema(context, data.schema_name, OnEntryNotFound::RETURN_NULL);
	if (!schema_entry) {
		return std::move(state);
	}
	schema_entry->Scan(context, CatalogType::INDEX_ENTRY, [&](CatalogEntry &entry) {
		auto &index = entry.Cast<IndexCatalogEntry>();
		if (StringUtil::CIEquals(index.GetSchemaName(), data.schema_name) &&
		    StringUtil::CIEquals(index.GetTableName(), data.table_name)) {
			auto sql = index.ToSQL();
			state->rows.push_back({Value(index.name), sql.empty() ? Value() : Value(std::move(sql))});
		}
	});
	return std::move(state);
}

static unique_ptr<FunctionData> LocalTableDependentsBind(ClientContext &, TableFunctionBindInput &input,
                                                         vector<LogicalType> &types, vector<string> &names) {
	types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT};
	names = {"referencing_constraints", "referencing_views", "referencing_macros"};
	auto parsed = ParseLocalTableInputs(input, "local_table_dependents");
	auto data = make_uniq<LocalTableTargetData>();
	data->schema_name = std::move(parsed.first);
	data->table_name = std::move(parsed.second);
	return std::move(data);
}

static unique_ptr<GlobalTableFunctionState> LocalTableDependentsInit(ClientContext &context,
                                                                     TableFunctionInitInput &input) {
	auto state = make_uniq<LocalRowListState>();
	const auto &data = input.bind_data->Cast<LocalTableTargetData>();
	auto &local_catalog = GetLocalDuckCatalog(context, "local_table_dependents");
	const auto target_lower = StringUtil::Lower(data.table_name);
	int64_t referencing_constraints = 0;
	int64_t referencing_views = 0;
	int64_t referencing_macros = 0;

	auto scan_catalog = [&](Catalog &cat) {
		cat.ScanSchemas(context, [&](SchemaCatalogEntry &schema) {
			schema.Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
				if (entry.type != CatalogType::TABLE_ENTRY) {
					return;
				}
				const auto &table = entry.Cast<TableCatalogEntry>();
				for (const auto &constraint : table.GetConstraints()) {
					if (constraint->type != ConstraintType::FOREIGN_KEY) {
						continue;
					}
					const auto &fk = constraint->Cast<ForeignKeyConstraint>();
					if (fk.info.type == ForeignKeyType::FK_TYPE_PRIMARY_KEY_TABLE) {
						continue;
					}
					if (StringUtil::CIEquals(fk.info.table, data.table_name) &&
					    (fk.info.schema.empty() || StringUtil::CIEquals(fk.info.schema, data.schema_name))) {
						referencing_constraints++;
					}
				}
			});
			schema.Scan(context, CatalogType::VIEW_ENTRY, [&](CatalogEntry &entry) {
				if (entry.type != CatalogType::VIEW_ENTRY) {
					return;
				}
				const auto &view = entry.Cast<ViewCatalogEntry>();
				if (!view.internal && StringUtil::Contains(StringUtil::Lower(view.ToSQL()), target_lower)) {
					referencing_views++;
				}
			});
			schema.Scan(context, CatalogType::MACRO_ENTRY, [&](CatalogEntry &entry) {
				if (entry.type != CatalogType::MACRO_ENTRY || entry.internal) {
					return;
				}
				const auto &macro_entry = entry.Cast<ScalarMacroCatalogEntry>();
				for (const auto &macro_ptr : macro_entry.macros) {
					if (macro_ptr && macro_ptr->type == MacroType::SCALAR_MACRO) {
						const auto &func = macro_ptr->Cast<ScalarMacroFunction>();
						if (func.expression &&
						    StringUtil::Contains(StringUtil::Lower(func.expression->ToString()), target_lower)) {
							referencing_macros++;
						}
					}
				}
			});
			schema.Scan(context, CatalogType::TABLE_MACRO_ENTRY, [&](CatalogEntry &entry) {
				if (entry.type != CatalogType::TABLE_MACRO_ENTRY || entry.internal) {
					return;
				}
				const auto &macro_entry = entry.Cast<TableMacroCatalogEntry>();
				for (const auto &macro_ptr : macro_entry.macros) {
					if (macro_ptr && macro_ptr->type == MacroType::TABLE_MACRO) {
						const auto &func = macro_ptr->Cast<TableMacroFunction>();
						if (func.query_node &&
						    StringUtil::Contains(StringUtil::Lower(func.query_node->ToString()), target_lower)) {
							referencing_macros++;
						}
					}
				}
			});
		});
	};

	scan_catalog(local_catalog);
	auto temp_catalog = Catalog::GetCatalogEntry(context, TEMP_CATALOG);
	if (temp_catalog && temp_catalog.get() != &local_catalog && temp_catalog->IsDuckCatalog()) {
		scan_catalog(*temp_catalog);
	}

	state->rows.push_back({Value::BIGINT(referencing_constraints), Value::BIGINT(referencing_views),
	                       Value::BIGINT(referencing_macros)});
	return std::move(state);
}

void RegisterLocalCatalogInspector(ExtensionLoader &loader) {
	loader.RegisterFunction(TableFunction("local_table_columns", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                      EmitRowListScan, LocalTableColumnsBind, LocalTableColumnsInit));
	loader.RegisterFunction(TableFunction("local_table_constraints", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                      EmitRowListScan, LocalTableConstraintsBind, LocalTableConstraintsInit));
	loader.RegisterFunction(TableFunction("local_table_indexes", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                      EmitRowListScan, LocalTableIndexesBind, LocalTableIndexesInit));
	loader.RegisterFunction(TableFunction("local_table_dependents", {LogicalType::VARCHAR, LogicalType::VARCHAR},
	                                      EmitRowListScan, LocalTableDependentsBind, LocalTableDependentsInit));
}

} // namespace duckdb
