#pragma once

#include "spatial/compat/compat_vector.hpp"

namespace spatial {

//----------------------------------------------------------------------------------------------------------------------
// Function state
//----------------------------------------------------------------------------------------------------------------------
class FunctionData {
public:
	virtual ~FunctionData() = default;
	virtual unique_ptr<FunctionData> Copy() const {
		throw InternalException("FunctionData::Copy is not implemented");
	}
	virtual bool Equals(const FunctionData &other) const {
		return this == &other;
	}
	template <class T>
	T &Cast() {
		return static_cast<T &>(*this);
	}
	template <class T>
	const T &Cast() const {
		return static_cast<const T &>(*this);
	}
};

class FunctionLocalState {
public:
	virtual ~FunctionLocalState() = default;
	template <class T>
	T &Cast() {
		return static_cast<T &>(*this);
	}
};

//! Holds the bind data of a call; compared through FunctionData::Equals
struct BindDataHolder {
	explicit BindDataHolder(unique_ptr<FunctionData> data_p, vector<Value> extra_args_p = {})
	    : data(std::move(data_p)), extra_args(std::move(extra_args_p)) {
	}
	bool operator==(const BindDataHolder &other) const {
		if (!data || !other.data) {
			return data == other.data;
		}
		return extra_args == other.extra_args && data->Equals(*other.data);
	}
	unique_ptr<FunctionData> data;
	//! Constant arguments the bind appended to the call
	vector<Value> extra_args;
};

struct LocalStateHolder {
	explicit LocalStateHolder(unique_ptr<FunctionLocalState> state_p) : state(std::move(state_p)) {
	}
	unique_ptr<FunctionLocalState> state;
};

//! The bound call, as an exec callback sees it
struct BoundFunctionExpression {
	const FunctionData *bind_info = nullptr;
	string name;
	optional_ptr<FunctionData> BindInfo() const {
		return const_cast<FunctionData *>(bind_info); // NOLINT
	}
	template <class T>
	const T &Cast() const {
		return *this;
	}
};

class ExpressionState {
public:
	BoundFunctionExpression expr;
	FunctionLocalState *local_state = nullptr;
	ClientContext context;
	ClientContext &GetContext() {
		return context;
	}
};

struct ExecuteFunctionState {
	static FunctionLocalState *GetFunctionState(ExpressionState &state) {
		return state.local_state;
	}
};

//----------------------------------------------------------------------------------------------------------------------
// Bind-time arguments
//----------------------------------------------------------------------------------------------------------------------
enum class ExpressionType : uint8_t { INVALID, VALUE_CONSTANT, BOUND_COLUMN_REF, OTHER };

//! One argument of a call being bound
class Expression {
public:
	Expression(LogicalType type_p, optional<Value> constant_p)
	    : return_type(std::move(type_p)), constant(std::move(constant_p)) {
	}
	const LogicalType &GetReturnType() const {
		return return_type;
	}
	bool IsFoldable() const {
		return constant.has_value();
	}
	//! Prepared-statement parameters are not constant at bind time: they surface as non-foldable arguments
	bool HasParameter() const {
		return false;
	}
	ExpressionType GetExpressionType() const {
		return constant ? ExpressionType::VALUE_CONSTANT : ExpressionType::OTHER;
	}
	optional<idx_t> GetQueryLocation() const {
		return std::nullopt;
	}
	const Value &GetConstant() const {
		if (!constant) {
			throw InvalidInputException("Argument is not a constant expression");
		}
		return *constant;
	}
	string ToString() const {
		return constant ? constant->ToString() : return_type.ToString();
	}

	const string &GetAlias() const {
		return alias;
	}

