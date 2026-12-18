#pragma once

#include "spatial/geometry/bbox.hpp"

#include <algorithm>
#include <cstdint>

namespace spatial {

//-------------------------------------------------------------
// RTree Pointer
//-------------------------------------------------------------

enum class RTreeNodeType : uint8_t {
	ROW_ID = 0,
	LEAF_PAGE = 1,
	BRANCH_PAGE = 2,
};

//! A row id or a node of the tree: the node type in the top byte, the row id or node id in the 56 bits below
class RTreePointer {
	static constexpr uint64_t AND_PAYLOAD = 0x00FFFFFFFFFFFFFF;
	static constexpr uint8_t SHIFT_METADATA = 56;

public:
	RTreePointer() = default;

	uint64_t Get() const {
		return data & AND_PAYLOAD;
	}
	void Set(uint64_t value) {
		data = (data & ~AND_PAYLOAD) | (value & AND_PAYLOAD);
	}
	uint8_t GetMetadata() const {
		return static_cast<uint8_t>(data >> SHIFT_METADATA);
	}
	void SetMetadata(uint8_t metadata) {
		data = (data & AND_PAYLOAD) | (static_cast<uint64_t>(metadata) << SHIFT_METADATA);
	}
	void Clear() {
		data = 0;
	}

	int64_t GetRowId() const {
		return static_cast<int64_t>(Get());
	}

	void SetRowId(const int64_t row_id) {
		Set(static_cast<uint64_t>(row_id));
	}

	RTreeNodeType GetType() const {
		return static_cast<RTreeNodeType>(GetMetadata());
	}

	bool IsRowId() const {
		return GetType() == RTreeNodeType::ROW_ID;
	}
	bool IsLeafPage() const {
		return GetType() == RTreeNodeType::LEAF_PAGE;
	}
	bool IsBranchPage() const {
		return GetType() == RTreeNodeType::BRANCH_PAGE;
	}
	bool IsPage() const {
		return IsLeafPage() || IsBranchPage();
	}
	bool IsSet() const {
		return Get() != 0;
	}

private:
	uint64_t data = 0;
};

using RTreeBounds = Box2D<float>;

struct RTreeEntry {
	RTreePointer pointer;
	RTreeBounds bounds;
	RTreeEntry() = default;
	RTreeEntry(const RTreePointer &pointer_p, const RTreeBounds &bounds_p) : pointer(pointer_p), bounds(bounds_p) {
	}
	void Clear() {
		pointer.Clear();
	}
};

//! A node: a count followed by its entries, in the same allocation
struct alignas(RTreeEntry) RTreeNode {
	RTreeNode() = delete;
	RTreeNode(const RTreeNode &) = delete;
	RTreeNode &operator=(const RTreeNode &) = delete;
	RTreeNode(RTreeNode &&) = delete;
	RTreeNode &operator=(RTreeNode &&) = delete;

public:
	idx_t GetCount() const {
		return count;
	}

	RTreeBounds GetBounds() const {
		RTreeBounds result;
		for (idx_t i = 0; i < count; i++) {
			result.Union(begin()[i].bounds);
		}
		return result;
	}

	void Clear() {
		count = 0;
	}

	void PushEntry(const RTreeEntry &entry) {
		begin()[count++] = entry;
	}

	//! Moves the last entry to `idx` and removes it; does not preserve the order
	RTreeEntry SwapRemove(const idx_t idx) {
		D_ASSERT(idx < count);
		const auto result = begin()[idx];
		begin()[idx] = begin()[--count];
		return result;
	}

	//! Removes the entry at `idx`, preserving the order of the others
	RTreeEntry CompactRemove(const idx_t idx) {
		D_ASSERT(idx < count);
		const auto result = begin()[idx];
		for (idx_t i = idx + 1; i < count; i++) {
			begin()[i - 1] = begin()[i];
		}
		count--;
		return result;
	}

	void Verify(const idx_t capacity) const {
#ifdef DEBUG
		D_ASSERT(count <= capacity);
		if (count != 0 && begin()[0].pointer.IsRowId()) {
			// a leaf keeps its row ids sorted
			D_ASSERT(std::is_sorted(begin(), end(), [](const RTreeEntry &a, const RTreeEntry &b) {
				return a.pointer.GetRowId() < b.pointer.GetRowId();
			}));
		}
#else
		(void)capacity;
#endif
	}

	void SortEntriesByXMin() {
		std::sort(begin(), end(),
		          [&](const RTreeEntry &a, const RTreeEntry &b) { return a.bounds.min.x < b.bounds.min.x; });
	}

	void SortEntriesByRowId() {
		std::sort(begin(), end(), [&](const RTreeEntry &a, const RTreeEntry &b) {
			return a.pointer.GetRowId() < b.pointer.GetRowId();
		});
	}

public: // Collection interface
	RTreeEntry *begin() {
		return reinterpret_cast<RTreeEntry *>(this + 1);
	}
	RTreeEntry *end() {
		return begin() + count;
	}
	const RTreeEntry *begin() const {
		return reinterpret_cast<const RTreeEntry *>(this + 1);
	}
	const RTreeEntry *end() const {
		return begin() + count;
	}

	RTreeEntry &operator[](const idx_t idx) {
		D_ASSERT(idx < count);
		return begin()[idx];
	}

	const RTreeEntry &operator[](const idx_t idx) const {
		D_ASSERT(idx < count);
		return begin()[idx];
	}

private:
	uint32_t count;

public:
	uint8_t _unused[20] = {};
};

} // namespace spatial
