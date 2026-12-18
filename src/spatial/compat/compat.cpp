#include "spatial/compat/compat_function.hpp"

namespace spatial {

//----------------------------------------------------------------------------------------------------------------------
// Formatting
//----------------------------------------------------------------------------------------------------------------------
namespace detail {

string FormatImpl(const string &fmt, const vector<FormatArg> &args) {
	string result;
	idx_t arg_idx = 0;
	for (idx_t i = 0; i < fmt.size(); i++) {
		const char c = fmt[i];
		if (c != '%') {
			result += c;
			continue;
		}
		if (i + 1 < fmt.size() && fmt[i + 1] == '%') {
			result += '%';
			i++;
			continue;
		}
		// Parse a printf-like specification: flags, width, precision, length, conversion
		idx_t j = i + 1;
		string spec = "%";
		while (j < fmt.size() && strchr("-+ #0", fmt[j])) {
			spec += fmt[j++];
		}
		while (j < fmt.size() && (isdigit(fmt[j]) || fmt[j] == '.')) {
			spec += fmt[j++];
		}
		while (j < fmt.size() && strchr("hlLqjzt", fmt[j])) {
			j++;
		}
		if (j >= fmt.size()) {
			result += fmt.substr(i);
			break;
		}
		const char conv = fmt[j];
		i = j;
		if (arg_idx >= args.size()) {
			result += spec + conv;
			continue;
		}
		auto &arg = args[arg_idx++];
		char buf[512];
		switch (conv) {
		case 'd':
		case 'i':
		case 'u':
		case 'x':
		case 'X':
		case 'o':
		case 'c': {
			string s = spec + (conv == 'c' ? "c" : string("ll") + conv);
			if (arg.kind == FormatArg::Kind::INT) {
				snprintf(buf, sizeof(buf), s.c_str(), static_cast<long long>(arg.i));
			} else if (arg.kind == FormatArg::Kind::UINT) {
				snprintf(buf, sizeof(buf), s.c_str(), static_cast<unsigned long long>(arg.u));
			} else if (arg.kind == FormatArg::Kind::DOUBLE) {
				snprintf(buf, sizeof(buf), s.c_str(), static_cast<long long>(arg.d));
			} else if (arg.kind == FormatArg::Kind::PTR) {
				snprintf(buf, sizeof(buf), s.c_str(), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(arg.p)));
			} else {
				result += arg.s;
				continue;
			}
			result += buf;
			break;
		}
		case 'f':
		case 'F':
		case 'g':
		case 'G':
		case 'e':
		case 'E': {
			string s = spec + conv;
			double d = arg.kind == FormatArg::Kind::DOUBLE ? arg.d
			           : arg.kind == FormatArg::Kind::INT  ? static_cast<double>(arg.i)
			                                               : static_cast<double>(arg.u);
			snprintf(buf, sizeof(buf), s.c_str(), d);
			result += buf;
			break;
		}
		case 'p': {
			snprintf(buf, sizeof(buf), "%p", arg.p);
			result += buf;
			break;
		}
		default: {
			// %s and anything else: render the argument as text
			switch (arg.kind) {
			case FormatArg::Kind::STRING:
				result += arg.s;
				break;
			case FormatArg::Kind::INT:
				result += std::to_string(arg.i);
				break;
			case FormatArg::Kind::UINT:
				result += std::to_string(arg.u);
				break;
			case FormatArg::Kind::DOUBLE: {
				snprintf(buf, sizeof(buf), "%g", arg.d);
				result += buf;
				break;
			}
			case FormatArg::Kind::PTR: {
				snprintf(buf, sizeof(buf), "%p", arg.p);
				result += buf;
				break;
			}
			}
			break;
		}
		}
	}
	return result;
}

} // namespace detail

const int Blob::HEX_MAP[256] = {
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, -1, -1, -1, -1, -1, -1,
    -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, 10, 11, 12, 13, 14, 15, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1,
    -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};

//----------------------------------------------------------------------------------------------------------------------
// StringUtil
//----------------------------------------------------------------------------------------------------------------------
string StringUtil::Lower(const string &s) {
	string r = s;
	for (auto &c : r) {
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	}
	return r;
}
string StringUtil::Upper(const string &s) {
	string r = s;
	for (auto &c : r) {
		c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	}
	return r;
}
bool StringUtil::CIEquals(const string &a, const string &b) {
	return a.size() == b.size() && Lower(a) == Lower(b);
}
vector<string> StringUtil::Split(const string &s, char delim) {
	return Split(s, string(1, delim));
}
vector<string> StringUtil::Split(const string &s, const string &delim) {
	vector<string> result;
	if (s.empty()) {
		return result;
	}
	idx_t start = 0;
	while (true) {
		auto pos = s.find(delim, start);
		if (pos == string::npos) {
			result.push_back(s.substr(start));
			break;
		}
		result.push_back(s.substr(start, pos - start));
		start = pos + delim.size();
	}
	// as the engine: no empty trailing element
	if (!result.empty() && result.back().empty()) {
		result.pop_back();
	}
	return result;
}
string StringUtil::Join(const vector<string> &input, const string &sep) {
	string r;
	for (idx_t i = 0; i < input.size(); i++) {
		if (i > 0) {
			r += sep;
		}
		r += input[i];
	}
	return r;
}
bool StringUtil::StartsWith(const string &s, const string &prefix) {
	return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}
bool StringUtil::EndsWith(const string &s, const string &suffix) {
	return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}
bool StringUtil::Contains(const string &s, const string &needle) {
	return s.find(needle) != string::npos;
}
string StringUtil::Replace(string s, const string &from, const string &to) {
	if (from.empty()) {
		return s;
	}
	idx_t pos = 0;
	while ((pos = s.find(from, pos)) != string::npos) {
		s.replace(pos, from.size(), to);
		pos += to.size();
	}
	return s;
}
void StringUtil::LTrim(string &s) {
	idx_t i = 0;
	while (i < s.size() && CharacterIsSpace(s[i])) {
		i++;
	}
	s.erase(0, i);
}
void StringUtil::RTrim(string &s) {
	while (!s.empty() && CharacterIsSpace(s.back())) {
		s.pop_back();
	}
}
void StringUtil::Trim(string &s) {
	LTrim(s);
	RTrim(s);
}
string StringUtil::GetFileName(const string &path) {
	auto pos = path.find_last_of("/\\");
	return pos == string::npos ? path : path.substr(pos + 1);
}
string StringUtil::GetFileExtension(const string &path) {
	auto name = GetFileName(path);
	auto pos = name.find_last_of('.');
	if (pos == string::npos || pos == 0) {
		return "";
	}
	return name.substr(pos + 1);
}

