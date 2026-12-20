#pragma once

#include "spatial/compat/compat_base.hpp"

namespace spatial {

enum class VectorType : uint8_t {
	FLAT_VECTOR,
	CONSTANT_VECTOR,
	DICTIONARY_VECTOR,
	SEQUENCE_VECTOR,
	FSST_VECTOR,
	SHREDDED_VECTOR
};

//! A selection: which element each row reads
struct SelectionVector {
	SelectionVector() = default;
	explicit SelectionVector(const sel_t *sel_p) : sel(sel_p) {
	}
	idx_t get_index(idx_t i) const {
		return sel ? sel[i] : i;
	}
	const sel_t *data() const {
		return sel;
	}
	const sel_t *sel = nullptr;
};

//! A validity mask over a vector, as the engine's. Read-only when borrowed from an input.
class ValidityMask {
public:
	ValidityMask() = default;
	explicit ValidityMask(uint64_t *words_p, idx_t count_p = 0) : words(words_p), count(count_p) {
	}

	bool RowIsValid(idx_t row) const {
		return !words || (words[row >> 6] & (uint64_t(1) << (row & 63))) != 0;
	}
	bool RowIsValidUnsafe(idx_t row) const {
		return RowIsValid(row);
	}
	bool AllValid() const;
	bool CheckAllValid(idx_t n) const;
	bool CannotHaveNull() const {
		return !words;
	}
	void SetInvalid(idx_t row);
	void SetValid(idx_t row);
	void Set(idx_t row, bool valid) {
		if (valid) {
			SetValid(row);
		} else {
			SetInvalid(row);
		}
	}
	uint64_t *GetData() const {
		return words;
	}

	//! The owning vector, which hands out a writable mask on the first write
	class Vector *owner = nullptr;
	uint64_t *words = nullptr;
	idx_t count = 0;
};

struct UnifiedVectorFormat {
	const SelectionVector *sel = &owned_sel;
	const_data_ptr_t data = nullptr;
	ValidityMask validity;
	SelectionVector owned_sel;

	UnifiedVectorFormat() = default;
	UnifiedVectorFormat(const UnifiedVectorFormat &other)
	    : data(other.data), validity(other.validity), owned_sel(other.owned_sel) {
		sel = &owned_sel;
	}
	UnifiedVectorFormat &operator=(const UnifiedVectorFormat &other) {
		data = other.data;
		validity = other.validity;
		owned_sel = other.owned_sel;
		sel = &owned_sel;
		return *this;
	}

	template <class T>
	static const T *GetData(const UnifiedVectorFormat &format) {
		return reinterpret_cast<const T *>(format.data);
	}
	template <class T>
	static T *GetDataNoConst(UnifiedVectorFormat &format) {
		return reinterpret_cast<T *>(const_cast<data_ptr_t>(format.data)); // NOLINT
	}
};

//! A vector: either a column borrowed from the engine through the stable API, or a raw array of state pointers (the
//! aggregate adapters). A vector written by a callback is a "result" vector: its validity starts all-valid on the
//! first NULL written, list children grow on demand, and `FinalizeResult` sets the sizes the engine reads.
class Vector {
public:
	//! Wraps an engine vector
	Vector(cxx::Vector handle, idx_t count, bool is_result);
	//! A raw array of `count` pointers, e.g. aggregate states
	Vector(data_ptr_t *pointers, idx_t count);
	//! An owned, flat vector of a primitive type, e.g. a scratch buffer
	Vector(const LogicalType &type, idx_t capacity);
	//! A constant vector of a fixed-width value
	Vector(const Value &value, idx_t count);
	Vector(Vector &&other) noexcept;
	Vector &operator=(Vector &&other) noexcept;
	Vector(const Vector &) = delete;
	~Vector();

	idx_t size() const {
		return count;
	}
	const LogicalType &GetType() const;
	VectorType GetVectorType() const;
	void SetVectorType(VectorType type);
	void ToUnifiedFormat(UnifiedVectorFormat &format) const;
	void ToUnifiedFormat(idx_t, UnifiedVectorFormat &format) const {
		ToUnifiedFormat(format);
	}
	void Flatten() const;
	void Flatten(idx_t) const {
		Flatten();
	}
	//! Points this vector at another one's data, without copying
	void Reference(const Vector &other);
	//! Makes the vector a constant of the value
	void Reference(const Value &value, idx_t count);
	Value GetValue(idx_t row) const;
	void SetValue(idx_t row, const Value &value);
	void Verify(idx_t) const {
	}

