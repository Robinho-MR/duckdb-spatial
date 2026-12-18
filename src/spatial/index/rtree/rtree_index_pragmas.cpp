#include "spatial/index/rtree/rtree_index.hpp"
#include "spatial/index/rtree/rtree_scanner.hpp"
#include "spatial/spatial_types.hpp"

#include <string>
#include <vector>

namespace spatial {

namespace {

//-------------------------------------------------------------------------
// pragma_rtree_index_info()
//-------------------------------------------------------------------------
struct IndexInfoRow {
	std::string catalog_name;
	std::string schema_name;
	std::string index_name;
	std::string table_name;
};

struct IndexInfoState {
	std::vector<IndexInfoRow> rows;
	idx_t position = 0;
};

void IndexInfoBind(cxx::TableFunction::BindInput &input) {
	auto varchar = input.GetContext().GetFactory().ParseType("VARCHAR");
	input.AddResultColumn("catalog_name", varchar);
	input.AddResultColumn("schema_name", varchar);
	input.AddResultColumn("index_name", varchar);
	input.AddResultColumn("table_name", varchar);
}

void IndexInfoInit(cxx::TableFunction::InitGlobalInput &input) {
	IndexInfoState state;
	input.GetContext().VisitIndexes(RTreeIndex::TYPE_NAME, [&](cxx::VisitedIndex &visited) {
		state.rows.push_back({std::string(visited.GetCatalogName()), std::string(visited.GetSchemaName()),
		                      std::string(visited.GetIndexName()), std::string(visited.GetTableName())});
	});
	input.SetGlobalState<IndexInfoState>(std::move(state));
}

void IndexInfoExec(cxx::TableFunction::ExecInput &input) {
	auto &state = input.GetGlobalState<IndexInfoState>();
	auto &factory = input.GetContext().GetFactory();
	auto chunk = input.GetOutputChunk();
	const auto count = MinValue<idx_t>(chunk.GetCapacity(), state.rows.size() - state.position);
	for (idx_t col = 0; col < 4; col++) {
		chunk.GetVector(col).SetSize(count);
	}
	for (idx_t i = 0; i < count; i++) {
		auto &row = state.rows[state.position++];
		chunk.GetVector(0).SetValue(i, cxx::Value::Create(factory, cxx::varchar_t(row.catalog_name)));
		chunk.GetVector(1).SetValue(i, cxx::Value::Create(factory, cxx::varchar_t(row.schema_name)));
		chunk.GetVector(2).SetValue(i, cxx::Value::Create(factory, cxx::varchar_t(row.index_name)));
		chunk.GetVector(3).SetValue(i, cxx::Value::Create(factory, cxx::varchar_t(row.table_name)));
	}
}

//-------------------------------------------------------------------------
// rtree_index_dump(index_name)
//-------------------------------------------------------------------------
struct IndexDumpBindData {
	std::string index_name;
	bool operator==(const IndexDumpBindData &other) const {
		return index_name == other.index_name;
	}
};

struct IndexDumpRow {
	int32_t level;
	RTreeBounds bounds;
	//! Negative for a node
	int64_t row_id;
};

struct IndexDumpState {
	std::vector<IndexDumpRow> rows;
	idx_t position = 0;
};

//! Splits `[catalog.][schema.]name` at its dots
std::vector<std::string> SplitQualifiedName(const std::string &name) {
	std::vector<std::string> parts;
	std::string current;
	for (auto c : name) {
		if (c == '.') {
			parts.push_back(current);
			current.clear();
		} else {
			current += c;
		}
	}
	parts.push_back(current);
	return parts;
}

void IndexDumpBind(cxx::TableFunction::BindInput &input) {
	auto argument = input.GetConstantArgument(0);
	if (argument.IsNull()) {
		throw BinderException("rtree_index_dump: the index name must not be NULL");
	}
	IndexDumpBindData data;
	data.index_name = std::string(argument.Get<cxx::varchar_t>().view());

	auto &factory = input.GetContext().GetFactory();
	input.AddResultColumn("level", factory.ParseType("INTEGER"));
	input.AddResultColumn("bounds", GeoTypes::BOX_2DF().ToCxx(factory));
	input.AddResultColumn("row_id", factory.ParseType("BIGINT"));
	input.SetBindData<IndexDumpBindData>(std::move(data));
}

void IndexDumpInit(cxx::TableFunction::InitGlobalInput &input) {
	auto &data = input.GetBindData<IndexDumpBindData>();
	IndexDumpState state;

	auto parts = SplitQualifiedName(data.index_name);
	if (parts.size() > 3) {
		throw BinderException("Index " + data.index_name + " not found");
	}
	cxx::IndexVisitFilter filter;
	filter.index_name = parts.back();
	if (parts.size() >= 2) {
		filter.schema = parts[parts.size() - 2];
	}
	if (parts.size() == 3) {
		filter.catalog = parts[0];
	}
	bool found = false;
	input.GetContext().VisitIndexes(
	    RTreeIndex::TYPE_NAME,
	    [&](cxx::VisitedIndex &visited) {
		    found = true;
		    visited.Stop();
		    auto &tree = visited.GetIndex<RTreeIndex>().GetTree();
		    auto &root = tree.GetRoot();
		    if (!root.pointer.IsSet()) {
			    return;
		    }
		    RTreeScanner scanner;
		    scanner.Init(root);
		    scanner.Scan(tree, [&](const RTreeEntry &entry, const idx_t &level) {
			    state.rows.push_back({static_cast<int32_t>(level), entry.bounds,
			                          entry.pointer.IsRowId() ? entry.pointer.GetRowId() : -1});
			    return RTreeScanResult::CONTINUE;
		    });
	    },
	    filter);
	if (!found) {
		throw BinderException("Index " + data.index_name + " not found");
	}
	input.SetGlobalState<IndexDumpState>(std::move(state));
}

void IndexDumpExec(cxx::TableFunction::ExecInput &input) {
	auto &state = input.GetGlobalState<IndexDumpState>();
	auto chunk = input.GetOutputChunk();
	const auto count = MinValue<idx_t>(chunk.GetCapacity(), state.rows.size() - state.position);
	if (count == 0) {
		return;
	}
	auto level_vec = chunk.GetVector(0);
	auto bounds_vec = chunk.GetVector(1);
	auto row_id_vec = chunk.GetVector(2);
	level_vec.SetSize(count);
	bounds_vec.SetSize(count);
	row_id_vec.SetSize(count);

	auto level_data = level_vec.GetDataMutable<int32_t>();
	float *bounds_data[4];
	for (idx_t i = 0; i < 4; i++) {
		bounds_data[i] = bounds_vec.GetChild(i).GetDataMutable<float>();
	}
	auto row_id_data = row_id_vec.GetDataMutable<int64_t>();
	for (idx_t i = 0; i < count; i++) {
		auto &row = state.rows[state.position++];
		level_data[i] = row.level;
		bounds_data[0][i] = row.bounds.min.x;
		bounds_data[1][i] = row.bounds.min.y;
		bounds_data[2][i] = row.bounds.max.x;
		bounds_data[3][i] = row.bounds.max.y;
		if (row.row_id < 0) {
			row_id_vec.SetNull(i);
		} else {
			row_id_data[i] = row.row_id;
		}
	}
}

} // namespace

void RegisterRTreeIndexPragmas(ExtensionLoader &loader) {
	auto &factory = loader.GetFactory();

	auto info = cxx::TableFunction::Create(factory);
	info.SetName("pragma_rtree_index_info");
	info.SetBindCallback(IndexInfoBind).SetInitGlobalCallback(IndexInfoInit).SetExecCallback(IndexInfoExec);
	loader.GetExtension().Register(info);

	auto dump = cxx::TableFunction::Create(factory);
	dump.SetName("rtree_index_dump");
	dump.WithSignature(
	    [&](cxx::FunctionSignature &sig) { sig.AddParameter("index_name", factory.ParseType("VARCHAR")); });
	dump.SetBindCallback(IndexDumpBind).SetInitGlobalCallback(IndexDumpInit).SetExecCallback(IndexDumpExec);
	loader.GetExtension().Register(dump);
}

} // namespace spatial