//----------------------------------------------------------------------------------------------------------------------
// Factory of the running callback
//----------------------------------------------------------------------------------------------------------------------
namespace {
thread_local cxx::Factory *current_factory = nullptr;

const char *KindName(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::INVALID:
		return "INVALID";
	case LogicalTypeId::SQLNULL:
		return "NULL";
	case LogicalTypeId::UNKNOWN:
		return "UNKNOWN";
	case LogicalTypeId::ANY:
		return "ANY";
	case LogicalTypeId::TYPE:
		return "TYPE";
	case LogicalTypeId::BOOLEAN:
		return "BOOLEAN";
	case LogicalTypeId::TINYINT:
		return "TINYINT";
	case LogicalTypeId::SMALLINT:
		return "SMALLINT";
	case LogicalTypeId::INTEGER:
		return "INTEGER";
	case LogicalTypeId::BIGINT:
		return "BIGINT";
	case LogicalTypeId::DATE:
		return "DATE";
	case LogicalTypeId::TIME:
		return "TIME";
	case LogicalTypeId::TIMESTAMP_SEC:
		return "TIMESTAMP_S";
	case LogicalTypeId::TIMESTAMP_MS:
		return "TIMESTAMP_MS";
	case LogicalTypeId::TIMESTAMP:
		return "TIMESTAMP";
	case LogicalTypeId::TIMESTAMP_NS:
		return "TIMESTAMP_NS";
	case LogicalTypeId::DECIMAL:
		return "DECIMAL";
	case LogicalTypeId::FLOAT:
		return "FLOAT";
	case LogicalTypeId::DOUBLE:
		return "DOUBLE";
	case LogicalTypeId::VARCHAR:
		return "VARCHAR";
	case LogicalTypeId::BLOB:
		return "BLOB";
	case LogicalTypeId::INTERVAL:
		return "INTERVAL";
	case LogicalTypeId::UTINYINT:
		return "UTINYINT";
	case LogicalTypeId::USMALLINT:
		return "USMALLINT";
	case LogicalTypeId::UINTEGER:
		return "UINTEGER";
	case LogicalTypeId::UBIGINT:
		return "UBIGINT";
	case LogicalTypeId::TIMESTAMP_TZ:
		return "TIMESTAMP WITH TIME ZONE";
	case LogicalTypeId::TIME_TZ:
		return "TIME WITH TIME ZONE";
	case LogicalTypeId::BIT:
		return "BIT";
	case LogicalTypeId::BIGNUM:
		return "BIGNUM";
	case LogicalTypeId::UHUGEINT:
		return "UHUGEINT";
	case LogicalTypeId::HUGEINT:
		return "HUGEINT";
	case LogicalTypeId::UUID:
		return "UUID";
	case LogicalTypeId::GEOMETRY:
		return "GEOMETRY";
	case LogicalTypeId::STRUCT:
		return "STRUCT";
	case LogicalTypeId::LIST:
		return "LIST";
	case LogicalTypeId::MAP:
		return "MAP";
	case LogicalTypeId::ENUM:
		return "ENUM";
	case LogicalTypeId::UNION:
		return "UNION";
	case LogicalTypeId::ARRAY:
		return "ARRAY";
	case LogicalTypeId::VARIANT:
		return "VARIANT";
	default:
		return "";
	}
}

//! The engine's fixed name of a type id, as `LogicalType::GetName` reports it for a type without alias
const char *CanonicalName(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::SQLNULL:
		return "SQLNULL";
	case LogicalTypeId::TIMESTAMP_SEC:
		return "TIMESTAMP_SEC";
	case LogicalTypeId::TIMESTAMP_TZ:
		return "TIMESTAMP_TZ";
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		return "TIMESTAMP_TZ_NS";
	case LogicalTypeId::TIME_TZ:
		return "TIME_TZ";
	case LogicalTypeId::TIME_NS:
		return "TIME_NS";
	default:
		return KindName(id);
	}
}

string QuoteString(const string &s) {
	string r = "'";
	for (auto c : s) {
		if (c == '\'') {
			r += "''";
		} else {
			r += c;
		}
	}
	return r + "'";
}

string QuoteIdent(const string &s) {
	string r = "\"";
	for (auto c : s) {
		if (c == '"') {
			r += "\"\"";
		} else {
			r += c;
		}
	}
	return r + "\"";
}

//! Names of the alias types registered through ExtensionLoader::RegisterType
std::set<string> &RegisteredAliases() {
	static auto *aliases = new std::set<string>();
	return *aliases;
}
std::mutex &RegisteredAliasesLock() {
	static auto *lock = new std::mutex();
	return *lock;
}
} // namespace

void RegisterAliasTypeName(const string &name) {
	std::lock_guard<std::mutex> guard(RegisteredAliasesLock());
	RegisteredAliases().insert(name);
}

cxx::Factory &CurrentFactory() {
	if (!current_factory) {
		throw InternalException("spatial: no factory available outside of a callback");
	}
	return *current_factory;
}
bool HasCurrentFactory() {
	return current_factory != nullptr;
}
cxx::Factory *SetCurrentFactory(cxx::Factory *factory) {
	auto prev = current_factory;
	current_factory = factory;
	return prev;
}

//----------------------------------------------------------------------------------------------------------------------
// LogicalType
//----------------------------------------------------------------------------------------------------------------------
bool LogicalType::IsNumeric() const {
	switch (type_id) {
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::DECIMAL:
		return true;
	default:
		return false;
	}
}
bool LogicalType::IsIntegral() const {
	return IsNumeric() && type_id != LogicalTypeId::FLOAT && type_id != LogicalTypeId::DOUBLE &&
	       type_id != LogicalTypeId::DECIMAL;
}
bool LogicalType::operator==(const LogicalType &o) const {
	if (type_id != o.type_id || alias != o.alias || crs != o.crs || children.size() != o.children.size() ||
	    enum_values != o.enum_values || array_size != o.array_size || width != o.width || scale != o.scale) {
		return false;
	}
	for (idx_t i = 0; i < children.size(); i++) {
		if (children[i].first != o.children[i].first || children[i].second != o.children[i].second) {
			return false;
		}
	}
	return true;
}
LogicalType LogicalType::STRUCT(child_list_t<LogicalType> children_p) {
	LogicalType t(LogicalTypeId::STRUCT);
	t.children = std::move(children_p);
	return t;
}
LogicalType LogicalType::LIST(const LogicalType &child) {
	LogicalType t(LogicalTypeId::LIST);
	t.children.emplace_back("", child);
	return t;
}
LogicalType LogicalType::ARRAY(const LogicalType &child, idx_t size) {
	LogicalType t(LogicalTypeId::ARRAY);
	t.children.emplace_back("", child);
	t.array_size = size;
	return t;
}
LogicalType LogicalType::MAP(const LogicalType &key, const LogicalType &value) {
	LogicalType t(LogicalTypeId::MAP);
	t.children.emplace_back("key", key);
	t.children.emplace_back("value", value);
	return t;
}
LogicalType LogicalType::ENUM(const vector<string> &values) {
	LogicalType t(LogicalTypeId::ENUM);
	t.enum_values = values;
	return t;
}
LogicalType LogicalType::DECIMAL(uint8_t width, uint8_t scale) {
	LogicalType t(LogicalTypeId::DECIMAL);
	t.width = width;
	t.scale = scale;
	return t;
}
string LogicalType::ToString() const {
	if (!alias.empty()) {
		return alias;
	}
	return ToBaseString();
}
string LogicalType::ToBaseString() const {
	switch (type_id) {
	case LogicalTypeId::STRUCT: {
		string r = "STRUCT(";
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				r += ", ";
			}
			r += QuoteIdent(children[i].first) + " " + children[i].second.ToString();
		}
		return r + ")";
	}
	case LogicalTypeId::LIST:
		return children[0].second.ToString() + "[]";
	case LogicalTypeId::ARRAY:
		return children[0].second.ToString() + "[" + std::to_string(array_size) + "]";
	case LogicalTypeId::MAP:
		return "MAP(" + children[0].second.ToString() + ", " + children[1].second.ToString() + ")";
	case LogicalTypeId::ENUM: {
		string r = "ENUM(";
		for (idx_t i = 0; i < enum_values.size(); i++) {
			if (i > 0) {
				r += ", ";
			}
			r += QuoteString(enum_values[i]);
		}
		return r + ")";
	}
	case LogicalTypeId::DECIMAL:
		return "DECIMAL(" + std::to_string(width) + ", " + std::to_string(scale) + ")";
	case LogicalTypeId::GEOMETRY:
		return crs.empty() ? "GEOMETRY" : "GEOMETRY(" + QuoteString(crs) + ")";
	default:
		return KindName(type_id);
	}
}

