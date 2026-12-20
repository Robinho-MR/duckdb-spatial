// Spatial
#include "spatial/modules/gdal/gdal_module.hpp"
#include "spatial/util/function_builder.hpp"
#include "spatial/compat/compat_function.hpp"
#include "spatial/spatial_settings.hpp"
#include "spatial/modules/proj/proj_module.hpp"

#include <cerrno>
#include <random>
#include <utility>
#include <sys/stat.h>

// GDAL
#include "gdal.h"
#include "ogr_core.h"
#include "ogr_api.h"
#include "ogr_recordbatch.h"
#include "ogr_srs_api.h"
#include "ogrsf_frmts.h"
#include "cpl_string.h"
#include "cpl_error.h"
#include "cpl_vsi.h"
#include "cpl_vsi_error.h"
#include "cpl_vsi_virtual.h"

namespace spatial {
namespace {

//======================================================================================================================
// Helpers
//======================================================================================================================

//! A random version 4 UUID, as text (36 characters)
string GenerateUUIDString() {
	static auto *rng_lock = new std::mutex();
	static auto *rng = new std::mt19937_64(std::random_device {}());
	uint64_t hi;
	uint64_t lo;
	{
		lock_guard<std::mutex> guard(*rng_lock);
		hi = (*rng)();
		lo = (*rng)();
	}
	hi = (hi & 0xFFFFFFFFFFFF0FFFULL) | 0x0000000000004000ULL;
	lo = (lo & 0x3FFFFFFFFFFFFFFFULL) | 0x8000000000000000ULL;
	char buf[40];
	snprintf(buf, sizeof(buf), "%08x-%04x-%04x-%04x-%012llx", static_cast<uint32_t>(hi >> 32),
	         static_cast<uint32_t>((hi >> 16) & 0xFFFF), static_cast<uint32_t>(hi & 0xFFFF),
	         static_cast<uint32_t>(lo >> 48), static_cast<unsigned long long>(lo & 0xFFFFFFFFFFFFULL));
	return string(buf);
}

//! Whether `enable_external_access` is on for a context
bool ReadExternalAccess(const cxx::Context &context) {
	try {
		const auto option = context.GetConfig().TryGetOption("enable_external_access");
		if (!option || option->value.IsNull()) {
			return true;
		}
		return option->value.Get<bool>();
	} catch (std::exception &) {
		return true;
	}
}

//! The directory part of a path (without the trailing separator), or empty
string GetFileDirectory(const string &path) {
	const auto pos = path.find_last_of("/\\");
	if (pos == string::npos) {
		return string();
	}
	return path.substr(0, pos);
}

//! The file name without its directory and without its extension(s), as the engine's FileSystem::ExtractBaseName
string ExtractBaseName(const string &path) {
	const auto name = StringUtil::GetFileName(path);
	const auto dot = name.find('.');
	return dot == string::npos ? name : name.substr(0, dot);
}

//! The file name without its directory and its last extension
string GetFileStem(const string &path) {
	const auto name = StringUtil::GetFileName(path);
	const auto dot = name.rfind('.');
	if (dot == string::npos || dot == 0) {
		return name;
	}
	return name.substr(0, dot);
}

string JoinPath(const string &dir, const string &name) {
	if (dir.empty()) {
		return name;
	}
	return dir + "/" + name;
}

//! Parses a complete base-10 integer
bool TryParseInt32(const string &text, int32_t &result) {
	if (text.empty()) {
		return false;
	}
	char *end = nullptr;
	errno = 0;
	const auto value = strtoll(text.c_str(), &end, 10);
	if (errno != 0 || end == text.c_str() || *end != '\0' || value < NumericLimits<int32_t>::Minimum() ||
	    value > NumericLimits<int32_t>::Maximum()) {
		return false;
	}
	result = static_cast<int32_t>(value);
	return true;
}

//! A named argument of a table function call, if the call passed it
optional<Value> GetNamedArgument(cxx::FunctionBindInput &input, const string &name) {
	const auto idx = input.FindArg(name);
	if (!idx) {
		return std::nullopt;
	}
	return Value::FromCxx(input.GetConstantArgument(*idx));
}

Value VarcharOrNull(const char *str) {
	return str ? Value(string(str)) : Value(LogicalType(LogicalType::VARCHAR));
}

//======================================================================================================================
// GDAL Error Handling
//======================================================================================================================
// GDAL's internals are not exception-safe: throwing a C++ exception from a CPLErrorHandler (or a VSI callback) unwinds
// through GDAL's own C/C++ frames and leaks heap allocations that would otherwise be freed on the normal return path.
// Instead we install a non-throwing handler that just silences GDAL's default stderr output, and inspect GDAL's
// thread-local error state at our own call boundaries.

// Strip any /vsiduckdb-<uuid>/ prefix to make the error more readable when we print file paths.
string CleanGDALMessage(const char *raw_msg) {
	string msg = raw_msg ? raw_msg : "";
	static constexpr idx_t PREFIX_LENGTH = 11 + 36 + 1; // "/vsiduckdb-" + uuid + "/"
	auto path_pos = msg.find("/vsiduckdb-");
	while (path_pos != string::npos) {
		msg.erase(path_pos, PREFIX_LENGTH);
		path_pos = msg.find("/vsiduckdb-", path_pos);
	}
	return msg;
}

// Map GDAL's thread-local last-error state to a DuckDB exception and throw it. Call this only once a GDAL call has
// already reported failure through its return value. `fallback` is used when GDAL recorded no fresh failure of its own.
[[noreturn]] void ThrowGDALError(const string &fallback) {
	if (CPLGetLastErrorType() < CE_Failure) {
		CPLErrorReset();
		throw IOException(fallback);
	}

	const auto code = CPLGetLastErrorNo();

	auto msg = CleanGDALMessage(CPLGetLastErrorMsg());
	if (msg.empty()) {
		msg = fallback;
	}

	// Reset GDAL's error state before throwing so a recovered/stale error can't leak onto the next call on this thread.
	CPLErrorReset();

	switch (code) {
	case CPLE_NoWriteAccess:
		throw PermissionException(msg);
	case CPLE_UserInterrupt:
		throw InterruptException("Interrupted!");
	case CPLE_OutOfMemory:
		throw OutOfMemoryException(msg);
	case CPLE_NotSupported:
		throw NotImplementedException(msg);
	case CPLE_AssertionFailed:
	case CPLE_ObjectNull:
		throw InternalException(msg);
	case CPLE_IllegalArg:
		throw InvalidInputException(msg);
	case CPLE_AppDefined:
	case CPLE_HttpResponse:
	case CPLE_FileIO:
	case CPLE_OpenFailed:
	default:
		throw IOException(msg);
	}
}

// Run a DuckDB file system operation from within a GDAL VSI callback, converting any C++ exception into a VSI error plus
// the given error return value. Exceptions must never cross the C VSI boundary
template <class FUNC>
auto VSIGuard(FUNC &&func, decltype(std::declval<FUNC &>()()) error_value) -> decltype(std::declval<FUNC &>()()) {
	try {
		return func();
	} catch (std::exception &ex) {
		VSIError(VSIE_FileError, "%s", CleanGDALMessage(ex.what()).c_str());
		return error_value;
	} catch (...) {
		VSIError(VSIE_FileError, "Unknown error in GDAL VSI callback");
		return error_value;
	}
}

//======================================================================================================================
// GDAL FILE
//======================================================================================================================
class DuckDBFileHandle final : public VSIVirtualHandle {
public:
	explicit DuckDBFileHandle(cxx::FileHandle file_handle_p) : file_handle(std::move(file_handle_p)) {
	}

	vsi_l_offset Tell() override {
		return VSIGuard([&]() -> vsi_l_offset { return static_cast<vsi_l_offset>(file_handle.Tell()); },
		                static_cast<vsi_l_offset>(-1));
	}

	int Seek(vsi_l_offset nOffset, int nWhence) override {
		return VSIGuard(
		    [&]() -> int {
			    is_eof = false;
			    switch (nWhence) {
			    case SEEK_SET:
				    file_handle.Seek(static_cast<idx_t>(nOffset));
				    return 0;
			    case SEEK_CUR:
				    file_handle.Seek(file_handle.Tell() + static_cast<idx_t>(nOffset));
				    return 0;
			    case SEEK_END:
				    file_handle.Seek(file_handle.Size() + static_cast<idx_t>(nOffset));
				    return 0;
			    default:
				    return -1;
			    }
		    },
		    -1);
	}

	//! Reads up to `size` bytes; never throws
	size_t ReadBytes(void *buffer, size_t size) {
		auto bytes_data = static_cast<char *>(buffer);
		size_t bytes_left = size;
		try {
			while (bytes_left > 0) {
				const auto bytes_read = file_handle.Read(bytes_data, bytes_left);
				if (bytes_read == 0) {
					is_eof = true;
					break;
				}
				bytes_left -= bytes_read;
				bytes_data += bytes_read;
			}
		} catch (std::exception &ex) {
			// Never let the exception cross into GDAL (it is not exception-safe). A clean EOF is reported as EOF;
			// otherwise record a VSI error and return the partial count.
			bool at_end = false;
			try {
				at_end = file_handle.Tell() == file_handle.Size();
			} catch (...) {
			}
			if (at_end) {
				is_eof = true;
			} else {
				is_error = true;
				VSIError(VSIE_FileError, "%s", CleanGDALMessage(ex.what()).c_str());
			}
		} catch (...) {
			is_error = true;
			VSIError(VSIE_FileError, "Unknown error reading file");
		}
		return size - bytes_left;
	}

	//! Writes `size` bytes; never throws
	size_t WriteBytes(const void *buffer, size_t size) {
		try {
			return file_handle.Write(buffer, size);
		} catch (std::exception &ex) {
			VSIError(VSIE_FileError, "%s", CleanGDALMessage(ex.what()).c_str());
		} catch (...) {
			VSIError(VSIE_FileError, "Unknown error writing file");
		}
		return 0;
	}

#if GDAL_VERSION_MAJOR > 3 || (GDAL_VERSION_MAJOR == 3 && GDAL_VERSION_MINOR >= 13)
	size_t Read(void *buffer, size_t size) override {
		return ReadBytes(buffer, size);
	}

	size_t Write(const void *buffer, size_t size) override {
		return WriteBytes(buffer, size);
	}
#else
	size_t Read(void *buffer, size_t size, size_t count) override {
		if (size == 0 || count == 0) {
			return 0;
		}
		return ReadBytes(buffer, size * count) / size;
	}

	size_t Write(const void *buffer, size_t size, size_t count) override {
		if (size == 0 || count == 0) {
			return 0;
		}
		return WriteBytes(buffer, size * count) / size;
	}
#endif

	int Eof() override {
		return is_eof ? TRUE : FALSE;
	}

	int Error() override {
		return is_error ? TRUE : FALSE;
	}

	void ClearErr() override {
		is_eof = false;
		is_error = false;
	}

	int Flush() override {
		return VSIGuard(
		    [&]() -> int {
			    file_handle.Sync();
			    return 0;
		    },
		    -1);
	}