	LogicalType return_type;
	optional<Value> constant;
	//! The name of a named argument
	string alias;
};

class BoundConstantExpression : public Expression {
public:
	explicit BoundConstantExpression(Value value) : Expression(value.type(), value) {
	}
};

struct ExpressionExecutor {
	static Value EvaluateScalar(ClientContext &, const Expression &expr, bool = false) {
		return expr.GetConstant();
	}
	static bool TryEvaluateScalar(ClientContext &, const Expression &expr, Value &result) {
		if (!expr.IsFoldable()) {
			return false;
		}
		result = expr.GetConstant();
		return true;
	}
};

//! The function being bound
class BoundSimpleFunction {
public:
	const string &GetName() const {
		return name;
	}
	vector<LogicalType> &GetArguments() {
		return arguments;
	}
	const LogicalType &GetReturnType() const {
		return return_type;
	}
	void SetReturnType(LogicalType type);

	string name;
	vector<LogicalType> arguments;
	LogicalType return_type;
	//! Applies the return type to the engine
	std::function<void(const LogicalType &)> set_return_type;
};
using BoundScalarFunction = BoundSimpleFunction;

class FunctionBindInputBase {
public:
	FunctionBindInputBase(cxx::FunctionBindInput &input, const string &name, const LogicalType &declared_return,
	                      std::function<void(const LogicalType &)> set_return);
	ClientContext &GetClientContext() {
		return context;
	}
	vector<unique_ptr<Expression>> &GetArguments() {
		return arguments;
	}
	const Expression &GetArgument(idx_t i) const {
		return *arguments[i];
	}
	BoundSimpleFunction &GetBoundFunction() {
		return bound_function;
	}
	cxx::FunctionBindInput &GetCxx() {
		return input;
	}

protected:
	cxx::FunctionBindInput &input;
	ClientContext context;
	vector<unique_ptr<Expression>> arguments;
	BoundSimpleFunction bound_function;
};

class BindScalarFunctionInput : public FunctionBindInputBase {
public:
	using FunctionBindInputBase::FunctionBindInputBase;
};
class ResolveScalarFunctionTypesInput : public FunctionBindInputBase {
public:
	using FunctionBindInputBase::FunctionBindInputBase;
};
class BindAggregateFunctionInput : public FunctionBindInputBase {
public:
	using FunctionBindInputBase::FunctionBindInputBase;
};

//----------------------------------------------------------------------------------------------------------------------
// Filter pruning
//----------------------------------------------------------------------------------------------------------------------
enum class FilterPropagateResult : uint8_t {
	NO_PRUNING_POSSIBLE = 0,
	FILTER_ALWAYS_TRUE = 1,
	FILTER_ALWAYS_FALSE = 2,
	FILTER_TRUE_OR_NULL = 3,
	FILTER_FALSE_OR_NULL = 4
};

//! The extent of geometry statistics, as the engine reports it
struct GeometryExtent {
	static constexpr double EMPTY_MIN = +std::numeric_limits<double>::infinity();
	static constexpr double EMPTY_MAX = -std::numeric_limits<double>::infinity();
	double x_min = EMPTY_MIN;
	double y_min = EMPTY_MIN;
	double z_min = EMPTY_MIN;
	double m_min = EMPTY_MIN;
	double x_max = EMPTY_MAX;
	double y_max = EMPTY_MAX;
	double z_max = EMPTY_MAX;
	double m_max = EMPTY_MAX;
	static GeometryExtent Empty() {
		return GeometryExtent();
	}
	bool HasXY() const {
		return std::isfinite(x_min) && std::isfinite(y_min) && std::isfinite(x_max) && std::isfinite(y_max);
	}
	bool IntersectsXY(const GeometryExtent &o) const {
		return !(x_min > o.x_max || x_max < o.x_min || y_min > o.y_max || y_max < o.y_min);
	}
	bool ContainsXY(const GeometryExtent &o) const {
		return x_min <= o.x_min && x_max >= o.x_max && y_min <= o.y_min && y_max >= o.y_max;
	}
};

//! WKB helpers that the engine's Geometry class provides
struct Geometry {
	//! Grows the extent by the vertices of a WKB geometry. Returns the number of non-empty vertices.
	static idx_t GetExtent(const string_t &wkb, GeometryExtent &extent);
	//! GEOMETRY values are WKB: copies them into a BLOB result
	static void ToBinary(Vector &source, Vector &result);
	//! Normalizes WKB (either byte order, ISO or extended dimensions, SRID dropped) into GEOMETRY values. With strict,
	//! invalid WKB throws; otherwise it is recorded as a cast error and the row becomes NULL.
	static bool FromBinary(Vector &source, Vector &result, idx_t count, bool strict);
	//! Normalizes one WKB value into little-endian ISO WKB. Throws on invalid input.
	static string NormalizeWKB(const char *data, idx_t size);
};

//! Statistics of one argument, decoded from the stable API's statistics value
struct ArgumentStatistics {
	bool can_have_null = true;
	bool can_have_valid = true;
	bool has_extent = false;
	GeometryExtent extent;
};

class FunctionStatisticsPruneInput {
public:
	FunctionStatisticsPruneInput(idx_t arg_count_p, const FunctionData *bind_data_p) : arg_count(arg_count_p) {
		bind_data = bind_data_p;
	}
	idx_t GetArgCount() const {
		return arg_count;
	}
	//! The constant value of an argument, if it is one
	const optional<Value> &ArgConstant(idx_t i) const {
		return constants[i];
	}
	//! The statistics of an argument, if known
	const optional<ArgumentStatistics> &ArgStats(idx_t i) const {
		return stats[i];
	}