cxx::LogicalType LogicalType::ToCxx(cxx::Factory &factory) const {
	if (!alias.empty()) {
		bool registered;
		{
			std::lock_guard<std::mutex> guard(RegisteredAliasesLock());
			registered = RegisteredAliases().count(alias) > 0;
		}
		if (registered) {
			return factory.ParseType(alias);
		}
		if (alias == "JSON") {
			try {
				return factory.ParseType("JSON");
			} catch (std::exception &) {
				// json is not loaded: an aliased VARCHAR
			}
		}
		auto base = *this;
		base.alias.clear();
		return base.ToCxx(factory).WithAlias(factory, alias);
	}
	switch (type_id) {
	case LogicalTypeId::ANY:
		return factory.CreateType(LogicalTypeId::ANY);
	case LogicalTypeId::INVALID:
		throw InternalException("spatial: cannot convert an INVALID type");
	default:
		return factory.ParseType(ToBaseString());
	}
}

LogicalType LogicalType::FromCxx(const cxx::LogicalType &type) {
	LogicalType result(type.GetTypeId());
	switch (result.type_id) {
	case LogicalTypeId::STRUCT: {
		for (idx_t i = 0; i < type.GetStructChildCount(); i++) {
			result.children.emplace_back(type.GetStructChildName(i), FromCxx(type.GetStructChildType(i)));
		}
		break;
	}
	case LogicalTypeId::LIST:
		result.children.emplace_back("", FromCxx(type.GetListChildType()));
		break;
	case LogicalTypeId::ARRAY:
		result.children.emplace_back("", FromCxx(type.GetArrayChildType()));
		result.array_size = type.GetArraySize();
		break;
	case LogicalTypeId::MAP:
		result.children.emplace_back("key", FromCxx(type.GetMapKeyType()));
		result.children.emplace_back("value", FromCxx(type.GetMapValueType()));
		break;
	case LogicalTypeId::ENUM:
		for (idx_t i = 0; i < type.GetEnumSize(); i++) {
			result.enum_values.push_back(type.GetEnumValue(i));
		}
		break;
	case LogicalTypeId::DECIMAL:
		result.width = static_cast<uint8_t>(type.GetDecimalWidth());
		result.scale = static_cast<uint8_t>(type.GetDecimalScale());
		break;
	case LogicalTypeId::GEOMETRY:
		if (type.GetParamCount() == 1) {
			auto param = type.GetParam(0);
			auto &value = param.GetValue();
			if (!value.IsNull()) {
				try {
					result.crs = static_cast<string>(value.Get<cxx::varchar_t>());
				} catch (std::exception &) {
					result.crs = value.ToText();
				}
			}
		}
		break;
	default:
		break;
	}
	const auto name = string(type.GetName());
	if (name != CanonicalName(result.type_id)) {
		result.alias = name;
	}
	return result;
}

optional<CoordinateReferenceSystem> CoordinateReferenceSystem::TryIdentify(ClientContext &context, const string &crs) {
	if (crs.empty()) {
		return std::nullopt;
	}
	try {
		auto type = context.GetFactory().ParseType("GEOMETRY(" + QuoteString(crs) + ")");
		auto converted = LogicalType::FromCxx(type);
		if (converted.crs.empty()) {
			return std::nullopt;
		}
		return CoordinateReferenceSystem(converted.crs);
	} catch (std::exception &) {
		return std::nullopt;
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Value
//----------------------------------------------------------------------------------------------------------------------
Value Value::BOOLEAN(bool v) {
	Value r(LogicalType(LogicalTypeId::BOOLEAN));
	r.is_null = false;
	r.bool_value = v;
	r.int_value = v ? 1 : 0;
	return r;
}
#define SPATIAL_INT_VALUE(NAME, CTYPE)                                                                                 \
	Value Value::NAME(CTYPE v) {                                                                                       \
		Value r(LogicalType(LogicalTypeId::NAME));                                                                     \
		r.is_null = false;                                                                                             \
		r.int_value = static_cast<int64_t>(v);                                                                         \
		r.uint_value = static_cast<uint64_t>(v);                                                                       \
		r.double_value = static_cast<double>(v);                                                                       \
		return r;                                                                                                      \
	}
SPATIAL_INT_VALUE(TINYINT, int8_t)
SPATIAL_INT_VALUE(SMALLINT, int16_t)
SPATIAL_INT_VALUE(INTEGER, int32_t)
SPATIAL_INT_VALUE(BIGINT, int64_t)
SPATIAL_INT_VALUE(UTINYINT, uint8_t)
SPATIAL_INT_VALUE(USMALLINT, uint16_t)
SPATIAL_INT_VALUE(UINTEGER, uint32_t)
SPATIAL_INT_VALUE(UBIGINT, uint64_t)
#undef SPATIAL_INT_VALUE
Value Value::FLOAT(float v) {
	Value r(LogicalType(LogicalTypeId::FLOAT));
	r.is_null = false;
	r.double_value = v;
	return r;
}
Value Value::DOUBLE(double v) {
	Value r(LogicalType(LogicalTypeId::DOUBLE));
	r.is_null = false;
	r.double_value = v;
	return r;
}
Value Value::BLOB(const_data_ptr_t data, idx_t len) {
	Value r(LogicalType(LogicalTypeId::BLOB));
	r.is_null = false;
	r.str_value = string(reinterpret_cast<const char *>(data), len);
	return r;
}
Value Value::BLOB(const string &data) {
	return BLOB(reinterpret_cast<const_data_ptr_t>(data.data()), data.size());
}
Value Value::GEOMETRY(const_data_ptr_t data, idx_t len) {
	Value r = BLOB(data, len);
	r.type_ = LogicalType::GEOMETRY();
	return r;
}
Value Value::STRUCT(child_list_t<Value> children_p) {
	child_list_t<LogicalType> types;
	Value r;
	for (auto &c : children_p) {
		types.emplace_back(c.first, c.second.type());
		r.child_names.push_back(c.first);
		r.children.push_back(std::move(c.second));
	}
	r.type_ = LogicalType::STRUCT(std::move(types));
	r.is_null = false;
	return r;
}
Value Value::LIST(const LogicalType &child_type, vector<Value> values) {
	Value r(LogicalType::LIST(child_type));
	r.is_null = false;
	r.children = std::move(values);
	return r;
}
Value Value::LIST(vector<Value> values) {
	if (values.empty()) {
		throw InternalException("Value::LIST without a child type needs at least one value");
	}
	auto type = values[0].type();
	return LIST(type, std::move(values));
}
Value Value::MAP(const LogicalType &key, const LogicalType &value, vector<Value> keys, vector<Value> values) {
	Value r(LogicalType::MAP(key, value));
	r.is_null = false;
	for (idx_t i = 0; i < keys.size(); i++) {
		r.children.push_back(STRUCT({{"key", std::move(keys[i])}, {"value", std::move(values[i])}}));
	}
	return r;
}

string Value::ToString() const {
	if (is_null) {
		return "NULL";
	}
	switch (type_.id()) {
	case LogicalTypeId::BOOLEAN:
		return bool_value ? "true" : "false";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
		return std::to_string(int_value);
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::UBIGINT:
		return std::to_string(uint_value);
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE: {
		std::ostringstream ss;
		ss.precision(17);
		ss << double_value;
		return ss.str();
	}
	case LogicalTypeId::STRUCT: {
		string r = "{";
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				r += ", ";
			}
			r += "'" + (i < child_names.size() ? child_names[i] : "") + "': " + children[i].ToString();
		}
		return r + "}";
	}
	case LogicalTypeId::LIST: {
		string r = "[";
		for (idx_t i = 0; i < children.size(); i++) {
			if (i > 0) {
				r += ", ";
			}
			r += children[i].ToString();
		}
		return r + "]";
	}
	default:
		return str_value;
	}
}

