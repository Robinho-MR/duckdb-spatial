#pragma once

#include "spatial/index/rtree/rtree_node.hpp"

#include <memory>
#include <string>
#include <vector>

namespace spatial {

struct InsertResult;
struct DeleteResult;

struct RTreeConfig {
	idx_t max_node_capacity = 128;
	idx_t min_node_capacity = 50;

	idx_t GetNodeByteSize() const {
		return sizeof(RTreeNode) + (sizeof(RTreeEntry) * max_node_capacity);
	}
};

//! The nodes of a tree, each in an allocation of its own. Node ids start at 1, so that 0 stands for no node.
class RTreeNodePool {
public:
	explicit RTreeNodePool(idx_t node_byte_size);

	idx_t New();
	void Free(idx_t id);
	void Reset();

	RTreeNode &Get(idx_t id) const {
		D_ASSERT(id != 0 && id <= nodes.size() && nodes[id - 1]);
		return *reinterpret_cast<RTreeNode *>(nodes[id - 1].get());
	}

	//! The number of bytes the nodes take
	idx_t GetInMemorySize() const {
		return live_count * node_words * sizeof(uint64_t);
	}

private:
	idx_t node_words;
	std::vector<std::unique_ptr<uint64_t[]>> nodes;
	std::vector<idx_t> free_ids;
	idx_t live_count = 0;
};

struct RTree {
public:
	explicit RTree(const RTreeConfig &config_p) : pool(config_p.GetNodeByteSize()), config(config_p) {
	}

	void Insert(const RTreeEntry &entry) {
		RootInsert(root, entry);
	}

	//! Removes a row id; does nothing if the tree does not hold it
	void Delete(const RTreeEntry &entry) {
		if (root.pointer.IsSet()) {
			RootDelete(root, entry);
		}
	}

	const RTreeEntry &GetRoot() const {
		return root;
	}

	const RTreeConfig &GetConfig() const {
		return config;
	}

	void SetRoot(const RTreeEntry &entry) {
		root = entry;
	}

	void Reset() {
		pool.Reset();
		root.Clear();
		root.bounds = RTreeBounds();
	}

	idx_t GetInMemorySize() const {
		return pool.GetInMemorySize();
	}

	const RTreeNode &Ref(const RTreePointer &pointer) const {
		return pool.Get(pointer.Get());
	}
	RTreeNode &RefMutable(const RTreePointer &pointer) const {
		return pool.Get(pointer.Get());
	}

	RTreePointer MakePage(RTreeNodeType type);
	static RTreePointer MakeRowId(int64_t row_id);

	//! Builds the tree bottom up from row id entries (sort-tile-recursive packing), replacing its contents
	void BulkLoad(std::vector<RTreeEntry> &entries);

	std::string ToString() const;

private:
	void Free(RTreePointer &pointer);

	void RootInsert(RTreeEntry &root_entry, const RTreeEntry &new_entry);
	InsertResult NodeInsert(RTreeEntry &entry, const RTreeEntry &new_entry);
	InsertResult LeafInsert(RTreeEntry &entry, const RTreeEntry &new_entry);
	InsertResult BranchInsert(RTreeEntry &entry, const RTreeEntry &new_entry);
	RTreeEntry &PickSubtree(RTreeNode &node, const RTreeEntry &new_entry) const;

	RTreeEntry SplitNode(RTreeEntry &entry);
	void RebalanceSplitNodes(RTreeNode &src, RTreeNode &dst, bool split_axis, PointXY<float> &split_point) const;

	void RootDelete(RTreeEntry &root, const RTreeEntry &target);
	DeleteResult NodeDelete(RTreeEntry &entry, const RTreeEntry &target, std::vector<RTreeEntry> &orphans);
	DeleteResult LeafDelete(RTreeEntry &entry, const RTreeEntry &target, std::vector<RTreeEntry> &orphans);
	DeleteResult BranchDelete(RTreeEntry &entry, const RTreeEntry &target, std::vector<RTreeEntry> &orphans);
	void ReInsertNode(RTreeEntry &root, RTreeEntry &target);

private:
	RTreeNodePool pool;
	RTreeEntry root;
	const RTreeConfig config;
};

} // namespace spatial