	bool HasHandle() const {
		return handle.has_value();
	}
	cxx::Vector &GetHandle() {
		return *handle;
	}
	const cxx::Vector &GetHandle() const {
		return *handle;
	}

public:
	// Implementation details used by the static helpers below
	void *GetDataMutableRaw();
	const void *GetDataRaw() const;
	ValidityMask &GetValidityMutable();
	const ValidityMask &GetValidityRead() const;
	void SetNull(idx_t row, bool is_null);
	bool IsNull(idx_t row) const;
	vector<Vector> &GetChildren() const;
	Vector &GetListChild() const;
	idx_t GetListSize() const;
	void ReserveList(idx_t capacity);
	void SetListSize(idx_t size);
	cxx::Arena &GetHeap();
	void SetSize(idx_t size);
	//! Writes the sizes of list children and expands a constant result; called after a callback wrote it
	void FinalizeResult();
	//! Forgets the cached views, after the engine may have reallocated the vector
	void Invalidate();
	//! The validity of the result is valid already (no reset on first use)
	void MarkValidityInitialized() {
		validity_initialized = true;
	}

private:
	void MakeView() const;

	std::optional<cxx::Vector> handle;
	idx_t count;
	bool is_result;
	bool constant_result = false;
	//! Raw pointer array (aggregate states) or an owned buffer
	data_ptr_t *raw_pointers = nullptr;
	unique_ptr<data_t[]> owned_data;
	unique_ptr<uint64_t[]> owned_validity;
	bool owned_constant = false;

	mutable unique_ptr<LogicalType> type_cache;
	mutable std::optional<cxx::VectorView> view;
	mutable ValidityMask read_validity;
	mutable unique_ptr<vector<Vector>> children;
	ValidityMask write_validity;
	bool validity_initialized = false;
	std::optional<cxx::Arena> heap;
	idx_t list_size = 0;
	idx_t list_capacity = 0;
	bool list_written = false;
};

struct FlatVector {
	template <class T>
	static T *GetDataMutable(Vector &vector) {
		return static_cast<T *>(vector.GetDataMutableRaw());
	}
	template <class T>
	static T *GetData(Vector &vector) {
		return static_cast<T *>(vector.GetDataMutableRaw());
	}
	template <class T>
	static const T *GetData(const Vector &vector) {
		return static_cast<const T *>(vector.GetDataRaw());
	}
	template <class T>
	static T *GetDataUnsafe(Vector &vector) {
		return GetData<T>(vector);
	}
	static void SetNull(Vector &vector, idx_t row, bool is_null) {
		vector.SetNull(row, is_null);
	}
	static bool IsNull(const Vector &vector, idx_t row) {
		return vector.IsNull(row);
	}
	static ValidityMask &Validity(Vector &vector) {
		return vector.GetValidityMutable();
	}
	static const ValidityMask &Validity(const Vector &vector) {
		return vector.GetValidityRead();
	}
	static ValidityMask &ValidityMutable(Vector &vector) {
		return vector.GetValidityMutable();
	}
	static void SetSize(Vector &vector, idx_t size) {
		vector.SetSize(size);
	}
	static void SetSize(Vector &vector, idx_t, idx_t size) {
		vector.SetSize(size);
	}
	static void VerifyFlatVector(const Vector &) {
	}
};

struct ConstantVector {
	template <class T>
	static T *GetData(Vector &vector) {
		return static_cast<T *>(vector.GetDataMutableRaw());
	}
	template <class T>
	static const T *GetData(const Vector &vector) {
		return static_cast<const T *>(vector.GetDataRaw());
	}
	template <class T>
	static T *GetDataMutable(Vector &vector) {
		return static_cast<T *>(vector.GetDataMutableRaw());
	}
	static bool IsNull(const Vector &vector) {
		return vector.IsNull(0);
	}
	static void SetNull(Vector &vector, bool is_null) {
		vector.SetVectorType(VectorType::CONSTANT_VECTOR);
		vector.SetNull(0, is_null);
	}
};

struct ListVector {
	static Vector &GetChild(const Vector &vector) {
		return vector.GetListChild();
	}
	static Vector &GetEntry(const Vector &vector) {
		return vector.GetListChild();
	}
	static Vector &GetChildMutable(Vector &vector) {
		return vector.GetListChild();
	}
	static idx_t GetListSize(const Vector &vector) {
		return vector.GetListSize();
	}
	static void Reserve(Vector &vector, idx_t capacity) {
		vector.ReserveList(capacity);
	}
	static void SetListSize(Vector &vector, idx_t size) {
		vector.SetListSize(size);
	}
	static list_entry_t *GetData(Vector &vector) {
		return FlatVector::GetData<list_entry_t>(vector);
	}
};

struct ArrayVector {
	static Vector &GetEntry(const Vector &vector) {
		return vector.GetListChild();
	}
};

struct StructVector {
	static vector<Vector> &GetEntries(const Vector &vector) {
		return vector.GetChildren();
	}
};

struct StringVector {
	static string_t AddString(Vector &vector, const char *data, idx_t len);
	static string_t AddString(Vector &vector, const char *data) {
		return AddString(vector, data, strlen(data));
	}
	static string_t AddString(Vector &vector, const string &data) {
		return AddString(vector, data.data(), data.size());
	}
	static string_t AddString(Vector &vector, string_t data) {
		return AddString(vector, data.GetData(), data.GetSize());
	}
	static string_t AddStringOrBlob(Vector &vector, string_t data) {
		return AddString(vector, data);
	}
	static string_t AddStringOrBlob(Vector &vector, const char *data, idx_t len) {
		return AddString(vector, data, len);
	}
	static string_t AddStringOrBlob(Vector &vector, const string &data) {
		return AddString(vector, data);
	}
	static string_t EmptyString(Vector &vector, idx_t len);
};

//! The arguments of a call, or the output of a scan
class DataChunk {
public:
	DataChunk() = default;
	DataChunk(DataChunk &&) = default;
	DataChunk &operator=(DataChunk &&) = default;