#define SPATIAL_NUMERIC_GET(CTYPE)                                                                                     \
	template <>                                                                                                        \
	CTYPE Value::GetValue() const {                                                                                    \
		if (is_null) {                                                                                                 \
			throw InternalException("Cannot read a NULL value");                                                       \
		}                                                                                                              \
		switch (type_.id()) {                                                                                          \
		case LogicalTypeId::BOOLEAN:                                                                                   \
			return static_cast<CTYPE>(bool_value);                                                                     \
		case LogicalTypeId::FLOAT:                                                                                     \
		case LogicalTypeId::DOUBLE:                                                                                    \
		case LogicalTypeId::DECIMAL:                                                                                   \
			return static_cast<CTYPE>(double_value);                                                                   \
		case LogicalTypeId::UTINYINT:                                                                                  \
		case LogicalTypeId::USMALLINT:                                                                                 \
		case LogicalTypeId::UINTEGER:                                                                                  \
		case LogicalTypeId::UBIGINT:                                                                                   \
			return static_cast<CTYPE>(uint_value);                                                                     \
		case LogicalTypeId::VARCHAR:                                                                                   \
			return static_cast<CTYPE>(std::stod(str_value));                                                           \
		default:                                                                                                       \
			return static_cast<CTYPE>(int_value);                                                                      \
		}                                                                                                              \
	}
SPATIAL_NUMERIC_GET(int8_t)
SPATIAL_NUMERIC_GET(int16_t)
SPATIAL_NUMERIC_GET(int32_t)
SPATIAL_NUMERIC_GET(int64_t)
SPATIAL_NUMERIC_GET(uint8_t)
SPATIAL_NUMERIC_GET(uint16_t)
SPATIAL_NUMERIC_GET(uint32_t)
SPATIAL_NUMERIC_GET(uint64_t)
SPATIAL_NUMERIC_GET(float)
SPATIAL_NUMERIC_GET(double)
#undef SPATIAL_NUMERIC_GET

template <>
bool Value::GetValue() const {
	if (is_null) {
		throw InternalException("Cannot read a NULL value");
	}
	switch (type_.id()) {
	case LogicalTypeId::BOOLEAN:
		return bool_value;
	case LogicalTypeId::VARCHAR: {
		auto l = StringUtil::Lower(str_value);
		return l == "true" || l == "t" || l == "1";
	}
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return double_value != 0;
	default:
		return int_value != 0 || uint_value != 0;
	}
}
template <>
string Value::GetValue() const {
	return ToString();
}

Value Value::DefaultCastAs(const LogicalType &target) const {
	if (is_null) {
		return Value(target);
	}
	if (target.id() == type_.id()) {
		auto copy = *this;
		copy.type_ = target;
		return copy;
	}
	switch (target.id()) {
	case LogicalTypeId::BOOLEAN:
		return BOOLEAN(GetValue<bool>());
	case LogicalTypeId::INTEGER:
		return INTEGER(GetValue<int32_t>());
	case LogicalTypeId::BIGINT:
		return BIGINT(GetValue<int64_t>());
	case LogicalTypeId::UINTEGER:
		return UINTEGER(GetValue<uint32_t>());
	case LogicalTypeId::UBIGINT:
		return UBIGINT(GetValue<uint64_t>());
	case LogicalTypeId::FLOAT:
		return FLOAT(GetValue<float>());
	case LogicalTypeId::DOUBLE:
		return DOUBLE(GetValue<double>());
	case LogicalTypeId::VARCHAR:
		return Value(ToString());
	default:
		throw ConversionException("Cannot cast %s to %s", type_.ToString(), target.ToString());
	}
}

Value Value::CastAs(cxx::Factory &factory, const LogicalType &target) const {
	auto value = ToCxx(factory);
	return FromCxx(value.Cast(factory, target.ToCxx(factory)));
}

bool Value::operator==(const Value &o) const {
	if (is_null != o.is_null || type_ != o.type_) {
		return false;
	}
	if (is_null) {
		return true;
	}
	return bool_value == o.bool_value && int_value == o.int_value && uint_value == o.uint_value &&
	       (double_value == o.double_value || (std::isnan(double_value) && std::isnan(o.double_value))) &&
	       str_value == o.str_value && children == o.children && child_names == o.child_names;
}

cxx::Value Value::ToCxx(cxx::Factory &factory) const {
	auto type = type_.ToCxx(factory);
	if (is_null) {
		return cxx::Value::CreateNull(factory, type);
	}
	auto cast_to_type = [&](cxx::Value v) {
		if (type_.HasAlias() || type_.id() == LogicalTypeId::GEOMETRY) {
			return v.Cast(factory, type);
		}
		return v;
	};
	switch (type_.id()) {
	case LogicalTypeId::BOOLEAN:
		return cxx::Value::Create(factory, bool_value);
	case LogicalTypeId::TINYINT:
		return cxx::Value::Create(factory, static_cast<int8_t>(int_value));
	case LogicalTypeId::SMALLINT:
		return cxx::Value::Create(factory, static_cast<int16_t>(int_value));
	case LogicalTypeId::INTEGER:
		return cxx::Value::Create(factory, static_cast<int32_t>(int_value));
	case LogicalTypeId::BIGINT:
		return cxx::Value::Create(factory, static_cast<int64_t>(int_value));
	case LogicalTypeId::UTINYINT:
		return cxx::Value::Create(factory, static_cast<uint8_t>(uint_value));
	case LogicalTypeId::USMALLINT:
		return cxx::Value::Create(factory, static_cast<uint16_t>(uint_value));
	case LogicalTypeId::UINTEGER:
		return cxx::Value::Create(factory, static_cast<uint32_t>(uint_value));
	case LogicalTypeId::UBIGINT:
		return cxx::Value::Create(factory, static_cast<uint64_t>(uint_value));
	case LogicalTypeId::FLOAT:
		return cxx::Value::Create(factory, static_cast<float>(double_value));
	case LogicalTypeId::DOUBLE:
		return cxx::Value::Create(factory, double_value);
	case LogicalTypeId::VARCHAR:
		return cast_to_type(cxx::Value::Create(factory, cxx::varchar_t(str_value)));
	case LogicalTypeId::BLOB:
	case LogicalTypeId::GEOMETRY:
		return cast_to_type(cxx::Value::Create(factory, cxx::blob_t(str_value)));
	case LogicalTypeId::STRUCT: {
		std::vector<std::pair<std::string, cxx::Value>> fields;
		for (idx_t i = 0; i < children.size(); i++) {
			fields.emplace_back(type_.children[i].first, children[i].ToCxx(factory));
		}
		return cast_to_type(cxx::Value::CreateStruct(factory, fields));
	}
	case LogicalTypeId::LIST: {
		if (children.empty()) {
			return cast_to_type(cxx::Value::CreateList(factory, type_.children[0].second.ToCxx(factory)));
		}
		std::vector<cxx::Value> values;
		for (auto &c : children) {
			values.push_back(c.ToCxx(factory));
		}
		return cxx::Value::CreateList(factory, values).Cast(factory, type);
	}
	default:
		return cxx::Value::Create(factory, cxx::varchar_t(str_value)).Cast(factory, type);
	}
}