	idx_t arg_count;
	const FunctionData *bind_data = nullptr;
	vector<optional<Value>> constants;
	vector<optional<ArgumentStatistics>> stats;
};

//! Plans are not serialized through the stable API: these keep the (unused) serialize callbacks compiling
class Serializer {
public:
	template <class T>
	void WritePropertyWithDefault(uint16_t, const char *, const T &) {
	}
	template <class T>
	void WritePropertyWithDefault(uint16_t, const char *, const T &, const T &) {
	}
	template <class T>
	void WriteProperty(uint16_t, const char *, const T &) {
	}
};
class Deserializer {
public:
	template <class T>
	T ReadPropertyWithDefault(uint16_t, const char *) {
		return T();
	}
	template <class T>
	T ReadPropertyWithDefault(uint16_t, const char *, const T &default_value) {
		return default_value;
	}
	template <class T>
	void ReadPropertyWithDefault(uint16_t, const char *, T &) {
	}
	template <class T>
	T ReadProperty(uint16_t, const char *) {
		return T();
	}
};

//----------------------------------------------------------------------------------------------------------------------
// Callback types
//----------------------------------------------------------------------------------------------------------------------
using scalar_function_t = void (*)(DataChunk &args, ExpressionState &state, Vector &result);
using init_local_state_t = unique_ptr<FunctionLocalState> (*)(ExpressionState &state,
                                                              const BoundFunctionExpression &expr,
                                                              FunctionData *bind_data);
using bind_scalar_function_t = unique_ptr<FunctionData> (*)(BindScalarFunctionInput &input);
using resolve_scalar_types_t = void (*)(ResolveScalarFunctionTypesInput &input);
using propagate_filter_t = FilterPropagateResult (*)(const FunctionStatisticsPruneInput &input);
using bind_aggregate_function_t = unique_ptr<FunctionData> (*)(BindAggregateFunctionInput &input);

//----------------------------------------------------------------------------------------------------------------------
// Casts
//----------------------------------------------------------------------------------------------------------------------
struct CastLocalStateParameters {
	ClientContext *context = nullptr;
	const FunctionData *cast_data = nullptr;
};
struct CastParameters {
	//! Set for TRY_CAST: a row that does not convert becomes NULL, and the error is recorded here
	string *error_message = nullptr;
	FunctionLocalState *local_state = nullptr;
	bool strict = false;
	ClientContext *context = nullptr;
};
using cast_function_t = bool (*)(Vector &source, Vector &result, idx_t count, CastParameters &parameters);
using init_cast_local_state_t = unique_ptr<FunctionLocalState> (*)(CastLocalStateParameters &parameters);

struct BoundCastInfo {
	BoundCastInfo(cast_function_t function_p, std::nullptr_t = nullptr, init_cast_local_state_t init_p = nullptr)
	    : function(function_p), init_local_state(init_p) {
	}
	cast_function_t function;
	init_cast_local_state_t init_local_state;
};

struct HandleCastError {
	static void AssignError(const string &error, string *error_message) {
		if (!error_message) {
			throw ConversionException(error);
		}
		if (error_message->empty()) {
			*error_message = error;
		}
	}
	static void AssignError(const string &error, CastParameters &params) {
		AssignError(error, params.error_message);
	}
};

struct DefaultCasts {
	//! Copies the bytes of a string-backed source into a string-backed result of another (alias) type
	static bool ReinterpretCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters);
};