	int Truncate(vsi_l_offset nNewSize) override {
		return VSIGuard(
		    [&]() -> int {
			    file_handle.Truncate(static_cast<idx_t>(nNewSize));
			    return 0;
		    },
		    -1);
	}

	int Close() override {
		return VSIGuard(
		    [&]() -> int {
			    file_handle.Close();
			    return 0;
		    },
		    -1);
	}

private:
	cxx::FileHandle file_handle;
	bool is_eof = false;
	bool is_error = false;
};

//! Serves the files under a "/vsiduckdb-<uuid>/" prefix to GDAL from the DuckDB file system of one client. The file
//! system is borrowed from the client's context when its state is created and stays valid until the state is
//! destroyed, from any thread: GDAL drivers open and read files from their own threads, outside any DuckDB callback.
//! Files are served as stored: gzip files are decompressed by GDAL's own "/vsigzip/" (see AddPrefix).
class DuckDBFileSystemHandler final : public VSIFilesystemHandler {
public:
	DuckDBFileSystemHandler(string client_prefix_p, cxx::FileSystem fs_p)
	    : client_prefix(std::move(client_prefix_p)), fs(std::move(fs_p)) {
	}

	const char *StripPrefix(const char *pszFilename) const {
		if (strncmp(pszFilename, client_prefix.c_str(), client_prefix.size()) == 0) {
			return pszFilename + client_prefix.size();
		}
		return pszFilename;
	}

	void SetExternalAccess(bool value) {
		external_access = value;
	}

	bool GetExternalAccess() const {
		return external_access;
	}

	VSIVirtualHandleUniquePtr Open(const char *gdal_file_path, const char *access, bool set_error,
	                               CSLConstList /*papszoptions */) override {

		const auto real_file_path = StripPrefix(gdal_file_path);
		const string path(real_file_path);

		// Determine the file open flags
		vector<cxx::FileFlags> flags;
		const auto len = strlen(access);
		const auto plus = (len > 1 && access[1] == '+') || (len > 2 && access[2] == '+');
		if (access[0] == 'r') {
			flags.push_back(cxx::FileFlags::READ);
			if (plus) {
				flags.push_back(cxx::FileFlags::WRITE);
			}
		} else if (access[0] == 'w') {
			flags.push_back(cxx::FileFlags::WRITE);
			if (!IsPipe(path)) {
				flags.push_back(cxx::FileFlags::FILE_CREATE_NEW);
			}
			if (plus) {
				flags.push_back(cxx::FileFlags::READ);
			}
		} else if (access[0] == 'a') {
			flags.push_back(cxx::FileFlags::WRITE);
			flags.push_back(cxx::FileFlags::APPEND);
			flags.push_back(cxx::FileFlags::FILE_CREATE);
			if (plus) {
				flags.push_back(cxx::FileFlags::READ);
			}
		} else {
			VSIError(VSIE_FileError, "Unknown file access type: %s", access);
			return nullptr;
		}

		string error_message;
		try {
			auto file = fs.OpenFile(path, flags);
			return VSIVirtualHandleUniquePtr(new DuckDBFileHandle(std::move(file)));
		} catch (std::exception &ex) {
			error_message = CleanGDALMessage(ex.what());
		} catch (...) {
			error_message = "Unknown error opening file";
		}

		// Failed to open file via DuckDB File System. If this doesnt have a VSI prefix we can return an error here.
		// Otherwise fall back to GDAL instead (if external access is enabled).
		if (strncmp(real_file_path, "/vsi", 4) != 0 || !external_access) {
			if (set_error) {
				VSIError(VSIE_FileError, "%s", error_message.c_str());
			}
			return nullptr;
		}

		const auto handler = VSIFileManager::GetHandler(real_file_path);
		if (!handler || handler == this) {
			if (set_error) {
				VSIError(VSIE_FileError, "%s", error_message.c_str());
			}
			return nullptr;
		}
		return handler->Open(real_file_path, access);
	}

	int Stat(const char *gdal_file_name, VSIStatBufL *result, int /*n_flags*/) override {
		return VSIGuard(
		    [&]() -> int {
			    const string path(StripPrefix(gdal_file_name));
			    memset(result, 0, sizeof(VSIStatBufL));

			    auto metadata = fs.Stat(path);
			    if (!metadata) {
				    return -1;
			    }

			    switch (metadata->GetType()) {
			    case cxx::FileType::DIRECTORY:
				    result->st_mode = S_IFDIR;
				    return 0;
			    case cxx::FileType::PIPE:
				    result->st_mode = S_IFCHR;
				    return 0;
			    default:
				    // Remote file systems (and the ones that do not report a type) report a regular file. GDAL's
				    // archive handlers stat the archive before opening it, and would otherwise report it missing.
				    result->st_mode = S_IFREG;
				    break;
			    }

			    try {
				    const auto size = metadata->GetSize();
				    if (size) {
					    result->st_size = static_cast<off_t>(*size);
				    }
			    } catch (...) {
			    }
			    try {
				    const auto modified = metadata->GetLastModified();
				    if (modified) {
					    result->st_mtime = static_cast<time_t>(modified->micros / 1000000);
				    }
			    } catch (...) {
			    }
			    return 0;
		    },
		    -1);
	}

	bool IsLocal(const char *gdal_file_path) const override {
		try {
			return !fs.IsRemote(StripPrefix(gdal_file_path));
		} catch (...) {
			return false;
		}
	}

	int Mkdir(const char *pszDirname, long /*nMode*/) override {
		return VSIGuard(
		    [&]() -> int {
			    fs.CreateDirectory(StripPrefix(pszDirname));
			    return 0;
		    },
		    -1);
	}

	int Rmdir(const char *pszDirname) override {
		return VSIGuard(
		    [&]() -> int {
			    fs.RemoveDirectory(StripPrefix(pszDirname));
			    return 0;
		    },
		    -1);
	}

	int RmdirRecursive(const char *pszDirname) override {
		return VSIGuard(
		    [&]() -> int {
			    fs.RemoveDirectory(StripPrefix(pszDirname));
			    return 0;
		    },
		    -1);
	}

	// The names of the entries of a directory, without the directory (as VSIReadDirEx returns them).
	char **ReadDirEx(const char *gdal_dir_name, int max_files) override {
		return VSIGuard(
		    [&]() -> char ** {
			    const auto listing = fs.List(StripPrefix(gdal_dir_name));
			    CPLStringList files;
			    const auto count = listing.GetEntryCount();
			    for (idx_t i = 0; i < count; i++) {
				    if (max_files > 0 && files.size() >= max_files) {
					    break;
				    }
				    files.AddString(StringUtil::GetFileName(listing.GetEntryPath(i)).c_str());
			    }
			    return files.StealList();
		    },
		    nullptr);
	}

	// The names of the files next to a file that share its stem, without the directory.
	char **SiblingFiles(const char *gdal_file_path) override {
		return VSIGuard(
		    [&]() -> char ** {
			    const string path(StripPrefix(gdal_file_path));
			    if (fs.IsRemote(path)) {
				    // Sibling file listing is expensive for remote files, so avoid it here.
				    // GDAL will fall back to a ReadDir if needed.
				    return nullptr;
			    }
			    const auto glob_file_path = JoinPath(GetFileDirectory(path), GetFileStem(path)) + ".*";

			    CPLStringList files;
			    for (auto &file : fs.Glob(glob_file_path)) {
				    files.AddString(StringUtil::GetFileName(file).c_str());
			    }
			    return files.StealList();
		    },
		    nullptr);
	}

	int HasOptimizedReadMultiRange(const char * /*pszPath*/) override {
		return 0;
	}

	int Unlink(const char *prefixed_file_name) override {
		try {
			fs.Remove(StripPrefix(prefixed_file_name));
			return 0;
		} catch (...) {
			return -1;
		}
	}

	int Rename(const char *oldpath, const char *newpath, GDALProgressFunc /*pfnProgress*/,
	           void * /*pProgressData*/) override {
		try {
			fs.Move(StripPrefix(oldpath), StripPrefix(newpath));
			return 0;
		} catch (...) {
			return -1;
		}
	}

private:
	bool IsPipe(const string &path) const {
		try {
			auto metadata = fs.Stat(path);
			return metadata && metadata->GetType() == cxx::FileType::PIPE;
		} catch (...) {
			return false;
		}
	}

	string client_prefix;
	cxx::FileSystem fs;
	//! The client's `enable_external_access`, refreshed by every bind and init that uses the handler
	std::atomic<bool> external_access {true};
};

//! The per-client GDAL state: a random "/vsiduckdb-<uuid>/" prefix whose handler reads through the client's file system
class DuckDBFileSystemPrefix final : public cxx::ContextState {
public:
	// An intentionally leaked heap-allocated mutex: a static mutex can be destroyed before the last
	// DuckDBFileSystemPrefix destructor runs during program teardown.
	static std::mutex &GetVSIMutex() {
		static auto *mtx = new std::mutex();
		return *mtx;
	}

	explicit DuckDBFileSystemPrefix(cxx::Context &context)
	    : client_prefix("/vsiduckdb-" + GenerateUUIDString() + "/") {
		fs_handler = make_uniq<DuckDBFileSystemHandler>(client_prefix, context.GetFileSystem());
		fs_handler->SetExternalAccess(ReadExternalAccess(context));

		lock_guard<std::mutex> lock(GetVSIMutex());
		VSIFileManager::InstallHandler(client_prefix, fs_handler.get());
	}

	DuckDBFileSystemPrefix(const DuckDBFileSystemPrefix &) = delete;
	DuckDBFileSystemPrefix &operator=(const DuckDBFileSystemPrefix &) = delete;

	~DuckDBFileSystemPrefix() override {
		lock_guard<std::mutex> lock(GetVSIMutex());
		VSIFileManager::RemoveHandler(client_prefix);
	}

	// Check if a path looks like a GDAL driver-prefixed URL (e.g., "WFS:https://...", "OAPIF:https://...")
	// These need to be passed directly to GDALOpenEx without our custom VSI prefix.
	static bool IsGDALDriverPrefixedURL(const string &value) {
		auto colon_pos = value.find(':');
		if (colon_pos == string::npos || colon_pos == 0 || colon_pos > 20) {
			return false;
		}
		for (idx_t i = 0; i < colon_pos; i++) {
			if (value[i] < 'A' || value[i] > 'Z') {
				return false;
			}
		}
		// This excludes database connection strings like "PG:dbname=..." which are not supported.
		auto rest = value.substr(colon_pos + 1);
		return StringUtil::StartsWith(rest, "http://") || StringUtil::StartsWith(rest, "https://");
	}

