#pragma once

// Wrapper around SGL that injects the DuckDB assert macro
#include "spatial/compat/compat_function.hpp"
#define SGL_ASSERT(x) D_ASSERT(x)
#include "sgl/sgl.hpp"


namespace spatial {

// sgl::allocator that uses a DuckDB ArenaAllocator to allocate memory
class GeometryAllocator final : public sgl::allocator {
public:
	explicit GeometryAllocator(ArenaAllocator &arena_p) : arena(arena_p) {
	}

	void *alloc(size_t size) override {
		return arena.AllocateAligned(size);
	}
	void dealloc(void *ptr, size_t size) override {
		arena.ReallocateAligned(data_ptr_cast(ptr), size, 0);
	}
	void *realloc(void *ptr, size_t old_size, size_t new_size) override {
		return arena.ReallocateAligned(data_ptr_cast(ptr), old_size, new_size);
	}

private:
	ArenaAllocator &arena;
};

} // namespace spatial