#include "spatial/spatial_extension.hpp"

#include "duckdb_cpp_extension.hpp"

#include "spatial/index/rtree/rtree_index.hpp"
#include "spatial/modules/gdal/gdal_module.hpp"
#if SPATIAL_USE_GEOS
#include "spatial/modules/geos/geos_module.hpp"
#endif
#include "spatial/modules/mvt/mvt_module.hpp"
#include "spatial/modules/main/spatial_functions.hpp"
#include "spatial/modules/osm/osm_module.hpp"
#include "spatial/modules/proj/proj_module.hpp"
#include "spatial/modules/shapefile/shapefile_module.hpp"
#include "spatial/modules/wkb/wkb_module.hpp"
#include "spatial/spatial_types.hpp"
#include "spatial/spatial_settings.hpp"

namespace spatial {

void LoadSpatial(ExtensionLoader &loader) {
	CurrentFactoryGuard guard(&loader.GetFactory());

	// Register the types
	GeoTypes::Register(loader);
	// Before the functions that take or return WKB_BLOB, so that they resolve the registered type
	RegisterWKBModule(loader);

	// Register Settings
	SpatialSettings::Register(loader);

	RegisterSpatialCastFunctions(loader);
	RegisterSpatialScalarFunctions(loader);
	RegisterSpatialAggregateFunctions(loader);
	RegisterSpatialTableFunctions(loader);

	RegisterProjModule(loader);
	RegisterGDALModule(loader);
#if SPATIAL_USE_GEOS
	RegisterGEOSModule(loader);
#endif
	RegisterOSMModule(loader);
	RegisterShapefileModule(loader);
	RegisterMapboxVectorTileModule(loader);

	RTreeIndex::Register(loader);
	RegisterRTreeIndexPragmas(loader);

	// Not ported yet: the window functions (ST_ClusterDBSCAN, ST_ClusterKMeans) and the spatial join
}

} // namespace spatial

DUCKDB_CPP_EXTENSION_ENTRYPOINT(duckdb::cxx::Extension &extension, duckdb::cxx::Context &context) {
	spatial::ExtensionLoader loader(extension, context);
	spatial::LoadSpatial(loader);
}