	// Route the archive inside an archive VSI path ("/vsizip/<archive>/<member>", or "/vsizip/{<archive>}/<member>")
	// through the DuckDB file system, so that "/vsizip/data.zip/a.shp" opens "data.zip" with the same file system as
	// "data.zip" alone would. Archives that are themselves VSI paths ("/vsizip//vsis3/...") are left to GDAL.
	string AddArchivePrefix(const string &value) const {
		static constexpr const char *ARCHIVE_VSI_PREFIXES[] = {"/vsizip/", "/vsitar/", "/vsigzip/", "/vsi7z/",
		                                                       "/vsirar/"};
		for (const auto vsi_prefix : ARCHIVE_VSI_PREFIXES) {
			if (!StringUtil::StartsWith(value, vsi_prefix)) {
				continue;
			}
			auto inner = value.substr(strlen(vsi_prefix));
			const auto braced = StringUtil::StartsWith(inner, "{");
			if (braced) {
				inner = inner.substr(1);
			}
			if (inner.empty() || StringUtil::StartsWith(inner, "/vsi")) {
				return value;
			}
			return string(vsi_prefix) + (braced ? "{" : "") + client_prefix + inner;
		}
		return value;
	}

	// The path GDAL opens for a path the user gave. `for_reading`: whether to route the archive of an archive VSI path,
	// and gzip-compressed files, through the DuckDB file system and GDAL's decompression. Only for reading; GDAL writes
	// archives with seeks the DuckDB handler is not meant for.
	string AddPrefix(const string &value, bool for_reading = true) const {
		const auto external_access = fs_handler->GetExternalAccess();
		// If the user explicitly asked for a VSI prefix, we don't add our own
		if (StringUtil::StartsWith(value, "/vsi")) {
			if (!external_access) {
				throw PermissionException("Cannot open file '%s' with VSI prefix: External access is disabled", value);
			}
			return for_reading ? AddArchivePrefix(value) : value;
		}
		// If the path is a GDAL driver-prefixed URL (e.g., "WFS:https://..."), pass it through directly
		if (IsGDALDriverPrefixedURL(value)) {
			if (!external_access) {
				throw PermissionException("Cannot open file '%s' with GDAL driver prefix: External access is disabled",
				                          value);
			}
			return value;
		}
		// The DuckDB file system serves files as stored: let GDAL decompress gzip files, so that "data.geojson.gz"
		// reads as GeoJSON.
		if (for_reading && StringUtil::EndsWith(StringUtil::Lower(value), ".gz")) {
			return "/vsigzip/" + client_prefix + value;
		}
		return client_prefix + value;
	}

	//! The state of the context's client, created on first use. Refreshes `enable_external_access` from the context.
	static DuckDBFileSystemPrefix &GetOrCreate(cxx::Context &context) {
		auto &state = context.GetOrCreateState<DuckDBFileSystemPrefix>(
		    "spatial_gdal_vsi", [](cxx::Context &ctx) { return make_uniq<DuckDBFileSystemPrefix>(ctx); });
		state.fs_handler->SetExternalAccess(ReadExternalAccess(context));
		return state;
	}

private:
	string client_prefix;
	unique_ptr<DuckDBFileSystemHandler> fs_handler;
};

//======================================================================================================================
// GDAL READ
//======================================================================================================================
namespace gdal_read {

//----------------------------------------------------------------------------------------------------------------------
// BIND
//----------------------------------------------------------------------------------------------------------------------
class BindData {
public:
	string real_file_path;
	string gdal_file_path;

	int layer_idx = 0;
	bool keep_wkb = false;

	CPLStringList layer_options;
	CPLStringList dataset_options;
	CPLStringList dataset_sibling;
	CPLStringList dataset_drivers;

	int64_t estimated_cardinality = -1;
	unordered_set<idx_t> geometry_columns = {};

	bool can_filter = false;
	bool has_extent = false;
	bool has_filter = false;
	OGREnvelope layer_extent;
	OGREnvelope layer_filter;

	OGRwkbGeometryType layer_type = wkbUnknown;
};

void AddStringList(CPLStringList &target, const optional<Value> &value,
                   const DuckDBFileSystemPrefix *prefix = nullptr) {
	if (!value || value->IsNull()) {
		return;
	}
	for (auto &param : ListValue::GetChildren(*value)) {
		if (param.IsNull()) {
			continue;
		}
		const auto &str = StringValue::Get(param);
		target.AddString(prefix ? prefix->AddPrefix(str).c_str() : str.c_str());
	}
}

//! Releases an Arrow stream, its schema and a GDAL dataset on scope exit
struct ArrowStreamGuard {
	ArrowSchema schema = {};
	ArrowArrayStream stream = {};
	GDALDatasetH dataset = nullptr;
	~ArrowStreamGuard() {
		if (schema.release) {
			schema.release(&schema);
		}
		if (stream.release) {
			stream.release(&stream);
		}
		if (dataset) {
			GDALClose(dataset);
		}
	}
};

void Bind(cxx::TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	CurrentFactoryGuard factory_guard(&factory);
	ClientContext client(&context);

	BindData result;

	// Get the file prefix associated with this connection
	const auto &file_prefix = DuckDBFileSystemPrefix::GetOrCreate(context);

	// Pass file path
	const auto path_value = Value::FromCxx(input.GetConstantArgument(0));
	if (path_value.IsNull()) {
		throw BinderException("ST_Read: the file name must not be NULL");
	}
	result.real_file_path = path_value.GetValue<string>();
	result.gdal_file_path = file_prefix.AddPrefix(result.real_file_path);

	// Parse options
	AddStringList(result.dataset_options, GetNamedArgument(input, "open_options"));
	AddStringList(result.dataset_drivers, GetNamedArgument(input, "allowed_drivers"));
	AddStringList(result.dataset_sibling, GetNamedArgument(input, "sibling_files"), &file_prefix);

	const auto keep_wkb_param = GetNamedArgument(input, "keep_wkb");
	if (keep_wkb_param && !keep_wkb_param->IsNull()) {
		result.keep_wkb = BooleanValue::Get(*keep_wkb_param);
	}

	// This is so that we dont have to deal with chunking ourselves, let GDAL do it for us
	result.layer_options.AddString(("MAX_FEATURES_IN_BATCH=" + std::to_string(STANDARD_VECTOR_SIZE)).c_str());

	// We always want GeoArrow geometry which DuckDB knows how to convert to GEOMETRY type, unless `keep_wkb` is set
	if (!result.keep_wkb) {
		result.layer_options.AddString("GEOMETRY_METADATA_ENCODING=GEOARROW");
	}

	ArrowStreamGuard guard;

	// Open the dataset and get the Arrow schema
	guard.dataset = GDALOpenEx(result.gdal_file_path.c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY,
	                           result.dataset_drivers, result.dataset_options, result.dataset_sibling);
	if (!guard.dataset) {
		ThrowGDALError(StringUtil::Format("Could not open GDAL dataset at: %s", result.real_file_path));
	}
	const auto dataset = guard.dataset;

	const auto layer_count = GDALDatasetGetLayerCount(dataset);
	if (layer_count <= 0) {
		throw IOException("GDAL dataset contains no layers at: %s", result.real_file_path);
	}

	// Find layer. A NULL layer means "use the first layer"
	const auto layer_param = GetNamedArgument(input, "layer");
	if (layer_param && !layer_param->IsNull()) {
		const auto layer_name = layer_param->GetValue<string>();
		auto found = false;

		// First, try to find the layer by name
		for (int i = 0; i < layer_count; i++) {
			const auto layer = GDALDatasetGetLayer(dataset, i);
			if (!layer) {
				continue;
			}
			if (OGR_L_GetName(layer) == layer_name) {
				result.layer_idx = i;
				found = true;
				break;
			}
		}

		// Otherwise, try to interpret the value as a layer index
		int32_t layer_idx;
		if (!found && TryParseInt32(layer_name, layer_idx)) {
			if (layer_idx < 0 || layer_idx >= layer_count) {
				throw BinderException("Layer index out of range (%d), dataset has %d layer(s)", layer_idx,
				                      layer_count);
			}
			result.layer_idx = layer_idx;
			found = true;
		}

		if (!found) {
			throw BinderException("Could not find layer with name: %s", layer_name);
		}
	}

	// Get the layer by index
	const auto layer = GDALDatasetGetLayer(dataset, result.layer_idx);
	if (!layer) {
		throw IOException("Could not get GDAL layer at: %s", result.real_file_path);
	}

	// Estimate cardinality
	result.estimated_cardinality = OGR_L_GetFeatureCount(layer, 0);

	// Get extent
	if (OGR_L_GetExtent(layer, &result.layer_extent, 0) == OGRERR_NONE) {
		result.has_extent = true;
	}

	// Check if fast spatial filtering is available
	if (OGR_L_TestCapability(layer, OLCFastSpatialFilter)) {
		result.can_filter = true;
	}

	// Get the layer geometry type if available
	result.layer_type = OGR_L_GetGeomType(layer);

	// Only suppress the FID if the layer already exposes it as a regular attribute field
	const auto fid_col = OGR_L_GetFIDColumn(layer);
	if (fid_col && strcmp(fid_col, "") != 0) {
		const auto layer_defn = OGR_L_GetLayerDefn(layer);
		if (OGR_FD_GetFieldIndex(layer_defn, fid_col) >= 0) {
			result.layer_options.AddString("INCLUDE_FID=NO");
		}
	}

	const auto geom_col_name = OGR_L_GetGeometryColumn(layer);

	// Get the arrow stream
	if (!OGR_L_GetArrowStream(layer, &guard.stream, result.layer_options.List())) {
		ThrowGDALError(StringUtil::Format("Could not get GDAL Arrow stream at: %s", result.real_file_path));
	}

	// And the schema
	if (guard.stream.get_schema(&guard.stream, &guard.schema) != 0) {
		throw IOException("Could not get GDAL Arrow schema at: %s", result.real_file_path);
	}

	// Convert the Arrow schema to DuckDB types: the importer resolves the extension types, GeoArrow WKB included
	cxx::ArrowImporter importer(context, guard.schema);
	const auto duck_schema = importer.GetSchema();
	const auto field_count = duck_schema.GetFieldCount();

	for (idx_t i = 0; i < field_count; i++) {
		const auto child_name = string(duck_schema.GetFieldName(i));
		auto duck_type = LogicalType::FromCxx(duck_schema.GetFieldType(i));

		// Track geometry columns to compute stats later
		if (duck_type.id() == LogicalTypeId::GEOMETRY) {
			result.geometry_columns.insert(i);
		}

		string col_name = child_name;
		if (geom_col_name && strcmp(geom_col_name, "") == 0 && child_name == "wkb_geometry" && !result.keep_wkb) {
			// Rename the geometry column to "geom" unless keep_wkb is set
			col_name = "geom";
		}

		if (GeoType::HasCRS(duck_type)) {
			// Try to identify the CRS: if PROJ identifies it, DuckDB is likely to recognize the authority code.
			const auto gdal_crs = GeoType::GetCRS(duck_type);
			string auth_name;
			string auth_code;
			if (IdentifyProjCRS(gdal_crs.GetDefinition().c_str(), auth_name, auth_code)) {
				const auto duck_crs = CoordinateReferenceSystem::TryIdentify(client, auth_name + ":" + auth_code);
				if (duck_crs) {
					duck_type = LogicalType::GEOMETRY(*duck_crs);
				}
			}
		}

		input.AddResultColumn(col_name, duck_type.ToCxx(factory));
	}

	if (result.estimated_cardinality > -1) {
		input.SetCardinality(static_cast<idx_t>(result.estimated_cardinality), false);
	}

	input.SetBindData<BindData>(std::move(result));
}

//----------------------------------------------------------------------------------------------------------------------
// FILTER (EXPRESSION) PUSHDOWN
//----------------------------------------------------------------------------------------------------------------------
// The geometry predicates that can be optimized using the bounding box
constexpr const char *GEOMETRY_PREDICATES[] = {
    "ST_Equals",   "ST_Intersects", "ST_Touches",   "ST_Crosses",          "ST_Within", "ST_Contains",
    "ST_Overlaps", "ST_Covers",     "ST_CoveredBy", "ST_ContainsProperly", "&&",        "ST_Intersects_Extent"};

// The predicates the bounding box filter answers on its own, so the engine no longer has to evaluate them
constexpr const char *BBOX_PREDICATES[] = {"&&", "ST_Intersects_Extent"};

template <size_t N>
bool MatchesAny(const string &name, const char *const (&names)[N]) {
	for (const auto candidate : names) {
		if (StringUtil::CIEquals(name, candidate)) {
			return true;
		}
	}
	return false;
}

// A column ref, or a cast of one between GEOMETRY types, which keeps the extent
bool GetGeometryColumnRef(const cxx::Expression &expr, idx_t &column_ref) {
	if (expr.GetType() == cxx::ExpressionType::BOUND_COLUMN_REF) {
		column_ref = expr.GetColumnIndex();
		return true;
	}
	if (expr.GetType() != cxx::ExpressionType::OPERATOR_CAST || expr.GetChildCount() != 1) {
		return false;
	}
	const auto child = expr.GetChild(0);
	if (child.GetReturnType().GetTypeId() != LogicalTypeId::GEOMETRY) {
		return false;
	}
	return GetGeometryColumnRef(child, column_ref);
}

void Pushdown(cxx::TableFunction::FilterPushdownInput &input) {
	auto &bdata = input.GetBindData<BindData>();

	if (!bdata.can_filter) {
		return;
	}
	if (bdata.geometry_columns.size() != 1) {
		return; // Only optimize if there is a single geometry column
	}
	const auto geom_col = *bdata.geometry_columns.begin();

	for (idx_t expr_idx = 0; expr_idx < input.GetFilterCount(); expr_idx++) {
		const auto expr = input.GetFilter(expr_idx);

		if (expr.GetType() != cxx::ExpressionType::BOUND_FUNCTION) {
			continue;
		}
		if (expr.GetReturnType().GetTypeId() != LogicalTypeId::BOOLEAN) {
			continue;
		}
		if (expr.GetChildCount() != 2) {
			continue;
		}
		const auto func_name = expr.GetFunctionName();
		if (!MatchesAny(func_name, GEOMETRY_PREDICATES)) {
			continue;
		}

		const auto lhs = expr.GetChild(0);
		const auto rhs = expr.GetChild(1);
		if (lhs.GetReturnType().GetTypeId() != LogicalTypeId::GEOMETRY ||
		    rhs.GetReturnType().GetTypeId() != LogicalTypeId::GEOMETRY) {
			continue;
		}

		const auto lhs_is_const = lhs.GetType() == cxx::ExpressionType::VALUE_CONSTANT;
		const auto rhs_is_const = rhs.GetType() == cxx::ExpressionType::VALUE_CONSTANT;
		if (lhs_is_const == rhs_is_const) {
			// Both sides are constant or neither is
			continue;
		}

		const auto &constant_expr = lhs_is_const ? lhs : rhs;
		const auto &geometry_expr = lhs_is_const ? rhs : lhs;

		// The other side must be the geometry column, possibly cast to another coordinate system
		idx_t column_ref = 0;
		if (!GetGeometryColumnRef(geometry_expr, column_ref)) {
			continue;
		}
		const auto col_idx = input.GetColumnIndex(column_ref);
		if (cxx::TableFunction::IsVirtualColumn(col_idx) || col_idx != geom_col) {
			continue;
		}

		const auto constant = Value::FromCxx(constant_expr.GetConstantValue());
		if (constant.IsNull() || constant.type().id() != LogicalTypeId::GEOMETRY) {
			continue;
		}

		auto geom_extent = GeometryExtent::Empty();
		const auto &geom_bytes = StringValue::Get(constant);
		const string_t geom_binary(geom_bytes.data(), static_cast<uint32_t>(geom_bytes.size()));
		if (Geometry::GetExtent(geom_binary, geom_extent) == 0 || !geom_extent.HasXY()) {
			// An empty constant: nothing to filter by
			break;
		}

		bdata.has_filter = true;
		bdata.layer_filter.MinX = geom_extent.x_min;
		bdata.layer_filter.MinY = geom_extent.y_min;
		bdata.layer_filter.MaxX = geom_extent.x_max;
		bdata.layer_filter.MaxY = geom_extent.y_max;

		// We can __ONLY__ accept the filter if the predicate is "&&" or "st_intersects_extent", as other predicates
		// require exact geometry evaluation: those are still evaluated by the engine.
		if (MatchesAny(func_name, BBOX_PREDICATES)) {
			input.Accept(expr_idx);
		}
		break;
	}
}

//----------------------------------------------------------------------------------------------------------------------
// GLOBAL STATE
//----------------------------------------------------------------------------------------------------------------------
class GlobalState {
public:
	GlobalState() = default;
	GlobalState(const GlobalState &) = delete;
	GlobalState &operator=(const GlobalState &) = delete;