//----------------------------------------------------------------------------------------------------------------------
// Aggregates
//----------------------------------------------------------------------------------------------------------------------
enum class AggregateCombineType : uint8_t { PRESERVE_INPUT = 0, ALLOW_DESTRUCTIVE = 1 };

struct AggregateInputData {
	AggregateInputData(const FunctionData *bind_data_p, ArenaAllocator &allocator_p,
	                   AggregateCombineType combine_type_p = AggregateCombineType::PRESERVE_INPUT)
	    : bind_data(bind_data_p), allocator(allocator_p), combine_type(combine_type_p) {
	}
	const FunctionData *bind_data;
	ArenaAllocator &allocator;
	AggregateCombineType combine_type;
};
struct AggregateUnaryInput {
	AggregateUnaryInput(AggregateInputData &input_p, ValidityMask &mask_p) : input(input_p), input_mask(mask_p) {
	}
	AggregateInputData &input;
	ValidityMask &input_mask;
	idx_t input_idx = 0;
};
struct AggregateStateInput {
	const FunctionData *bind_data = nullptr;
};
struct AggregateFinalizeInputData : public AggregateInputData {
	using AggregateInputData::AggregateInputData;
};
class AggregateFinalizeData {
public:
	AggregateFinalizeData(Vector &result_p, AggregateInputData &input_p) : result(result_p), input(input_p) {
	}
	void ReturnNull() {
		result.SetNull(result_idx, true);
	}
	Vector &result;
	AggregateInputData &input;
	idx_t result_idx = 0;
};

using aggregate_size_t = idx_t (*)(AggregateStateInput &input);
using aggregate_initialize_t = void (*)(AggregateStateInput &input, data_ptr_t *states, idx_t count);
using aggregate_update_t = void (*)(Vector inputs[], AggregateInputData &aggr_input_data, idx_t input_count,
                                    Vector &state, idx_t count);
using aggregate_combine_t = void (*)(Vector &state, Vector &combined, AggregateInputData &aggr_input_data,
                                     idx_t count);
using aggregate_finalize_t = void (*)(Vector &state, AggregateFinalizeInputData &aggr_input_data, Vector &result,
                                      idx_t count, idx_t offset);
using aggregate_destructor_t = void (*)(Vector &state, AggregateInputData &aggr_input_data, idx_t count);