	//! The arguments of an exec callback
	void InitializeArguments(vector<cxx::Vector> args, idx_t count);
	//! An output chunk to fill, of capacity `capacity`
	void InitializeOutput(const cxx::DataChunk &chunk);

	idx_t size() const {
		return count;
	}
	idx_t ColumnCount() const {
		return data.size();
	}
	bool AllConstant() const {
		for (auto &v : data) {
			if (v.GetVectorType() != VectorType::CONSTANT_VECTOR) {
				return false;
			}
		}
		return true;
	}
	void SetCardinality(idx_t n) {
		count = n;
	}
	void SetCardinality(const DataChunk &other) {
		count = other.count;
	}
	idx_t GetCapacity() const {
		return capacity;
	}
	//! Sets the size the engine reads on every column, and finalizes list children
	void FinalizeOutput();
	void Flatten() {
		for (auto &v : data) {
			v.Flatten();
		}
	}

	vector<Vector> data;

private:
	idx_t count = 0;
	idx_t capacity = 0;
};

//----------------------------------------------------------------------------------------------------------------------
// Executors
//----------------------------------------------------------------------------------------------------------------------
namespace detail {
template <class T>
struct is_optional : std::false_type {};
template <class T>
struct is_optional<std::optional<T>> : std::true_type {};

template <class RESULT, class FUN, class... ARGS>
inline void AssignResult(Vector &result, RESULT *result_data, idx_t i, FUN &fun, ARGS &&...args) {
	using RET = decltype(fun(std::forward<ARGS>(args)...));
	if constexpr (is_optional<RET>::value) {
		auto r = fun(std::forward<ARGS>(args)...);
		if (!r.has_value()) {
			result.SetNull(i, true);
		} else {
			result_data[i] = *r;
		}
	} else {
		result_data[i] = fun(std::forward<ARGS>(args)...);
	}
}
} // namespace detail

struct UnaryExecutor {
	template <class IN, class OUT, class FUN>
	static void Execute(const Vector &input, Vector &result, idx_t count, FUN &&fun) {
		UnifiedVectorFormat fmt;
		input.ToUnifiedFormat(fmt);
		auto data = UnifiedVectorFormat::GetData<IN>(fmt);
		auto out = FlatVector::GetDataMutable<OUT>(result);
		for (idx_t i = 0; i < count; i++) {
			auto idx = fmt.sel->get_index(i);
			if (!fmt.validity.RowIsValid(idx)) {
				result.SetNull(i, true);
				continue;
			}
			detail::AssignResult<OUT>(result, out, i, fun, data[idx]);
		}
	}
	template <class IN, class OUT, class FUN>
	static void Execute(const Vector &input, Vector &result, FUN &&fun) {
		Execute<IN, OUT>(input, result, input.size(), std::forward<FUN>(fun));
	}
	//! The callable takes (input, result validity, row) and may set the row NULL itself
	template <class IN, class OUT, class FUN>
	static void ExecuteWithNulls(const Vector &input, Vector &result, idx_t count, FUN &&fun) {
		UnifiedVectorFormat fmt;
		input.ToUnifiedFormat(fmt);
		auto data = UnifiedVectorFormat::GetData<IN>(fmt);
		auto out = FlatVector::GetDataMutable<OUT>(result);
		auto &mask = FlatVector::Validity(result);
		for (idx_t i = 0; i < count; i++) {
			auto idx = fmt.sel->get_index(i);
			if (!fmt.validity.RowIsValid(idx)) {
				result.SetNull(i, true);
				continue;
			}
			out[i] = fun(data[idx], mask, i);
		}
	}
	template <class IN, class OUT, class FUN>
	static void ExecuteWithNulls(const Vector &input, Vector &result, FUN &&fun) {
		ExecuteWithNulls<IN, OUT>(input, result, input.size(), std::forward<FUN>(fun));
	}
};

struct BinaryExecutor {
	template <class A, class B, class OUT, class FUN>
	static void Execute(const Vector &a, const Vector &b, Vector &result, idx_t count, FUN &&fun) {
		UnifiedVectorFormat af, bf;
		a.ToUnifiedFormat(af);
		b.ToUnifiedFormat(bf);
		auto ad = UnifiedVectorFormat::GetData<A>(af);
		auto bd = UnifiedVectorFormat::GetData<B>(bf);
		auto out = FlatVector::GetDataMutable<OUT>(result);
		for (idx_t i = 0; i < count; i++) {
			auto ai = af.sel->get_index(i);
			auto bi = bf.sel->get_index(i);
			if (!af.validity.RowIsValid(ai) || !bf.validity.RowIsValid(bi)) {
				result.SetNull(i, true);
				continue;
			}
			detail::AssignResult<OUT>(result, out, i, fun, ad[ai], bd[bi]);
		}
	}
	template <class A, class B, class OUT, class FUN>
	static void Execute(const Vector &a, const Vector &b, Vector &result, FUN &&fun) {
		Execute<A, B, OUT>(a, b, result, a.size(), std::forward<FUN>(fun));
	}
	template <class A, class B, class OUT, class FUN>
	static void ExecuteWithNulls(const Vector &a, const Vector &b, Vector &result, idx_t count, FUN &&fun) {
		UnifiedVectorFormat af, bf;
		a.ToUnifiedFormat(af);
		b.ToUnifiedFormat(bf);
		auto ad = UnifiedVectorFormat::GetData<A>(af);
		auto bd = UnifiedVectorFormat::GetData<B>(bf);
		auto out = FlatVector::GetDataMutable<OUT>(result);
		auto &mask = FlatVector::Validity(result);
		for (idx_t i = 0; i < count; i++) {
			auto ai = af.sel->get_index(i);
			auto bi = bf.sel->get_index(i);
			if (!af.validity.RowIsValid(ai) || !bf.validity.RowIsValid(bi)) {
				result.SetNull(i, true);
				continue;
			}
			out[i] = fun(ad[ai], bd[bi], mask, i);
		}
	}
	template <class A, class B, class OUT, class FUN>
	static void ExecuteWithNulls(const Vector &a, const Vector &b, Vector &result, FUN &&fun) {
		ExecuteWithNulls<A, B, OUT>(a, b, result, a.size(), std::forward<FUN>(fun));
	}
};

struct TernaryExecutor {
	template <class A, class B, class C, class OUT, class FUN>
	static void Execute(const Vector &a, const Vector &b, const Vector &c, Vector &result, idx_t count, FUN &&fun) {
		UnifiedVectorFormat af, bf, cf;
		a.ToUnifiedFormat(af);
		b.ToUnifiedFormat(bf);
		c.ToUnifiedFormat(cf);
		auto ad = UnifiedVectorFormat::GetData<A>(af);
		auto bd = UnifiedVectorFormat::GetData<B>(bf);
		auto cd = UnifiedVectorFormat::GetData<C>(cf);
		auto out = FlatVector::GetDataMutable<OUT>(result);
		for (idx_t i = 0; i < count; i++) {
			auto ai = af.sel->get_index(i);
			auto bi = bf.sel->get_index(i);
			auto ci = cf.sel->get_index(i);
			if (!af.validity.RowIsValid(ai) || !bf.validity.RowIsValid(bi) || !cf.validity.RowIsValid(ci)) {
				result.SetNull(i, true);
				continue;
			}
			detail::AssignResult<OUT>(result, out, i, fun, ad[ai], bd[bi], cd[ci]);
		}
	}
	template <class A, class B, class C, class OUT, class FUN>
	static void Execute(const Vector &a, const Vector &b, const Vector &c, Vector &result, FUN &&fun) {
		Execute<A, B, C, OUT>(a, b, c, result, a.size(), std::forward<FUN>(fun));
	}
	template <class A, class B, class C, class OUT, class FUN>
	static void ExecuteWithNulls(const Vector &a, const Vector &b, const Vector &c, Vector &result, idx_t count,
	                             FUN &&fun) {
		UnifiedVectorFormat af, bf, cf;
		a.ToUnifiedFormat(af);
		b.ToUnifiedFormat(bf);
		c.ToUnifiedFormat(cf);
		auto ad = UnifiedVectorFormat::GetData<A>(af);
		auto bd = UnifiedVectorFormat::GetData<B>(bf);
		auto cd = UnifiedVectorFormat::GetData<C>(cf);
		auto out = FlatVector::GetDataMutable<OUT>(result);
		auto &mask = FlatVector::Validity(result);
		for (idx_t i = 0; i < count; i++) {
			auto ai = af.sel->get_index(i);
			auto bi = bf.sel->get_index(i);
			auto ci = cf.sel->get_index(i);
			if (!af.validity.RowIsValid(ai) || !bf.validity.RowIsValid(bi) || !cf.validity.RowIsValid(ci)) {
				result.SetNull(i, true);
				continue;
			}
			out[i] = fun(ad[ai], bd[bi], cd[ci], mask, i);
		}
	}
};

struct VariadicExecutor {
	template <class OUT, class... ARGS, class FUN>
	static void Execute(DataChunk &args, Vector &result, FUN &&fun) {
		ExecuteImpl<OUT, ARGS...>(args, result, fun, std::index_sequence_for<ARGS...> {});
	}

private:
	template <class OUT, class... ARGS, class FUN, size_t... Is>
	static void ExecuteImpl(DataChunk &args, Vector &result, FUN &fun, std::index_sequence<Is...>) {
		UnifiedVectorFormat formats[sizeof...(ARGS)];
		for (idx_t i = 0; i < sizeof...(ARGS); i++) {
			args.data[i].ToUnifiedFormat(formats[i]);
		}
		auto out = FlatVector::GetDataMutable<OUT>(result);
		const auto count = args.size();
		for (idx_t row = 0; row < count; row++) {
			bool valid = true;
			for (idx_t i = 0; i < sizeof...(ARGS); i++) {
				if (!formats[i].validity.RowIsValid(formats[i].sel->get_index(row))) {
					valid = false;
					break;
				}
			}
			if (!valid) {
				result.SetNull(row, true);
				continue;
			}
			detail::AssignResult<OUT>(
			    result, out, row, fun,
			    UnifiedVectorFormat::GetData<ARGS>(formats[Is])[formats[Is].sel->get_index(row)]...);
		}
	}
};

//----------------------------------------------------------------------------------------------------------------------
// Generic executor (structs of primitives)
//----------------------------------------------------------------------------------------------------------------------
struct PrimitiveTypeState {
	UnifiedVectorFormat main_data;
	void PrepareVector(const Vector &input) {
		input.ToUnifiedFormat(main_data);
	}
};

template <class INPUT_TYPE>
struct PrimitiveType {
	PrimitiveType() = default;
	PrimitiveType(INPUT_TYPE val) : val(val) { // NOLINT
	}
	INPUT_TYPE val;
	using STRUCT_STATE = PrimitiveTypeState;
	static bool ConstructType(STRUCT_STATE &state, idx_t i, PrimitiveType<INPUT_TYPE> &result) {
		auto &vdata = state.main_data;
		auto idx = vdata.sel->get_index(i);
		result.val = UnifiedVectorFormat::GetData<INPUT_TYPE>(vdata)[idx];
		return true;
	}
	static void AssignResult(Vector &result, idx_t i, PrimitiveType<INPUT_TYPE> value) {
		FlatVector::GetDataMutable<INPUT_TYPE>(result)[i] = value.val;
	}
};

template <idx_t CHILD_COUNT>
struct StructTypeState {
	UnifiedVectorFormat main_data;
	UnifiedVectorFormat child_data[CHILD_COUNT];
	void PrepareVector(const Vector &input) {
		input.ToUnifiedFormat(main_data);
		auto &entries = StructVector::GetEntries(input);
		for (idx_t i = 0; i < CHILD_COUNT; i++) {
			entries[i].ToUnifiedFormat(child_data[i]);
		}
	}
};

namespace detail {
template <class T>
inline bool ReadChild(const UnifiedVectorFormat &format, idx_t entry, T &out) {
	auto idx = format.sel->get_index(entry);
	if (!format.validity.RowIsValid(idx)) {
		return false;
	}
	out = UnifiedVectorFormat::GetData<T>(format)[idx];
	return true;
}
//! The struct entry of row i: children align with the parent's elements
inline idx_t StructEntry(const UnifiedVectorFormat &main, idx_t i) {
	return main.sel->get_index(i);
}
} // namespace detail

template <class A_TYPE>
struct StructTypeUnary {
	A_TYPE a_val;
	using STRUCT_STATE = StructTypeState<1>;
	static bool ConstructType(STRUCT_STATE &state, idx_t i, StructTypeUnary &result) {
		auto e = detail::StructEntry(state.main_data, i);
		return detail::ReadChild(state.child_data[0], e, result.a_val);
	}
	static void AssignResult(Vector &result, idx_t i, StructTypeUnary value) {
		auto &entries = StructVector::GetEntries(result);
		FlatVector::GetDataMutable<A_TYPE>(entries[0])[i] = value.a_val;
	}
};

template <class A_TYPE, class B_TYPE>
struct StructTypeBinary {
	A_TYPE a_val;
	B_TYPE b_val;
	using STRUCT_STATE = StructTypeState<2>;
	static bool ConstructType(STRUCT_STATE &state, idx_t i, StructTypeBinary &result) {
		auto e = detail::StructEntry(state.main_data, i);
		return detail::ReadChild(state.child_data[0], e, result.a_val) &&
		       detail::ReadChild(state.child_data[1], e, result.b_val);
	}
	static void AssignResult(Vector &result, idx_t i, StructTypeBinary value) {
		auto &entries = StructVector::GetEntries(result);
		FlatVector::GetDataMutable<A_TYPE>(entries[0])[i] = value.a_val;
		FlatVector::GetDataMutable<B_TYPE>(entries[1])[i] = value.b_val;
	}
};

template <class A_TYPE, class B_TYPE, class C_TYPE>
struct StructTypeTernary {
	A_TYPE a_val;
	B_TYPE b_val;
	C_TYPE c_val;
	using STRUCT_STATE = StructTypeState<3>;
	static bool ConstructType(STRUCT_STATE &state, idx_t i, StructTypeTernary &result) {
		auto e = detail::StructEntry(state.main_data, i);
		return detail::ReadChild(state.child_data[0], e, result.a_val) &&
		       detail::ReadChild(state.child_data[1], e, result.b_val) &&
		       detail::ReadChild(state.child_data[2], e, result.c_val);
	}
	static void AssignResult(Vector &result, idx_t i, StructTypeTernary value) {
		auto &entries = StructVector::GetEntries(result);
		FlatVector::GetDataMutable<A_TYPE>(entries[0])[i] = value.a_val;
		FlatVector::GetDataMutable<B_TYPE>(entries[1])[i] = value.b_val;
		FlatVector::GetDataMutable<C_TYPE>(entries[2])[i] = value.c_val;
	}
};

template <class A_TYPE, class B_TYPE, class C_TYPE, class D_TYPE>
struct StructTypeQuaternary {
	A_TYPE a_val;
	B_TYPE b_val;
	C_TYPE c_val;
	D_TYPE d_val;
	using STRUCT_STATE = StructTypeState<4>;
	static bool ConstructType(STRUCT_STATE &state, idx_t i, StructTypeQuaternary &result) {
		auto e = detail::StructEntry(state.main_data, i);
		return detail::ReadChild(state.child_data[0], e, result.a_val) &&
		       detail::ReadChild(state.child_data[1], e, result.b_val) &&
		       detail::ReadChild(state.child_data[2], e, result.c_val) &&
		       detail::ReadChild(state.child_data[3], e, result.d_val);
	}
	static void AssignResult(Vector &result, idx_t i, StructTypeQuaternary value) {
		auto &entries = StructVector::GetEntries(result);
		FlatVector::GetDataMutable<A_TYPE>(entries[0])[i] = value.a_val;
		FlatVector::GetDataMutable<B_TYPE>(entries[1])[i] = value.b_val;
		FlatVector::GetDataMutable<C_TYPE>(entries[2])[i] = value.c_val;
		FlatVector::GetDataMutable<D_TYPE>(entries[3])[i] = value.d_val;
	}
};

template <class CHILD_TYPE>
struct GenericListType {
	vector<CHILD_TYPE> values;
	using STRUCT_STATE = PrimitiveTypeState;
	static bool ConstructType(STRUCT_STATE &, idx_t, GenericListType &) {
		throw InternalException("GenericListType::ConstructType is not implemented");
	}
	static void AssignResult(Vector &result, idx_t i, GenericListType value) {
		auto current_size = ListVector::GetListSize(result);
		auto list_size = value.values.size();
		ListVector::Reserve(result, current_size + list_size);
		auto &child = ListVector::GetChildMutable(result);
		auto entries = FlatVector::GetDataMutable<list_entry_t>(result);
		entries[i].offset = current_size;
		entries[i].length = list_size;
		for (idx_t c = 0; c < list_size; c++) {
			CHILD_TYPE::AssignResult(child, current_size + c, value.values[c]);
		}
		ListVector::SetListSize(result, current_size + list_size);
	}
};

struct GenericExecutor {
	template <class A_TYPE, class RESULT_TYPE, class FUNC>
	static void ExecuteUnary(const Vector &input, Vector &result, idx_t count, FUNC &&fun) {
		typename A_TYPE::STRUCT_STATE state;
		state.PrepareVector(input);
		for (idx_t i = 0; i < count; i++) {
			auto idx = state.main_data.sel->get_index(i);
			A_TYPE a;
			if (!state.main_data.validity.RowIsValid(idx) || !A_TYPE::ConstructType(state, i, a)) {
				result.SetNull(i, true);
				continue;
			}
			RESULT_TYPE::AssignResult(result, i, fun(a));
		}
	}
	template <class A_TYPE, class RESULT_TYPE, class FUNC>
	static void ExecuteUnary(const Vector &input, Vector &result, FUNC &&fun) {
		ExecuteUnary<A_TYPE, RESULT_TYPE>(input, result, input.size(), std::forward<FUNC>(fun));
	}