	~GlobalState() {
		// The chunks and the importer reference the arrays of the stream: drop them first
		current_chunk.reset();
		importer.reset();
		if (stream.release) {
			stream.release(&stream);
		}
		if (schema.release) {
			schema.release(&schema);
		}
		if (dataset) {
			GDALClose(dataset);
			dataset = nullptr;
		}
	}

	GDALDatasetH dataset = nullptr;
	OGRLayerH layer = nullptr;
	ArrowArrayStream stream = {};
	ArrowSchema schema = {};
	optional<cxx::ArrowImporter> importer;
	//! The chunk the last output references, kept alive until the next scan call
	optional<cxx::DataChunk> current_chunk;
	bool stream_done = false;
	bool flushed = false;
	atomic<idx_t> features_read = {0};
};

using GlobalStatePtr = unique_ptr<GlobalState>;

void InitGlobal(cxx::TableFunction::InitGlobalInput &input) {
	auto &context = input.GetContext();
	CurrentFactoryGuard factory_guard(&context.GetFactory());
	const auto &bdata = input.GetBindData<BindData>();

	// Refresh the external access setting the GDAL file handler checks
	DuckDBFileSystemPrefix::GetOrCreate(context);

	auto state = make_uniq<GlobalState>();

	state->dataset = GDALOpenEx(bdata.gdal_file_path.c_str(), GDAL_OF_VECTOR | GDAL_OF_READONLY,
	                            bdata.dataset_drivers, bdata.dataset_options, bdata.dataset_sibling);
	if (!state->dataset) {
		ThrowGDALError(StringUtil::Format("Could not open GDAL dataset at: %s", bdata.real_file_path));
	}

	const auto driver = GDALGetDatasetDriver(state->dataset);
	if (strcmp(GDALGetDriverShortName(driver), "OSM") != 0) {
		state->layer = GDALDatasetGetLayer(state->dataset, bdata.layer_idx);
	} else {
		// Special case for OSM, which requires sequential reading of layers
		const auto layer_count = GDALDatasetGetLayerCount(state->dataset);
		for (int i = 0; i < layer_count; i++) {
			state->layer = GDALDatasetGetLayer(state->dataset, i);
			if (i == bdata.layer_idx) {
				break;
			}
			// else scan through and empty the layer
			OGRFeatureH feature;
			while ((feature = OGR_L_GetNextFeature(state->layer)) != nullptr) {
				OGR_F_Destroy(feature);
			}
		}
	}

	if (!state->layer) {
		throw IOException("Could not get GDAL layer at: %s", bdata.real_file_path);
	}

	// Set the filter, if we got one
	if (bdata.has_filter) {
		OGR_L_SetSpatialFilterRect(state->layer, bdata.layer_filter.MinX, bdata.layer_filter.MinY,
		                           bdata.layer_filter.MaxX, bdata.layer_filter.MaxY);
	}

	// Open the Arrow stream
	CPLStringList layer_options(bdata.layer_options);
	if (!OGR_L_GetArrowStream(state->layer, &state->stream, layer_options.List())) {
		ThrowGDALError("Could not get GDAL Arrow stream");
	}
	if (state->stream.get_schema(&state->stream, &state->schema) != 0) {
		throw IOException("Could not get GDAL Arrow schema");
	}

	// The importer converts in batches of at most a vector, so a chunk always fits the output
	state->importer.emplace(context, state->schema, STANDARD_VECTOR_SIZE);

	input.SetGlobalState<GlobalStatePtr>(std::move(state));
}

//----------------------------------------------------------------------------------------------------------------------
// SCAN
//----------------------------------------------------------------------------------------------------------------------
//! Copies the GEOMETRY rows of `source` into `target`, a GEOMETRY vector of another CRS
void CopyGeometryVector(const cxx::Vector &source, cxx::Vector &target, idx_t count) {
	target.SetSize(count);
	const auto view = source.GetView();
	const auto data = view.Data<cxx::blob_t>();
	for (idx_t i = 0; i < count; i++) {
		if (!view.IsValid(i)) {
			target.SetNull(i);
			continue;
		}
		target.AssignString(i, data[view.SelAt(i)].view());
	}
}

void Scan(cxx::TableFunction::ExecInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	auto &state = *input.GetGlobalState<GlobalStatePtr>();

	// The previous output has been consumed
	state.current_chunk.reset();

	optional<cxx::DataChunk> chunk;
	while (true) {
		auto next = state.importer->NextChunk();
		if (next) {
			chunk.emplace(std::move(next));
			break;
		}
		if (state.flushed) {
			// Finished reading
			return;
		}
		if (state.stream_done) {
			state.importer->Flush();
			state.flushed = true;
			continue;
		}

		ArrowArray arrow_array = {};
		if (state.stream.get_next(&state.stream, &arrow_array) != 0) {
			ThrowGDALError("Could not read the next batch of the GDAL Arrow stream");
		}
		if (arrow_array.release == nullptr) {
			state.stream_done = true;
			continue;
		}
		// The importer takes the array over; release it ourselves if it throws without taking it
		try {
			state.importer->Append(arrow_array, true, false);
		} catch (...) {
			if (arrow_array.release) {
				arrow_array.release(&arrow_array);
			}
			throw;
		}
	}

	const auto count = chunk->GetRowCount();
	auto output = input.GetOutputChunk();
	const auto column_count = output.GetVectorCount();
	for (idx_t col_idx = 0; col_idx < column_count; col_idx++) {
		auto target = output.GetVector(col_idx);
		const auto source = chunk->GetVector(col_idx);
		const auto source_type = source.GetLogicalType();
		const auto target_type = target.GetLogicalType();
		if (source_type.ToText() == target_type.ToText()) {
			target.Reference(source);
		} else if (source_type.GetTypeId() == LogicalTypeId::GEOMETRY &&
		           target_type.GetTypeId() == LogicalTypeId::GEOMETRY) {
			// The bind replaced the CRS of the column by the one DuckDB identifies
			CopyGeometryVector(source, target, count);
		} else {
			source.Cast(factory, target);
		}
	}
	output.GetVector(0).SetSize(count);

	state.features_read += count;
	state.current_chunk = std::move(chunk);
}

//------------------------------------------------------------------------------------------------------------------
// STATISTICS
//------------------------------------------------------------------------------------------------------------------
void Statistics(cxx::TableFunction::StatsInput &input) {
	const auto &bdata = input.GetBindData<BindData>();
	if (!bdata.has_extent) {
		return;
	}

	const auto column_index = input.GetColumnIndex();
	const auto is_geom_col = bdata.geometry_columns.find(column_index) != bdata.geometry_columns.end();
	const auto is_only_one = bdata.geometry_columns.size() == 1;
	if (!is_geom_col || !is_only_one) {
		return;
	}

	auto &factory = input.GetContext().GetFactory();
	CurrentFactoryGuard factory_guard(&factory);

	child_list_t<Value> extent;
	extent.emplace_back("x_min", Value::DOUBLE(bdata.layer_extent.MinX));
	extent.emplace_back("x_max", Value::DOUBLE(bdata.layer_extent.MaxX));
	extent.emplace_back("y_min", Value::DOUBLE(bdata.layer_extent.MinY));
	extent.emplace_back("y_max", Value::DOUBLE(bdata.layer_extent.MaxY));

	child_list_t<Value> fields;
	fields.emplace_back("extent", Value::STRUCT(std::move(extent)));

	// The layer's declared geometry type. Drivers such as the shapefile one declare the single-part type for layers
	// that also hold multi-part geometries, so the multi-part variant is included too.
	const auto flat_type = static_cast<int>(wkbFlatten(bdata.layer_type));
	if (flat_type >= wkbPoint && flat_type <= wkbGeometryCollection) {
		static constexpr const char *TYPE_NAMES[] = {
		    "", "point", "linestring", "polygon", "multipoint", "multilinestring", "multipolygon", "geometrycollection"};
		const bool has_z = wkbHasZ(bdata.layer_type);
		const bool has_m = wkbHasM(bdata.layer_type);
		const string suffix = has_z && has_m ? "_zm" : has_z ? "_z" : has_m ? "_m" : "";

		vector<Value> types;
		types.emplace_back(string(TYPE_NAMES[flat_type]) + suffix);
		if (flat_type >= wkbPoint && flat_type <= wkbPolygon) {
			types.emplace_back(string(TYPE_NAMES[flat_type + 3]) + suffix);
		}
		fields.emplace_back("types", Value::LIST(LogicalType(LogicalType::VARCHAR), std::move(types)));
	}

	input.GetResultStats().SetValue(Value::STRUCT(std::move(fields)).ToCxx(factory));
}

//----------------------------------------------------------------------------------------------------------------------
// PROGRESS
//----------------------------------------------------------------------------------------------------------------------
void Progress(cxx::TableFunction::ProgressInput &input) {
	const auto &bdata = input.GetBindData<BindData>();
	const auto gstate = input.TryGetGlobalState<GlobalStatePtr>();
	if (!gstate || !*gstate || bdata.estimated_cardinality < 0) {
		return;
	}
	if (bdata.estimated_cardinality == 0) {
		input.SetProgress(0.0);
		return;
	}
	const auto count = static_cast<double>((*gstate)->features_read.load());
	const auto total = static_cast<double>(bdata.estimated_cardinality);
	input.SetProgress(MinValue(count / total, 1.0));
}

//------------------------------------------------------------------------------------------------------------------
// REPLACEMENT SCAN
//------------------------------------------------------------------------------------------------------------------
void ReplacementScan(cxx::ReplacementScan::Input &input) {
	const auto name = input.GetName();
	if (name.GetPartCount() != 1) {
		return;
	}
	const auto table_name = string(name.GetPart(0));
	const auto lower_name = StringUtil::Lower(table_name);
	// Check if the table name ends with some common geospatial file extensions
	if (StringUtil::EndsWith(lower_name, ".gpkg") || StringUtil::EndsWith(lower_name, ".fgb")) {
		auto &factory = input.GetContext().GetFactory();
		input.SetFunctionName("ST_Read");
		input.AddArgument(cxx::Value::Create(factory, cxx::varchar_t(table_name)));
	}
}

//------------------------------------------------------------------------------------------------------------------
// TO STRING
//------------------------------------------------------------------------------------------------------------------
void ToString(cxx::TableFunction::ToStringInput &input) {
	const auto &bdata = input.GetBindData<BindData>();
	input.Set("Layer", std::to_string(bdata.layer_idx));

	if (bdata.has_filter) {
		char buf[256];
		snprintf(buf, sizeof(buf), "(%f, %f, %f, %f)", bdata.layer_filter.MinX, bdata.layer_filter.MinY,
		         bdata.layer_filter.MaxX, bdata.layer_filter.MaxY);
		input.Set("Filter (MinX, MinY, MaxX, MaxY)", buf);
	}
}

//----------------------------------------------------------------------------------------------------------------------
// REGISTER
//----------------------------------------------------------------------------------------------------------------------
constexpr auto DOCUMENTATION = R"(
	    Read and import a variety of geospatial file formats using the GDAL library.

