#include "spatial/compat/compat_function.hpp"
#include "spatial/modules/shapefile/shapefile_module.hpp"
#include "spatial/geometry/geometry_serialization.hpp"
#include "spatial/geometry/sgl.hpp"
#include "spatial/spatial_types.hpp"
#include "spatial/util/function_builder.hpp"


#include "shapefil.h"

void SASetupDefaultHooks(SAHooks *hooks) {
	// Should never be called, use OpenLL and pass in the hooks
	D_ASSERT(false);
}

namespace spatial {

namespace {

//######################################################################################################################
// Shapefile Utilities and Wrappers
//######################################################################################################################

struct SHPHandleDeleter {
	void operator()(SHPInfo *info) const {
		if (info) {
			SHPClose(info);
		}
	}
};
using SHPHandlePtr = unique_ptr<SHPInfo, SHPHandleDeleter>;

struct DBFHandleDeleter {
	void operator()(DBFInfo *info) const {
		if (info) {
			DBFClose(info);
		}
	}
};
using DBFHandlePtr = unique_ptr<DBFInfo, DBFHandleDeleter>;

struct SHPObjectDeleter {
	void operator()(SHPObject *obj) const {
		if (obj) {
			SHPDestroyObject(obj);
		}
	}
};
using SHPObjectPtr = unique_ptr<SHPObject, SHPObjectDeleter>;

enum class AttributeEncoding {
	UTF8,
	LATIN1,
	BLOB,
};

// TODO: DuckDB can do this natively now. We dont need this.
struct EncodingUtil {
	static inline uint8_t GetUTF8ByteLength(data_t first_char) {
		if (first_char < 0x80)
			return 1;
		if (!(first_char & 0x20))
			return 2;
		if (!(first_char & 0x10))
			return 3;
		if (!(first_char & 0x08))
			return 4;
		if (!(first_char & 0x04))
			return 5;
		return 6;
	}
	static inline data_t UTF8ToLatin1Char(const_data_ptr_t ptr) {
		auto len = GetUTF8ByteLength(*ptr);
		if (len == 1) {
			return *ptr;
		}
		uint32_t res = static_cast<data_t>(*ptr & (0xff >> (len + 1))) << ((len - 1) * 6);
		while (--len) {
			res |= (*(++ptr) - 0x80) << ((len - 1) * 6);
		}
		// TODO: Throw exception instead if character can't be encoded?
		return res > 0xff ? '?' : static_cast<data_t>(res);
	}

	// Convert UTF-8 to ISO-8859-1
	// out must be at least the size of in
	static void UTF8ToLatin1Buffer(const_data_ptr_t in, data_ptr_t out) {
		while (*in) {
			*out++ = UTF8ToLatin1Char(in);
		}
		*out = 0;
	}

