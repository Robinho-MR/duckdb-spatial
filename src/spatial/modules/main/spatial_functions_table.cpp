#include "spatial/compat/compat_function.hpp"

#include <random>
#include "spatial/geometry/bbox.hpp"
#include "spatial/modules/main/spatial_functions.hpp"
#include "spatial/spatial_types.hpp"
#include "spatial/util/function_builder.hpp"

namespace spatial {

namespace {

//######################################################################################################################
// Table Functions
//######################################################################################################################

//======================================================================================================================
// ST_GeneratePoints
//======================================================================================================================

struct ST_GeneratePoints {

	//------------------------------------------------------------------------------------------------------------------
	// Bind
	//------------------------------------------------------------------------------------------------------------------
	struct GeneratePointsBindData {
		idx_t count = 0;
		int64_t seed = -1;
		Box2D<double> bbox;

		bool operator==(const GeneratePointsBindData &other) const {
			return count == other.count && seed == other.seed && bbox.min.x == other.bbox.min.x &&
			       bbox.min.y == other.bbox.min.y && bbox.max.x == other.bbox.max.x && bbox.max.y == other.bbox.max.y;
		}
	};

	static void Bind(cxx::TableFunction::BindInput &input) {
		auto &factory = input.GetContext().GetFactory();
		CurrentFactoryGuard guard(&factory);

		GeneratePointsBindData result;
		input.AddResultColumn("point", GeoTypes::POINT_2D().ToCxx(factory));

		// Extract the bounding box
		const auto box_value = Value::FromCxx(input.GetConstantArgument(0));
		if (box_value.IsNull()) {
			throw BinderException("Bounding box must not be NULL");
		}
		auto &box_components = StructValue::GetChildren(box_value);
		result.bbox.min.x = box_components[0].GetValue<double>();
		result.bbox.min.y = box_components[1].GetValue<double>();
		result.bbox.max.x = box_components[2].GetValue<double>();
		result.bbox.max.y = box_components[3].GetValue<double>();

		// Extract the count
		const auto count_value = Value::FromCxx(input.GetConstantArgument(1));
		const auto count = count_value.IsNull() ? -1 : count_value.GetValue<int64_t>();
		if (count < 0) {
			throw BinderException("Count must be a non-negative integer");
		}
		result.count = UnsafeNumericCast<idx_t>(count);

		// Extract the seed (optional)
		if (input.GetArgCount() == 3) {
			const auto seed_value = Value::FromCxx(input.GetConstantArgument(2));
			if (!seed_value.IsNull()) {
				result.seed = seed_value.GetValue<int64_t>();
			}
		}

		input.SetCardinality(result.count, true);
		input.SetBindData<GeneratePointsBindData>(result);
	}

	//------------------------------------------------------------------------------------------------------------------
	// Init
	//------------------------------------------------------------------------------------------------------------------
	struct GeneratePointsState {
		std::mt19937_64 rng;
		idx_t current_idx = 0;

		explicit GeneratePointsState(const int64_t seed)
		    : rng(seed >= 0 ? static_cast<uint64_t>(seed) : std::random_device()()) {
		}

		double NextRandom(double min, double max) {
			return min + std::uniform_real_distribution<double>(0.0, 1.0)(rng) * (max - min);
		}
	};

	static void Init(cxx::TableFunction::InitGlobalInput &input) {
		auto &bind_data = input.GetBindData<GeneratePointsBindData>();
		input.SetGlobalState<GeneratePointsState>(bind_data.seed);
	}

	//------------------------------------------------------------------------------------------------------------------
	// Execute
	//------------------------------------------------------------------------------------------------------------------
	static void Execute(cxx::TableFunction::ExecInput &input) {
		auto &bind_data = input.GetBindData<GeneratePointsBindData>();
		auto &state = input.GetGlobalState<GeneratePointsState>();

		auto output = input.GetOutputChunk();
		auto point_vec = output.GetVector(0);
		const auto chunk_size = MinValue<idx_t>(output.GetCapacity(), bind_data.count - state.current_idx);
		if (chunk_size == 0) {
			return;
		}
		point_vec.SetSize(chunk_size);
		auto x_vec = point_vec.GetChild(0);
		auto y_vec = point_vec.GetChild(1);
		auto x_data = static_cast<double *>(x_vec.GetDataMutable());
		auto y_data = static_cast<double *>(y_vec.GetDataMutable());

		for (idx_t i = 0; i < chunk_size; i++) {
			x_data[i] = state.NextRandom(bind_data.bbox.min.x, bind_data.bbox.max.x);
			y_data[i] = state.NextRandom(bind_data.bbox.min.y, bind_data.bbox.max.y);
			state.current_idx++;
		}
	}

	//------------------------------------------------------------------------------------------------------------------
	// DOCUMENTATION
	//------------------------------------------------------------------------------------------------------------------
	static constexpr auto DESCRIPTION = R"(
		Generates a set of random points within the specified bounding box.

		Takes a bounding box (min_x, min_y, max_x, max_y), a count of points to generate, and optionally a seed for the random number generator.
	)";
	static constexpr auto EXAMPLE =
	    "SELECT * FROM ST_GeneratePoints({min_x: 0, min_y:0, max_x:10, max_y:10}::BOX_2D, 5, 42);";

	//------------------------------------------------------------------------------------------------------------------
	// Register
	//------------------------------------------------------------------------------------------------------------------
	static void Register(ExtensionLoader &loader) {
		// TODO: Dont overload, make seed named parameter instead
		auto &factory = loader.GetFactory();
		for (const bool with_seed : {false, true}) {
			auto fn = cxx::TableFunction::Create(factory);
			fn.SetName("ST_GeneratePoints");
			fn.WithSignature([&](cxx::FunctionSignature &sig) {
				sig.AddParameter("box", GeoTypes::BOX_2D().ToCxx(factory));
				sig.AddParameter("count", LogicalType(LogicalType::BIGINT).ToCxx(factory));
				if (with_seed) {
					sig.AddParameter("seed", LogicalType(LogicalType::BIGINT).ToCxx(factory));
				}
			});
			fn.SetBindCallback(Bind);
			fn.SetInitGlobalCallback(Init);
			fn.SetExecCallback(Execute);
			auto docs = fn.GetDocs();
			docs.SetDescription(FunctionBuilder::RemoveIndentAndTrailingWhitespace(DESCRIPTION));
			docs.AddExample("", EXAMPLE);
			loader.GetExtension().Register(fn);
		}
	}
};

} // namespace

//######################################################################################################################
// Register
//######################################################################################################################
void RegisterSpatialTableFunctions(ExtensionLoader &loader) {
	ST_GeneratePoints::Register(loader);
}

} // namespace spatial
