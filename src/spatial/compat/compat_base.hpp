#pragma once

// Spatial is written against DuckDB's stable C++ API (tools/cpp/duckdb_cpp.hpp) only. This header and its siblings
// provide the small subset of engine-style helpers (typedefs, strings, exceptions, a value-type LogicalType, values)
// that the spatial code base was written with, implemented on top of the stable API. Everything lives in namespace
// `spatial`, so nothing here collides with the engine when the extension is linked statically.

#include "duckdb_cpp.hpp"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef DEBUG
#define D_ASSERT(x) assert(x)
#else
#define D_ASSERT(x) ((void)0)
#endif

#ifndef DUCKDB_API
#define DUCKDB_API
#endif

namespace spatial {

namespace cxx = ::duckdb::cxx;

//----------------------------------------------------------------------------------------------------------------------
// Typedefs and helpers
//----------------------------------------------------------------------------------------------------------------------
using idx_t = uint64_t;
using data_t = uint8_t;
using data_ptr_t = data_t *;
using const_data_ptr_t = const data_t *;
using sel_t = uint32_t;
using hash_t = uint64_t;
using count_t = uint64_t;

using std::atomic;
using std::lock_guard;
using std::make_pair;
using std::map;
using std::mutex;
using std::pair;
using std::set;
using std::shared_ptr;
using std::string;
using std::unique_lock;
using std::unique_ptr;
using std::unordered_map;
using std::unordered_set;
using std::vector;
using std::weak_ptr;
using std::nullopt;
template <class T>
using optional = std::optional<T>;
template <class T>
using reference = std::reference_wrapper<T>;
template <class T>
using unsafe_vector = std::vector<T>;
template <class T>
using child_list_t = vector<pair<string, T>>;

static constexpr idx_t DConstants_INVALID_INDEX = static_cast<idx_t>(-1);
struct DConstants {
	static constexpr idx_t INVALID_INDEX = static_cast<idx_t>(-1);
};
static constexpr idx_t STANDARD_VECTOR_SIZE = 2048;
static constexpr double PI = 3.141592653589793;

template <class T, class... ARGS>
unique_ptr<T> make_uniq(ARGS &&...args) {
	return unique_ptr<T>(new T(std::forward<ARGS>(args)...));
}
template <class BASE, class T, class... ARGS>
unique_ptr<BASE> make_uniq_base(ARGS &&...args) {
	return unique_ptr<BASE>(new T(std::forward<ARGS>(args)...));
}
template <class T>
unique_ptr<T[]> make_uniq_array(idx_t n) {
	return unique_ptr<T[]>(new T[n]);
}
template <class T>
unique_ptr<T[]> make_unsafe_uniq_array(idx_t n) {
	return unique_ptr<T[]>(new T[n]);
}
template <class T>
unique_ptr<T[]> make_unsafe_uniq_array_uninitialized(idx_t n) {
	return unique_ptr<T[]>(new T[n]);
}
template <class T, class... ARGS>
shared_ptr<T> make_shared_ptr(ARGS &&...args) {
	return std::make_shared<T>(std::forward<ARGS>(args)...);
}
template <class TARGET, class SOURCE>
unique_ptr<TARGET> unique_ptr_cast(unique_ptr<SOURCE> src) {
	return unique_ptr<TARGET>(static_cast<TARGET *>(src.release()));
}

template <class T>
inline data_ptr_t data_ptr_cast(T *src) {
	return reinterpret_cast<data_ptr_t>(src);
}
template <class T>
inline const_data_ptr_t const_data_ptr_cast(const T *src) {
	return reinterpret_cast<const_data_ptr_t>(src);
}
template <class T>
inline char *char_ptr_cast(T *src) {
	return reinterpret_cast<char *>(src);
}
template <class T>
inline const char *const_char_ptr_cast(const T *src) {
	return reinterpret_cast<const char *>(src);
}
template <class T>
inline uintptr_t CastPointerToValue(T *src) {
	return reinterpret_cast<uintptr_t>(src);
}

template <class T>
inline void Store(const T &val, data_ptr_t ptr) {
	std::memcpy(ptr, &val, sizeof(T));
}
template <class T>
inline T Load(const_data_ptr_t ptr) {
	T ret;
	std::memcpy(&ret, ptr, sizeof(T));
	return ret;
}

template <class T>
inline T MaxValue(T a, T b) {
	return a > b ? a : b;
}
template <class T>
inline T MinValue(T a, T b) {
	return a < b ? a : b;
}
template <class T>
inline T AbsValue(T a) {
	return a < 0 ? -a : a;
}
template <class TO, class FROM>
inline TO NumericCast(FROM val) {
	return static_cast<TO>(val);
}
template <class TO, class FROM>
inline TO UnsafeNumericCast(FROM val) {
	return static_cast<TO>(val);
}
inline idx_t NextPowerOfTwo(idx_t v) {
	idx_t r = 1;
	while (r < v) {
		r <<= 1;
	}
	return r;
}
inline idx_t AlignValue(idx_t n, idx_t val = 8) {
	return ((n + (val - 1)) / val) * val;
}

template <class T>
struct NumericLimits {
	static constexpr T Minimum() {
		return std::numeric_limits<T>::lowest();
	}
	static constexpr T Maximum() {
		return std::numeric_limits<T>::max();
	}
};

//! A nullable non-owning pointer
template <class T>
class optional_ptr {
public:
	optional_ptr() : ptr(nullptr) {
	}
	optional_ptr(T *ptr_p) : ptr(ptr_p) { // NOLINT
	}
	optional_ptr(T &ref) : ptr(&ref) { // NOLINT
	}
	template <class U, class = typename std::enable_if<std::is_convertible<U *, T *>::value>::type>
	optional_ptr(const unique_ptr<U> &p) : ptr(p.get()) { // NOLINT
	}
	template <class U, class = typename std::enable_if<std::is_convertible<U *, T *>::value>::type>
	optional_ptr(optional_ptr<U> p) : ptr(p.get()) { // NOLINT
	}
	operator bool() const { // NOLINT
		return ptr != nullptr;
	}
	T &operator*() const {
		return *ptr;
	}
	T *operator->() const {
		return ptr;
	}
	T *get() const {
		return ptr;
	}
	bool operator==(const optional_ptr &o) const {
		return ptr == o.ptr;
	}
	bool operator!=(const optional_ptr &o) const {
		return ptr != o.ptr;
	}

private:
	T *ptr;
};

//! An index that may be unset
class optional_idx {
public:
	optional_idx() = default;
	optional_idx(idx_t index_p) : index(index_p) { // NOLINT
	}
	static optional_idx Invalid() {
		return optional_idx();
	}
	bool IsValid() const {
		return index != INVALID;
	}
	idx_t GetIndex() const {
		if (!IsValid()) {
			throw std::logic_error("optional_idx is not set");
		}
		return index;
	}
	bool operator==(const optional_idx &o) const {
		return index == o.index;
	}
	bool operator!=(const optional_idx &o) const {
		return index != o.index;
	}

private:
	static constexpr idx_t INVALID = static_cast<idx_t>(-1);
	idx_t index = INVALID;
};

//! Hashes for in-memory hash tables (not persisted, so any good hash does)
template <class T>
inline hash_t Hash(T value) {
	return std::hash<T>()(value);
}
inline hash_t Hash(const char *data, size_t size) {
	return std::hash<std::string_view>()(std::string_view(data, size));
}
inline hash_t CombineHash(hash_t left, hash_t right) {
	return left ^ (right + 0x9e3779b97f4a7c15ULL + (left << 6) + (left >> 2));
}

//! Vertex layouts of WKB coordinates
struct VertexXY {
	static constexpr auto HAS_Z = false;
	static constexpr auto HAS_M = false;
	static constexpr auto WIDTH = 2;
	double x;
	double y;
	bool AllNan() const {
		return std::isnan(x) && std::isnan(y);
	}
};
struct VertexXYZ {
	static constexpr auto HAS_Z = true;
	static constexpr auto HAS_M = false;
	static constexpr auto WIDTH = 3;
	double x;
	double y;
	double z;
	bool AllNan() const {
		return std::isnan(x) && std::isnan(y) && std::isnan(z);
	}
};
struct VertexXYM {
	static constexpr auto HAS_M = true;
	static constexpr auto HAS_Z = false;
	static constexpr auto WIDTH = 3;
	double x;
	double y;
	double m;
	bool AllNan() const {
		return std::isnan(x) && std::isnan(y) && std::isnan(m);
	}
};
struct VertexXYZM {
	static constexpr auto HAS_Z = true;
	static constexpr auto HAS_M = true;
	static constexpr auto WIDTH = 4;
	double x;
	double y;
	double z;
	double m;
	bool AllNan() const {
		return std::isnan(x) && std::isnan(y) && std::isnan(z) && std::isnan(m);
	}
};

//----------------------------------------------------------------------------------------------------------------------
// Formatting
//----------------------------------------------------------------------------------------------------------------------
namespace detail {
struct FormatArg {
	enum class Kind { INT, UINT, DOUBLE, STRING, PTR } kind;
	int64_t i = 0;
	uint64_t u = 0;
	double d = 0;
	string s;
	const void *p = nullptr;
};
template <class T>
inline FormatArg MakeFormatArg(const T &v) {
	FormatArg a;
	if constexpr (std::is_same<T, bool>::value) {
		a.kind = FormatArg::Kind::INT;
		a.i = v ? 1 : 0;
	} else if constexpr (std::is_enum<T>::value) {
		a.kind = FormatArg::Kind::INT;
		a.i = static_cast<int64_t>(v);
	} else if constexpr (std::is_integral<T>::value && std::is_signed<T>::value) {
		a.kind = FormatArg::Kind::INT;
		a.i = static_cast<int64_t>(v);
	} else if constexpr (std::is_integral<T>::value) {
		a.kind = FormatArg::Kind::UINT;
		a.u = static_cast<uint64_t>(v);
	} else if constexpr (std::is_floating_point<T>::value) {
		a.kind = FormatArg::Kind::DOUBLE;
		a.d = static_cast<double>(v);
	} else if constexpr (std::is_convertible<T, std::string>::value) {
		a.kind = FormatArg::Kind::STRING;
		a.s = std::string(v);
	} else if constexpr (std::is_convertible<T, std::string_view>::value) {
		a.kind = FormatArg::Kind::STRING;
		a.s = std::string(std::string_view(v));
	} else if constexpr (std::is_pointer<T>::value) {
		a.kind = FormatArg::Kind::PTR;
		a.p = static_cast<const void *>(v);
	} else {
		a.kind = FormatArg::Kind::STRING;
		a.s = v.ToString();
	}
	return a;
}
string FormatImpl(const string &fmt, const vector<FormatArg> &args);
} // namespace detail

//----------------------------------------------------------------------------------------------------------------------
// Exceptions
//----------------------------------------------------------------------------------------------------------------------
// The engine-style exceptions take a printf-like format string. They derive from the stable API's exceptions, which the
// API turns into errors of the matching type.
template <class... ARGS>
inline string FormatString(const string &fmt, ARGS &&...args) {
	if (sizeof...(ARGS) == 0) {
		return fmt;
	}
	vector<detail::FormatArg> v {detail::MakeFormatArg(args)...};
	return detail::FormatImpl(fmt, v);
}

#define SPATIAL_DEFINE_EXCEPTION(NAME, BASE)                                                                           \
	class NAME : public cxx::BASE {                                                                                    \
	public:                                                                                                            \
		explicit NAME(const string &msg) : cxx::BASE(msg) {                                                            \
		}                                                                                                              \
		template <class... ARGS>                                                                                       \
		explicit NAME(const string &fmt, ARGS &&...args) : cxx::BASE(FormatString(fmt, std::forward<ARGS>(args)...)) { \
		}                                                                                                              \
		template <class... ARGS>                                                                                       \
		explicit NAME(optional<idx_t>, const string &fmt, ARGS &&...args)                                              \
		    : cxx::BASE(FormatString(fmt, std::forward<ARGS>(args)...)) {                                              \
		}                                                                                                              \
	};

SPATIAL_DEFINE_EXCEPTION(InvalidInputException, InvalidInputException)
SPATIAL_DEFINE_EXCEPTION(NotImplementedException, NotImplementedException)
SPATIAL_DEFINE_EXCEPTION(InternalException, InternalException)
SPATIAL_DEFINE_EXCEPTION(BinderException, BinderException)
SPATIAL_DEFINE_EXCEPTION(IOException, IOException)
SPATIAL_DEFINE_EXCEPTION(ConversionException, ConversionException)
SPATIAL_DEFINE_EXCEPTION(OutOfRangeException, OutOfRangeException)
SPATIAL_DEFINE_EXCEPTION(PermissionException, PermissionException)
SPATIAL_DEFINE_EXCEPTION(InterruptException, InterruptException)
SPATIAL_DEFINE_EXCEPTION(OutOfMemoryException, OutOfMemoryException)
SPATIAL_DEFINE_EXCEPTION(InvalidConfigurationException, InvalidConfigurationException)
SPATIAL_DEFINE_EXCEPTION(FileNotFoundException, FileNotFoundException)
// No dedicated stable-API category: reported as invalid input
SPATIAL_DEFINE_EXCEPTION(ParserException, InvalidInputException)
SPATIAL_DEFINE_EXCEPTION(SerializationException, InvalidInputException)
SPATIAL_DEFINE_EXCEPTION(SyntaxException, InvalidInputException)
SPATIAL_DEFINE_EXCEPTION(DependencyException, InvalidInputException)
SPATIAL_DEFINE_EXCEPTION(CatalogException, InvalidInputException)
#undef SPATIAL_DEFINE_EXCEPTION

using Exception = cxx::Exception;

//----------------------------------------------------------------------------------------------------------------------
// StringUtil
//----------------------------------------------------------------------------------------------------------------------
struct StringUtil {
	template <class... ARGS>
	static string Format(const string &fmt, ARGS &&...args) {
		return FormatString(fmt, std::forward<ARGS>(args)...);
	}
	static string Lower(const string &s);
	static string Upper(const string &s);
	static bool CIEquals(const string &a, const string &b);
	static bool Equals(const string &a, const string &b) {
		return a == b;
	}
	static bool Equals(const char *a, const char *b) {
		return strcmp(a, b) == 0;
	}
	static vector<string> Split(const string &s, char delim);
	static vector<string> Split(const string &s, const string &delim);
	static string Join(const vector<string> &input, const string &sep);
	static bool StartsWith(const string &s, const string &prefix);
	static bool EndsWith(const string &s, const string &suffix);
	static bool Contains(const string &s, const string &needle);
	static bool Contains(const string &s, char c) {
		return s.find(c) != string::npos;
	}
	static string Replace(string s, const string &from, const string &to);
	static void Trim(string &s);
	static void LTrim(string &s);
	static void RTrim(string &s);
	static string GetFileExtension(const string &path);
	static string GetFileName(const string &path);
	static bool IsLower(char c) {
		return c >= 'a' && c <= 'z';
	}
	static bool CharacterIsSpace(char c) {
		return c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r';
	}
	static bool CharacterIsDigit(char c) {
		return c >= '0' && c <= '9';
	}
	static char CharacterToLower(char c) {
		return (c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : c;
	}
};

//! Hex conversion tables, as the engine's Blob
struct Blob {
	static constexpr const char *HEX_TABLE = "0123456789ABCDEF";
	static const int HEX_MAP[256];
};

//----------------------------------------------------------------------------------------------------------------------
// string_t: a vector element of a VARCHAR / BLOB / GEOMETRY vector (same layout as the stable API's blob_t)
//----------------------------------------------------------------------------------------------------------------------
struct string_t {
	static constexpr uint32_t PREFIX_LENGTH = 4;
	static constexpr uint32_t INLINE_LENGTH = 12;
	static constexpr uint32_t PREFIX_BYTES = PREFIX_LENGTH;
	static constexpr uint32_t INLINE_BYTES = INLINE_LENGTH;