//! An aggregate, as the engine's AggregateFunction: either built from the raw callbacks, or by UnaryAggregate from an
//! operation class
class AggregateFunction {
public:
	AggregateFunction() = default;
	AggregateFunction(vector<LogicalType> arguments_p, LogicalType return_type_p, aggregate_size_t state_size_p,
	                  aggregate_initialize_t initialize_p, aggregate_update_t update_p, aggregate_combine_t combine_p,
	                  aggregate_finalize_t finalize_p, std::nullptr_t = nullptr,
	                  bind_aggregate_function_t bind_p = nullptr, aggregate_destructor_t destructor_p = nullptr,
	                  std::nullptr_t = nullptr)
	    : arguments(std::move(arguments_p)), return_type(std::move(return_type_p)), state_size(state_size_p),
	      initialize(initialize_p), update(update_p), combine(combine_p), finalize(finalize_p), bind(bind_p),
	      destructor(destructor_p) {
	}

	template <class STATE, class INPUT_TYPE, class RESULT_TYPE, class OP>
	static AggregateFunction UnaryAggregate(const LogicalType &input_type, LogicalType return_type);
	template <class STATE, class INPUT_TYPE, class RESULT_TYPE, class OP>
	static AggregateFunction UnaryAggregateDestructor(const LogicalType &input_type, LogicalType return_type);

	void SetBindCallback(bind_aggregate_function_t bind_p) {
		bind = bind_p;
	}
	void SetDestructorCallback(aggregate_destructor_t destructor_p) {
		destructor = destructor_p;
	}
	void SetFallible() {
	}
	void SetOrderDependent(bool order_dependent_p) {
		order_dependent = order_dependent_p;
	}
	vector<LogicalType> &GetArguments() {
		return arguments;
	}
	struct SignatureRef {
		vector<LogicalType> &arguments;
		void AddParameter(const LogicalType &type) {
			arguments.push_back(type);
		}
	};
	SignatureRef GetSignature() {
		return SignatureRef {arguments};
	}

	vector<LogicalType> arguments;
	vector<pair<string, Value>> named_defaults;
	LogicalType return_type;
	aggregate_size_t state_size = nullptr;
	aggregate_initialize_t initialize = nullptr;
	aggregate_update_t update = nullptr;
	aggregate_combine_t combine = nullptr;
	aggregate_finalize_t finalize = nullptr;
	bind_aggregate_function_t bind = nullptr;
	aggregate_destructor_t destructor = nullptr;
	bool order_dependent = false;
	//! Whether NULL inputs are skipped before the update
	bool ignore_nulls = true;
};

namespace detail {
template <class OP, class STATE, class = void>
struct has_destroy_op : std::false_type {};
template <class OP, class STATE>
struct has_destroy_op<OP, STATE,
                      std::void_t<decltype(OP::template Destroy<STATE>(std::declval<STATE &>(),
                                                                       std::declval<AggregateInputData &>()))>>
    : std::true_type {};

template <class STATE, class INPUT_TYPE, class RESULT_TYPE, class OP>
struct UnaryAggregateAdapter {
	static idx_t StateSize(AggregateStateInput &) {
		return sizeof(STATE);
	}
	static void Initialize(AggregateStateInput &, data_ptr_t *states, idx_t count) {
		for (idx_t i = 0; i < count; i++) {
			auto &state = *new (states[i]) STATE();
			OP::template Initialize<STATE>(state);
		}
	}
	static void Update(Vector inputs[], AggregateInputData &aggr, idx_t, Vector &state_vec, idx_t count) {
		UnifiedVectorFormat fmt;
		inputs[0].ToUnifiedFormat(fmt);
		auto data = UnifiedVectorFormat::GetData<INPUT_TYPE>(fmt);
		auto states = FlatVector::GetData<data_ptr_t>(state_vec);
		ValidityMask mask;
		AggregateUnaryInput unary(aggr, mask);
		for (idx_t i = 0; i < count; i++) {
			auto idx = fmt.sel->get_index(i);
			if (!fmt.validity.RowIsValid(idx)) {
				continue;
			}
			unary.input_idx = idx;
			OP::template Operation<INPUT_TYPE, STATE, OP>(*reinterpret_cast<STATE *>(states[i]), data[idx], unary);
		}
	}
	static void Combine(Vector &source, Vector &target, AggregateInputData &aggr, idx_t count) {
		auto sources = FlatVector::GetData<data_ptr_t>(source);
		auto targets = FlatVector::GetData<data_ptr_t>(target);
		for (idx_t i = 0; i < count; i++) {
			OP::template Combine<STATE, OP>(*reinterpret_cast<STATE *>(sources[i]),
			                                *reinterpret_cast<STATE *>(targets[i]), aggr);
		}
	}
	static void Finalize(Vector &state_vec, AggregateFinalizeInputData &aggr, Vector &result, idx_t count,
	                     idx_t offset) {
		auto states = FlatVector::GetData<data_ptr_t>(state_vec);
		auto out = FlatVector::GetDataMutable<RESULT_TYPE>(result);
		AggregateFinalizeData finalize_data(result, aggr);
		for (idx_t i = 0; i < count; i++) {
			finalize_data.result_idx = i + offset;
			OP::template Finalize<RESULT_TYPE, STATE>(*reinterpret_cast<STATE *>(states[i]), out[i + offset],
			                                          finalize_data);
		}
	}
	static void Destroy(Vector &state_vec, AggregateInputData &aggr, idx_t count) {
		auto states = FlatVector::GetData<data_ptr_t>(state_vec);
		for (idx_t i = 0; i < count; i++) {
			auto state = reinterpret_cast<STATE *>(states[i]);
			if constexpr (has_destroy_op<OP, STATE>::value) {
				OP::template Destroy<STATE>(*state, aggr);
			}
			state->~STATE();
		}
	}
};
} // namespace detail


