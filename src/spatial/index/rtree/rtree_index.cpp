#include "spatial/index/rtree/rtree_index.hpp"

#include "spatial/geometry/geometry_serialization.hpp"
#include "spatial/index/rtree/rtree_scanner.hpp"
#include "spatial/spatial_settings.hpp"
#include "spatial/util/math.hpp"

#include <cmath>
#include <cstring>

namespace spatial {

namespace {

//------------------------------------------------------------------------------
// Configuration
//------------------------------------------------------------------------------
int64_t GetIntegerOption(const cxx::Value &value, const char *name) {
	if (value.IsNull()) {
		throw InvalidInputException(string("RTree: ") + name + " must be an integer");
	}
	return value.Get<int64_t>();
}

RTreeConfig ParseOptions(cxx::IndexType::CreateInput &input) {
	RTreeConfig config = {};

	const auto max_capacity = input.GetOption("max_node_capacity");
	if (max_capacity) {
		const auto val = GetIntegerOption(*max_capacity, "max_node_capacity");
		if (val < 4) {
			throw InvalidInputException("RTree: max_node_capacity must be at least 4");
		}
		if (val > 255) {
			throw InvalidInputException("RTree: max_node_capacity must be at most 255");
		}
		config.max_node_capacity = static_cast<idx_t>(val);
	}

	const auto min_capacity = input.GetOption("min_node_capacity");
	if (min_capacity) {
		const auto val = GetIntegerOption(*min_capacity, "min_node_capacity");
		if (val < 0) {
			throw InvalidInputException("RTree: min_node_capacity must be at least 0");
		}
		if (static_cast<idx_t>(val) > config.max_node_capacity / 2) {
			throw InvalidInputException("RTree: min_node_capacity must be at most 'max_node_capacity / 2'");
		}
		config.min_node_capacity = static_cast<idx_t>(val);
	} else if (max_capacity) {
		// Without a min capacity, use 40% of the max capacity
		config.min_node_capacity = static_cast<idx_t>(std::ceil(static_cast<double>(config.max_node_capacity) * 0.4));
	}
	return config;
}

//------------------------------------------------------------------------------
// Entries
//------------------------------------------------------------------------------

//! Converts geometries to index entries from the bounds in their WKB, skipping empty geometries
template <class CALLBACK>
void ForEachEntry(const cxx::DataChunk &keys, const cxx::Vector &row_ids, CALLBACK &&callback) {
	const auto count = keys.GetRowCount();
	if (count == 0) {
		return;
	}
	auto geometries = keys.GetVector(0);
	// Storage may hand out geometries in a shredded layout
	geometries.Flatten();
	const auto geom_view = geometries.GetView();
	const auto geom_data = geom_view.Data<cxx::blob_t>();
	const auto row_view = row_ids.GetView();
	const auto row_data = row_view.Data<int64_t>();

	for (idx_t i = 0; i < count; i++) {
		if (!geom_view.IsValid(i) || !row_view.IsValid(i)) {
			continue;
		}
		const auto &blob = geom_data[geom_view.SelAt(i)];
		RTreeBounds box;
		if (!Serde::TryGetBounds(string_t(blob.data(), blob.size()), box)) {
			continue;
		}
		callback(RTreeEntry {RTree::MakeRowId(row_data[row_view.SelAt(i)]), box});
	}
}

//------------------------------------------------------------------------------
// Scan
//------------------------------------------------------------------------------
class RTreeIndexScan final : public cxx::IndexScan {
public:
	RTreeIndexScan(const RTree &tree_p, const RTreeBounds &query_p) : tree(tree_p), query(query_p) {
		auto &root = tree.GetRoot();
		if (root.pointer.IsSet() && query.Intersects(root.bounds)) {
			scanner.Init(root);
		}
	}