	string_t() {
		std::memset(&value, 0, sizeof(value));
	}
	string_t(uint32_t len) { // NOLINT
		std::memset(&value, 0, sizeof(value));
		value.inlined.length = len;
	}
	string_t(const char *data, uint32_t len) {
		std::memset(&value, 0, sizeof(value));
		value.inlined.length = len;
		if (IsInlined()) {
			if (len) {
				std::memcpy(value.inlined.inlined, data, len);
			}
		} else {
			std::memcpy(value.pointer.prefix, data, PREFIX_LENGTH);
			value.pointer.ptr = const_cast<char *>(data); // NOLINT
		}
	}
	string_t(const char *data) : string_t(data, static_cast<uint32_t>(strlen(data))) { // NOLINT
	}
	string_t(const string &s) : string_t(s.data(), static_cast<uint32_t>(s.size())) { // NOLINT
	}
	string_t(std::string_view s) : string_t(s.data(), static_cast<uint32_t>(s.size())) { // NOLINT
	}

	bool IsInlined() const {
		return value.inlined.length <= INLINE_LENGTH;
	}
	const char *GetData() const {
		return IsInlined() ? value.inlined.inlined : value.pointer.ptr;
	}
	const char *GetDataUnsafe() const {
		return GetData();
	}
	char *GetDataWriteable() const {
		return IsInlined() ? const_cast<char *>(value.inlined.inlined) : value.pointer.ptr; // NOLINT
	}
	const char *GetPrefix() const {
		return value.inlined.inlined;
	}
	uint32_t GetSize() const {
		return value.inlined.length;
	}
	bool Empty() const {
		return value.inlined.length == 0;
	}
	string GetString() const {
		return string(GetData(), GetSize());
	}
	explicit operator string() const {
		return GetString();
	}
	std::string_view GetStringView() const {
		return std::string_view(GetData(), GetSize());
	}
	void Finalize() {
		if (GetSize() <= INLINE_LENGTH) {
			for (idx_t i = GetSize(); i < INLINE_LENGTH; i++) {
				value.inlined.inlined[i] = '\0';
			}
		} else {
			std::memcpy(value.pointer.prefix, value.pointer.ptr, PREFIX_LENGTH);
		}
	}
	void SetSizeAndFinalize(uint32_t size, idx_t) {
		value.inlined.length = size;
		Finalize();
	}
	bool operator==(const string_t &o) const {
		return GetSize() == o.GetSize() && std::memcmp(GetData(), o.GetData(), GetSize()) == 0;
	}
	bool operator!=(const string_t &o) const {
		return !(*this == o);
	}
	cxx::blob_t ToBlob() const {
		cxx::blob_t b;
		std::memcpy(&b, this, sizeof(string_t));
		return b;
	}