Value Value::FromCxx(const cxx::Value &value) {
	Value r(LogicalType::FromCxx(value.GetLogicalType()));
	if (value.IsNull()) {
		return r;
	}
	r.is_null = false;
	switch (r.type_.id()) {
	case LogicalTypeId::BOOLEAN:
		r.bool_value = value.Get<bool>();
		r.int_value = r.bool_value;
		break;
	case LogicalTypeId::TINYINT:
		r.int_value = value.Get<int8_t>();
		break;
	case LogicalTypeId::SMALLINT:
		r.int_value = value.Get<int16_t>();
		break;
	case LogicalTypeId::INTEGER:
		r.int_value = value.Get<int32_t>();
		break;
	case LogicalTypeId::BIGINT:
		r.int_value = value.Get<int64_t>();
		break;
	case LogicalTypeId::UTINYINT:
		r.uint_value = value.Get<uint8_t>();
		break;
	case LogicalTypeId::USMALLINT:
		r.uint_value = value.Get<uint16_t>();
		break;
	case LogicalTypeId::UINTEGER:
		r.uint_value = value.Get<uint32_t>();
		break;
	case LogicalTypeId::UBIGINT:
		r.uint_value = value.Get<uint64_t>();
		break;
	case LogicalTypeId::FLOAT:
		r.double_value = value.Get<float>();
		break;
	case LogicalTypeId::DOUBLE:
		r.double_value = value.Get<double>();
		break;
	case LogicalTypeId::DECIMAL: {
		auto dec = value.GetDecimal();
		double v = static_cast<double>(dec.value.upper) * 18446744073709551616.0 + static_cast<double>(dec.value.lower);
		for (uint32_t i = 0; i < dec.scale; i++) {
			v /= 10;
		}
		r.double_value = v;
		break;
	}
	case LogicalTypeId::VARCHAR:
		r.str_value = static_cast<string>(value.Get<cxx::varchar_t>());
		break;
	case LogicalTypeId::BLOB:
	case LogicalTypeId::GEOMETRY:
		r.str_value = static_cast<string>(value.Get<cxx::blob_t>());
		break;
	case LogicalTypeId::STRUCT:
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			r.child_names.push_back(r.type_.children[i].first);
			r.children.push_back(FromCxx(value.GetChild(i)));
		}
		break;
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::MAP:
		for (idx_t i = 0; i < value.GetChildCount(); i++) {
			r.children.push_back(FromCxx(value.GetChild(i)));
		}
		break;
	default:
		r.str_value = value.ToText();
		break;
	}
	if (r.type_.IsIntegral()) {
		if (r.type_.id() == LogicalTypeId::UTINYINT || r.type_.id() == LogicalTypeId::USMALLINT ||
		    r.type_.id() == LogicalTypeId::UINTEGER || r.type_.id() == LogicalTypeId::UBIGINT) {
			r.int_value = static_cast<int64_t>(r.uint_value);
		} else {
			r.uint_value = static_cast<uint64_t>(r.int_value);
		}
		r.double_value = static_cast<double>(r.int_value);
	}
	return r;
}

//----------------------------------------------------------------------------------------------------------------------
// ArenaAllocator
//----------------------------------------------------------------------------------------------------------------------
ArenaAllocator::ArenaAllocator(idx_t initial_capacity_p) : initial_capacity(initial_capacity_p) {
}
ArenaAllocator::ArenaAllocator(ArenaAllocator &&other) noexcept
    : initial_capacity(other.initial_capacity), head(other.head), allocated(other.allocated) {
	other.head = nullptr;
	other.allocated = 0;
}
ArenaAllocator::~ArenaAllocator() {
	Destroy();
}
void ArenaAllocator::AllocateNewBlock(idx_t min_size) {
	idx_t capacity = head ? head->capacity * 2 : initial_capacity;
	capacity = MaxValue<idx_t>(capacity, NextPowerOfTwo(min_size));
	auto header = AlignValue(sizeof(Chunk), 16);
	auto mem = static_cast<data_ptr_t>(malloc(header + capacity));
	if (!mem) {
		throw OutOfMemoryException("spatial: failed to allocate %llu bytes", capacity);
	}
	auto chunk = reinterpret_cast<Chunk *>(mem);
	chunk->prev = head;
	chunk->capacity = capacity;
	chunk->current = 0;
	head = chunk;
	allocated += capacity;
}
data_ptr_t ArenaAllocator::Allocate(idx_t size) {
	if (size == 0) {
		size = 1;
	}
	size = AlignValue(size);
	if (!head || head->current + size > head->capacity) {
		AllocateNewBlock(size);
	}
	auto result = head->Data() + head->current;
	head->current += size;
	return result;
}
data_ptr_t ArenaAllocator::Reallocate(data_ptr_t pointer, idx_t old_size, idx_t size) {
	if (size == old_size) {
		return pointer;
	}
	auto aligned_old = AlignValue(old_size);
	// Grow or shrink in place when this was the last allocation
	if (head && pointer && pointer + aligned_old == head->Data() + head->current) {
		auto aligned_new = AlignValue(size);
		if (head->current - aligned_old + aligned_new <= head->capacity) {
			head->current = head->current - aligned_old + aligned_new;
			return pointer;
		}
	}
	if (size <= old_size) {
		return pointer;
	}
	auto result = Allocate(size);
	if (pointer && old_size) {
		std::memcpy(result, pointer, old_size);
	}
	return result;
}
void ArenaAllocator::Reset() {
	if (!head) {
		return;
	}
	// Keep the largest (most recent) block, free the others
	auto keep = head;
	auto chunk = head->prev;
	while (chunk) {
		auto prev = chunk->prev;
		free(chunk);
		chunk = prev;
	}
	keep->prev = nullptr;
	keep->current = 0;
	allocated = keep->capacity;
}
void ArenaAllocator::Destroy() {
	auto chunk = head;
	while (chunk) {
		auto prev = chunk->prev;
		free(chunk);
		chunk = prev;
	}
	head = nullptr;
	allocated = 0;
}
idx_t ArenaAllocator::SizeInBytes() const {
	idx_t total = 0;
	for (auto chunk = head; chunk; chunk = chunk->prev) {
		total += chunk->current;
	}
	return total;
}

//----------------------------------------------------------------------------------------------------------------------
// ClientContext
//----------------------------------------------------------------------------------------------------------------------
optional<Value> ClientContext::TryGetCurrentSetting(const string &name) const {
	if (!ctx) {
		return std::nullopt;
	}
	auto option = ctx->GetConfig().TryGetOption(name);
	if (!option) {
		return std::nullopt;
	}
	return Value::FromCxx(option->value);
}

//----------------------------------------------------------------------------------------------------------------------
// ValidityMask
//----------------------------------------------------------------------------------------------------------------------
bool ValidityMask::AllValid() const {
	return CheckAllValid(count);
}
bool ValidityMask::CheckAllValid(idx_t n) const {
	if (!words) {
		return true;
	}
	for (idx_t i = 0; i < n; i++) {
		if (!RowIsValid(i)) {
			return false;
		}
	}
	return true;
}
void ValidityMask::SetInvalid(idx_t row) {
	if (!words) {
		if (!owner) {
			throw InternalException("spatial: write to a read-only validity mask");
		}
		*this = owner->GetValidityMutable();
	}
	words[row >> 6] &= ~(uint64_t(1) << (row & 63));
}
void ValidityMask::SetValid(idx_t row) {
	if (!words) {
		// a missing mask means all valid
		return;
	}
	words[row >> 6] |= uint64_t(1) << (row & 63);
}

//----------------------------------------------------------------------------------------------------------------------
// Vector
//----------------------------------------------------------------------------------------------------------------------
namespace {
VectorType ConvertVectorType(cxx::VectorType type) {
	switch (type) {
	case cxx::VectorType::FLAT:
		return VectorType::FLAT_VECTOR;
	case cxx::VectorType::CONSTANT:
		return VectorType::CONSTANT_VECTOR;
	case cxx::VectorType::DICTIONARY:
		return VectorType::DICTIONARY_VECTOR;
	default:
		return VectorType::SHREDDED_VECTOR;
	}
}
bool IsNestedId(LogicalTypeId id) {
	return id == LogicalTypeId::STRUCT || id == LogicalTypeId::LIST || id == LogicalTypeId::MAP ||
	       id == LogicalTypeId::ARRAY || id == LogicalTypeId::UNION;
}
} // namespace