	    The `ST_Read` table function is based on the [GDAL](https://gdal.org/index.html) translator library and enables reading spatial data from a variety of geospatial vector file formats as if they were DuckDB tables.

	    > See [ST_Drivers](#st_drivers) for a list of supported file formats and drivers.

	    Except for the `path` parameter, all parameters are optional.

	    | Parameter | Type | Description |
	    | --------- | -----| ----------- |
	    | `path` | VARCHAR | The path to the file to read. Mandatory |
	    | `open_options` | VARCHAR[] | A list of key-value pairs that are passed to the GDAL driver to control the opening of the file. E.g., the GeoJSON driver supports a FLATTEN_NESTED_ATTRIBUTES=YES option to flatten nested attributes. |
	    | `layer` | VARCHAR | The name of the layer to read from the file. If NULL, the first layer is returned. Can also be a layer index (starting at 0). |
	    | `allowed_drivers` | VARCHAR[] | A list of GDAL driver names that are allowed to be used to open the file. If empty, all drivers are allowed. |
	    | `sibling_files` | VARCHAR[] | A list of sibling files that are required to open the file. E.g., the ESRI Shapefile driver requires a .shx file to be present. Although most of the time these can be discovered automatically. |
	    | `keep_wkb` | BOOLEAN | If set, the table function will return geometries in a wkb_geometry column with the type WKB_BLOB (which can be cast to BLOB) instead of GEOMETRY. This is useful if you want to use DuckDB with more exotic geometry subtypes that DuckDB spatial doesn't support representing in the GEOMETRY type yet. |

	    Note that GDAL is single-threaded, so this table function will not be able to make full use of parallelism.

	    By using `ST_Read`, the spatial extension also provides “replacement scans” for common geospatial file formats, allowing you to query files of these formats as if they were tables directly.

	    ```sql
	    SELECT * FROM './path/to/some/shapefile/dataset.shp';
	    ```

	    In practice this is just syntax-sugar for calling ST_Read, so there is no difference in performance. If you want to pass additional options, you should use the ST_Read table function directly.

	    The following formats are currently recognized by their file extension:

	    | Format | Extension |
	    | ------ | --------- |
	    | ESRI ShapeFile | .shp |
	    | GeoPackage | .gpkg |
	    | FlatGeoBuf | .fgb |
	)";

constexpr auto EXAMPLE = R"(
		-- Read a Shapefile
		SELECT * FROM ST_Read('some/file/path/filename.shp');

		-- Read a GeoJSON file
		CREATE TABLE my_geojson_table AS SELECT * FROM ST_Read('some/file/path/filename.json');
	)";

void Register(ExtensionLoader &loader) {
	auto &factory = loader.GetFactory();
	const auto varchar = LogicalType(LogicalType::VARCHAR).ToCxx(factory);
	const auto varchar_list = LogicalType::LIST(LogicalType::VARCHAR).ToCxx(factory);

	auto fn = cxx::TableFunction::Create(factory);
	fn.SetName("ST_Read");
	fn.WithSignature([&](cxx::FunctionSignature &sig) {
		sig.AddParameter("file_name", varchar);
		sig.AddTypedKwarg("options", "open_options", varchar_list);
		sig.AddTypedKwarg("options", "allowed_drivers", varchar_list);
		sig.AddTypedKwarg("options", "sibling_files", varchar_list);
		sig.AddTypedKwarg("options", "layer", varchar);
		sig.AddTypedKwarg("options", "max_batch_size", LogicalType(LogicalType::INTEGER).ToCxx(factory));
		sig.AddTypedKwarg("options", "keep_wkb", LogicalType(LogicalType::BOOLEAN).ToCxx(factory));
	});
	fn.SetBindCallback(Bind);
	fn.SetInitGlobalCallback(InitGlobal);
	fn.SetExecCallback(Scan);
	fn.SetFilterPushdownCallback(Pushdown);
	fn.SetStatsCallback(Statistics);
	fn.SetProgressCallback(Progress);
	fn.SetToStringCallback(ToString);
	auto docs = fn.GetDocs();
	docs.SetDescription(FunctionBuilder::RemoveIndentAndTrailingWhitespace(DOCUMENTATION));
	docs.AddExample("", FunctionBuilder::RemoveIndentAndTrailingWhitespace(EXAMPLE));
	docs.AddCategory("spatial");
	loader.GetExtension().Register(fn);

	auto scan = cxx::ReplacementScan::Create(factory);
	scan.SetCallback(ReplacementScan);
	loader.GetExtension().Register(scan);
}

} // namespace gdal_read

//======================================================================================================================
// GDAL COPY
//======================================================================================================================
namespace gdal_copy {

//----------------------------------------------------------------------------------------------------------------------
// Bind
//----------------------------------------------------------------------------------------------------------------------
class BindData {
public:
	string driver_name;
	string layer_name;

	CPLStringList driver_options;
	CPLStringList layer_options;

	string target_srs;
	bool always_xy = false;
	OGRwkbGeometryType geometry_type = wkbUnknown;