	union {
		struct {
			uint32_t length;
			char prefix[4];
			char *ptr;
		} pointer;
		struct {
			uint32_t length;
			char inlined[12];
		} inlined;
	} value;
};
static_assert(sizeof(string_t) == sizeof(cxx::blob_t), "string_t must match the blob_t vector element layout");

//! A LIST vector element (same layout as the stable API's list_entry_t)
struct list_entry_t {
	list_entry_t() = default;
	list_entry_t(uint64_t offset_p, uint64_t length_p) : offset(offset_p), length(length_p) {
	}
	uint64_t offset = 0;
	uint64_t length = 0;
};
static_assert(sizeof(list_entry_t) == sizeof(cxx::list_entry_t), "list_entry_t layout");
using interval_t = cxx::interval_t;
using date_t = cxx::date_t;
using timestamp_t = cxx::timestamp_t;
using hugeint_t = cxx::int128_t;

//----------------------------------------------------------------------------------------------------------------------
// LogicalType: a plain value type, converted to the stable API's LogicalType where one is needed
//----------------------------------------------------------------------------------------------------------------------
using LogicalTypeId = cxx::LogicalTypeId;

class ClientContext;

class CoordinateReferenceSystem {
public:
	CoordinateReferenceSystem() = default;
	explicit CoordinateReferenceSystem(string identifier_p) : identifier(std::move(identifier_p)) {
	}
	const string &GetIdentifier() const {
		return identifier;
	}
	const string &GetDefinition() const {
		return identifier;
	}
	bool Equals(const CoordinateReferenceSystem &other) const {
		return identifier == other.identifier;
	}
	bool IsSet() const {
		return !identifier.empty();
	}
	//! Resolves a CRS the way the engine resolves the parameter of a GEOMETRY type (through the catalog of coordinate
	//! systems). nullopt when the engine does not recognize it.
	static optional<CoordinateReferenceSystem> TryIdentify(ClientContext &context, const string &crs);

private:
	string identifier;
};

struct LogicalType {
	LogicalType() : type_id(LogicalTypeId::INVALID) {
	}
	LogicalType(LogicalTypeId id) : type_id(id) { // NOLINT
	}

