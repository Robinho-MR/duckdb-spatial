#pragma once

#include "spatial/compat/compat_function.hpp"

namespace spatial {

//------------------------------------------------------------------------------
// Function Builder
//------------------------------------------------------------------------------
// Builds scalar functions, aggregates and macros, and registers them through the stable C++ API. Every variant of a
// scalar function becomes one overload of the same name.

class ScalarFunctionBuilder;
class AggregateFunctionBuilder;
class MacroFunctionBuilder;

using InsertionOrderPreservingMap = vector<pair<string, string>>;

class FunctionBuilder {
public:
	template <class CALLBACK>
	static void RegisterScalar(ExtensionLoader &loader, const char *name, CALLBACK &&callback);

	template <class CALLBACK>
	static void RegisterAggregate(ExtensionLoader &loader, const char *name, CALLBACK &&callback);

	//! Registers a macro with one definition. The overloaded affine shorthands are scalar overload sets instead (see
	//! RegisterAffineShorthands): the stable API registers one macro per name.
	template <class CALLBACK>
	static void RegisterMacro(ExtensionLoader &loader, const char *name, CALLBACK &&callback);

	static string RemoveIndentAndTrailingWhitespace(const char *str);

private:
	static void Register(ExtensionLoader &loader, const char *name, ScalarFunctionBuilder &builder);
	static void Register(ExtensionLoader &loader, const char *name, AggregateFunctionBuilder &builder);
	static void Register(ExtensionLoader &loader, const char *name, MacroFunctionBuilder &builder);
};

//------------------------------------------------------------------------------
// Scalar Function Variant Builder
//------------------------------------------------------------------------------

//! Everything the callbacks of one registered overload need
struct ScalarVariantInfo {
	string name;
	vector<pair<string, LogicalType>> parameters;
	LogicalType return_type = LogicalTypeId::INVALID;
	scalar_function_t function = nullptr;
	init_local_state_t init = nullptr;
	bind_scalar_function_t bind = nullptr;
	resolve_scalar_types_t resolve_types = nullptr;
	propagate_filter_t filter_prune = nullptr;
	bool volatile_function = false;
	bool special_null_handling = false;
};

class ScalarFunctionVariantBuilder {
	friend class ScalarFunctionBuilder;
	friend class FunctionBuilder;

public:
	void AddParameter(const char *name, const LogicalType &type) {
		info.parameters.emplace_back(name, type);
	}
	void SetReturnType(LogicalType type) {
		info.return_type = std::move(type);
	}
	void SetFunction(scalar_function_t fn) {
		info.function = fn;
	}
	void SetInit(init_local_state_t init) {
		info.init = init;
	}
	void SetBind(bind_scalar_function_t bind) {
		info.bind = bind;
	}
	void SetResolveTypes(resolve_scalar_types_t resolve_types) {
		info.resolve_types = resolve_types;
	}
	//! The stable API does not serialize plans: kept so the sources stay as they were
	template <class T>
	void SetSerialize(T) {
	}
	template <class T>
	void SetDeserialize(T) {
	}
	void SetFilterPrune(propagate_filter_t filter_prune) {
		info.filter_prune = filter_prune;
	}
	void SetDescription(const string &desc) {
		description = desc;
	}
	void SetExample(const string &ex) {
		examples.push_back(ex);
	}
	void CanThrowErrors() {
	}
	void SetVolatile() {
		info.volatile_function = true;
	}
	void SetSpecialNullHandling() {
		info.special_null_handling = true;
	}

private:
	ScalarFunctionVariantBuilder() = default;

	ScalarVariantInfo info;
	string description;
	vector<string> examples;
};

//------------------------------------------------------------------------------
// Scalar Function Builder
//------------------------------------------------------------------------------

class ScalarFunctionBuilder {
	friend class FunctionBuilder;

public:
	template <class CALLBACK>
	void AddVariant(CALLBACK &&callback) {
		ScalarFunctionVariantBuilder builder;
		callback(builder);
		if (builder.info.return_type.id() == LogicalTypeId::INVALID) {
			throw InternalException("Return type not set in ScalarFunctionBuilder::AddVariant");
		}
		variants.push_back(std::move(builder));
	}
	void SetTag(const string &key, const string &value) {
		tags.emplace_back(key, value);
	}
	void SetDescription(const string &desc) {
		default_description = FunctionBuilder::RemoveIndentAndTrailingWhitespace(desc.c_str());
	}
	void SetExample(const string &ex) {
		default_example = FunctionBuilder::RemoveIndentAndTrailingWhitespace(ex.c_str());
	}

private:
	explicit ScalarFunctionBuilder(const char *name_p) : name(name_p) {
	}

	string name;
	vector<ScalarFunctionVariantBuilder> variants;
	InsertionOrderPreservingMap tags;
	string default_description;
	string default_example;
};

//------------------------------------------------------------------------------
// Macro
//------------------------------------------------------------------------------
class MacroFunctionBuilder {
	friend class FunctionBuilder;

public:
	void AddDefinition(const vector<string> &parameters, const string &body, const char *desc = nullptr,
	                   const char *example = nullptr) {
		macros.push_back({parameters, body, desc, example});
	}

private:
	struct MacroDef {
		vector<string> parameters;
		string body;
		const char *description;
		const char *example;
	};

	vector<MacroDef> macros;
};

//------------------------------------------------------------------------------
// Aggregate
//------------------------------------------------------------------------------

class AggregateFunctionBuilder {
	friend class FunctionBuilder;

public:
	void SetTag(const string &key, const string &value) {
		tags.emplace_back(key, value);
	}
	void SetDescription(const string &desc) {
		description = desc;
	}
	void SetExample(const string &ex) {
		example = ex;
	}
	void SetFunction(const AggregateFunction &function) {
		functions.push_back(function);
	}
	void CanThrowErrors() {
	}

private:
	explicit AggregateFunctionBuilder(const char *name_p) : name(name_p) {
	}
	string name;
	string description;
	string example;
	InsertionOrderPreservingMap tags;
	vector<AggregateFunction> functions;
};

//------------------------------------------------------------------------------
// Function Builder Methods
//------------------------------------------------------------------------------

template <class CALLBACK>
void FunctionBuilder::RegisterScalar(ExtensionLoader &loader, const char *name, CALLBACK &&callback) {
	ScalarFunctionBuilder builder(name);
	callback(builder);
	Register(loader, name, builder);
}

template <class CALLBACK>
void FunctionBuilder::RegisterAggregate(ExtensionLoader &loader, const char *name, CALLBACK &&callback) {
	AggregateFunctionBuilder builder(name);
	callback(builder);
	Register(loader, name, builder);
}

template <class CALLBACK>
void FunctionBuilder::RegisterMacro(ExtensionLoader &loader, const char *name, CALLBACK &&callback) {
	MacroFunctionBuilder builder;
	callback(builder);
	Register(loader, name, builder);
}

} // namespace spatial