	// The columns, for the Arrow export
	vector<cxx::LogicalType> types;
	vector<string> names;
	vector<bool> is_geometry;
};

//! The values of an option: the elements of a parenthesized list, or the value itself
vector<Value> GetOptionValues(const Value &value) {
	if (!value.IsNull() && (value.type().id() == LogicalTypeId::STRUCT || value.type().id() == LogicalTypeId::LIST)) {
		return value.children;
	}
	return {value};
}

bool MatchOption(const char *name, const string &option_name, const vector<Value> &values, bool list = false) {
	if (!StringUtil::CIEquals(option_name, name)) {
		return false;
	}
	if (values.empty()) {
		throw BinderException("GDAL COPY option '%s' requires a value", name);
	}
	if (!list) {
		if (values.size() != 1) {
			throw BinderException("GDAL COPY option '%s' only accepts a single value", name);
		}
		if (values.back().type().id() != LogicalTypeId::VARCHAR) {
			throw BinderException("GDAL COPY option '%s' must be a string", name);
		}
	} else {
		for (auto &val : values) {
			if (val.type().id() != LogicalTypeId::VARCHAR) {
				throw BinderException("GDAL COPY option '%s' must be a list of strings", name);
			}
		}
	}
	return true;
}

void Bind(cxx::CopyFunction::CopyToBindInput &input) {
	auto &context = input.GetContext();
	CurrentFactoryGuard factory_guard(&context.GetFactory());
	ClientContext client(&context);

	BindData result;
	const auto file_path = input.GetFilePath();

	// Parse options
	for (idx_t i = 0; i < input.GetOptionCount(); i++) {
		const auto option_name = input.GetOptionName(i);
		const auto values = GetOptionValues(Value::FromCxx(input.GetOptionValue(i)));

		if (MatchOption("DRIVER", option_name, values)) {
			result.driver_name = values.back().GetValue<string>();
			continue;
		}
		if (MatchOption("LAYER_NAME", option_name, values)) {
			result.layer_name = values.back().GetValue<string>();
			continue;
		}
		if (MatchOption("SRS", option_name, values) || MatchOption("CRS", option_name, values)) {
			result.target_srs = values.back().GetValue<string>();
			continue;
		}
		if (MatchOption("GEOMETRY_TYPE", option_name, values)) {
			auto type = values.back().GetValue<string>();
			if (StringUtil::CIEquals(type, "POINT")) {
				result.geometry_type = wkbPoint;
			} else if (StringUtil::CIEquals(type, "LINESTRING")) {
				result.geometry_type = wkbLineString;
			} else if (StringUtil::CIEquals(type, "POLYGON")) {
				result.geometry_type = wkbPolygon;
			} else if (StringUtil::CIEquals(type, "MULTIPOINT")) {
				result.geometry_type = wkbMultiPoint;
			} else if (StringUtil::CIEquals(type, "MULTILINESTRING")) {
				result.geometry_type = wkbMultiLineString;
			} else if (StringUtil::CIEquals(type, "MULTIPOLYGON")) {
				result.geometry_type = wkbMultiPolygon;
			} else if (StringUtil::CIEquals(type, "GEOMETRYCOLLECTION")) {
				result.geometry_type = wkbGeometryCollection;
			} else {
				throw BinderException("Unsupported GEOMETRY_TYPE: '%s'", type);
			}
			continue;
		}
		if (MatchOption("LAYER_CREATION_OPTIONS", option_name, values, true)) {
			for (auto &val : values) {
				result.layer_options.AddString(val.GetValue<string>().c_str());
			}
			continue;
		}
		if (MatchOption("DATASET_CREATION_OPTIONS", option_name, values, true)) {
			for (auto &val : values) {
				result.driver_options.AddString(val.GetValue<string>().c_str());
			}
			continue;
		}
		throw BinderException("Unknown GDAL COPY option: '%s'", option_name);
	}

	// The columns
	for (idx_t i = 0; i < input.GetColumnCount(); i++) {
		auto type = input.GetColumnType(i);
		const auto spatial_type = LogicalType::FromCxx(type);
		result.is_geometry.push_back(spatial_type.id() == LogicalTypeId::GEOMETRY);
		// If no override SRS is set, we will use the SRS of the first geometry column
		if (result.target_srs.empty() && GeoType::HasCRS(spatial_type)) {
			result.target_srs = GeoType::GetCRS(spatial_type).GetDefinition();
		}
		result.names.push_back(input.GetColumnName(i));
		result.types.push_back(std::move(type));
	}

	// The axis order only matters when the output has an SRS, so only require the setting in that case.
	if (!result.target_srs.empty()) {
		constexpr auto message =
		    "GDAL COPY TO with an SRS is sensitive to the coordinate axis order.\n"
		    "DuckDB GEOMETRY uses [EASTING, NORTHING] (= LONGITUDE, LATITUDE) internally.\n"
		    "Unless 'geometry_always_xy' is enabled, GDAL interprets coordinates in authority-defined order\n"
		    "(e.g., [LATITUDE, LONGITUDE] for EPSG:4326), causing incorrect output in KML and similar formats.";
		result.always_xy = SpatialSettings::AlwaysXYOrThrow(client, message);
	}

	if (result.driver_name.empty()) {
		throw BinderException("GDAL COPY option 'DRIVER' is required");
	}

	if (result.layer_name.empty()) {
		result.layer_name = ExtractBaseName(file_path);
	}

	const auto driver = GDALGetDriverByName(result.driver_name.c_str());
	if (!driver) {
		throw BinderException("Could not find GDAL driver: " + result.driver_name);
	}

	// Driver-specific checks
	if (result.driver_name == "OpenFileGDB" && result.geometry_type == wkbUnknown) {
		throw BinderException("OpenFileGDB requires 'GEOMETRY_TYPE' parameter to be set when writing!");
	}

	input.SetBindData<BindData>(std::move(result));
}

//----------------------------------------------------------------------------------------------------------------------
// Init (once per output file)
//----------------------------------------------------------------------------------------------------------------------
class InitData {
public:
	InitData() = default;
	InitData(const InitData &) = delete;
	InitData &operator=(const InitData &) = delete;

	~InitData() {
		if (dataset) {
			GDALClose(dataset);
			dataset = nullptr;
		}
		if (srs) {
			OSRRelease(srs);
			srs = nullptr;
		}
		if (schema.release) {
			schema.release(&schema);
		}
	}

	// The path the dataset was created at, which DuckDB rewrites to a temporary "tmp_*" name when copying over an
	// existing file.
	string file_path;
	GDALDatasetH dataset = nullptr;
	OGRLayerH layer = nullptr;
	OGRSpatialReferenceH srs = nullptr;
	//! The Arrow schema of the batches
	ArrowSchema schema = {};
};

using InitDataPtr = unique_ptr<InitData>;

void Init(cxx::CopyFunction::CopyToInitInput &input) {
	auto &context = input.GetContext();
	CurrentFactoryGuard factory_guard(&context.GetFactory());
	const auto &bdata = input.GetBindData<BindData>();
	const auto real_file_path = input.GetFilePath();

	auto result = make_uniq<InitData>();

	const auto driver = GDALGetDriverByName(bdata.driver_name.c_str());
	if (!driver) {
		throw InvalidInputException("Could not find GDAL driver: " + bdata.driver_name);
	}

	const auto &file_prefix = DuckDBFileSystemPrefix::GetOrCreate(context);
	const auto gdal_file_path = file_prefix.AddPrefix(real_file_path, false);

	result->file_path = real_file_path;

	// The Arrow schema the batches are exported with
	cxx::ArrowExporter exporter(context, bdata.types, bdata.names);
	exporter.GetSchema(result->schema);

	// Create Dataset
	result->dataset = GDALCreate(driver, gdal_file_path.c_str(), 0, 0, 0, GDT_Unknown, bdata.driver_options);
	if (!result->dataset) {
		ThrowGDALError("Could not create GDAL dataset at: " + real_file_path);
	}

	if (!bdata.target_srs.empty()) {
		// GDAL understands authority codes, WKT and PROJJSON, which is what a DuckDB CRS holds
		result->srs = OSRNewSpatialReference(nullptr);
		OSRSetFromUserInput(result->srs, bdata.target_srs.c_str());

		if (bdata.always_xy) {
			// Controlled by the global 'geometry_always_xy' setting. DuckDB GEOMETRY uses traditional GIS axis order
			// (lon, lat). Without this, GDAL 3.x defaults to authority-compliant order for EPSG:4326 (lat, lon).
			OSRSetAxisMappingStrategy(result->srs, OAMS_TRADITIONAL_GIS_ORDER);
		}
	}

	// Create Layer
	result->layer = GDALDatasetCreateLayer(result->dataset, bdata.layer_name.c_str(), result->srs, bdata.geometry_type,
	                                       bdata.layer_options);
	if (!result->layer) {
		ThrowGDALError("Could not create GDAL layer in dataset at: " + real_file_path);
	}

	// Create fields for all children
	idx_t geometry_field_count = 0;
	for (int64_t i = 0; i < result->schema.n_children; i++) {
		const auto child_schema = result->schema.children[i];

		// Geometry columns are written to the layer's geometry field
		if (static_cast<idx_t>(i) < bdata.is_geometry.size() && bdata.is_geometry[i]) {
			geometry_field_count++;
			if (geometry_field_count > 1) {
				throw NotImplementedException("Multiple geometry fields not supported yet");
			}
			continue;
		}

		// Skip the FID field
		if (strcmp(child_schema->name, OGRLayer::DEFAULT_ARROW_FID_NAME) == 0) {
			continue;
		}

		// Register normal attribute
		if (!OGR_L_CreateFieldFromArrowSchema(result->layer, child_schema, nullptr)) {
			ThrowGDALError("Could not create field in GDAL layer for column: " + string(child_schema->name));
		}
	}

	input.SetInitData<InitDataPtr>(std::move(result));
}

//----------------------------------------------------------------------------------------------------------------------
// Batch: convert the rows to Arrow arrays (may run in parallel)
//----------------------------------------------------------------------------------------------------------------------
class BatchData {
public:
	BatchData() = default;
	BatchData(const BatchData &) = delete;
	BatchData &operator=(const BatchData &) = delete;

	~BatchData() {
		for (auto &array : arrays) {
			if (array.release) {
				array.release(&array);
			}
		}
	}

