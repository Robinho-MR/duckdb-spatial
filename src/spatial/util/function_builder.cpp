#include "spatial/util/function_builder.hpp"

namespace spatial {

//======================================================================================================================
// Bind inputs
//======================================================================================================================

FunctionBindInputBase::FunctionBindInputBase(cxx::FunctionBindInput &input_p, const string &name,
                                             const LogicalType &declared_return,
                                             std::function<void(const LogicalType &)> set_return)
    : input(input_p), context(&input_p.GetContext()) {
	bound_function.name = name;
	bound_function.return_type = declared_return;
	bound_function.set_return_type = std::move(set_return);
	const auto count = input.GetArgCount();
	for (idx_t i = 0; i < count; i++) {
		auto type = LogicalType::FromCxx(input.GetArgType(i));
		optional<Value> constant;
		auto cxx_constant = input.TryGetConstantArgument(i);
		if (cxx_constant) {
			constant = Value::FromCxx(*cxx_constant);
		}
		bound_function.arguments.push_back(type);
		arguments.push_back(make_uniq<Expression>(std::move(type), std::move(constant)));
		try {
			arguments.back()->alias = input.GetArgName(i);
		} catch (std::exception &) {
			// unnamed
		}
	}
}

void BoundSimpleFunction::SetReturnType(LogicalType type) {
	return_type = std::move(type);
	if (set_return_type) {
		set_return_type(return_type);
	}
}

//======================================================================================================================
// Helpers
//======================================================================================================================

namespace {

cxx::Factory *FactoryOf(cxx::Context *context) {
	return context ? &context->GetFactory() : nullptr;
}

//! A scratch arena for the aggregate callbacks: reset when the callback returns
ArenaAllocator &AggregateScratchArena() {
	// Leaked on purpose: a thread-local destructor may run after the extension is unloaded
	thread_local ArenaAllocator *arena = nullptr;
	if (!arena) {
		arena = new ArenaAllocator();
	}
	return *arena;
}

struct ScratchArenaReset {
	~ScratchArenaReset() {
		AggregateScratchArena().Reset();
	}
};

string CategoryOf(const InsertionOrderPreservingMap &tags) {
	for (auto &tag : tags) {
		if (tag.first == "category") {
			return tag.second;
		}
	}
	return "";
}

void SetDocs(cxx::FunctionDocs docs, const string &description, const vector<string> &examples,
             const string &category) {
	if (!description.empty()) {
		docs.SetDescription(description);
	}
	for (auto &example : examples) {
		if (!example.empty()) {
			docs.AddExample("", example);
		}
	}
	if (!category.empty()) {
		docs.AddCategory(category);
	}
}

bool HasGeometry(const LogicalType &type) {
	return TypeVisitor::Contains(type, LogicalTypeId::GEOMETRY);
}

//! Whether an overload is only true where the boxes of its two GEOMETRY arguments intersect, widened by the distance
//! argument of ST_DWithin: a join on it is planned as an overlap join
bool IsOverlapPredicate(const ScalarVariantInfo &info, idx_t &expand_argument) {
	static constexpr const char *PREDICATES[] = {"&&",
	                                             "ST_Intersects_Extent",
	                                             "ST_Equals",
	                                             "ST_Intersects",
	                                             "ST_Touches",
	                                             "ST_Crosses",
	                                             "ST_Within",
	                                             "ST_Contains",
	                                             "ST_Overlaps",
	                                             "ST_Covers",
	                                             "ST_CoveredBy",
	                                             "ST_ContainsProperly",
	                                             "ST_WithinProperly"};
	auto &params = info.parameters;
	if (info.return_type.id() != LogicalTypeId::BOOLEAN || params.size() < 2 ||
	    params[0].second.id() != LogicalTypeId::GEOMETRY || params[1].second.id() != LogicalTypeId::GEOMETRY) {
		return false;
	}
	if (StringUtil::CIEquals(info.name, "ST_DWithin")) {
		expand_argument = 2;
		return params.size() == 3;
	}
	expand_argument = 0;
	for (auto name : PREDICATES) {
		if (StringUtil::CIEquals(info.name, name)) {
			return params.size() == 2;
		}
	}
	return false;
}

//! Decodes the statistics of an argument, including the GEOMETRY extent if the engine provides one
ArgumentStatistics DecodeStats(const cxx::Stats &stats) {
	ArgumentStatistics result;
	result.can_have_null = stats.CanHaveNull();
	result.can_have_valid = stats.CanHaveValid();
	try {
		auto value = Value::FromCxx(stats.GetValue());
		if (value.IsNull() || value.type().id() != LogicalTypeId::STRUCT) {
			return result;
		}
		for (idx_t i = 0; i < value.children.size(); i++) {
			if (value.child_names[i] != "extent") {
				continue;
			}
			auto &extent = value.children[i];
			if (extent.IsNull() || extent.type().id() != LogicalTypeId::STRUCT) {
				break;
			}
			auto get = [&](const char *name, double &out) {
				for (idx_t j = 0; j < extent.children.size(); j++) {
					if (extent.child_names[j] == name && !extent.children[j].IsNull()) {
						out = extent.children[j].GetValue<double>();
						return true;
					}
				}
				return false;
			};
			result.has_extent = get("x_min", result.extent.x_min) && get("y_min", result.extent.y_min) &&
			                    get("x_max", result.extent.x_max) && get("y_max", result.extent.y_max);
			get("z_min", result.extent.z_min);
			get("z_max", result.extent.z_max);
			get("m_min", result.extent.m_min);
			get("m_max", result.extent.m_max);
			break;
		}
	} catch (std::exception &) {
		// Statistics we cannot decode do not prune
		result.has_extent = false;
	}
	return result;
}

//======================================================================================================================
// Scalar trampolines
//======================================================================================================================

void ScalarResolveTypes(cxx::ScalarFunction::ResolveTypesInput &in) {
	auto &info = in.GetUserData<ScalarVariantInfo>();
	auto &factory = in.GetContext().GetFactory();
	CurrentFactoryGuard guard(&factory);
	auto set_return = [&](const LogicalType &type) {
		in.SetReturnType(type.ToCxx(factory));
	};
	if (info.resolve_types) {
		ResolveScalarFunctionTypesInput input(in, info.name, info.return_type, set_return);
		info.resolve_types(input);
	} else if (info.bind) {
		// The stable API decides the return type before the bind: binds that set it also run here
		BindScalarFunctionInput input(in, info.name, info.return_type, set_return);
		info.bind(input);
	}
}

void ScalarBind(cxx::ScalarFunction::BindInput &in) {
	auto &info = in.GetUserData<ScalarVariantInfo>();
	CurrentFactoryGuard guard(&in.GetContext().GetFactory());
	BindScalarFunctionInput input(in, info.name, info.return_type, nullptr);
	if (info.resolve_types) {
		// The return type of the call, as the resolve callback decided it
		ResolveScalarFunctionTypesInput resolve(in, info.name, info.return_type, nullptr);
		info.resolve_types(resolve);
		input.GetBoundFunction().return_type = resolve.GetBoundFunction().return_type;
	}
	const auto declared_args = input.GetArguments().size();
	auto data = info.bind(input);
	vector<Value> extra_args;
	auto &arguments = input.GetArguments();
	for (idx_t i = declared_args; i < arguments.size(); i++) {
		extra_args.push_back(arguments[i]->GetConstant());
	}
	in.SetBindData<BindDataHolder>(std::move(data), std::move(extra_args));
}

void ScalarInit(cxx::ScalarFunction::InitInput &in) {
	auto &info = in.GetUserData<ScalarVariantInfo>();
	cxx::Context *ctx = in.HasContext() ? &in.GetContext() : nullptr;
	CurrentFactoryGuard guard(FactoryOf(ctx));
	ExpressionState state;
	state.context = ClientContext(ctx);
	state.expr.name = info.name;
	if (info.bind) {
		state.expr.bind_info = in.GetBindData<BindDataHolder>().data.get();
	}
	auto local_state = info.init(state, state.expr, const_cast<FunctionData *>(state.expr.bind_info)); // NOLINT
	in.SetInitData<LocalStateHolder>(std::move(local_state));
}

void ScalarExec(cxx::ScalarFunction::ExecInput &in) {
	auto &info = in.GetUserData<ScalarVariantInfo>();
	cxx::Context *ctx = in.HasContext() ? &in.GetContext() : nullptr;
	CurrentFactoryGuard guard(FactoryOf(ctx));

	const auto count = in.GetRowCount();
	vector<cxx::Vector> arg_handles;
	const auto arg_count = in.GetArgCount();
	arg_handles.reserve(arg_count);
	for (idx_t i = 0; i < arg_count; i++) {
		arg_handles.push_back(in.GetArg(i));
	}
	DataChunk args;
	args.InitializeArguments(std::move(arg_handles), count);
	Vector result(in.GetResult(), count, true);

	ExpressionState state;
	state.context = ClientContext(ctx);
	state.expr.name = info.name;
	if (info.bind) {
		auto &holder = in.GetBindData<BindDataHolder>();
		state.expr.bind_info = holder.data.get();
		for (auto &extra : holder.extra_args) {
			args.data.emplace_back(extra, count);
		}
	}
	if (info.init) {
		state.local_state = in.GetInitData<LocalStateHolder>().state.get();
	}
	info.function(args, state, result);
	result.FinalizeResult();
}

cxx::FilterPropagateResult ScalarFilterPrune(cxx::ScalarFunction::FilterPruneInput &in) {
	auto &info = in.GetUserData<ScalarVariantInfo>();
	const FunctionData *bind_data = nullptr;
	if (info.bind && in.HasBindData()) {
		bind_data = in.GetBindData<BindDataHolder>().data.get();
	}
	FunctionStatisticsPruneInput input(in.GetArgCount(), bind_data);
	for (idx_t i = 0; i < input.arg_count; i++) {
		auto constant = in.GetArgConstant(i);
		input.constants.push_back(constant ? optional<Value>(Value::FromCxx(*constant)) : std::nullopt);
		auto stats = in.GetArgStats(i);
		input.stats.push_back(stats ? optional<ArgumentStatistics>(DecodeStats(*stats)) : std::nullopt);
	}
	return static_cast<cxx::FilterPropagateResult>(info.filter_prune(input));
}

//======================================================================================================================
// Aggregate trampolines
//======================================================================================================================

struct AggregateInfo {
	string name;
	AggregateFunction function;
};

template <class INPUT>
const FunctionData *GetAggregateBindData(const AggregateInfo &info, INPUT &in) {
	if (!info.function.bind) {
		return nullptr;
	}
	return in.template GetBindData<BindDataHolder>().data.get();
}

void AggregateBind(cxx::AggregateFunction::BindInput &in) {
	auto &info = in.GetUserData<AggregateInfo>();
	auto &factory = in.GetContext().GetFactory();
	CurrentFactoryGuard guard(&factory);
	auto set_return = [&](const LogicalType &type) {
		in.SetReturnType(type.ToCxx(factory));
	};
	BindAggregateFunctionInput input(in, info.name, info.function.return_type, set_return);
	auto data = info.function.bind(input);
	in.SetBindData<BindDataHolder>(std::move(data));
}

void AggregateSize(cxx::AggregateFunction::SizeInput &in) {
	auto &info = in.GetUserData<AggregateInfo>();
	AggregateStateInput input;
	input.bind_data = GetAggregateBindData(info, in);
	in.SetStateSize(info.function.state_size(input));
}

void AggregateInit(cxx::AggregateFunction::InitInput &in) {
	auto &info = in.GetUserData<AggregateInfo>();
	AggregateStateInput input;
	input.bind_data = GetAggregateBindData(info, in);
	info.function.initialize(input, reinterpret_cast<data_ptr_t *>(in.GetStates()), in.GetStateCount());
}

void AggregateUpdate(cxx::AggregateFunction::UpdateInput &in) {
	auto &info = in.GetUserData<AggregateInfo>();
	ScratchArenaReset reset;
	const auto count = in.GetRowCount();
	vector<Vector> inputs;
	const auto arg_count = in.GetArgCount();
	inputs.reserve(arg_count);
	for (idx_t i = 0; i < arg_count; i++) {
		inputs.emplace_back(in.GetArg(i), count, false);
	}
	Vector states(reinterpret_cast<data_ptr_t *>(in.GetStates()), count);
	AggregateInputData aggr(GetAggregateBindData(info, in), AggregateScratchArena());
	info.function.update(inputs.data(), aggr, arg_count, states, count);
}

void AggregateCombine(cxx::AggregateFunction::CombineInput &in) {
	auto &info = in.GetUserData<AggregateInfo>();
	ScratchArenaReset reset;
	const auto count = in.GetStateCount();
	Vector sources(reinterpret_cast<data_ptr_t *>(in.GetSources()), count);
	Vector targets(reinterpret_cast<data_ptr_t *>(in.GetTargets()), count);
	AggregateInputData aggr(GetAggregateBindData(info, in), AggregateScratchArena());
	info.function.combine(sources, targets, aggr, count);
}

void AggregateFinalize(cxx::AggregateFunction::FinalizeInput &in) {
	auto &info = in.GetUserData<AggregateInfo>();
	ScratchArenaReset reset;
	const auto count = in.GetStateCount();
	const auto offset = in.GetResultOffset();
	Vector states(reinterpret_cast<data_ptr_t *>(in.GetStates()), count);
	Vector result(in.GetResult(), offset + count, true);
	// The result may hold the rows of earlier batches: keep their validity
	result.MarkValidityInitialized();
	AggregateFinalizeInputData aggr(GetAggregateBindData(info, in), AggregateScratchArena());
	info.function.finalize(states, aggr, result, count, offset);
	result.FinalizeResult();
}

void AggregateDestroy(cxx::AggregateFunction::DestroyInput &in) {
	auto &info = in.GetUserData<AggregateInfo>();
	ScratchArenaReset reset;
	const auto count = in.GetStateCount();
	Vector states(reinterpret_cast<data_ptr_t *>(in.GetStates()), count);
	AggregateInputData aggr(GetAggregateBindData(info, in), AggregateScratchArena());
	info.function.destructor(states, aggr, count);
}

//======================================================================================================================
// Cast trampolines
//======================================================================================================================

struct CastInfo {
	BoundCastInfo info;
	bool try_cast;
};

void CastInit(cxx::ScalarFunction::InitInput &in) {
	auto &info = in.GetUserData<CastInfo>();
	cxx::Context *ctx = in.HasContext() ? &in.GetContext() : nullptr;
	CurrentFactoryGuard guard(FactoryOf(ctx));
	ClientContext context(ctx);
	CastLocalStateParameters params;
	params.context = &context;
	in.SetInitData<LocalStateHolder>(info.info.init_local_state(params));
}

void CastExec(cxx::ScalarFunction::ExecInput &in) {
	auto &info = in.GetUserData<CastInfo>();
	cxx::Context *ctx = in.HasContext() ? &in.GetContext() : nullptr;
	CurrentFactoryGuard guard(FactoryOf(ctx));
	ClientContext context(ctx);

	const auto count = in.GetRowCount();
	Vector source(in.GetArg(0), count, false);
	Vector result(in.GetResult(), count, true);

	string error;
	CastParameters params;
	params.error_message = info.try_cast ? &error : nullptr;
	params.strict = !info.try_cast;
	params.context = &context;
	if (info.info.init_local_state) {
		params.local_state = in.GetInitData<LocalStateHolder>().state.get();
	}
	// A plain cast throws on the first row that does not convert; a TRY cast leaves those rows NULL
	info.info.function(source, result, count, params);
	result.FinalizeResult();
}

cxx::ScalarFunction MakeCastFunction(cxx::Factory &factory, const string &name, const cxx::LogicalType &source,
                                     const cxx::LogicalType &target, const BoundCastInfo &info, bool try_cast) {
	auto fn = cxx::ScalarFunction::Create(factory);
	fn.SetName(name);
	fn.WithSignature([&](cxx::FunctionSignature &sig) {
		sig.AddParameter("source", source);
		sig.SetReturnType(target);
	});
	fn.SetUserData<CastInfo>(CastInfo {info, try_cast});
	if (info.init_local_state) {
		fn.SetInitCallback(CastInit);
	}
	fn.SetExecCallback(CastExec);
	return fn;
}

} // namespace

//======================================================================================================================
// Extension loader
//======================================================================================================================

void ExtensionLoader::RegisterType(const string &name, const LogicalType &type) {
	auto &factory = GetFactory();
	auto base = type;
	base.alias.clear();
	auto custom = cxx::CustomType::Create(factory);
	custom.SetName(name);
	custom.SetBaseType(base.ToCxx(factory));
	extension.Register(custom);
	RegisterAliasTypeName(name);
}

void ExtensionLoader::RegisterCastFunction(const LogicalType &source, const LogicalType &target, BoundCastInfo info,
                                           int64_t implicit_cost) {
	auto &factory = GetFactory();
	auto source_type = source.ToCxx(factory);
	auto target_type = target.ToCxx(factory);
	const auto name = "spatial_cast_" + source.ToString() + "_to_" + target.ToString();
	auto cast_fn = MakeCastFunction(factory, name, source_type, target_type, info, false);
	auto try_fn = MakeCastFunction(factory, "try_" + name, source_type, target_type, info, true);
	auto cast = cxx::CastFunction::Create(factory);
	cast.SetSourceType(source_type).SetTargetType(target_type).SetImplicitCastCost(implicit_cost);
	cast.SetFunction(cast_fn).SetTryFunction(try_fn);
	extension.Register(cast);
}

//======================================================================================================================
// Function builder
//======================================================================================================================

string FunctionBuilder::RemoveIndentAndTrailingWhitespace(const char *ptr) {
	string tmp;
	// Replace all tabs with 4 spaces in ptr
	for (const char *text = ptr; *text; text++) {
		if (*text == '\t') {
			tmp.append("    ");
		} else {
			tmp += *text;
		}
	}

	auto text = tmp.c_str();

	string result;
	// Skip any empty first newlines if present
	while (*text == '\n') {
		text++;
	}

	// Track indent length
	auto indent_start = text;
	while (isspace(*text) && *text != '\n') {
		text++;
	}
	auto indent_len = text - indent_start;
	while (*text) {
		result += *text;
		if (*text++ == '\n') {
			// Remove all indentation, but only if it matches the first line's indentation
			bool matched_indent = true;
			for (auto i = 0; i < indent_len; i++) {
				if (*text != indent_start[i]) {
					matched_indent = false;
					break;
				}
			}
			if (matched_indent) {
				auto remaining_indent = indent_len;
				while (*text && remaining_indent > 0) {
					text++;
					remaining_indent--;
				}
			}
		}
	}

	// Also remove any trailing whitespace
	result.erase(result.find_last_not_of(" \n\r\t") + 1);
	return result;
}

void FunctionBuilder::Register(ExtensionLoader &loader, const char *name, ScalarFunctionBuilder &builder) {
	auto &factory = loader.GetFactory();
	const auto category = CategoryOf(builder.tags);
	for (auto &variant : builder.variants) {
		auto info = variant.info;
		info.name = name;

		auto fn = cxx::ScalarFunction::Create(factory);
		fn.SetName(name);
		bool has_geometry = HasGeometry(info.return_type);
		fn.WithSignature([&](cxx::FunctionSignature &sig) {
			for (auto &param : info.parameters) {
				sig.AddParameter(param.first, param.second.ToCxx(factory));
				has_geometry = has_geometry || HasGeometry(param.second);
			}
			sig.SetReturnType(info.return_type.ToCxx(factory));
		});

		auto description = variant.description.empty() ? builder.default_description
		                                                : RemoveIndentAndTrailingWhitespace(variant.description.c_str());
		vector<string> examples;
		for (auto &example : variant.examples) {
			examples.push_back(RemoveIndentAndTrailingWhitespace(example.c_str()));
		}
		if (examples.empty()) {
			examples.push_back(builder.default_example);
		}
		SetDocs(fn.GetDocs(), description, examples, category);

		if (info.resolve_types || info.bind) {
			fn.SetResolveTypesCallback(ScalarResolveTypes);
		}
		if (info.bind) {
			fn.SetBindCallback(ScalarBind);
		}
		if (info.init) {
			fn.SetInitCallback(ScalarInit);
		}
		fn.SetExecCallback(ScalarExec);
		if (info.filter_prune) {
			fn.SetFilterPruneCallback(ScalarFilterPrune);
		}
		if (has_geometry) {
			// The coordinate reference system of the arguments is part of their type
			fn.SetKeepArgumentTypeParameters();
		}
		if (info.volatile_function) {
			fn.SetStability(cxx::FunctionStability::VOLATILE);
		}
		if (info.special_null_handling) {
			fn.SetNullHandling(cxx::FunctionNullHandling::SPECIAL);
		}
		idx_t expand_argument;
		if (IsOverlapPredicate(info, expand_argument)) {
			// the probe-side scan is filtered by ST_Intersects_Extent(geom, the box around the build side)
			fn.SetOverlapJoin("ST_Extent_Approx", expand_argument).SetOverlapJoinPushdown("ST_Intersects_Extent");
		}
		fn.SetUserData<ScalarVariantInfo>(std::move(info));
		loader.GetExtension().Register(fn);
	}
}

void FunctionBuilder::Register(ExtensionLoader &loader, const char *name, AggregateFunctionBuilder &builder) {
	auto &factory = loader.GetFactory();
	const auto category = CategoryOf(builder.tags);
	const auto description = RemoveIndentAndTrailingWhitespace(builder.description.c_str());
	const auto example = RemoveIndentAndTrailingWhitespace(builder.example.c_str());
	for (auto &function : builder.functions) {
		auto fn = cxx::AggregateFunction::Create(factory);
		fn.SetName(name);
		bool has_geometry = HasGeometry(function.return_type);
		fn.WithSignature([&](cxx::FunctionSignature &sig) {
			idx_t i = 0;
			for (auto &arg : function.arguments) {
				sig.AddParameter("arg" + std::to_string(i++), arg.ToCxx(factory));
				has_geometry = has_geometry || HasGeometry(arg);
			}
			sig.SetReturnType(function.return_type.ToCxx(factory));
		});
		SetDocs(fn.GetDocs(), description, {example}, category);
		if (function.bind) {
			fn.SetBindCallback(AggregateBind);
		}
		fn.SetSizeCallback(AggregateSize);
		fn.SetInitCallback(AggregateInit);
		fn.SetUpdateCallback(AggregateUpdate);
		fn.SetCombineCallback(AggregateCombine);
		fn.SetFinalizeCallback(AggregateFinalize);
		if (function.destructor) {
			fn.SetDestroyCallback(AggregateDestroy);
		}
		if (has_geometry) {
			fn.SetKeepArgumentTypeParameters();
		}
		fn.SetOrderDependence(function.order_dependent ? cxx::AggregateFunction::OrderDependence::DEPENDENT
		                                               : cxx::AggregateFunction::OrderDependence::INDEPENDENT);
		fn.SetUserData<AggregateInfo>(AggregateInfo {name, function});
		loader.GetExtension().Register(fn);
	}
}

void FunctionBuilder::Register(ExtensionLoader &loader, const char *name, MacroFunctionBuilder &builder) {
	if (builder.macros.size() != 1) {
		// The stable API registers one macro per name: overloaded shorthands are scalar overload sets instead
		throw InternalException("Macro \"%s\" must have exactly one definition", name);
	}
	auto &factory = loader.GetFactory();
	auto &def = builder.macros[0];
	auto any = factory.CreateType(LogicalTypeId::ANY);
	auto macro = cxx::MacroFunction::CreateScalar(factory);
	macro.SetName(name);
	macro.SetBody(def.body);
	macro.WithSignature([&](cxx::FunctionSignature &sig) {
		for (auto &param : def.parameters) {
			sig.AddParameter(param, any);
		}
	});
	auto docs = macro.GetDocs();
	if (def.description) {
		docs.SetDescription(RemoveIndentAndTrailingWhitespace(def.description));
	}
	if (def.example) {
		docs.AddExample("", RemoveIndentAndTrailingWhitespace(def.example));
	}
	loader.GetExtension().Register(macro);
}

} // namespace spatial