Vector::Vector(cxx::Vector handle_p, idx_t count_p, bool is_result_p)
    : handle(std::move(handle_p)), count(count_p), is_result(is_result_p) {
	if (!is_result) {
		// Nested inputs are read through their children, which only line up with a FLAT or CONSTANT parent
		auto vtype = handle->GetVectorType();
		if (vtype != cxx::VectorType::FLAT && vtype != cxx::VectorType::CONSTANT) {
			if (IsNestedId(GetType().id()) || vtype == cxx::VectorType::OTHER) {
				handle->Flatten();
			}
		}
	}
	write_validity.owner = this;
	write_validity.count = count;
}

Vector::Vector(data_ptr_t *pointers, idx_t count_p) : count(count_p), is_result(false), raw_pointers(pointers) {
	type_cache = make_uniq<LogicalType>(LogicalType::POINTER);
}

Vector::Vector(const LogicalType &type, idx_t capacity) : count(capacity), is_result(true) {
	type_cache = make_uniq<LogicalType>(type);
	idx_t width = 8;
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::UTINYINT:
		width = 1;
		break;
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::USMALLINT:
		width = 2;
		break;
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::UINTEGER:
	case LogicalTypeId::FLOAT:
		width = 4;
		break;
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::GEOMETRY:
	case LogicalTypeId::HUGEINT:
	case LogicalTypeId::UHUGEINT:
	case LogicalTypeId::LIST:
		width = 16;
		break;
	default:
		break;
	}
	owned_data = unique_ptr<data_t[]>(new data_t[MaxValue<idx_t>(capacity, 1) * width]());
	write_validity.owner = this;
	write_validity.count = count;
}

Vector::Vector(const Value &value, idx_t count_p) : Vector(value.type(), 1) {
	count = count_p;
	owned_constant = true;
	auto data = owned_data.get();
	if (value.IsNull()) {
		GetValidityMutable().SetInvalid(0);
		return;
	}
	switch (value.type().id()) {
	case LogicalTypeId::BOOLEAN:
		data[0] = value.GetValue<bool>();
		break;
	case LogicalTypeId::INTEGER:
		Store<int32_t>(value.GetValue<int32_t>(), data);
		break;
	case LogicalTypeId::BIGINT:
		Store<int64_t>(value.GetValue<int64_t>(), data);
		break;
	case LogicalTypeId::UBIGINT:
		Store<uint64_t>(value.GetValue<uint64_t>(), data);
		break;
	case LogicalTypeId::FLOAT:
		Store<float>(value.GetValue<float>(), data);
		break;
	case LogicalTypeId::DOUBLE:
		Store<double>(value.GetValue<double>(), data);
		break;
	default:
		throw InternalException("spatial: unsupported constant argument type %s", value.type().ToString());
	}
}

Vector::Vector(Vector &&other) noexcept {
	*this = std::move(other);
}

Vector &Vector::operator=(Vector &&other) noexcept {
	handle = std::move(other.handle);
	count = other.count;
	is_result = other.is_result;
	constant_result = other.constant_result;
	raw_pointers = other.raw_pointers;
	owned_data = std::move(other.owned_data);
	owned_validity = std::move(other.owned_validity);
	owned_constant = other.owned_constant;
	type_cache = std::move(other.type_cache);
	view = other.view;
	read_validity = other.read_validity;
	children = std::move(other.children);
	write_validity = other.write_validity;
	write_validity.owner = this;
	validity_initialized = other.validity_initialized;
	heap = std::move(other.heap);
	list_size = other.list_size;
	list_capacity = other.list_capacity;
	list_written = other.list_written;
	return *this;
}

Vector::~Vector() = default;

const LogicalType &Vector::GetType() const {
	if (!type_cache) {
		type_cache = make_uniq<LogicalType>(LogicalType::FromCxx(handle->GetLogicalType()));
	}
	return *type_cache;
}

VectorType Vector::GetVectorType() const {
	if (!handle) {
		return owned_constant ? VectorType::CONSTANT_VECTOR : VectorType::FLAT_VECTOR;
	}
	if (is_result) {
		return constant_result ? VectorType::CONSTANT_VECTOR : VectorType::FLAT_VECTOR;
	}
	return ConvertVectorType(handle->GetVectorType());
}

void Vector::SetVectorType(VectorType type) {
	if (!is_result) {
		throw InternalException("spatial: SetVectorType on an input vector");
	}
	constant_result = type == VectorType::CONSTANT_VECTOR;
}

void Vector::MakeView() const {
	if (view) {
		return;
	}
	if (handle->GetVectorType() == cxx::VectorType::OTHER) {
		handle->Flatten();
	}
	view = handle->GetView();
	read_validity = ValidityMask(const_cast<uint64_t *>(view->validity), count); // NOLINT
}

void Vector::ToUnifiedFormat(UnifiedVectorFormat &format) const {
	format.owned_sel = SelectionVector();
	format.sel = &format.owned_sel;
	if (raw_pointers) {
		format.data = reinterpret_cast<const_data_ptr_t>(raw_pointers);
		format.validity = ValidityMask();
		return;
	}
	if (owned_data) {
		format.data = owned_data.get();
		format.validity = ValidityMask(owned_validity.get(), count);
		if (owned_constant) {
			static const sel_t ZERO_SEL[STANDARD_VECTOR_SIZE] = {0};
			format.owned_sel = SelectionVector(ZERO_SEL);
		}
		return;
	}
	if (is_result) {
		format.data = static_cast<const_data_ptr_t>(const_cast<Vector *>(this)->GetDataMutableRaw()); // NOLINT
		format.validity = validity_initialized ? write_validity : ValidityMask();
		if (constant_result) {
			static const sel_t ZERO_SEL[STANDARD_VECTOR_SIZE] = {0};
			format.owned_sel = SelectionVector(ZERO_SEL);
		}
		return;
	}
	MakeView();
	format.data = static_cast<const_data_ptr_t>(view->data);
	format.owned_sel = SelectionVector(view->sel);
	format.validity = read_validity;
}

void Vector::Flatten() const {
	if (!handle || is_result) {
		return;
	}
	handle->Flatten();
	view.reset();
	children.reset();
}

void Vector::Reference(const Vector &other) {
	if (!handle || !other.handle) {
		throw InternalException("spatial: Reference needs engine vectors");
	}
	handle->Reference(*other.handle);
	count = other.count;
	Invalidate();
	children.reset();
	// The data now is the other vector's, in its layout: read it as an input
	is_result = false;
	view.reset();
}

void Vector::Reference(const Value &value, idx_t count_p) {
	handle->MakeConstant(value.ToCxx(CurrentFactory()), count_p);
	count = count_p;
	constant_result = false;
	Invalidate();
	children.reset();
}

Value Vector::GetValue(idx_t row) const {
	if (is_result) {
		auto &self = const_cast<Vector &>(*this); // NOLINT
		self.handle->SetSize(MaxValue<idx_t>(count, row + 1));
	}
	return Value::FromCxx(handle->GetValue(row));
}

void Vector::SetValue(idx_t row, const Value &value) {
	if (is_result) {
		handle->SetSize(count);
		Invalidate();
	}
	handle->SetValue(row, value.ToCxx(CurrentFactory()));
}

void *Vector::GetDataMutableRaw() {
	if (raw_pointers) {
		return raw_pointers;
	}
	if (owned_data) {
		return owned_data.get();
	}
	if (!is_result) {
		MakeView();
		return const_cast<void *>(view->data); // NOLINT
	}
	return handle->GetDataMutable();
}

const void *Vector::GetDataRaw() const {
	return const_cast<Vector *>(this)->GetDataMutableRaw(); // NOLINT
}