	LogicalTypeId id() const {
		return type_id;
	}
	bool HasAlias() const {
		return !alias.empty();
	}
	const string &GetAlias() const {
		return alias;
	}
	LogicalType WithAlias(const string &alias_p) const {
		auto copy = *this;
		copy.alias = alias_p;
		return copy;
	}
	void SetAlias(const string &alias_p) {
		alias = alias_p;
	}
	bool IsNested() const {
		return type_id == LogicalTypeId::STRUCT || type_id == LogicalTypeId::LIST || type_id == LogicalTypeId::MAP ||
		       type_id == LogicalTypeId::ARRAY || type_id == LogicalTypeId::UNION;
	}
	bool IsNumeric() const;
	bool IsIntegral() const;
	bool operator==(const LogicalType &o) const;
	bool operator!=(const LogicalType &o) const {
		return !(*this == o);
	}
	//! SQL text of the type (an aliased type renders as its alias)
	string ToString() const;
	//! SQL text of the type, ignoring the outer alias
	string ToBaseString() const;

	//! Converts to the stable API type
	cxx::LogicalType ToCxx(cxx::Factory &factory) const;
	static LogicalType FromCxx(const cxx::LogicalType &type);

	static constexpr LogicalTypeId INVALID = LogicalTypeId::INVALID;
	static constexpr LogicalTypeId SQLNULL = LogicalTypeId::SQLNULL;
	static constexpr LogicalTypeId ANY = LogicalTypeId::ANY;
	static constexpr LogicalTypeId BOOLEAN = LogicalTypeId::BOOLEAN;
	static constexpr LogicalTypeId TINYINT = LogicalTypeId::TINYINT;
	static constexpr LogicalTypeId SMALLINT = LogicalTypeId::SMALLINT;
	static constexpr LogicalTypeId INTEGER = LogicalTypeId::INTEGER;
	static constexpr LogicalTypeId BIGINT = LogicalTypeId::BIGINT;
	static constexpr LogicalTypeId HUGEINT = LogicalTypeId::HUGEINT;
	static constexpr LogicalTypeId UTINYINT = LogicalTypeId::UTINYINT;
	static constexpr LogicalTypeId USMALLINT = LogicalTypeId::USMALLINT;
	static constexpr LogicalTypeId UINTEGER = LogicalTypeId::UINTEGER;
	static constexpr LogicalTypeId UBIGINT = LogicalTypeId::UBIGINT;
	static constexpr LogicalTypeId FLOAT = LogicalTypeId::FLOAT;
	static constexpr LogicalTypeId DOUBLE = LogicalTypeId::DOUBLE;
	static constexpr LogicalTypeId VARCHAR = LogicalTypeId::VARCHAR;
	static constexpr LogicalTypeId BLOB = LogicalTypeId::BLOB;
	static constexpr LogicalTypeId DATE = LogicalTypeId::DATE;
	static constexpr LogicalTypeId TIME = LogicalTypeId::TIME;
	static constexpr LogicalTypeId TIMESTAMP = LogicalTypeId::TIMESTAMP;
	static constexpr LogicalTypeId TIMESTAMP_TZ = LogicalTypeId::TIMESTAMP_TZ;
	static constexpr LogicalTypeId INTERVAL = LogicalTypeId::INTERVAL;
	static constexpr LogicalTypeId UUID = LogicalTypeId::UUID;
	static constexpr LogicalTypeId POINTER = LogicalTypeId::UBIGINT;

