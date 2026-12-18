#pragma once

#include "spatial/compat/compat_function.hpp"

namespace spatial {

struct GeoTypes {
	static LogicalType POINT_2D();
	static LogicalType POINT_3D();
	static LogicalType POINT_4D();
	static LogicalType LINESTRING_2D();
	static LogicalType LINESTRING_3D();
	static LogicalType POLYGON_2D();
	static LogicalType POLYGON_3D();
	static LogicalType BOX_2D();
	static LogicalType BOX_2DF();

	static void Register(ExtensionLoader &loader);

	static LogicalType CreateEnumType(const string &name, const vector<string> &members);

	//! Verifies that the geometry arguments share the same CRS, and propagates it to the return type
	static void PropagateCRS(ResolveScalarFunctionTypesInput &input);
	static unique_ptr<FunctionData> PropagateCRS(BindAggregateFunctionInput &input);

	template <bind_aggregate_function_t BIND>
	static unique_ptr<FunctionData> PropagateCRS(BindAggregateFunctionInput &input) {
		PropagateCRS(input);
		return BIND(input);
	}

};

} // namespace spatial