ValidityMask &Vector::GetValidityMutable() {
	if (owned_data) {
		if (!owned_validity) {
			auto words = (count + 63) / 64 + 1;
			owned_validity = unique_ptr<uint64_t[]>(new uint64_t[words]);
			for (idx_t i = 0; i < words; i++) {
				owned_validity[i] = ~uint64_t(0);
			}
		}
		write_validity.words = owned_validity.get();
		validity_initialized = true;
		return write_validity;
	}
	if (!is_result) {
		MakeView();
		read_validity.owner = nullptr;
		return read_validity;
	}
	if (!write_validity.words) {
		auto mask = handle->GetValidityMutable();
		if (!validity_initialized) {
			mask.SetAllValid(count);
			validity_initialized = true;
		}
		write_validity.words = mask.words;
	}
	write_validity.count = count;
	return write_validity;
}

const ValidityMask &Vector::GetValidityRead() const {
	if (is_result || owned_data) {
		return const_cast<Vector *>(this)->GetValidityMutable(); // NOLINT
	}
	MakeView();
	return read_validity;
}

void Vector::SetNull(idx_t row, bool is_null) {
	if (!is_result) {
		throw InternalException("spatial: SetNull on an input vector");
	}
	if (is_null) {
		GetValidityMutable().SetInvalid(row);
		if (GetType().id() == LogicalTypeId::STRUCT) {
			for (auto &child : GetChildren()) {
				child.SetNull(row, true);
			}
		}
	} else if (validity_initialized) {
		GetValidityMutable().SetValid(row);
	}
}

bool Vector::IsNull(idx_t row) const {
	if (raw_pointers) {
		return false;
	}
	if (is_result || owned_data) {
		if (!validity_initialized) {
			return false;
		}
		return !const_cast<Vector *>(this)->GetValidityMutable().RowIsValid(row); // NOLINT
	}
	MakeView();
	return !view->IsValid(row);
}

vector<Vector> &Vector::GetChildren() const {
	if (!children) {
		children = make_uniq<vector<Vector>>();
		if (!handle) {
			return *children;
		}
		const auto n = handle->GetChildCount();
		const auto id = GetType().id();
		for (idx_t i = 0; i < n; i++) {
			idx_t child_count = count;
			auto child = handle->GetChild(i);
			if (id == LogicalTypeId::LIST || id == LogicalTypeId::MAP) {
				child_count = is_result ? list_capacity : child.GetSize();
			} else if (id == LogicalTypeId::ARRAY) {
				child_count = count * GetType().array_size;
			}
			children->emplace_back(std::move(child), child_count, is_result);
		}
	}
	return *children;
}

Vector &Vector::GetListChild() const {
	auto &c = GetChildren();
	if (c.empty()) {
		throw InternalException("spatial: vector has no list child");
	}
	return c[0];
}

idx_t Vector::GetListSize() const {
	if (is_result) {
		return list_size;
	}
	return GetListChild().size();
}

void Vector::ReserveList(idx_t capacity) {
	if (!is_result) {
		throw InternalException("spatial: Reserve on an input list");
	}
	if (capacity <= list_capacity) {
		return;
	}
	auto new_capacity = MaxValue<idx_t>(capacity, list_capacity * 2);
	auto &child = GetListChild();
	child.GetHandle().SetSize(new_capacity);
	list_capacity = new_capacity;
	child.count = new_capacity;
	child.Invalidate();
}

void Vector::SetListSize(idx_t size) {
	if (size > list_capacity) {
		ReserveList(size);
	}
	list_size = size;
	list_written = true;
}

cxx::Arena &Vector::GetHeap() {
	if (!heap) {
		heap = handle->GetHeap();
	}
	return *heap;
}

void Vector::SetSize(idx_t size) {
	if (handle) {
		handle->SetSize(size);
	}
	count = size;
	write_validity.count = size;
	Invalidate();
}

void Vector::Invalidate() {
	view.reset();
	heap.reset();
	write_validity.words = nullptr;
	if (children) {
		for (auto &child : *children) {
			child.Invalidate();
			if (GetType().id() == LogicalTypeId::STRUCT) {
				child.count = count;
				child.write_validity.count = count;
			}
		}
	}
}

void Vector::FinalizeResult() {
	if (!is_result || !handle) {
		return;
	}
	const auto id = GetType().id();
	if ((id == LogicalTypeId::LIST || id == LogicalTypeId::MAP) && (list_written || children)) {
		auto &child = GetListChild();
		child.GetHandle().SetSize(list_size);
		child.count = list_size;
		child.FinalizeResult();
	} else if (children) {
		for (auto &child : *children) {
			child.FinalizeResult();
		}
	}
	if (constant_result && count > 1) {
		handle->SetSize(count);
		auto value = handle->GetValue(0);
		handle->MakeConstant(value, count);
		Invalidate();
	}
}

string_t StringVector::AddString(Vector &vector, const char *data, idx_t len) {
	if (len <= string_t::INLINE_LENGTH) {
		return string_t(data, static_cast<uint32_t>(len));
	}
	auto ptr = vector.GetHeap().Allocate(len);
	std::memcpy(ptr, data, len);
	return string_t(reinterpret_cast<const char *>(ptr), static_cast<uint32_t>(len));
}

string_t StringVector::EmptyString(Vector &vector, idx_t len) {
	if (len <= string_t::INLINE_LENGTH) {
		return string_t(static_cast<uint32_t>(len));
	}
	auto ptr = vector.GetHeap().Allocate(len);
	string_t result;
	result.value.pointer.length = static_cast<uint32_t>(len);
	result.value.pointer.ptr = reinterpret_cast<char *>(ptr);
	return result;
}

//----------------------------------------------------------------------------------------------------------------------
// DataChunk
//----------------------------------------------------------------------------------------------------------------------
void DataChunk::InitializeArguments(vector<cxx::Vector> args, idx_t count_p) {
	count = count_p;
	capacity = count_p;
	data.clear();
	data.reserve(args.size());
	for (auto &arg : args) {
		data.emplace_back(std::move(arg), count_p, false);
	}
}

void DataChunk::InitializeOutput(const cxx::DataChunk &chunk) {
	capacity = chunk.GetCapacity();
	count = 0;
	data.clear();
	data.reserve(chunk.GetVectorCount());
	for (idx_t i = 0; i < chunk.GetVectorCount(); i++) {
		data.emplace_back(chunk.GetVector(i), capacity, true);
	}
}

static void SetSizeRecursive(Vector &vec, idx_t size) {
	vec.GetHandle().SetSize(size);
	if (vec.GetType().id() == LogicalTypeId::STRUCT) {
		for (auto &child : vec.GetChildren()) {
			SetSizeRecursive(child, size);
		}
	}
}