	static LogicalType GEOMETRY() {
		return LogicalType(LogicalTypeId::GEOMETRY);
	}
	static LogicalType GEOMETRY(const CoordinateReferenceSystem &crs) {
		LogicalType t(LogicalTypeId::GEOMETRY);
		t.crs = crs.GetIdentifier();
		return t;
	}
	static LogicalType GEOMETRY(const string &crs) {
		LogicalType t(LogicalTypeId::GEOMETRY);
		t.crs = crs;
		return t;
	}
	static LogicalType JSON() {
		return LogicalType(LogicalTypeId::VARCHAR).WithAlias("JSON");
	}
	static LogicalType STRUCT(child_list_t<LogicalType> children);
	static LogicalType LIST(const LogicalType &child);
	static LogicalType MAP(const LogicalType &key, const LogicalType &value);
	static LogicalType ARRAY(const LogicalType &child, idx_t size);
	static LogicalType ENUM(const vector<string> &values);
	static LogicalType DECIMAL(uint8_t width, uint8_t scale);

	LogicalTypeId type_id;
	string alias;
	//! STRUCT fields, LIST/ARRAY element (one entry), MAP key and value (two entries)
	child_list_t<LogicalType> children;
	//! GEOMETRY coordinate reference system (empty if none)
	string crs;
	//! ENUM dictionary
	vector<string> enum_values;
	idx_t array_size = 0;
	uint8_t width = 0;
	uint8_t scale = 0;
};

//! Records an alias registered as a custom type, so conversions to the stable API resolve it by name
void RegisterAliasTypeName(const string &name);

struct StructType {
	static const child_list_t<LogicalType> &GetChildTypes(const LogicalType &type) {
		return type.children;
	}
	static const LogicalType &GetChildType(const LogicalType &type, idx_t i) {
		return type.children[i].second;
	}
	static const string &GetChildName(const LogicalType &type, idx_t i) {
		return type.children[i].first;
	}
	static idx_t GetChildCount(const LogicalType &type) {
		return type.children.size();
	}
};
struct ListType {
	static const LogicalType &GetChildType(const LogicalType &type) {
		return type.children[0].second;
	}
};
struct ArrayType {
	static const LogicalType &GetChildType(const LogicalType &type) {
		return type.children[0].second;
	}
	static idx_t GetSize(const LogicalType &type) {
		return type.array_size;
	}
};
struct MapType {
	static const LogicalType &KeyType(const LogicalType &type) {
		return type.children[0].second;
	}
	static const LogicalType &ValueType(const LogicalType &type) {
		return type.children[1].second;
	}
};
struct EnumType {
	static idx_t GetSize(const LogicalType &type) {
		return type.enum_values.size();
	}
	static const vector<string> &GetValues(const LogicalType &type) {
		return type.enum_values;
	}
};
struct GeoType {
	static bool HasCRS(const LogicalType &type) {
		return type.id() == LogicalTypeId::GEOMETRY && !type.crs.empty();
	}
	static CoordinateReferenceSystem GetCRS(const LogicalType &type) {
		return CoordinateReferenceSystem(type.crs);
	}
};

struct TypeVisitor {
	//! Whether the type or one of its children satisfies the predicate
	template <class F>
	static bool Contains(const LogicalType &type, F &&pred) {
		if (pred(type)) {
			return true;
		}
		for (auto &child : type.children) {
			if (Contains(child.second, pred)) {
				return true;
			}
		}
		return false;
	}
	static bool Contains(const LogicalType &type, LogicalTypeId id) {
		return Contains(type, [&](const LogicalType &t) { return t.id() == id; });
	}
	template <class F>
	static LogicalType VisitReplace(const LogicalType &type, F &&func) {
		auto copy = type;
		for (auto &child : copy.children) {
			child.second = VisitReplace(child.second, func);
		}
		return func(copy);
	}
};

//----------------------------------------------------------------------------------------------------------------------
// Value: a plain value type, converted to the stable API's Value where one is needed
//----------------------------------------------------------------------------------------------------------------------
class Value {
public:
	Value() : type_(LogicalTypeId::SQLNULL), is_null(true) {
	}
	Value(LogicalType type) : type_(std::move(type)), is_null(true) { // NOLINT
	}
	Value(const char *s) : Value(string(s)) { // NOLINT
	}
	Value(string s) : type_(LogicalTypeId::VARCHAR), is_null(false), str_value(std::move(s)) { // NOLINT
	}
	Value(string_t s) : Value(s.GetString()) { // NOLINT
	}