	template <class A_TYPE, class B_TYPE, class RESULT_TYPE, class FUNC>
	static void ExecuteBinary(const Vector &a, const Vector &b, Vector &result, idx_t count, FUNC &&fun) {
		typename A_TYPE::STRUCT_STATE as;
		typename B_TYPE::STRUCT_STATE bs;
		as.PrepareVector(a);
		bs.PrepareVector(b);
		for (idx_t i = 0; i < count; i++) {
			A_TYPE av;
			B_TYPE bv;
			if (!as.main_data.validity.RowIsValid(as.main_data.sel->get_index(i)) ||
			    !bs.main_data.validity.RowIsValid(bs.main_data.sel->get_index(i)) ||
			    !A_TYPE::ConstructType(as, i, av) || !B_TYPE::ConstructType(bs, i, bv)) {
				result.SetNull(i, true);
				continue;
			}
			RESULT_TYPE::AssignResult(result, i, fun(av, bv));
		}
	}
	template <class A_TYPE, class B_TYPE, class RESULT_TYPE, class FUNC>
	static void ExecuteBinary(const Vector &a, const Vector &b, Vector &result, FUNC &&fun) {
		ExecuteBinary<A_TYPE, B_TYPE, RESULT_TYPE>(a, b, result, a.size(), std::forward<FUNC>(fun));
	}