void DataChunk::FinalizeOutput() {
	for (auto &vec : data) {
		vec.FinalizeResult();
		SetSizeRecursive(vec, count);
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Geometry
//----------------------------------------------------------------------------------------------------------------------
namespace {
class WKBExtentReader {
public:
	WKBExtentReader(const char *data_p, idx_t size_p, GeometryExtent &extent_p)
	    : data(data_p), size(size_p), extent(extent_p) {
	}
	void ReadGeometry(uint32_t depth = 0) {
		if (depth > 256) {
			throw InvalidInputException("WKB nesting too deep");
		}
		const auto le = ReadByte() == 1;
		auto type = ReadU32(le);
		bool has_z = false;
		bool has_m = false;
		// EWKB flags
		if (type & 0x80000000) {
			has_z = true;
		}
		if (type & 0x40000000) {
			has_m = true;
		}
		if (type & 0x20000000) {
			ReadU32(le); // SRID
		}
		type &= 0x0FFFFFFF;
		// ISO WKB dimensions
		const auto iso = type / 1000;
		type = type % 1000;
		if (iso == 1 || iso == 3) {
			has_z = true;
		}
		if (iso == 2 || iso == 3) {
			has_m = true;
		}
		const idx_t width = 2 + (has_z ? 1 : 0) + (has_m ? 1 : 0);
		switch (type) {
		case 1:
			ReadVertices(1, width, has_z, has_m, le);
			break;
		case 2:
			ReadVertices(ReadU32(le), width, has_z, has_m, le);
			break;
		case 3: {
			const auto rings = ReadU32(le);
			for (uint32_t i = 0; i < rings; i++) {
				ReadVertices(ReadU32(le), width, has_z, has_m, le);
			}
			break;
		}
		case 4:
		case 5:
		case 6:
		case 7: {
			const auto parts = ReadU32(le);
			for (uint32_t i = 0; i < parts; i++) {
				ReadGeometry(depth + 1);
			}
			break;
		}
		default:
			throw InvalidInputException("Unsupported WKB geometry type %d", static_cast<int>(type));
		}
	}
	idx_t vertex_count = 0;

private:
	void Need(idx_t n) {
		if (pos + n > size) {
			throw InvalidInputException("WKB is truncated");
		}
	}
	uint8_t ReadByte() {
		Need(1);
		return static_cast<uint8_t>(data[pos++]);
	}
	uint32_t ReadU32(bool le) {
		Need(4);
		uint32_t v;
		std::memcpy(&v, data + pos, 4);
		pos += 4;
		if (!le) {
			v = __builtin_bswap32(v);
		}
		return v;
	}
	double ReadDouble(bool le) {
		Need(8);
		uint64_t v;
		std::memcpy(&v, data + pos, 8);
		pos += 8;
		if (!le) {
			v = __builtin_bswap64(v);
		}
		double d;
		std::memcpy(&d, &v, 8);
		return d;
	}
	void ReadVertices(uint32_t count, idx_t width, bool has_z, bool has_m, bool le) {
		Need(static_cast<idx_t>(count) * width * 8);
		for (uint32_t i = 0; i < count; i++) {
			const auto x = ReadDouble(le);
			const auto y = ReadDouble(le);
			const auto z = has_z ? ReadDouble(le) : 0.0;
			const auto m = has_m ? ReadDouble(le) : 0.0;
			if (std::isnan(x) || std::isnan(y)) {
				continue;
			}
			vertex_count++;
			extent.x_min = MinValue(extent.x_min, x);
			extent.y_min = MinValue(extent.y_min, y);
			extent.x_max = MaxValue(extent.x_max, x);
			extent.y_max = MaxValue(extent.y_max, y);
			if (has_z && !std::isnan(z)) {
				extent.z_min = MinValue(extent.z_min, z);
				extent.z_max = MaxValue(extent.z_max, z);
			}
			if (has_m && !std::isnan(m)) {
				extent.m_min = MinValue(extent.m_min, m);
				extent.m_max = MaxValue(extent.m_max, m);
			}
		}
	}

	const char *data;
	idx_t size;
	idx_t pos = 0;
	GeometryExtent &extent;
};
} // namespace

namespace {
class WKBNormalizer {
public:
	WKBNormalizer(const char *data_p, idx_t size_p) : data(data_p), size(size_p) {
	}
	string Run() {
		ReadGeometry(0);
		if (pos != size) {
			throw InvalidInputException("WKB has trailing bytes");
		}
		return std::move(out);
	}

private:
	void ReadGeometry(uint32_t depth) {
		if (depth > 256) {
			throw InvalidInputException("WKB nesting too deep");
		}
		Need(1);
		const auto order = static_cast<uint8_t>(data[pos++]);
		if (order > 1) {
			throw InvalidInputException("Invalid WKB byte order %d", static_cast<int>(order));
		}
		const auto le = order == 1;
		auto type = ReadU32(le);
		bool has_z = (type & 0x80000000) != 0;
		bool has_m = (type & 0x40000000) != 0;
		if (type & 0x20000000) {
			ReadU32(le);
		}
		type &= 0x0FFFFFFF;
		const auto iso = type / 1000;
		type = type % 1000;
		if (iso > 3 || type < 1 || type > 7) {
			throw InvalidInputException("Invalid WKB geometry type %d", static_cast<int>(type));
		}
		has_z = has_z || iso == 1 || iso == 3;
		has_m = has_m || iso == 2 || iso == 3;
		const uint32_t dims = (has_z ? 1000 : 0) + (has_m ? 2000 : 0);
		out.push_back(1);
		WriteU32(type + dims);
		const idx_t width = 2 + (has_z ? 1 : 0) + (has_m ? 1 : 0);
		switch (type) {
		case 1:
			CopyDoubles(width, le);
			break;
		case 2: {
			const auto n = ReadU32(le);
			WriteU32(n);
			CopyDoubles(static_cast<idx_t>(n) * width, le);
			break;
		}
		case 3: {
			const auto rings = ReadU32(le);
			WriteU32(rings);
			for (uint32_t i = 0; i < rings; i++) {
				const auto n = ReadU32(le);
				WriteU32(n);
				CopyDoubles(static_cast<idx_t>(n) * width, le);
			}
			break;
		}
		default: {
			const auto parts = ReadU32(le);
			WriteU32(parts);
			for (uint32_t i = 0; i < parts; i++) {
				ReadGeometry(depth + 1);
			}
			break;
		}
		}
	}
	void Need(idx_t n) {
		if (pos + n > size || pos + n < pos) {
			throw InvalidInputException("WKB is truncated");
		}
	}
	uint32_t ReadU32(bool le) {
		Need(4);
		uint32_t v;
		std::memcpy(&v, data + pos, 4);
		pos += 4;
		return le ? v : __builtin_bswap32(v);
	}
	void WriteU32(uint32_t v) {
		char buf[4];
		std::memcpy(buf, &v, 4);
		out.append(buf, 4);
	}
	void CopyDoubles(idx_t n, bool le) {
		Need(n * 8);
		if (le) {
			out.append(data + pos, n * 8);
			pos += n * 8;
			return;
		}
		for (idx_t i = 0; i < n; i++) {
			uint64_t v;
			std::memcpy(&v, data + pos, 8);
			pos += 8;
			v = __builtin_bswap64(v);
			char buf[8];
			std::memcpy(buf, &v, 8);
			out.append(buf, 8);
		}
	}

	const char *data;
	idx_t size;
	idx_t pos = 0;
	string out;
};
} // namespace

string Geometry::NormalizeWKB(const char *data, idx_t size) {
	return WKBNormalizer(data, size).Run();
}

bool Geometry::FromBinary(Vector &source, Vector &result, idx_t count, bool strict) {
	bool all_ok = true;
	UnaryExecutor::ExecuteWithNulls<string_t, string_t>(
	    source, result, count, [&](const string_t &input, ValidityMask &mask, idx_t idx) {
		    try {
			    auto wkb = NormalizeWKB(input.GetData(), input.GetSize());
			    return StringVector::AddString(result, wkb.data(), wkb.size());
		    } catch (std::exception &) {
			    if (strict) {
				    throw;
			    }
			    all_ok = false;
			    mask.SetInvalid(idx);
			    return string_t();
		    }
	    });
	return all_ok;
}

void Geometry::ToBinary(Vector &source, Vector &result) {
	const auto count = source.size();
	UnaryExecutor::Execute<string_t, string_t>(source, result, count, [&](const string_t &input) {
		return StringVector::AddString(result, input);
	});
}

idx_t Geometry::GetExtent(const string_t &wkb, GeometryExtent &extent) {
	WKBExtentReader reader(wkb.GetData(), wkb.GetSize(), extent);
	reader.ReadGeometry();
	return reader.vertex_count;
}

//----------------------------------------------------------------------------------------------------------------------
// Casts
//----------------------------------------------------------------------------------------------------------------------
bool DefaultCasts::ReinterpretCast(Vector &source, Vector &result, idx_t count, CastParameters &) {
	UnaryExecutor::Execute<string_t, string_t>(source, result, count, [&](const string_t &input) {
		return StringVector::AddString(result, input);
	});
	return true;
}

} // namespace spatial