	static Value BOOLEAN(bool v);
	static Value TINYINT(int8_t v);
	static Value SMALLINT(int16_t v);
	static Value INTEGER(int32_t v);
	static Value BIGINT(int64_t v);
	static Value UTINYINT(uint8_t v);
	static Value USMALLINT(uint16_t v);
	static Value UINTEGER(uint32_t v);
	static Value UBIGINT(uint64_t v);
	static Value FLOAT(float v);
	static Value DOUBLE(double v);
	static Value BLOB(const_data_ptr_t data, idx_t len);
	static Value BLOB(const string &data);
	static Value GEOMETRY(const_data_ptr_t data, idx_t len);
	static Value STRUCT(child_list_t<Value> children);
	static Value LIST(const LogicalType &child_type, vector<Value> values);
	static Value LIST(vector<Value> values);
	static Value MAP(const LogicalType &key, const LogicalType &value, vector<Value> keys, vector<Value> values);

	template <class T>
	static Value CreateValue(T v);

	const LogicalType &type() const {
		return type_;
	}
	bool IsNull() const {
		return is_null;
	}
	string ToString() const;

	template <class T>
	T GetValue() const;

	//! A cast through the engine (the factory decides whose cast functions apply)
	Value CastAs(cxx::Factory &factory, const LogicalType &target) const;
	//! A trivial in-process conversion between the primitive kinds
	Value DefaultCastAs(const LogicalType &target) const;