	auto Scan(int64_t *row_ids, idx_t capacity) -> idx_t override {
		idx_t output_idx = 0;
		scanner.Scan(tree, [&](const RTreeEntry &entry, const idx_t &) {
			if (!query.Intersects(entry.bounds)) {
				return RTreeScanResult::SKIP;
			}
			if (entry.pointer.IsRowId()) {
				row_ids[output_idx++] = entry.pointer.GetRowId();
				if (output_idx == capacity) {
					return RTreeScanResult::YIELD;
				}
			}
			return RTreeScanResult::CONTINUE;
		});
		return output_idx;
	}

private:
	const RTree &tree;
	const RTreeBounds query;
	RTreeScanner scanner;
};

//! The bounds a row has to intersect to satisfy a scan key. False when the key does not narrow the scan.
bool TryGetKeyBounds(const cxx::IndexScanKey &key, RTreeBounds &bounds) {
	if (key.key_index != 0 || key.arguments.empty()) {
		return false;
	}
	auto &geometry = key.arguments[0];
	if (geometry.IsNull() || geometry.GetLogicalType().GetTypeId() != cxx::LogicalTypeId::GEOMETRY) {
		return false;
	}
	const auto wkb = geometry.GetGeometry().wkb;
	if (!Serde::TryGetBounds(string_t(wkb.data(), static_cast<uint32_t>(wkb.size())), bounds)) {
		// An empty geometry
		return false;
	}
	if (key.strategy_id == RTreeIndex::STRATEGY_INTERSECTS) {
		return key.arguments.size() == 1;
	}
	if (key.strategy_id != RTreeIndex::STRATEGY_DWITHIN || key.arguments.size() != 2 || key.arguments[1].IsNull()) {
		return false;
	}
	const auto distance = key.arguments[1].Get<double>();
	if (!(distance >= 0)) {
		// A negative or NaN distance never matches
		return false;
	}
	const auto f_distance = MathUtil::DoubleToFloatUp(distance);
	bounds.min.x -= f_distance;
	bounds.min.y -= f_distance;
	bounds.max.x += f_distance;
	bounds.max.y += f_distance;
	return true;
}

//! Estimates the fraction of the rows below an entry that intersect the query. Partial overlaps descend into the node,
//! within a budget of nodes, and fall back to the overlapping area after that.
double EstimateOverlap(const RTree &tree, const RTreeEntry &entry, const RTreeBounds &query, idx_t &node_budget) {
	if (!query.Intersects(entry.bounds)) {
		return 0.0;
	}
	if (query.Contains(entry.bounds)) {
		return 1.0;
	}
	if (entry.pointer.IsPage() && node_budget != 0) {
		node_budget--;
		auto &node = tree.Ref(entry.pointer);
		const auto count = node.GetCount();
		if (count == 0) {
			return 0.0;
		}
		double sum = 0;
		for (idx_t i = 0; i < count; i++) {
			sum += EstimateOverlap(tree, node.begin()[i], query, node_budget);
		}
		// Node capacities are bounded, so each child holds about an equal share of the rows
		return sum / static_cast<double>(count);
	}
	const auto area = entry.bounds.Area();
	if (area <= 0) {
		// Degenerate bounds, e.g. a point, that intersect the query
		return 1.0;
	}
	return static_cast<double>(entry.bounds.OverlapArea(query)) / static_cast<double>(area);
}

//------------------------------------------------------------------------------
// Storage
//------------------------------------------------------------------------------
void WriteNode(const RTree &tree, const RTreePointer &pointer, cxx::IndexWriter &writer) {
	auto &node = tree.Ref(pointer);
	writer.Write<uint8_t>(static_cast<uint8_t>(pointer.GetType()));
	writer.Write<uint32_t>(static_cast<uint32_t>(node.GetCount()));
	if (pointer.IsLeafPage()) {
		// Bounds and row ids, in one piece
		writer.Write(node.begin(), node.GetCount() * sizeof(RTreeEntry));
		return;
	}
	for (auto &entry : node) {
		writer.Write(&entry.bounds, sizeof(RTreeBounds));
		WriteNode(tree, entry.pointer, writer);
	}
}

RTreePointer ReadNode(RTree &tree, cxx::IndexReader &reader, idx_t max_count) {
	const auto type = static_cast<RTreeNodeType>(reader.Read<uint8_t>());
	const auto count = reader.Read<uint32_t>();
	if ((type != RTreeNodeType::LEAF_PAGE && type != RTreeNodeType::BRANCH_PAGE) || count > max_count) {
		throw IOException("RTree: the stored index is corrupt");
	}
	auto pointer = tree.MakePage(type);
	auto &node = tree.RefMutable(pointer);
	if (type == RTreeNodeType::LEAF_PAGE) {
		std::vector<RTreeEntry> entries(count);
		reader.ReadExact(entries.data(), count * sizeof(RTreeEntry));
		for (auto &entry : entries) {
			if (!entry.pointer.IsRowId()) {
				throw IOException("RTree: the stored index is corrupt");
			}
			node.PushEntry(entry);
		}
		return pointer;
	}
	for (idx_t i = 0; i < count; i++) {
		RTreeEntry entry;
		reader.ReadExact(&entry.bounds, sizeof(RTreeBounds));
		entry.pointer = ReadNode(tree, reader, max_count);
		node.PushEntry(entry);
	}
	return pointer;
}

//! Copies a node the R-tree stored before it moved to the C API, and the nodes under it. A node is a segment of the
//! leaf allocator (0) or the branch allocator (1), laid out as an `RTreeNode`: a count, then the entries.
RTreePointer ReadLegacyNode(RTree &tree, const cxx::LegacyIndexStorage &storage, const RTreePointer &pointer,
                            idx_t max_count, idx_t depth) {
	static constexpr idx_t LEAF_ALLOCATOR = 0;
	static constexpr idx_t BRANCH_ALLOCATOR = 1;
	// A tree of nodes of at least two entries holds no more than 2^64 rows in 64 levels
	if (!pointer.IsPage() || depth > 64) {
		throw IOException("RTree: the stored index is corrupt");
	}
	const auto segment = storage.GetSegment(pointer.IsLeafPage() ? LEAF_ALLOCATOR : BRANCH_ALLOCATOR, pointer.Get());
	if (segment.size() < sizeof(RTreeNode)) {
		throw IOException("RTree: the stored index is corrupt");
	}
	uint32_t count = 0;
	std::memcpy(&count, segment.data(), sizeof(count));
	if (count > max_count || sizeof(RTreeNode) + count * sizeof(RTreeEntry) > segment.size()) {
		throw IOException("RTree: the stored index is corrupt");
	}
	std::vector<RTreeEntry> entries(count);
	std::memcpy(static_cast<void *>(entries.data()), segment.data() + sizeof(RTreeNode), count * sizeof(RTreeEntry));

	const auto result = tree.MakePage(pointer.GetType());
	for (auto &entry : entries) {
		if (pointer.IsLeafPage()) {
			if (!entry.pointer.IsRowId()) {
				throw IOException("RTree: the stored index is corrupt");
			}
		} else {
			entry.pointer = ReadLegacyNode(tree, storage, entry.pointer, max_count, depth + 1);
		}
		tree.RefMutable(result).PushEntry(entry);
	}
	return result;
}

} // namespace

//------------------------------------------------------------------------------
// RTreeIndex
//------------------------------------------------------------------------------
RTreeIndex::RTreeIndex(cxx::IndexType::CreateInput &input) {
	if (input.GetKeyCount() != 1) {
		throw BinderException("RTree indexes can only be created over a single column.");
	}
	if (input.GetKeyType(0).GetTypeId() != cxx::LogicalTypeId::GEOMETRY) {
		throw BinderException("RTree indexes can only be created over GEOMETRY columns.");
	}
	if (auto storage = input.GetLegacyStorage()) {
		RestoreLegacy(*storage, string(input.GetName()), ParseOptions(input));
		return;
	}
	if (auto reader = input.GetReader()) {
		Restore(*reader, string(input.GetName()));
		return;
	}
	tree = make_uniq<RTree>(ParseOptions(input));
}

void RTreeIndex::RestoreLegacy(const cxx::LegacyIndexStorage &storage, const string &name, const RTreeConfig &config) {
	if (storage.GetAllocatorCount() != 2) {
		throw IOException("Cannot load RTree index \"" + name + "\": it was stored in an unknown layout");
	}
	tree = make_uniq<RTree>(config);
	// The first segment of an allocator is at payload 0: only a root without a node type is no root
	const auto stored_root = storage.GetRoot();
	if (stored_root == 0) {
		return;
	}
	RTreePointer root;
	root.Set(stored_root);
	root.SetMetadata(static_cast<uint8_t>(stored_root >> 56));
	auto copy = ReadLegacyNode(*tree, storage, root, config.max_node_capacity, 0);
	tree->SetRoot(RTreeEntry {copy, tree->Ref(copy).GetBounds()});
}

void RTreeIndex::Restore(cxx::IndexReader &reader, const string &name) {
	if (reader.ReadHeader() != FORMAT_VERSION) {
		throw IOException("Cannot load RTree index \"" + name + "\": it was stored in an unknown format version");
	}
	RTreeConfig config;
	config.max_node_capacity = reader.Read<uint32_t>();
	config.min_node_capacity = reader.Read<uint32_t>();
	if (config.max_node_capacity < 4 || config.max_node_capacity > 255 ||
	    config.min_node_capacity > config.max_node_capacity / 2) {
		throw IOException("Cannot load RTree index \"" + name + "\": the stored index is corrupt");
	}
	tree = make_uniq<RTree>(config);
	if (reader.Read<uint8_t>() == 0) {
		return;
	}
	auto root = ReadNode(*tree, reader, config.max_node_capacity);
	tree->SetRoot(RTreeEntry {root, tree->Ref(root).GetBounds()});
}

auto RTreeIndex::Serialize(cxx::IndexWriter &writer) const -> void {
	writer.WriteHeader(FORMAT_VERSION);
	auto &config = tree->GetConfig();
	writer.Write<uint32_t>(static_cast<uint32_t>(config.max_node_capacity));
	writer.Write<uint32_t>(static_cast<uint32_t>(config.min_node_capacity));
	auto &root = tree->GetRoot();
	writer.Write<uint8_t>(root.pointer.IsSet() ? 1 : 0);
	if (root.pointer.IsSet()) {
		WriteNode(*tree, root.pointer, writer);
	}
}

auto RTreeIndex::Append(const cxx::DataChunk &keys, const cxx::Vector &row_ids) -> void {
	ForEachEntry(keys, row_ids, [&](const RTreeEntry &entry) { tree->Insert(entry); });
}

auto RTreeIndex::Delete(const cxx::DataChunk &keys, const cxx::Vector &row_ids) -> void {
	ForEachEntry(keys, row_ids, [&](const RTreeEntry &entry) { tree->Delete(entry); });
}

auto RTreeIndex::Clear() -> void {
	tree->Reset();
	build_entries.clear();
}

auto RTreeIndex::GetInMemorySize() const -> idx_t {
	return tree->GetInMemorySize() + build_entries.capacity() * sizeof(RTreeEntry);
}

auto RTreeIndex::InitLocal(cxx::IndexBuildInput &) -> std::unique_ptr<RTreeBuildLocal> {
	return make_uniq<RTreeBuildLocal>();
}

auto RTreeIndex::Sink(RTreeBuildLocal &local, const cxx::DataChunk &keys, const cxx::Vector &row_ids,
                      cxx::IndexBuildInput &) -> void {
	ForEachEntry(keys, row_ids, [&](const RTreeEntry &entry) { local.entries.push_back(entry); });
}

auto RTreeIndex::Combine(RTreeBuildLocal &local, cxx::IndexBuildInput &) -> void {
	if (build_entries.empty()) {
		build_entries = std::move(local.entries);
		return;
	}
	build_entries.insert(build_entries.end(), local.entries.begin(), local.entries.end());
	local.entries = {};
}

auto RTreeIndex::Finalize(cxx::IndexBuildInput &) -> void {
	tree->BulkLoad(build_entries);
	build_entries = {};
}

double RTreeIndex::EstimateSelectivity(const RTreeBounds &query) const {
	// Only partially overlapping nodes use up the budget, so this covers the query boundary of large trees
	static constexpr idx_t ESTIMATE_NODE_BUDGET = 256;
	idx_t node_budget = ESTIMATE_NODE_BUDGET;
	return EstimateOverlap(*tree, tree->GetRoot(), query, node_budget);
}

auto RTreeIndex::InitScan(cxx::IndexScanInit &init) const -> std::unique_ptr<cxx::IndexScan> {
	// Every key narrows down the rows: scan the intersection of their bounds
	bool has_query = false;
	RTreeBounds query;
	for (auto &key : init.GetScanKeys()) {
		RTreeBounds bounds;
		if (!TryGetKeyBounds(key, bounds)) {
			continue;
		}
		if (!has_query) {
			query = bounds;
			has_query = true;
			continue;
		}
		query.min.x = MaxValue(query.min.x, bounds.min.x);
		query.min.y = MaxValue(query.min.y, bounds.min.y);
		query.max.x = MinValue(query.max.x, bounds.max.x);
		query.max.y = MinValue(query.max.y, bounds.max.y);
	}
	if (!has_query) {
		return nullptr;
	}

	// Fetching rows by row id only beats a table scan for a selective query
	ClientContext context(&init.GetContext());
	const auto total_rows = init.GetTableRowCount();
	const auto max_ratio = SpatialSettings::RTreeIndexScanRatio(context);
	const auto min_rows = SpatialSettings::RTreeIndexScanMinRows(context);
	const auto max_rows = MaxValue<double>(max_ratio * static_cast<double>(total_rows), static_cast<double>(min_rows));
	const auto estimated_rows = EstimateSelectivity(query) * static_cast<double>(total_rows);
	if (estimated_rows > max_rows) {
		return nullptr;
	}
	return make_uniq<RTreeIndexScan>(*tree, query);
}

void RTreeIndex::Register(ExtensionLoader &loader) {
	auto index_type = cxx::IndexType::Create<RTreeIndex>(loader.GetFactory(), TYPE_NAME);
	// Each implies that the bounding boxes of its arguments intersect; the key may be either argument
	static constexpr const char *PREDICATES[] = {
	    "ST_Equals",   "ST_Intersects", "ST_Touches",   "ST_Crosses",          "ST_Within", "ST_Contains",
	    "ST_Overlaps", "ST_Covers",     "ST_CoveredBy", "ST_ContainsProperly", "&&",        "ST_Intersects_Extent"};
	for (auto name : PREDICATES) {
		for (idx_t key_argument = 0; key_argument < 2; key_argument++) {
			index_type.AddFilterStrategy(STRATEGY_INTERSECTS, name).SetKeyArgument(key_argument);
		}
	}
	for (idx_t key_argument = 0; key_argument < 2; key_argument++) {
		index_type.AddFilterStrategy(STRATEGY_DWITHIN, "ST_DWithin").SetKeyArgument(key_argument);
	}
	loader.GetExtension().Register(index_type);
}

} // namespace spatial