	template <class A_TYPE, class B_TYPE, class C_TYPE, class RESULT_TYPE, class FUNC>
	static void ExecuteTernary(const Vector &a, const Vector &b, const Vector &c, Vector &result, idx_t count,
	                           FUNC &&fun) {
		typename A_TYPE::STRUCT_STATE as;
		typename B_TYPE::STRUCT_STATE bs;
		typename C_TYPE::STRUCT_STATE cs;
		as.PrepareVector(a);
		bs.PrepareVector(b);
		cs.PrepareVector(c);
		for (idx_t i = 0; i < count; i++) {
			A_TYPE av;
			B_TYPE bv;
			C_TYPE cv;
			if (!as.main_data.validity.RowIsValid(as.main_data.sel->get_index(i)) ||
			    !bs.main_data.validity.RowIsValid(bs.main_data.sel->get_index(i)) ||
			    !cs.main_data.validity.RowIsValid(cs.main_data.sel->get_index(i)) ||
			    !A_TYPE::ConstructType(as, i, av) || !B_TYPE::ConstructType(bs, i, bv) ||
			    !C_TYPE::ConstructType(cs, i, cv)) {
				result.SetNull(i, true);
				continue;
			}
			RESULT_TYPE::AssignResult(result, i, fun(av, bv, cv));
		}
	}
	template <class A_TYPE, class B_TYPE, class C_TYPE, class RESULT_TYPE, class FUNC>
	static void ExecuteTernary(const Vector &a, const Vector &b, const Vector &c, Vector &result, FUNC &&fun) {
		ExecuteTernary<A_TYPE, B_TYPE, C_TYPE, RESULT_TYPE>(a, b, c, result, a.size(), std::forward<FUNC>(fun));
	}