	bool operator==(const Value &o) const;
	bool operator!=(const Value &o) const {
		return !(*this == o);
	}

	cxx::Value ToCxx(cxx::Factory &factory) const;
	static Value FromCxx(const cxx::Value &value);

public:
	LogicalType type_;
	bool is_null;
	bool bool_value = false;
	int64_t int_value = 0;
	uint64_t uint_value = 0;
	double double_value = 0;
	//! VARCHAR, BLOB and GEOMETRY payload
	string str_value;
	//! STRUCT fields, LIST/MAP elements (a MAP's elements are STRUCT(key, value) values)
	vector<Value> children;
	vector<string> child_names;
};

template <>
bool Value::GetValue() const;
template <>
int8_t Value::GetValue() const;
template <>
int16_t Value::GetValue() const;
template <>
int32_t Value::GetValue() const;
template <>
int64_t Value::GetValue() const;
template <>
uint8_t Value::GetValue() const;
template <>
uint16_t Value::GetValue() const;
template <>
uint32_t Value::GetValue() const;
template <>
uint64_t Value::GetValue() const;
template <>
float Value::GetValue() const;
template <>
double Value::GetValue() const;
template <>
string Value::GetValue() const;

struct BooleanValue {
	static bool Get(const Value &v) {
		return v.GetValue<bool>();
	}
};
struct IntegerValue {
	static int32_t Get(const Value &v) {
		return v.GetValue<int32_t>();
	}
};
struct BigIntValue {
	static int64_t Get(const Value &v) {
		return v.GetValue<int64_t>();
	}
};
struct UBigIntValue {
	static uint64_t Get(const Value &v) {
		return v.GetValue<uint64_t>();
	}
};
struct DoubleValue {
	static double Get(const Value &v) {
		return v.GetValue<double>();
	}
};
struct FloatValue {
	static float Get(const Value &v) {
		return v.GetValue<float>();
	}
};
struct StringValue {
	static const string &Get(const Value &v) {
		return v.str_value;
	}
};
struct ListValue {
	static const vector<Value> &GetChildren(const Value &v) {
		return v.children;
	}
};
struct StructValue {
	static const vector<Value> &GetChildren(const Value &v) {
		return v.children;
	}
};
struct MapValue {
	static const vector<Value> &GetChildren(const Value &v) {
		return v.children;
	}
};


template <>
inline Value Value::CreateValue(bool v) {
	return BOOLEAN(v);
}
template <>
inline Value Value::CreateValue(int32_t v) {
	return INTEGER(v);
}
template <>
inline Value Value::CreateValue(int64_t v) {
	return BIGINT(v);
}
template <>
inline Value Value::CreateValue(uint32_t v) {
	return UINTEGER(v);
}
template <>
inline Value Value::CreateValue(uint64_t v) {
	return UBIGINT(v);
}
template <>
inline Value Value::CreateValue(float v) {
	return FLOAT(v);
}
template <>
inline Value Value::CreateValue(double v) {
	return DOUBLE(v);
}
template <>
inline Value Value::CreateValue(string v) {
	return Value(std::move(v));
}
template <>
inline Value Value::CreateValue(const char *v) {
	return Value(string(v));
}

//----------------------------------------------------------------------------------------------------------------------
// ArenaAllocator: a bump allocator, as the engine's (blocks from the system allocator)
//----------------------------------------------------------------------------------------------------------------------
struct BufferAllocatorTag {};
struct BufferAllocator {
	template <class T>
	static BufferAllocatorTag Get(T &&) {
		return {};
	}
};
struct Allocator {
	static BufferAllocatorTag DefaultAllocator() {
		return {};
	}
	static BufferAllocatorTag &Get(...) {
		static BufferAllocatorTag tag;
		return tag;
	}
};

class ArenaAllocator {
public:
	static constexpr idx_t ARENA_ALLOCATOR_INITIAL_CAPACITY = 2048;