	vector<ArrowArray> arrays;
};

using BatchDataPtr = unique_ptr<BatchData>;

void Batch(cxx::CopyFunction::CopyToBatchInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	const auto &bdata = input.GetBindData<BindData>();

	auto result = make_uniq<BatchData>();
	auto collection = input.TakeBatch();

	cxx::ArrowExporter exporter(context, bdata.types, bdata.names);
	auto drain = [&]() {
		ArrowArray array = {};
		while (exporter.NextArray(array)) {
			result->arrays.push_back(array);
			array = {};
		}
	};

	auto shared = collection.CreateSharedScanState();
	auto worker = collection.CreateWorkerScanState();
	cxx::DataChunk chunk(factory, bdata.types);
	while (collection.Scan(shared, worker, chunk)) {
		exporter.Append(chunk);
		drain();
	}
	exporter.Flush();
	drain();

	input.SetBatchData<BatchDataPtr>(std::move(result));
}

//----------------------------------------------------------------------------------------------------------------------
// Flush: write the arrays to the layer (serial per file)
//----------------------------------------------------------------------------------------------------------------------
void Flush(cxx::CopyFunction::CopyToFlushInput &input) {
	auto &state = *input.GetInitData<InitDataPtr>();
	auto &batch = *input.GetBatchData<BatchDataPtr>();

	for (auto &array : batch.arrays) {
		if (!OGR_L_WriteArrowBatch(state.layer, &state.schema, &array, nullptr)) {
			ThrowGDALError("Could not write Arrow batch to GDAL layer");
		}
		if (array.release) {
			array.release(&array);
		}
	}
	batch.arrays.clear();
}

//----------------------------------------------------------------------------------------------------------------------
// Finalize
//----------------------------------------------------------------------------------------------------------------------
void Finalize(cxx::CopyFunction::CopyToFinalizeInput &input) {
	auto &context = input.GetContext();
	auto &gstate = *input.GetInitData<InitDataPtr>();

	// Some drivers spread a single dataset over several files, such as the .shx, .dbf and .prj sidecars of an ESRI
	// Shapefile. When copying over an existing file, DuckDB rewrites the output path to a "tmp_*" name and renames only
	// that one file back after this function returns, which would leave the sidecars of this dataset behind under
	// their temporary name. Look up which files belong to this dataset while it is still open so they can be renamed.
	vector<string> sidecar_files;
	const auto tmp_file_name = StringUtil::GetFileName(gstate.file_path);
	if (StringUtil::StartsWith(tmp_file_name, "tmp_")) {
		auto file_list = GDALGetFileList(gstate.dataset);
		if (file_list) {
			for (auto i = 0; file_list[i]; i++) {
				const auto file_name = StringUtil::GetFileName(file_list[i]);
				if (file_name != tmp_file_name && StringUtil::StartsWith(file_name, "tmp_")) {
					sidecar_files.emplace_back(file_name);
				}
			}
			CSLDestroy(file_list);
		}
	}

	// Flush and close the dataset. If a flush fails we leave the dataset set so the destructor still closes it.
	if (GDALFlushCache(gstate.dataset) != CE_None) {
		ThrowGDALError("Could not flush GDAL dataset");
	}

	// GDALClose frees the dataset even on error, so clear the handle before checking to avoid a double close.
	const auto close_err = GDALClose(gstate.dataset);
	gstate.dataset = nullptr;
	if (close_err != CE_None) {
		ThrowGDALError("Could not close GDAL dataset");
	}

	// Rename the remaining files of the dataset so that the output is a complete dataset again. The main file is left
	// alone, as DuckDB renames that one itself. Drivers may report components they did not create: skip the missing.
	if (!sidecar_files.empty()) {
		const auto fs = context.GetFileSystem();
		const auto dir = GetFileDirectory(gstate.file_path);
		for (const auto &file_name : sidecar_files) {
			const auto source = JoinPath(dir, file_name);
			if (!fs.Exists(source)) {
				continue;
			}
			fs.Move(source, JoinPath(dir, file_name.substr(4)));
		}
	}
}

//----------------------------------------------------------------------------------------------------------------------
// Register
//----------------------------------------------------------------------------------------------------------------------
void Register(ExtensionLoader &loader) {
	auto fn = cxx::CopyFunction::Create(loader.GetFactory());
	fn.SetName("GDAL");
	fn.SetFileExtension("gdal");
	fn.SetCopyToBindCallback(Bind);
	fn.SetCopyToInitCallback(Init);
	fn.SetCopyToBatchCallback(Batch);
	fn.SetCopyToFlushCallback(Flush);
	fn.SetCopyToFinalizeCallback(Finalize);
	loader.GetExtension().Register(fn);
}

} // namespace gdal_copy

//======================================================================================================================
// GDAL LIST
//======================================================================================================================
namespace gdal_list {

struct GlobalState {
	idx_t current_idx = 0;
	idx_t driver_count = 0;
};

void Bind(cxx::TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	const auto varchar = LogicalType(LogicalType::VARCHAR).ToCxx(factory);
	const auto boolean = LogicalType(LogicalType::BOOLEAN).ToCxx(factory);
	input.AddResultColumn("short_name", varchar);
	input.AddResultColumn("long_name", varchar);
	input.AddResultColumn("can_create", boolean);
	input.AddResultColumn("can_copy", boolean);
	input.AddResultColumn("can_open", boolean);
	input.AddResultColumn("help_url", varchar);
}

void InitGlobal(cxx::TableFunction::InitGlobalInput &input) {
	input.SetGlobalState<GlobalState>();
}

void SetString(cxx::Vector &vec, idx_t row, const char *str) {
	if (!str) {
		vec.SetNull(row);
		return;
	}
	vec.AssignString(row, str);
}

void Scan(cxx::TableFunction::ExecInput &input) {
	auto &state = input.GetGlobalState<GlobalState>();
	auto output = input.GetOutputChunk();
	const auto capacity = output.GetCapacity();
	if (state.current_idx == 0) {
		state.driver_count = static_cast<idx_t>(GDALGetDriverCount());
	}

	vector<GDALDriverH> drivers;
	while (state.current_idx < state.driver_count && drivers.size() < capacity) {
		auto driver = GDALGetDriver(static_cast<int>(state.current_idx++));
		// Check if the driver is a vector driver
		if (!driver || GDALGetMetadataItem(driver, GDAL_DCAP_VECTOR, nullptr) == nullptr) {
			continue;
		}
		drivers.push_back(driver);
	}
	if (drivers.empty()) {
		return;
	}

	const auto count = drivers.size();
	auto short_names = output.GetVector(0);
	auto long_names = output.GetVector(1);
	auto can_create = output.GetVector(2);
	auto can_copy = output.GetVector(3);
	auto can_open = output.GetVector(4);
	auto help_urls = output.GetVector(5);
	for (idx_t col = 0; col < 6; col++) {
		output.GetVector(col).SetSize(count);
	}
	auto create_data = can_create.GetDataMutable<bool>();
	auto copy_data = can_copy.GetDataMutable<bool>();
	auto open_data = can_open.GetDataMutable<bool>();

	for (idx_t i = 0; i < count; i++) {
		const auto driver = drivers[i];
		SetString(short_names, i, GDALGetDriverShortName(driver));
		SetString(long_names, i, GDALGetDriverLongName(driver));
		create_data[i] = GDALGetMetadataItem(driver, GDAL_DCAP_CREATE, nullptr) != nullptr;
		copy_data[i] = GDALGetMetadataItem(driver, GDAL_DCAP_CREATECOPY, nullptr) != nullptr;
		open_data[i] = GDALGetMetadataItem(driver, GDAL_DCAP_OPEN, nullptr) != nullptr;
		const auto help_topic = GDALGetDriverHelpTopic(driver);
		if (help_topic) {
			help_urls.AssignString(i, string("https://gdal.org/") + help_topic);
		} else {
			help_urls.SetNull(i);
		}
	}
}

constexpr auto DESCRIPTION = R"(
	Returns the list of supported GDAL drivers and file formats