	// convert ISO-8859-1 to UTF-8
	// mind = blown
	// out must be at least 2x the size of in
	static idx_t LatinToUTF8Buffer(const_data_ptr_t in, data_ptr_t out) {
		idx_t len = 0;
		while (*in) {
			if (*in < 128) {
				*out++ = *in++;
				len += 1;
			} else {
				*out++ = 0xc2 + (*in > 0xbf);
				*out++ = (*in++ & 0x3f) + 0x80;
				len += 2;
			}
		}
		return len;
	}
};

//======================================================================================================================
// Misc helpers
//======================================================================================================================
// Days since 1970-01-01 of a proleptic Gregorian date
int32_t DaysFromCivil(int64_t y, int64_t m, int64_t d) {
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const int64_t yoe = y - era * 400;
	const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return static_cast<int32_t>(era * 146097 + doe - 719468);
}

bool IsLeapYear(int64_t y) {
	return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

//! Parses an XBase date (YYYYMMDD)
date_t ParseXBaseDate(const char *value) {
	int64_t parts[3] = {0, 0, 0};
	const int widths[3] = {4, 2, 2};
	idx_t pos = 0;
	for (int p = 0; p < 3; p++) {
		for (int i = 0; i < widths[p]; i++) {
			const auto c = value ? value[pos] : '\0';
			if (c < '0' || c > '9') {
				throw ConversionException("Invalid date value in DBF file: \"%s\", expected format is YYYYMMDD",
				                          value ? value : "");
			}
			parts[p] = parts[p] * 10 + (c - '0');
			pos++;
		}
	}
	static constexpr int64_t DAYS_IN_MONTH[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	const auto year = parts[0];
	const auto month = parts[1];
	const auto day = parts[2];
	if (month < 1 || month > 12 || day < 1 ||
	    day > DAYS_IN_MONTH[month - 1] + ((month == 2 && IsLeapYear(year)) ? 1 : 0)) {
		throw ConversionException("Invalid date value in DBF file: \"%s\"", value);
	}
	date_t result;
	result.days = DaysFromCivil(year, month, day);
	return result;
}

bool IsValidUTF8(const char *data, idx_t len) {
	try {
		cxx::ValidateUTF8(std::string_view(data, len));
		return true;
	} catch (std::exception &) {
		return false;
	}
}

//======================================================================================================================
// File System Hooks
//======================================================================================================================
// shapelib only uses `userData` (the file system) while it opens files, so it may point at a file system handle that
// is only valid for the duration of the callback opening them. The file handles themselves stay valid across callbacks.
SAFile DuckDBShapefileOpen(void *userData, const char *filename, const char *access_mode) {
	try {
		auto &fs = *static_cast<cxx::FileSystem *>(userData);
		const string mode = access_mode ? access_mode : "rb";
		vector<cxx::FileFlags> flags;
		if (mode.find('w') != string::npos) {
			flags = {cxx::FileFlags::WRITE, cxx::FileFlags::FILE_CREATE_NEW};
			if (mode.find('+') != string::npos) {
				flags.push_back(cxx::FileFlags::READ);
			}
		} else if (mode.find('+') != string::npos) {
			flags = {cxx::FileFlags::READ, cxx::FileFlags::WRITE};
		} else {
			flags = {cxx::FileFlags::READ};
		}
		auto handle = new cxx::FileHandle(fs.OpenFile(filename, flags));
		return reinterpret_cast<SAFile>(handle);
	} catch (...) {
		return nullptr;
	}
}

SAOffset DuckDBShapefileRead(void *p, SAOffset size, SAOffset nmemb, SAFile file) {
	try {
		if (size == 0) {
			return 0;
		}
		const auto handle = reinterpret_cast<cxx::FileHandle *>(file);
		const idx_t total = size * nmemb;
		idx_t read = 0;
		while (read < total) {
			const auto n = handle->Read(static_cast<char *>(p) + read, total - read);
			if (n == 0) {
				break;
			}
			read += n;
		}
		return read / size;
	} catch (...) {
		return 0;
	}
}

SAOffset DuckDBShapefileWrite(const void *p, SAOffset size, SAOffset nmemb, SAFile file) {
	try {
		if (size == 0) {
			return 0;
		}
		const auto handle = reinterpret_cast<cxx::FileHandle *>(file);
		const auto written_bytes = handle->Write(p, size * nmemb);
		return written_bytes / size;
	} catch (...) {
		return 0;
	}
}

SAOffset DuckDBShapefileSeek(SAFile file, SAOffset offset, int whence) {
	try {
		const auto handle = reinterpret_cast<cxx::FileHandle *>(file);
		switch (whence) {
		case SEEK_SET:
			handle->Seek(offset);
			break;
		case SEEK_CUR:
			handle->Seek(handle->Tell() + offset);
			break;
		case SEEK_END:
			handle->Seek(handle->Size() + offset);
			break;
		default:
			return static_cast<SAOffset>(-1);
		}
		return 0;
	} catch (...) {
		return static_cast<SAOffset>(-1);
	}
}

SAOffset DuckDBShapefileTell(SAFile file) {
	try {
		const auto handle = reinterpret_cast<cxx::FileHandle *>(file);
		return handle->Tell();
	} catch (...) {
		return static_cast<SAOffset>(-1);
	}
}

int DuckDBShapefileFlush(SAFile file) {
	try {
		const auto handle = reinterpret_cast<cxx::FileHandle *>(file);
		handle->Sync();
		return 0;
	} catch (...) {
		return -1;
	}
}

int DuckDBShapefileClose(SAFile file) {
	const auto handle = reinterpret_cast<cxx::FileHandle *>(file);
	int result = 0;
	try {
		handle->Close();
	} catch (...) {
		result = -1;
	}
	delete handle;
	return result;
}

int DuckDBShapefileRemove(void *userData, const char *filename) {
	try {
		auto &fs = *static_cast<cxx::FileSystem *>(userData);
		const auto stat = fs.Stat(filename);
		if (!stat) {
			return -1;
		}
		if (stat->GetType() == cxx::FileType::DIRECTORY) {
			fs.RemoveDirectory(filename);
		} else {
			fs.Remove(filename);
		}
		return 0;
	} catch (...) {
		return -1;
	}
}

void DuckDBShapefileError(const char *message) {
	// shapelib is not exception safe, so we cannot throw here: report to stderr as before
	fprintf(stderr, "%s\n", message);
}

SAHooks GetDuckDBHooks(cxx::FileSystem &fs) {
	SAHooks hooks;
	hooks.FOpen = DuckDBShapefileOpen;
	hooks.FRead = DuckDBShapefileRead;
	hooks.FWrite = DuckDBShapefileWrite;
	hooks.FSeek = DuckDBShapefileSeek;
	hooks.FTell = DuckDBShapefileTell;
	hooks.FFlush = DuckDBShapefileFlush;
	hooks.FClose = DuckDBShapefileClose;
	hooks.Remove = DuckDBShapefileRemove;

	hooks.Error = DuckDBShapefileError;
	hooks.Atof = std::atof;
	hooks.userData = &fs;
	return hooks;
}

DBFHandlePtr OpenDBFFile(cxx::FileSystem &fs, const string &filename) {
	const auto hooks = GetDuckDBHooks(fs);
	const auto handle = DBFOpenLL(filename.c_str(), "rb", &hooks);

	if (!handle) {
		throw IOException("Failed to open DBF file %s", filename.c_str());
	}

	return DBFHandlePtr(handle);
}

SHPHandlePtr OpenSHPFile(cxx::FileSystem &fs, const string &filename) {
	const auto hooks = GetDuckDBHooks(fs);
	const auto handle = SHPOpenLL(filename.c_str(), "rb", &hooks);
	if (!handle) {
		throw IOException("Failed to open SHP file %s", filename);
	}
	return SHPHandlePtr(handle);
}

//! Reads the first line of a small text file
string ReadFirstLine(cxx::FileSystem &fs, const string &path) {
	auto handle = fs.OpenFile(path, {cxx::FileFlags::READ});
	string result;
	char buffer[256];
	while (true) {
		const auto n = handle.Read(buffer, sizeof(buffer));
		if (n == 0) {
			break;
		}
		result.append(buffer, n);
		const auto newline = result.find('\n');
		if (newline != string::npos) {
			result.resize(newline);
			break;
		}
		if (result.size() > 4096) {
			break;
		}
	}
	StringUtil::Trim(result);
	return result;
}

//######################################################################################################################
// Table Functions
//######################################################################################################################

//======================================================================================================================
// ST_ReadSHP
//======================================================================================================================
//
// TODO: This does not handle Z and M values
// TODO: also double check error reporting
//
struct ST_ReadSHP {

	//------------------------------------------------------------------------------------------------------------------
	// Bind
	//------------------------------------------------------------------------------------------------------------------
	struct ShapefileBindData {
		string file_name;
		int shape_count = 0;
		int shape_type = 0;
		double min_bound[4] = {0, 0, 0, 0};
		double max_bound[4] = {0, 0, 0, 0};
		AttributeEncoding attribute_encoding = AttributeEncoding::LATIN1;
		vector<LogicalType> attribute_types;
	};

	static AttributeEncoding ParseEncoding(const Value &value) {
		if (value.IsNull()) {
			throw InvalidInputException("Invalid encoding NULL");
		}
		const auto encoding = StringUtil::Lower(StringValue::Get(value));
		if (encoding == "utf-8") {
			return AttributeEncoding::UTF8;
		}
		if (encoding == "iso-8859-1") {
			return AttributeEncoding::LATIN1;
		}
		if (encoding == "blob") {
			return AttributeEncoding::BLOB;
		}
		throw InvalidInputException("Invalid encoding %s", encoding.c_str());
	}

	static void Bind(cxx::TableFunction::BindInput &input) {
		auto &factory = input.GetContext().GetFactory();
		CurrentFactoryGuard guard(&factory);
		auto fs = input.GetContext().GetFileSystem();

		const auto file_value = Value::FromCxx(input.GetConstantArgument(0));
		if (file_value.IsNull()) {
			throw InvalidInputException("ST_ReadSHP: the file name must not be NULL");
		}
		ShapefileBindData result;
		result.file_name = StringValue::Get(file_value);
		const auto &file_name = result.file_name;

		auto shp_handle = OpenSHPFile(fs, file_name);

		// Get info about the geometry
		SHPGetInfo(shp_handle.get(), &result.shape_count, &result.shape_type, result.min_bound, result.max_bound);

		// Ensure we have a supported shape type
		auto valid_types = {SHPT_NULL, SHPT_POINT, SHPT_ARC, SHPT_POLYGON, SHPT_MULTIPOINT};
		bool is_valid_type = false;
		for (auto type : valid_types) {
			if (result.shape_type == type) {
				is_valid_type = true;
				break;
			}
		}
		if (!is_valid_type) {
			throw InvalidInputException("Invalid shape type %d", result.shape_type);
		}

		auto base_name = file_name.substr(0, file_name.find_last_of('.'));

		// A standards compliant shapefile should use ISO-8859-1 encoding for attributes, but it can be overridden
		// by a .cpg file. So check if there is a .cpg file, if so use that to determine the encoding
		auto cpg_file = base_name + ".cpg";
		if (fs.Exists(cpg_file)) {
			auto cpg_type = StringUtil::Lower(ReadFirstLine(fs, cpg_file));
			if (cpg_type == "utf-8") {
				result.attribute_encoding = AttributeEncoding::UTF8;
			} else if (cpg_type == "iso-8859-1") {
				result.attribute_encoding = AttributeEncoding::LATIN1;
			} else {
				// Otherwise, parse as blob
				result.attribute_encoding = AttributeEncoding::BLOB;
			}
		}

		// An explicit encoding option overrides the .cpg file
		if (auto encoding_idx = input.FindArg("encoding")) {
			if (auto encoding = input.TryGetConstantArgument(*encoding_idx)) {
				result.attribute_encoding = ParseEncoding(Value::FromCxx(*encoding));
			}
		}

		// Get info about the attributes
		// Remove file extension and replace with .dbf
		auto dbf_handle = OpenDBFFile(fs, base_name + ".dbf");

		// Then return the attributes
		vector<string> names;
		vector<LogicalType> return_types;
		auto field_count = DBFGetFieldCount(dbf_handle.get());
		char field_name[12]; // Max field name length is 11 + null terminator
		int field_width = 0;
		int field_precision = 0;
		memset(field_name, 0, sizeof(field_name));

		for (int i = 0; i < field_count; i++) {
			auto field_type = DBFGetFieldInfo(dbf_handle.get(), i, field_name, &field_width, &field_precision);

			LogicalType type;
			switch (field_type) {
			case FTString:
				type = result.attribute_encoding == AttributeEncoding::BLOB ? LogicalType::BLOB : LogicalType::VARCHAR;
				break;
			case FTInteger:
				type = LogicalType::INTEGER;
				break;
			case FTDouble:
				if (field_precision == 0 && field_width < 19) {
					type = LogicalType::BIGINT;
				} else {
					type = LogicalType::DOUBLE;
				}
				break;
			case FTDate:
				// Dates are stored as 8-char strings
				// YYYYMMDD
				type = LogicalType::DATE;
				break;
			case FTLogical:
				type = LogicalType::BOOLEAN;
				break;
			default:
				throw InvalidInputException("DBF field type %d not supported", static_cast<int>(field_type));
			}
			names.emplace_back(field_name);
			return_types.push_back(type);
			result.attribute_types.push_back(type);
		}

		// Always return geometry last
		return_types.push_back(LogicalType::GEOMETRY());
		names.emplace_back("geom");

		// Deduplicate field names if necessary
		for (size_t i = 0; i < names.size(); i++) {
			idx_t count = 1;
			for (size_t j = i + 1; j < names.size(); j++) {
				if (names[i] == names[j]) {
					names[j] = names[j] + "_" + std::to_string(count++);
				}
			}
		}

		for (idx_t i = 0; i < names.size(); i++) {
			input.AddResultColumn(names[i], return_types[i].ToCxx(factory));
		}

		// This is the number of shapes in the file: one row per record
		input.SetCardinality(static_cast<idx_t>(MaxValue(result.shape_count, 0)), true);
		input.SetBindData<ShapefileBindData>(std::move(result));
	}

	//------------------------------------------------------------------------------------------------------------------
	// Init Global
	//------------------------------------------------------------------------------------------------------------------
	struct ShapefileGlobalState {
		atomic<int> shape_idx {0};
		SHPHandlePtr shp_handle;
		DBFHandlePtr dbf_handle;
		ArenaAllocator arena;

		ShapefileGlobalState(cxx::FileSystem &fs, const string &file_name) {
			shp_handle = OpenSHPFile(fs, file_name);

			// Remove file extension and replace with .dbf
			auto dot_idx = file_name.find_last_of('.');
			auto base_name = file_name.substr(0, dot_idx);
			dbf_handle = OpenDBFFile(fs, base_name + ".dbf");
		}
	};

	static void InitGlobal(cxx::TableFunction::InitGlobalInput &input) {
		auto &bind_data = input.GetBindData<ShapefileBindData>();
		auto fs = input.GetContext().GetFileSystem();
		input.SetGlobalState<ShapefileGlobalState>(fs, bind_data.file_name);
	}

	//------------------------------------------------------------------------------------------------------------------
	// Geometry Conversion
	//------------------------------------------------------------------------------------------------------------------
	struct ConvertPoint {
		static void Convert(sgl::geometry &point, const SHPObjectPtr &shape, ArenaAllocator &arena) {

			// Create a point
			point.set_type(sgl::geometry_type::POINT);

			// Allocate memory for the vertex
			const auto vertex_mem = arena.AllocateAligned(sizeof(double) * 2);
			const auto vertex_ptr = reinterpret_cast<double *>(vertex_mem);

			// Set the vertex data
			vertex_ptr[0] = shape->padfX[0];
			vertex_ptr[1] = shape->padfY[0];

			point.set_vertex_array(vertex_mem, 1);
		}
	};

	struct ConvertLineString {
		static void Convert(sgl::geometry &line, const SHPObjectPtr &shape, ArenaAllocator &arena) {
			if (shape->nParts == 1) {
				// Create a line
				line.set_type(sgl::geometry_type::LINESTRING);

				// Allocate memory for the vertices
				const auto vertex_mem = arena.AllocateAligned(sizeof(double) * 2 * shape->nVertices);
				const auto vertex_ptr = reinterpret_cast<double *>(vertex_mem);

				// Set the vertex data
				for (int i = 0; i < shape->nVertices; i++) {
					vertex_ptr[i * 2] = shape->padfX[i];
					vertex_ptr[i * 2 + 1] = shape->padfY[i];
				}
				line.set_vertex_array(vertex_mem, shape->nVertices);

				// Return the line
				return;
			}

			// Else, create a multi-line
			line.set_type(sgl::geometry_type::MULTI_LINESTRING);

			auto start = shape->panPartStart[0];
			for (int i = 0; i < shape->nParts; i++) {
				const auto end = i == shape->nParts - 1 ? shape->nVertices : shape->panPartStart[i + 1];
				const auto line_size = end - start;

				// Allocate a new line
				const auto line_mem = arena.AllocateAligned(sizeof(sgl::geometry));
				const auto line_ptr = new (line_mem) sgl::geometry(sgl::geometry_type::LINESTRING, false, false);

				// Allocate memory for the vertices
				const auto vertex_mem = arena.AllocateAligned(sizeof(double) * 2 * line_size);
				const auto vertex_ptr = reinterpret_cast<double *>(vertex_mem);

				for (int j = 0; j < line_size; j++) {
					const auto offset = start + j;

					vertex_ptr[j * 2] = shape->padfX[offset];
					vertex_ptr[j * 2 + 1] = shape->padfY[offset];
				}

				// Set the vertex data and append to the multi-line
				line_ptr->set_vertex_array(vertex_mem, line_size);
				line.append_part(line_ptr);

				start = end;
			}
		}
	};

	struct ConvertPolygon {
		static void Convert(sgl::geometry &poly, const SHPObjectPtr &shape, ArenaAllocator &arena) {
			// First off, check if there are more than one polygon.
			// Each polygon is identified by a part with clockwise winding order
			// we calculate the winding order by checking the sign of the area
			vector<int> polygon_part_starts;
			for (int i = 0; i < shape->nParts; i++) {
				const auto start = shape->panPartStart[i];
				const auto end = i == shape->nParts - 1 ? shape->nVertices : shape->panPartStart[i + 1];
				double area = 0;
				for (int j = start; j < end - 1; j++) {
					area += (shape->padfX[j] * shape->padfY[j + 1]) - (shape->padfX[j + 1] * shape->padfY[j]);
				}
				if (area < 0) {
					polygon_part_starts.push_back(i);
				}
			}

			if (polygon_part_starts.size() < 2) {
				// Single polygon, every part is an interior ring
				// Even if the polygon is counter-clockwise (which should not happen for shapefiles).
				// we still fall back and convert it to a single polygon.
				poly.set_type(sgl::geometry_type::POLYGON);

				auto start = shape->panPartStart[0];
				for (int i = 0; i < shape->nParts; i++) {
					const auto end = i == shape->nParts - 1 ? shape->nVertices : shape->panPartStart[i + 1];

					const auto ring_size = end - start;
					const auto ring_mem = arena.AllocateAligned(sizeof(sgl::geometry));
					const auto ring = new (ring_mem) sgl::geometry(sgl::geometry_type::LINESTRING, false, false);

					const auto vertex_mem = arena.AllocateAligned(sizeof(double) * 2 * ring_size);
					const auto vertex_ptr = reinterpret_cast<double *>(vertex_mem);

					for (int j = 0; j < ring_size; j++) {
						const auto offset = start + j;
						vertex_ptr[j * 2] = shape->padfX[offset];
						vertex_ptr[j * 2 + 1] = shape->padfY[offset];
					}

					ring->set_vertex_array(vertex_mem, ring_size);
					poly.append_part(ring);

					start = end;
				}

				return;
			}

			// Else, MultiPolygon
			poly.set_type(sgl::geometry_type::MULTI_POLYGON);

			for (size_t polygon_idx = 0; polygon_idx < polygon_part_starts.size(); polygon_idx++) {
				const auto part_start = polygon_part_starts[polygon_idx];
				const auto part_end = polygon_idx == polygon_part_starts.size() - 1
				                          ? shape->nParts
				                          : polygon_part_starts[polygon_idx + 1];

				const auto poly_mem = arena.AllocateAligned(sizeof(sgl::geometry));
				const auto poly_ptr = new (poly_mem) sgl::geometry(sgl::geometry_type::POLYGON, false, false);

				for (auto ring_idx = part_start; ring_idx < part_end; ring_idx++) {
					const auto start = shape->panPartStart[ring_idx];
					const auto end =
					    ring_idx == shape->nParts - 1 ? shape->nVertices : shape->panPartStart[ring_idx + 1];
					const auto ring_size = end - start;

					const auto ring_mem = arena.AllocateAligned(sizeof(sgl::geometry));
					const auto ring_ptr = new (ring_mem) sgl::geometry(sgl::geometry_type::LINESTRING, false, false);

					const auto vertex_mem = arena.AllocateAligned(sizeof(double) * 2 * ring_size);
					const auto vertex_ptr = reinterpret_cast<double *>(vertex_mem);

					for (int j = 0; j < ring_size; j++) {
						const auto offset = start + j;
						vertex_ptr[j * 2] = shape->padfX[offset];
						vertex_ptr[j * 2 + 1] = shape->padfY[offset];
					}

					ring_ptr->set_vertex_array(vertex_mem, ring_size);
					poly_ptr->append_part(ring_ptr);
				}

				poly.append_part(poly_ptr);
			}
		}
	};

	struct ConvertMultiPoint {
		static void Convert(sgl::geometry &mpoint, const SHPObjectPtr &shape, ArenaAllocator &arena) {
			mpoint.set_type(sgl::geometry_type::MULTI_POINT);

			for (int i = 0; i < shape->nVertices; i++) {
				const auto point_mem = arena.AllocateAligned(sizeof(sgl::geometry));
				const auto point_ptr = new (point_mem) sgl::geometry(sgl::geometry_type::POINT, false, false);

				const auto vertex_mem = arena.AllocateAligned(sizeof(double) * 2);
				const auto vertex_ptr = reinterpret_cast<double *>(vertex_mem);

				vertex_ptr[0] = shape->padfX[i];
				vertex_ptr[1] = shape->padfY[i];

				point_ptr->set_vertex_array(vertex_mem, 1);
				mpoint.append_part(point_ptr);
			}
		}
	};

	template <class OP>
	static void ConvertGeomLoop(Vector &result, int record_start, idx_t count, SHPHandle &shp_handle,
	                            ArenaAllocator &arena) {
		for (idx_t result_idx = 0; result_idx < count; result_idx++) {
			const auto record_idx = record_start++;
			auto shape = SHPObjectPtr(SHPReadObject(shp_handle, record_idx));
			if (!shape) {
				throw IOException("Failed to read shape record %d", record_idx);
			}
			if (shape->nSHPType == SHPT_NULL) {
				FlatVector::SetNull(result, result_idx, true);
				continue;
			}

			// TODO: Handle Z and M
			sgl::geometry geom;
			OP::Convert(geom, shape, arena);

			// Serialize into a blob
			const auto size = Serde::GetRequiredSize(geom);
			auto blob = StringVector::EmptyString(result, size);
			Serde::Serialize(geom, blob.GetDataWriteable(), size);
			blob.Finalize();

			// Set the blob in the result vector
			FlatVector::GetDataMutable<string_t>(result)[result_idx] = blob;
		}
	}

	static void ConvertGeometryVector(Vector &result, int record_start, idx_t count, SHPHandle shp_handle,
	                                  ArenaAllocator &arena, int geom_type) {
		switch (geom_type) {
		case SHPT_NULL:
			for (idx_t i = 0; i < count; i++) {
				FlatVector::SetNull(result, i, true);
			}
			break;
		case SHPT_POINT:
			ConvertGeomLoop<ConvertPoint>(result, record_start, count, shp_handle, arena);
			break;
		case SHPT_ARC:
			ConvertGeomLoop<ConvertLineString>(result, record_start, count, shp_handle, arena);
			break;
		case SHPT_POLYGON:
			ConvertGeomLoop<ConvertPolygon>(result, record_start, count, shp_handle, arena);
			break;
		case SHPT_MULTIPOINT:
			ConvertGeomLoop<ConvertMultiPoint>(result, record_start, count, shp_handle, arena);
			break;
		default:
			throw InvalidInputException("Shape type %d not supported", geom_type);
		}
	}

	//------------------------------------------------------------------------------------------------------------------
	// Attribute Conversion
	//------------------------------------------------------------------------------------------------------------------

	struct ConvertBlobAttribute {
		using TYPE = string_t;
		static string_t Convert(Vector &result, DBFHandle dbf_handle, int record_idx, int field_idx) {
			auto value = DBFReadStringAttribute(dbf_handle, record_idx, field_idx);
			return StringVector::AddString(result, const_char_ptr_cast(value));
		}
	};

	struct ConvertIntegerAttribute {
		using TYPE = int32_t;
		static int32_t Convert(Vector &, DBFHandle dbf_handle, int record_idx, int field_idx) {
			return DBFReadIntegerAttribute(dbf_handle, record_idx, field_idx);
		}
	};

	struct ConvertBigIntAttribute {
		using TYPE = int64_t;
		static int64_t Convert(Vector &, DBFHandle dbf_handle, int record_idx, int field_idx) {
			return static_cast<int64_t>(DBFReadDoubleAttribute(dbf_handle, record_idx, field_idx));
		}
	};

	struct ConvertDoubleAttribute {
		using TYPE = double;
		static double Convert(Vector &, DBFHandle dbf_handle, int record_idx, int field_idx) {
			return DBFReadDoubleAttribute(dbf_handle, record_idx, field_idx);
		}
	};

	struct ConvertDateAttribute {
		using TYPE = date_t;
		static date_t Convert(Vector &, DBFHandle dbf_handle, int record_idx, int field_idx) {
			// XBase stores dates as 8-char strings (without separators)
			return ParseXBaseDate(DBFReadStringAttribute(dbf_handle, record_idx, field_idx));
		}
	};

	struct ConvertBooleanAttribute {
		using TYPE = bool;
		static bool Convert(Vector &result, DBFHandle dbf_handle, int record_idx, int field_idx) {
			const auto value = DBFReadLogicalAttribute(dbf_handle, record_idx, field_idx);
			return value && *value == 'T';
		}
	};

	template <class OP>
	static void ConvertAttributeLoop(Vector &result, int record_start, idx_t count, DBFHandle dbf_handle,
	                                 int field_idx) {
		int record_idx = record_start;
		for (idx_t row_idx = 0; row_idx < count; row_idx++) {
			if (DBFIsAttributeNULL(dbf_handle, record_idx, field_idx)) {
				FlatVector::SetNull(result, row_idx, true);
			} else {
				FlatVector::GetDataMutable<typename OP::TYPE>(result)[row_idx] =
				    OP::Convert(result, dbf_handle, record_idx, field_idx);
			}
			record_idx++;
		}
	}

	static void ConvertStringAttributeLoop(Vector &result, int record_start, idx_t count, DBFHandle dbf_handle,
	                                       int field_idx, AttributeEncoding attribute_encoding) {
		int record_idx = record_start;
		vector<data_t> conversion_buffer;
		for (idx_t row_idx = 0; row_idx < count; row_idx++) {
			if (DBFIsAttributeNULL(dbf_handle, record_idx, field_idx)) {
				FlatVector::SetNull(result, row_idx, true);
			} else {
				auto string_bytes = DBFReadStringAttribute(dbf_handle, record_idx, field_idx);
				string_t result_str = {};
				if (attribute_encoding == AttributeEncoding::LATIN1) {
					conversion_buffer.resize(strlen(string_bytes) * 2 + 1); // worst case (all non-ascii chars)
					auto out_len =
					    EncodingUtil::LatinToUTF8Buffer(const_data_ptr_cast(string_bytes), conversion_buffer.data());
					result_str =
					    StringVector::AddString(result, const_char_ptr_cast(conversion_buffer.data()), out_len);
				} else {
					result_str = StringVector::AddString(result, const_char_ptr_cast(string_bytes));
				}
				if (!IsValidUTF8(result_str.GetDataUnsafe(), result_str.GetSize())) {
					throw InvalidInputException("Could not decode VARCHAR field as valid UTF-8, try passing "
					                            "encoding='blob' to skip decoding of string attributes");
				}
				FlatVector::GetDataMutable<string_t>(result)[row_idx] = result_str;
			}
			record_idx++;
		}
	}

	static void ConvertAttributeVector(Vector &result, int record_start, idx_t count, DBFHandle dbf_handle,
	                                   int field_idx, AttributeEncoding attribute_encoding) {
		switch (result.GetType().id()) {
		case LogicalTypeId::BLOB:
			ConvertAttributeLoop<ConvertBlobAttribute>(result, record_start, count, dbf_handle, field_idx);
			break;
		case LogicalTypeId::VARCHAR:
			ConvertStringAttributeLoop(result, record_start, count, dbf_handle, field_idx, attribute_encoding);
			break;
		case LogicalTypeId::INTEGER:
			ConvertAttributeLoop<ConvertIntegerAttribute>(result, record_start, count, dbf_handle, field_idx);
			break;
		case LogicalTypeId::BIGINT:
			ConvertAttributeLoop<ConvertBigIntAttribute>(result, record_start, count, dbf_handle, field_idx);
			break;
		case LogicalTypeId::DOUBLE:
			ConvertAttributeLoop<ConvertDoubleAttribute>(result, record_start, count, dbf_handle, field_idx);
			break;
		case LogicalTypeId::DATE:
			ConvertAttributeLoop<ConvertDateAttribute>(result, record_start, count, dbf_handle, field_idx);
			break;
		case LogicalTypeId::BOOLEAN:
			ConvertAttributeLoop<ConvertBooleanAttribute>(result, record_start, count, dbf_handle, field_idx);
			break;
		default:
			throw InvalidInputException("Attribute type %s not supported", result.GetType().ToString());
		}
	}

	//------------------------------------------------------------------------------------------------------------------
	// Execute
	//------------------------------------------------------------------------------------------------------------------

	static void Execute(cxx::TableFunction::ExecInput &input) {
		auto &factory = input.GetContext().GetFactory();
		CurrentFactoryGuard guard(&factory);
		auto &bind_data = input.GetBindData<ShapefileBindData>();
		auto &gstate = input.GetGlobalState<ShapefileGlobalState>();

		DataChunk output;
		output.InitializeOutput(input.GetOutputChunk());

		// Reset the buffer allocator
		gstate.arena.Reset();

		// Calculate how many record we can fit in the output
		const auto record_start = gstate.shape_idx.load();
		const auto max_rows = static_cast<int>(MinValue<idx_t>(output.GetCapacity(), STANDARD_VECTOR_SIZE));
		const auto output_size = std::min<int>(max_rows, bind_data.shape_count - record_start);
		if (output_size <= 0) {
			return;
		}
		const auto geom_col_idx = bind_data.attribute_types.size();
		for (idx_t col_idx = 0; col_idx < output.ColumnCount(); col_idx++) {

			// Projected column indices
			const auto projected_col_idx = input.GetColumnIndex(col_idx);
			if (cxx::TableFunction::IsVirtualColumn(projected_col_idx)) {
				// Only the row count is needed (e.g. count(*))
				continue;
			}

			auto &col_vec = output.data[col_idx];
			if (projected_col_idx == geom_col_idx) {
				ConvertGeometryVector(col_vec, record_start, static_cast<idx_t>(output_size), gstate.shp_handle.get(),
				                      gstate.arena, bind_data.shape_type);
			} else {
				// The geometry is always last, so we can use the projected column index directly
				const auto field_idx = static_cast<int>(projected_col_idx);
				ConvertAttributeVector(col_vec, record_start, static_cast<idx_t>(output_size),
				                       gstate.dbf_handle.get(), field_idx, bind_data.attribute_encoding);
			}
		}
		// Update the shape index
		gstate.shape_idx += output_size;

		// Set the cardinality of the output
		output.SetCardinality(static_cast<idx_t>(output_size));
		output.FinalizeOutput();
	}

	//------------------------------------------------------------------------------------------------------------------
	// Progress and Replacement Scans
	//------------------------------------------------------------------------------------------------------------------

	static void GetProgress(cxx::TableFunction::ProgressInput &input) {
		auto gstate = input.TryGetGlobalState<ShapefileGlobalState>();
		auto &bind_data = input.GetBindData<ShapefileBindData>();
		if (!gstate || bind_data.shape_count <= 0) {
			return;
		}
		input.SetProgress(static_cast<double>(gstate->shape_idx.load()) / static_cast<double>(bind_data.shape_count));
	}

	static void GetReplacementScan(cxx::ReplacementScan::Input &input) {
		const auto name = input.GetName();
		if (name.GetPartCount() != 1) {
			return;
		}
		const string table_name(name.GetName());
		// Check if the table name ends with .shp
		if (!StringUtil::EndsWith(StringUtil::Lower(table_name), ".shp")) {
			return;
		}
		auto &factory = input.GetContext().GetFactory();
		input.SetFunctionName("ST_ReadSHP");
		input.AddArgument(Value(table_name).ToCxx(factory));
	}

	//------------------------------------------------------------------------------------------------------------------
	// Register
	//------------------------------------------------------------------------------------------------------------------
	static void Register(ExtensionLoader &loader) {
		auto &factory = loader.GetFactory();
		const auto varchar = LogicalType(LogicalType::VARCHAR).ToCxx(factory);

		auto read_func = cxx::TableFunction::Create(factory);
		read_func.SetName("ST_ReadSHP");
		read_func.WithSignature([&](cxx::FunctionSignature &sig) {
			sig.AddParameter("file_name", varchar);
			sig.AddTypedKwarg("options", "encoding", varchar);
		});
		read_func.SetBindCallback(Bind);
		read_func.SetInitGlobalCallback(InitGlobal);
		read_func.SetExecCallback(Execute);
		read_func.SetProgressCallback(GetProgress);
		read_func.SetProjectionPushdown(true);
		read_func.AddVirtualColumn(cxx::TableFunction::VirtualColumn::EMPTY);
		read_func.GetDocs().SetDescription("Read a Shapefile without relying on the GDAL library");
		loader.GetExtension().Register(read_func);

		// Replacement scan
		auto scan = cxx::ReplacementScan::Create(factory);
		scan.SetCallback(GetReplacementScan);
		loader.GetExtension().Register(scan);
	}
};

//======================================================================================================================
// shapefile_meta
//======================================================================================================================
//
// TODO: This is a bit messy, rework
//

struct ShapeTypeEntry {
	int shp_type;
	const char *shp_name;
};

constexpr ShapeTypeEntry shape_type_map[] = {
    {SHPT_NULL, "NULL"},
    {SHPT_POINT, "POINT"},
    {SHPT_ARC, "LINESTRING"},
    {SHPT_POLYGON, "POLYGON"},
    {SHPT_MULTIPOINT, "MULTIPOINT"},
    {SHPT_POINTZ, "POINTZ"},
    {SHPT_ARCZ, "LINESTRINGZ"},
    {SHPT_POLYGONZ, "POLYGONZ"},
    {SHPT_MULTIPOINTZ, "MULTIPOINTZ"},
    {SHPT_POINTM, "POINTM"},
    {SHPT_ARCM, "LINESTRINGM"},
    {SHPT_POLYGONM, "POLYGONM"},
    {SHPT_MULTIPOINTM, "MULTIPOINTM"},
    {SHPT_MULTIPATCH, "MULTIPATCH"},
};

struct Shapefile_Meta {

	struct ShapeFileMetaBindData {
		vector<string> files;
	};

	static LogicalType ShapeTypeEnum() {
		vector<string> members;
		for (auto &entry : shape_type_map) {
			members.emplace_back(entry.shp_name);
		}
		return GeoTypes::CreateEnumType("SHAPE_TYPE", members);
	}

	static void Bind(cxx::TableFunction::BindInput &input) {
		auto &factory = input.GetContext().GetFactory();
		CurrentFactoryGuard guard(&factory);
		auto fs = input.GetContext().GetFileSystem();

		ShapeFileMetaBindData result;

		// Expand the path, or every path of a list, as a glob (no match is not an error)
		vector<string> patterns;
		const auto path_value = Value::FromCxx(input.GetConstantArgument(0));
		if (path_value.type().id() == LogicalTypeId::LIST) {
			for (auto &child : ListValue::GetChildren(path_value)) {
				if (child.IsNull()) {
					throw InvalidInputException("shapefile_meta: the file list must not contain NULL");
				}
				patterns.push_back(StringValue::Get(child));
			}
		} else if (!path_value.IsNull()) {
			patterns.push_back(StringValue::Get(path_value));
		} else {
			throw InvalidInputException("shapefile_meta: the file name must not be NULL");
		}

		for (auto &pattern : patterns) {
			auto matches = fs.Glob(pattern);
			std::sort(matches.begin(), matches.end());
			for (auto &file : matches) {
				if (StringUtil::EndsWith(StringUtil::Lower(file), ".shp")) {
					result.files.push_back(file);
				}
			}
		}

		input.AddResultColumn("name", LogicalType(LogicalType::VARCHAR).ToCxx(factory));
		input.AddResultColumn("shape_type", ShapeTypeEnum().ToCxx(factory));
		input.AddResultColumn("bounds", GeoTypes::BOX_2D().ToCxx(factory));
		input.AddResultColumn("count", LogicalType(LogicalType::INTEGER).ToCxx(factory));

		input.SetCardinality(result.files.size(), true);
		input.SetBindData<ShapeFileMetaBindData>(std::move(result));
	}

	struct ShapeFileMetaGlobalState {
		atomic<idx_t> current_file_idx {0};
	};

	static void InitGlobal(cxx::TableFunction::InitGlobalInput &input) {
		input.SetGlobalState<ShapeFileMetaGlobalState>();
	}

	static void Execute(cxx::TableFunction::ExecInput &input) {
		auto &factory = input.GetContext().GetFactory();
		CurrentFactoryGuard guard(&factory);
		auto &bind_data = input.GetBindData<ShapeFileMetaBindData>();
		auto &state = input.GetGlobalState<ShapeFileMetaGlobalState>();
		auto fs = input.GetContext().GetFileSystem();

		DataChunk output;
		output.InitializeOutput(input.GetOutputChunk());

		const auto current_file_idx = state.current_file_idx.load();
		auto output_count =
		    MinValue<idx_t>(MinValue<idx_t>(output.GetCapacity(), STANDARD_VECTOR_SIZE),
		                    bind_data.files.size() - current_file_idx);
		if (output_count == 0) {
			return;
		}

		auto &file_name_vector = output.data[0];
		auto file_name_data = FlatVector::GetDataMutable<string_t>(file_name_vector);
		auto &shape_type_vector = output.data[1];
		auto shape_type_data = FlatVector::GetDataMutable<uint8_t>(shape_type_vector);
		auto &bounds_vector = output.data[2];
		auto &bounds_vector_children = StructVector::GetEntries(bounds_vector);
		auto minx_data = FlatVector::GetDataMutable<double>(bounds_vector_children[0]);
		auto miny_data = FlatVector::GetDataMutable<double>(bounds_vector_children[1]);
		auto maxx_data = FlatVector::GetDataMutable<double>(bounds_vector_children[2]);
		auto maxy_data = FlatVector::GetDataMutable<double>(bounds_vector_children[3]);
		auto &record_count_vector = output.data[3];
		auto record_count_data = FlatVector::GetDataMutable<int32_t>(record_count_vector);

		for (idx_t out_idx = 0; out_idx < output_count; out_idx++) {
			auto &file = bind_data.files[current_file_idx + out_idx];

			auto shp_handle = OpenSHPFile(fs, file);

			double min_bound[4];
			double max_bound[4];
			int shape_type;
			int record_count;
			SHPGetInfo(shp_handle.get(), &record_count, &shape_type, min_bound, max_bound);
			file_name_data[out_idx] = StringVector::AddString(file_name_vector, file);
			shape_type_data[out_idx] = 0;
			for (size_t shape_type_idx = 0; shape_type_idx < sizeof(shape_type_map) / sizeof(ShapeTypeEntry);
			     shape_type_idx++) {
				if (shape_type_map[shape_type_idx].shp_type == shape_type) {
					shape_type_data[out_idx] = static_cast<uint8_t>(shape_type_idx);
					break;
				}
			}
			minx_data[out_idx] = min_bound[0];
			miny_data[out_idx] = min_bound[1];
			maxx_data[out_idx] = max_bound[0];
			maxy_data[out_idx] = max_bound[1];
			record_count_data[out_idx] = record_count;
		}

		state.current_file_idx += output_count;
		output.SetCardinality(output_count);
		output.FinalizeOutput();
	}

	static void GetProgress(cxx::TableFunction::ProgressInput &input) {
		auto state = input.TryGetGlobalState<ShapeFileMetaGlobalState>();
		auto &bind_data = input.GetBindData<ShapeFileMetaBindData>();
		if (!state || bind_data.files.empty()) {
			return;
		}
		input.SetProgress(static_cast<double>(state->current_file_idx.load()) /
		                  static_cast<double>(bind_data.files.size()));
	}

	static void Register(ExtensionLoader &loader) {
		auto &factory = loader.GetFactory();
		const LogicalType varchar(LogicalType::VARCHAR);
		// One overload for a single path or glob, one for a list of them
		for (auto &path_type : {varchar, LogicalType::LIST(varchar)}) {
			auto meta_func = cxx::TableFunction::Create(factory);
			meta_func.SetName("shapefile_meta");
			meta_func.WithSignature([&](cxx::FunctionSignature &sig) {
				sig.AddParameter("path", path_type.ToCxx(factory), cxx::FunctionParameterKind::POSITIONAL_ONLY);
			});
			meta_func.SetBindCallback(Bind);
			meta_func.SetInitGlobalCallback(InitGlobal);
			meta_func.SetExecCallback(Execute);
			meta_func.SetProgressCallback(GetProgress);
			loader.GetExtension().Register(meta_func);
		}
	}
};

} // namespace

//######################################################################################################################
// Module Registration
//######################################################################################################################

void RegisterShapefileModule(ExtensionLoader &loader) {
	ST_ReadSHP::Register(loader);
	Shapefile_Meta::Register(loader);
}

} // namespace spatial