template <class STATE, class INPUT_TYPE, class RESULT_TYPE, class OP>
AggregateFunction AggregateFunction::UnaryAggregate(const LogicalType &input_type, LogicalType return_type) {
	using A = detail::UnaryAggregateAdapter<STATE, INPUT_TYPE, RESULT_TYPE, OP>;
	AggregateFunction fun({input_type}, std::move(return_type), A::StateSize, A::Initialize, A::Update, A::Combine,
	                      A::Finalize);
	if constexpr (detail::has_destroy_op<OP, STATE>::value) {
		fun.destructor = A::Destroy;
	}
	return fun;
}
template <class STATE, class INPUT_TYPE, class RESULT_TYPE, class OP>
AggregateFunction AggregateFunction::UnaryAggregateDestructor(const LogicalType &input_type, LogicalType return_type) {
	using A = detail::UnaryAggregateAdapter<STATE, INPUT_TYPE, RESULT_TYPE, OP>;
	auto fun = UnaryAggregate<STATE, INPUT_TYPE, RESULT_TYPE, OP>(input_type, std::move(return_type));
	fun.destructor = A::Destroy;
	return fun;
}

//----------------------------------------------------------------------------------------------------------------------
// Extension loader
//----------------------------------------------------------------------------------------------------------------------
class ExtensionLoader {
public:
	ExtensionLoader(cxx::Extension &extension_p, cxx::Context &context_p)
	    : extension(extension_p), context(context_p) {
	}
	cxx::Extension &GetExtension() {
		return extension;
	}
	cxx::Context &GetContext() {
		return context;
	}
	cxx::Factory &GetFactory() {
		return context.GetFactory();
	}

	//! Registers an alias type under its own name
	void RegisterType(const string &name, const LogicalType &type);
	//! Registers a cast. A negative cost makes it explicit only
	void RegisterCastFunction(const LogicalType &source, const LogicalType &target, BoundCastInfo info,
	                          int64_t implicit_cost = -1);
	void RegisterCastFunction(const LogicalType &source, const LogicalType &target, cast_function_t function,
	                          int64_t implicit_cost = -1) {
		RegisterCastFunction(source, target, BoundCastInfo(function), implicit_cost);
	}

private:
	cxx::Extension &extension;
	cxx::Context &context;
};

} // namespace spatial