	Note that far from all of these drivers have been tested properly.
	Some may require additional options to be passed to work as expected.
	If you run into any issues please first consult the [consult the GDAL docs](https://gdal.org/drivers/vector/index.html).
)";

constexpr auto EXAMPLE = R"(
	SELECT * FROM ST_Drivers();
)";

void Register(ExtensionLoader &loader) {
	auto fn = cxx::TableFunction::Create(loader.GetFactory());
	fn.SetName("ST_Drivers");
	fn.SetBindCallback(Bind);
	fn.SetInitGlobalCallback(InitGlobal);
	fn.SetExecCallback(Scan);
	auto docs = fn.GetDocs();
	docs.SetDescription(FunctionBuilder::RemoveIndentAndTrailingWhitespace(DESCRIPTION));
	docs.AddExample("", FunctionBuilder::RemoveIndentAndTrailingWhitespace(EXAMPLE));
	docs.AddCategory("spatial");
	loader.GetExtension().Register(fn);
}

} // namespace gdal_list

//======================================================================================================================
// GDAL META
//======================================================================================================================
namespace gdal_meta {

class BindData {
public:
	vector<string> files;
	// Same meaning as in ST_Read: GDAL open options (e.g. "ENCODING=UTF-8" for a shapefile whose .dbf is not in the
	// encoding its header declares) and the drivers GDAL may try.
	CPLStringList dataset_options;
	CPLStringList dataset_drivers;
};

LogicalType GetCRSType() {
	return LogicalType::STRUCT({
	    {"name", LogicalType::VARCHAR},
	    {"auth_name", LogicalType::VARCHAR},
	    {"auth_code", LogicalType::VARCHAR},
	    {"wkt", LogicalType::VARCHAR},
	    {"proj4", LogicalType::VARCHAR},
	    {"projjson", LogicalType::VARCHAR},
	});
}

LogicalType GetGeometryFieldType() {
	return LogicalType::STRUCT({
	    {"name", LogicalType::VARCHAR},
	    {"type", LogicalType::VARCHAR},
	    {"nullable", LogicalType::BOOLEAN},
	    {"crs", GetCRSType()},
	});
}

LogicalType GetStandardFieldType() {
	return LogicalType::STRUCT({
	    {"name", LogicalType::VARCHAR},
	    {"type", LogicalType::VARCHAR},
	    {"subtype", LogicalType::VARCHAR},
	    {"nullable", LogicalType::BOOLEAN},
	    {"unique", LogicalType::BOOLEAN},
	    {"width", LogicalType::BIGINT},
	    {"precision", LogicalType::BIGINT},
	});
}

LogicalType GetLayerType() {
	return LogicalType::STRUCT({
	    {"name", LogicalType::VARCHAR},
	    {"feature_count", LogicalType::BIGINT},
	    {"geometry_fields", LogicalType::LIST(GetGeometryFieldType())},
	    {"fields", LogicalType::LIST(GetStandardFieldType())},
	});
}

//! Expands one path the user gave into the files to read
void AddFiles(const cxx::FileSystem &fs, const string &path, vector<string> &files) {
	// For /vsi* paths and GDAL driver-prefixed URLs (e.g., "WFS:https://..."), there is nothing to glob
	if (StringUtil::StartsWith(path, "/vsi") || DuckDBFileSystemPrefix::IsGDALDriverPrefixedURL(path)) {
		files.push_back(path);
		return;
	}
	for (auto &file : fs.Glob(path)) {
		files.push_back(std::move(file));
	}
}

void Bind(cxx::TableFunction::BindInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	CurrentFactoryGuard factory_guard(&factory);

	input.AddResultColumn("file_name", LogicalType(LogicalType::VARCHAR).ToCxx(factory));
	input.AddResultColumn("driver_short_name", LogicalType(LogicalType::VARCHAR).ToCxx(factory));
	input.AddResultColumn("driver_long_name", LogicalType(LogicalType::VARCHAR).ToCxx(factory));
	input.AddResultColumn("layers", LogicalType::LIST(GetLayerType()).ToCxx(factory));

	BindData result;

	// Check external access for the paths that bypass the DuckDB file system
	const auto &file_prefix = DuckDBFileSystemPrefix::GetOrCreate(context);

	const auto fs = context.GetFileSystem();
	const auto input_val = Value::FromCxx(input.GetConstantArgument(0));
	if (input_val.IsNull()) {
		throw BinderException("ST_Read_Meta: the path must not be NULL");
	}
	if (input_val.type().id() == LogicalTypeId::LIST) {
		for (auto &child : ListValue::GetChildren(input_val)) {
			if (child.IsNull()) {
				continue;
			}
			AddFiles(fs, child.GetValue<string>(), result.files);
		}
	} else {
		AddFiles(fs, input_val.GetValue<string>(), result.files);
	}
	for (auto &file : result.files) {
		// Fails early when external access is disabled for a path GDAL would open itself
		(void)file_prefix.AddPrefix(file);
	}

	gdal_read::AddStringList(result.dataset_options, GetNamedArgument(input, "open_options"));
	gdal_read::AddStringList(result.dataset_drivers, GetNamedArgument(input, "allowed_drivers"));

	input.SetBindData<BindData>(std::move(result));
}

struct GlobalState {
	idx_t current_idx = 0;
};

void InitGlobal(cxx::TableFunction::InitGlobalInput &input) {
	DuckDBFileSystemPrefix::GetOrCreate(input.GetContext());
	input.SetGlobalState<GlobalState>();
}

Value GetLayerData(const GDALDatasetUniquePtr &dataset) {
	vector<Value> layer_values;
	for (const auto &layer : dataset->GetLayers()) {
		child_list_t<Value> layer_value_fields;

		layer_value_fields.emplace_back("name", VarcharOrNull(layer->GetName()));
		layer_value_fields.emplace_back("feature_count", Value::BIGINT(static_cast<int64_t>(layer->GetFeatureCount())));

		vector<Value> geometry_fields;
		for (const auto &field : layer->GetLayerDefn()->GetGeomFields()) {
			child_list_t<Value> geometry_field_value_fields;
			auto field_name = field->GetNameRef();
			if (!field_name || std::strlen(field_name) == 0) {
				field_name = "geom";
			}
			geometry_field_value_fields.emplace_back("name", Value(string(field_name)));
			geometry_field_value_fields.emplace_back("type", VarcharOrNull(OGRGeometryTypeToName(field->GetType())));
			geometry_field_value_fields.emplace_back("nullable", Value::BOOLEAN(field->IsNullable() != 0));

			const auto crs = field->GetSpatialRef();
			if (crs != nullptr) {
				child_list_t<Value> crs_value_fields;
				crs_value_fields.emplace_back("name", VarcharOrNull(crs->GetName()));
				crs_value_fields.emplace_back("auth_name", VarcharOrNull(crs->GetAuthorityName(nullptr)));
				crs_value_fields.emplace_back("auth_code", VarcharOrNull(crs->GetAuthorityCode(nullptr)));

				char *wkt_ptr = nullptr;
				crs->exportToWkt(&wkt_ptr);
				crs_value_fields.emplace_back("wkt", VarcharOrNull(wkt_ptr));
				CPLFree(wkt_ptr);

				char *proj4_ptr = nullptr;
				crs->exportToProj4(&proj4_ptr);
				crs_value_fields.emplace_back("proj4", VarcharOrNull(proj4_ptr));
				CPLFree(proj4_ptr);

				char *projjson_ptr = nullptr;
				crs->exportToPROJJSON(&projjson_ptr, nullptr);
				crs_value_fields.emplace_back("projjson", VarcharOrNull(projjson_ptr));
				CPLFree(projjson_ptr);

				geometry_field_value_fields.emplace_back("crs", Value::STRUCT(std::move(crs_value_fields)));
			} else {
				geometry_field_value_fields.emplace_back("crs", Value(GetCRSType()));
			}

			geometry_fields.push_back(Value::STRUCT(std::move(geometry_field_value_fields)));
		}
		layer_value_fields.emplace_back("geometry_fields",
		                                Value::LIST(GetGeometryFieldType(), std::move(geometry_fields)));

		vector<Value> standard_fields;
		for (const auto &field : layer->GetLayerDefn()->GetFields()) {
			child_list_t<Value> standard_field_value_fields;
			standard_field_value_fields.emplace_back("name", VarcharOrNull(field->GetNameRef()));
			standard_field_value_fields.emplace_back("type", VarcharOrNull(OGR_GetFieldTypeName(field->GetType())));
			standard_field_value_fields.emplace_back("subtype",
			                                         VarcharOrNull(OGR_GetFieldSubTypeName(field->GetSubType())));
			standard_field_value_fields.emplace_back("nullable", Value::BOOLEAN(field->IsNullable() != 0));
			standard_field_value_fields.emplace_back("unique", Value::BOOLEAN(field->IsUnique() != 0));
			standard_field_value_fields.emplace_back("width", Value::BIGINT(field->GetWidth()));
			standard_field_value_fields.emplace_back("precision", Value::BIGINT(field->GetPrecision()));
			standard_fields.push_back(Value::STRUCT(std::move(standard_field_value_fields)));
		}
		layer_value_fields.emplace_back("fields", Value::LIST(GetStandardFieldType(), std::move(standard_fields)));

		layer_values.push_back(Value::STRUCT(std::move(layer_value_fields)));
	}

	return Value::LIST(GetLayerType(), std::move(layer_values));
}

struct MetaRow {
	string file_name;
	string driver_short_name;
	Value driver_long_name;
	Value layers;
};

void Scan(cxx::TableFunction::ExecInput &input) {
	auto &context = input.GetContext();
	auto &factory = context.GetFactory();
	CurrentFactoryGuard factory_guard(&factory);
	const auto &bdata = input.GetBindData<BindData>();
	auto &gstate = input.GetGlobalState<GlobalState>();

	const auto &file_prefix = DuckDBFileSystemPrefix::GetOrCreate(context);

	auto output = input.GetOutputChunk();
	const auto capacity = output.GetCapacity();

	vector<MetaRow> rows;
	while (gstate.current_idx < bdata.files.size() && rows.size() < capacity) {
		const auto &file = bdata.files[gstate.current_idx++];
		const auto prefixed_file_name = file_prefix.AddPrefix(file);

		GDALDatasetUniquePtr dataset;
		try {
			dataset = GDALDatasetUniquePtr(
			    GDALDataset::FromHandle(GDALOpenEx(prefixed_file_name.c_str(), GDAL_OF_VECTOR | GDAL_OF_VERBOSE_ERROR,
			                                       bdata.dataset_drivers, bdata.dataset_options, nullptr)));
		} catch (...) {
			// Just skip anything we cant open
			continue;
		}
		if (!dataset) {
			CPLErrorReset();
			continue;
		}

		MetaRow row;
		row.file_name = file;
		const auto driver = dataset->GetDriver();
		row.driver_short_name = driver->GetDescription();
		row.driver_long_name = VarcharOrNull(driver->GetMetadataItem(GDAL_DMD_LONGNAME));
		row.layers = GetLayerData(dataset);
		rows.push_back(std::move(row));
	}
	if (rows.empty()) {
		return;
	}

	const auto count = rows.size();
	for (idx_t col = 0; col < 4; col++) {
		output.GetVector(col).SetSize(count);
	}
	auto file_names = output.GetVector(0);
	auto short_names = output.GetVector(1);
	auto long_names = output.GetVector(2);
	auto layers = output.GetVector(3);
	for (idx_t i = 0; i < count; i++) {
		auto &row = rows[i];
		file_names.AssignString(i, row.file_name);
		short_names.AssignString(i, row.driver_short_name);
		if (row.driver_long_name.IsNull()) {
			long_names.SetNull(i);
		} else {
			long_names.AssignString(i, StringValue::Get(row.driver_long_name));
		}
		layers.SetValue(i, row.layers.ToCxx(factory));
	}
}

constexpr auto DESCRIPTION = R"(
	    Read the metadata from a variety of geospatial file formats using the GDAL library.

	    The `ST_Read_Meta` table function accompanies the `ST_Read` table function, but instead of reading the contents of a file, this function scans the metadata instead.
	    Since the data model of the underlying GDAL library is quite flexible, most of the interesting metadata is within the returned `layers` column, which is a somewhat complex nested structure of DuckDB `STRUCT` and `LIST` types.
	)";

constexpr auto EXAMPLE = R"(
	    -- Find the coordinate reference system authority name and code for the first layers first geometry column in the file
	    SELECT
	        layers[1].geometry_fields[1].crs.auth_name as name,
	        layers[1].geometry_fields[1].crs.auth_code as code
	    FROM st_read_meta('../../tmp/data/amsterdam_roads.fgb');
	)";

void Register(ExtensionLoader &loader) {
	auto &factory = loader.GetFactory();
	const auto varchar_list = LogicalType::LIST(LogicalType::VARCHAR);
	// One overload for a path or glob, one for a list of them
	for (const auto &path_type : {LogicalType(LogicalType::VARCHAR), varchar_list}) {
		auto fn = cxx::TableFunction::Create(factory);
		fn.SetName("ST_Read_Meta");
		fn.WithSignature([&](cxx::FunctionSignature &sig) {
			sig.AddParameter("path", path_type.ToCxx(factory), cxx::FunctionParameterKind::POSITIONAL_ONLY);
			sig.AddTypedKwarg("options", "open_options", varchar_list.ToCxx(factory));
			sig.AddTypedKwarg("options", "allowed_drivers", varchar_list.ToCxx(factory));
		});
		fn.SetBindCallback(Bind);
		fn.SetInitGlobalCallback(InitGlobal);
		fn.SetExecCallback(Scan);
		auto docs = fn.GetDocs();
		docs.SetDescription(FunctionBuilder::RemoveIndentAndTrailingWhitespace(DESCRIPTION));
		docs.AddExample("", FunctionBuilder::RemoveIndentAndTrailingWhitespace(EXAMPLE));
		docs.AddCategory("spatial");
		loader.GetExtension().Register(fn);
	}
}

} // namespace gdal_meta
} // namespace

//======================================================================================================================
// GDAL MODULE
//======================================================================================================================
void RegisterGDALModule(ExtensionLoader &loader) {

	// Load GDAL (once)
	static std::once_flag loaded;
	std::call_once(loaded, [&]() {
		// Register all embedded drivers (dont go looking for plugins)
		OGRRegisterAllInternal();

		// GDAL error handler. For ordinary failures we MUST NOT throw from here: GDAL is not exception-safe. Those are
		// recorded in GDAL's thread-local state (CPLGetLastError*) and surfaced at our call boundaries by
		// ThrowGDALError().
		//
		// CE_Fatal is the exception: GDAL would otherwise abort() the whole process right after the handler returns.
		// Throwing here pre-empts that abort. We accept the risk of unwinding through GDAL on a fatal error since the
		// process was going to die regardless.
		CPLSetErrorHandler([](CPLErr e, int /*code*/, const char *raw_msg) {
			if (e == CE_Fatal) {
				throw InternalException("Fatal GDAL error: " + CleanGDALMessage(raw_msg));
			}
		});
	});

	gdal_read::Register(loader);
	gdal_copy::Register(loader);
	gdal_list::Register(loader);
	gdal_meta::Register(loader);
}

} // namespace spatial
