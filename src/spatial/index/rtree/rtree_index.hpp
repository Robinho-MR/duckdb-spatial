#pragma once

#include "spatial/index/rtree/rtree.hpp"

#include "duckdb_cpp.hpp"

#include <memory>
#include <vector>

namespace spatial {

class ExtensionLoader;

//! The entries a worker of a parallel build collected
struct RTreeBuildLocal {
	std::vector<RTreeEntry> entries;
};

//! An R-tree over the bounding boxes of one GEOMETRY key
class RTreeIndex final : public cxx::IndexBuilder<RTreeBuildLocal> {
public:
	static constexpr const char *TYPE_NAME = "RTREE";
	//! The format version of the stream the index is stored as
	static constexpr uint32_t FORMAT_VERSION = 1;

	//! A predicate that implies that the bounding boxes of its two geometries intersect
	static constexpr idx_t STRATEGY_INTERSECTS = 1;
	//! ST_DWithin(a, b, distance): the bounding box of a intersects that of b, widened by the distance
	static constexpr idx_t STRATEGY_DWITHIN = 2;

	explicit RTreeIndex(cxx::IndexType::CreateInput &input);

	static void Register(ExtensionLoader &loader);

public:
	auto Append(const cxx::DataChunk &keys, const cxx::Vector &row_ids) -> void override;
	auto Delete(const cxx::DataChunk &keys, const cxx::Vector &row_ids) -> void override;
	auto Clear() -> void override;
	auto GetInMemorySize() const -> idx_t override;
	auto InitScan(cxx::IndexScanInit &init) const -> std::unique_ptr<cxx::IndexScan> override;
	auto Serialize(cxx::IndexWriter &writer) const -> void override;

	auto InitLocal(cxx::IndexBuildInput &input) -> std::unique_ptr<RTreeBuildLocal> override;
	auto Sink(RTreeBuildLocal &local, const cxx::DataChunk &keys, const cxx::Vector &row_ids,
	          cxx::IndexBuildInput &input) -> void override;
	auto Combine(RTreeBuildLocal &local, cxx::IndexBuildInput &input) -> void override;
	auto Finalize(cxx::IndexBuildInput &input) -> void override;

	const RTree &GetTree() const {
		return *tree;
	}

	//! Estimates the fraction of indexed rows whose bounds intersect the query, by walking the top of the tree
	double EstimateSelectivity(const RTreeBounds &query) const;

private:
	void Restore(cxx::IndexReader &reader, const std::string &name);
	//! Restores an index the R-tree stored before it moved to the C API, in two allocators: leaves, then branches
	void RestoreLegacy(const cxx::LegacyIndexStorage &storage, const std::string &name, const RTreeConfig &config);

private:
	std::unique_ptr<RTree> tree;
	//! The entries of a parallel build, until it finalizes
	std::vector<RTreeEntry> build_entries;
};

//! Registers pragma_rtree_index_info() and rtree_index_dump()
void RegisterRTreeIndexPragmas(ExtensionLoader &loader);

} // namespace spatial