	explicit ArenaAllocator(idx_t initial_capacity = ARENA_ALLOCATOR_INITIAL_CAPACITY);
	explicit ArenaAllocator(BufferAllocatorTag, idx_t initial_capacity = ARENA_ALLOCATOR_INITIAL_CAPACITY)
	    : ArenaAllocator(initial_capacity) {
	}
	ArenaAllocator(const ArenaAllocator &) = delete;
	ArenaAllocator &operator=(const ArenaAllocator &) = delete;
	ArenaAllocator(ArenaAllocator &&other) noexcept;
	~ArenaAllocator();

	data_ptr_t Allocate(idx_t size);
	data_ptr_t AllocateAligned(idx_t size) {
		return Allocate(AlignValue(size));
	}
	data_ptr_t Reallocate(data_ptr_t pointer, idx_t old_size, idx_t size);
	data_ptr_t ReallocateAligned(data_ptr_t pointer, idx_t old_size, idx_t size) {
		return Reallocate(pointer, old_size, AlignValue(size));
	}
	template <class T, class... ARGS>
	T *Make(ARGS &&...args) {
		auto mem = AllocateAligned(sizeof(T));
		return new (mem) T(std::forward<ARGS>(args)...);
	}
	void Reset();
	void Destroy();
	idx_t SizeInBytes() const;
	idx_t AllocationSize() const {
		return SizeInBytes();
	}
	bool IsEmpty() const {
		return head == nullptr;
	}

private:
	struct Chunk {
		Chunk *prev;
		idx_t capacity;
		idx_t current;
		data_ptr_t Data() {
			return reinterpret_cast<data_ptr_t>(this) + AlignValue(sizeof(Chunk), 16);
		}
	};
	void AllocateNewBlock(idx_t min_size);

	idx_t initial_capacity;
	Chunk *head = nullptr;
	//! The first block is kept across resets
	idx_t allocated = 0;
};

//----------------------------------------------------------------------------------------------------------------------
// Logging and context
//----------------------------------------------------------------------------------------------------------------------
//! The factory of the callback running on this thread (set by the function trampolines)
cxx::Factory &CurrentFactory();
cxx::Factory *SetCurrentFactory(cxx::Factory *factory);
bool HasCurrentFactory();

class CurrentFactoryGuard {
public:
	explicit CurrentFactoryGuard(cxx::Factory *factory) : prev(SetCurrentFactory(factory)) {
	}
	~CurrentFactoryGuard() {
		SetCurrentFactory(prev);
	}
	CurrentFactoryGuard(const CurrentFactoryGuard &) = delete;
	CurrentFactoryGuard &operator=(const CurrentFactoryGuard &) = delete;

private:
	cxx::Factory *prev;
};

//! The context a callback runs in. Null for callbacks that run without one (e.g. index key maintenance).
class ClientContext {
public:
	ClientContext() = default;
	explicit ClientContext(cxx::Context *ctx_p) : ctx(ctx_p) {
	}
	bool HasContext() const {
		return ctx != nullptr;
	}
	cxx::Context &Get() const {
		if (!ctx) {
			throw InternalException("spatial: this callback runs without a client context");
		}
		return *ctx;
	}
	cxx::Factory &GetFactory() const {
		return Get().GetFactory();
	}
	//! The current value of a setting, or nullopt when it is not set
	optional<Value> TryGetCurrentSetting(const string &name) const;
	bool TryGetCurrentSetting(const string &name, Value &result) const {
		auto value = TryGetCurrentSetting(name);
		if (!value) {
			return false;
		}
		result = std::move(*value);
		return true;
	}

private:
	cxx::Context *ctx = nullptr;
};

} // namespace spatial