	template <class A_TYPE, class B_TYPE, class C_TYPE, class D_TYPE, class RESULT_TYPE, class FUNC>
	static void ExecuteQuaternary(const Vector &a, const Vector &b, const Vector &c, const Vector &d, Vector &result,
	                              idx_t count, FUNC &&fun) {
		typename A_TYPE::STRUCT_STATE as;
		typename B_TYPE::STRUCT_STATE bs;
		typename C_TYPE::STRUCT_STATE cs;
		typename D_TYPE::STRUCT_STATE ds;
		as.PrepareVector(a);
		bs.PrepareVector(b);
		cs.PrepareVector(c);
		ds.PrepareVector(d);
		for (idx_t i = 0; i < count; i++) {
			A_TYPE av;
			B_TYPE bv;
			C_TYPE cv;
			D_TYPE dv;
			if (!as.main_data.validity.RowIsValid(as.main_data.sel->get_index(i)) ||
			    !bs.main_data.validity.RowIsValid(bs.main_data.sel->get_index(i)) ||
			    !cs.main_data.validity.RowIsValid(cs.main_data.sel->get_index(i)) ||
			    !ds.main_data.validity.RowIsValid(ds.main_data.sel->get_index(i)) ||
			    !A_TYPE::ConstructType(as, i, av) || !B_TYPE::ConstructType(bs, i, bv) ||
			    !C_TYPE::ConstructType(cs, i, cv) || !D_TYPE::ConstructType(ds, i, dv)) {
				result.SetNull(i, true);
				continue;
			}
			RESULT_TYPE::AssignResult(result, i, fun(av, bv, cv, dv));
		}
	}
	template <class A_TYPE, class B_TYPE, class C_TYPE, class D_TYPE, class RESULT_TYPE, class FUNC>
	static void ExecuteQuaternary(const Vector &a, const Vector &b, const Vector &c, const Vector &d, Vector &result,
	                              FUNC &&fun) {
		ExecuteQuaternary<A_TYPE, B_TYPE, C_TYPE, D_TYPE, RESULT_TYPE>(a, b, c, d, result, a.size(),
		                                                               std::forward<FUNC>(fun));
	}
};

} // namespace spatial
