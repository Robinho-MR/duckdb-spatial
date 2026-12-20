#include "spatial/compat/compat_function.hpp"
#include "spatial/modules/osm/osm_module.hpp"

#include "protozero/pbf_reader.hpp"
#include "spatial/spatial_types.hpp"
#include "zlib.h"

#include <spatial/util/function_builder.hpp>

namespace spatial {

namespace {
//------------------------------------------------------------------------------
// Utils
//------------------------------------------------------------------------------

namespace pz = protozero;

int32_t ReadInt32BigEndian(const_data_ptr_t ptr) {
	return static_cast<int32_t>((static_cast<uint32_t>(ptr[0]) << 24) | (static_cast<uint32_t>(ptr[1]) << 16) |
	                            (static_cast<uint32_t>(ptr[2]) << 8) | static_cast<uint32_t>(ptr[3]));
}

Vector &MapKeys(Vector &map) {
	return StructVector::GetEntries(ListVector::GetChildMutable(map))[0];
}

Vector &MapValues(Vector &map) {
	return StructVector::GetEntries(ListVector::GetChildMutable(map))[1];
}

//------------------------------------------------------------------------------
// OSM Table Function
//------------------------------------------------------------------------------

struct BindData {
	string file_name;

	explicit BindData(string file_name) : file_name(std::move(file_name)) {
	}
};

void Bind(cxx::TableFunction::BindInput &input) {
	auto &factory = input.GetContext().GetFactory();
	CurrentFactoryGuard guard(&factory);

	const auto add_column = [&](const char *name, const LogicalType &type) {
		input.AddResultColumn(name, type.ToCxx(factory));
	};

	// An enum type for all osm kinds
	add_column("kind", LogicalType::ENUM({"node", "way", "relation", "changeset"}));
	add_column("id", LogicalType::BIGINT);
	add_column("tags", LogicalType::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR));
	add_column("refs", LogicalType::LIST(LogicalType::BIGINT));
	add_column("lat", LogicalType::DOUBLE);
	add_column("lon", LogicalType::DOUBLE);
	add_column("ref_roles", LogicalType::LIST(LogicalType::VARCHAR));
	// An enum type for the member kind
	add_column("ref_types", LogicalType::LIST(LogicalType::ENUM({"node", "way", "relation"})));

	// Create bind data
	const auto file_value = Value::FromCxx(input.GetConstantArgument(0));
	if (file_value.IsNull()) {
		throw InvalidInputException("ST_ReadOSM: the file name must not be NULL");
	}
	input.SetBindData<BindData>(StringValue::Get(file_value));
}

enum class FileBlockType { Header, Data };

struct OsmBlob {
	FileBlockType type;
	unique_ptr<data_t[]> data;
	idx_t size;
	idx_t blob_idx;

	explicit OsmBlob(FileBlockType type, unique_ptr<data_t[]> data, idx_t size, idx_t blob_idx)
	    : type(type), data(std::move(data)), size(size), blob_idx(blob_idx) {
	}
};

struct FileBlock {
	FileBlockType type;          // type of block
	unique_ptr<data_t[]> data; // raw or decompressed data
	idx_t size;                  // size of the data
	idx_t block_idx;             // index of the block in the file

	explicit FileBlock(FileBlockType type, unique_ptr<data_t[]> data, idx_t size, idx_t block_idx)
	    : type(type), data(std::move(data)), size(size), block_idx(block_idx) {
	}
};

unique_ptr<FileBlock> DecompressBlob(OsmBlob &blob) {
	pz::pbf_reader reader(reinterpret_cast<const char *>(blob.data.get()), blob.size);

	// TODO: For now we assume they are all zlib compressed
	reader.next(2);
	auto blob_uncompressed_size = reader.get_int32();
	reader.next(3);
	auto view = reader.get_view();

	if (blob_uncompressed_size < 0) {
		throw ParserException("Invalid uncompressed blob size");
	}
	auto uncompressed_handle = make_unsafe_uniq_array<data_t>(MaxValue<idx_t>(1, blob_uncompressed_size));
	auto uncompressed_ptr = uncompressed_handle.get();

	z_stream zstream = {};
	zstream.avail_in = static_cast<uInt>(view.size());
	zstream.next_in = (Bytef *)view.data();
	zstream.avail_out = static_cast<uInt>(blob_uncompressed_size);
	zstream.next_out = (Bytef *)uncompressed_ptr;
	auto ok = inflateInit(&zstream);
	if (ok != Z_OK) {
		throw ParserException("Failed to initialize zlib");
	}
	ok = inflate(&zstream, Z_FINISH);
	if (ok != Z_STREAM_END) {
		inflateEnd(&zstream);
		throw ParserException("Failed to inflate zlib");
	}
	inflateEnd(&zstream);
	// Cool, we have the uncompressed data

	return make_uniq<FileBlock>(blob.type, std::move(uncompressed_handle), blob_uncompressed_size, blob.blob_idx);
}

class GlobalState {
	mutex lock;
	cxx::FileHandle handle;
	idx_t file_size;
	idx_t offset;
	bool done;
	idx_t blob_index;
	atomic<idx_t> bytes_read;

	void ReadExact(data_ptr_t buffer, idx_t size) {
		idx_t total = 0;
		while (total < size) {
			const auto n = handle.Read(buffer + total, size - total);
			if (n == 0) {
				throw ParserException("Unexpected end of file when reading OSM file");
			}
			total += n;
		}
		offset += size;
	}

public:
	GlobalState(cxx::FileHandle handle_p, idx_t file_size)
	    : handle(std::move(handle_p)), file_size(file_size), offset(0), done(false), blob_index(0), bytes_read(0) {
	}

	double GetProgress() const {
		if (file_size == 0) {
			return 1.0;
		}
		return static_cast<double>(bytes_read.load()) / static_cast<double>(file_size);
	}

	unique_ptr<OsmBlob> GetNextBlob() {
		lock_guard<mutex> glock(lock);

		if (done) {
			return nullptr;
		}
		if (offset >= file_size) {
			done = true;
			return nullptr;
		}

		// The format is a repeating sequence of:
		//    int4: length of the BlobHeader message in network byte order
		//    serialized BlobHeader message
		//    serialized Blob message (size is given in the header)

		// Read the length of the BlobHeader
		data_t header_length_be[4];
		if (offset + sizeof(int32_t) > file_size) {
			throw ParserException("Unexpected end of file when reading BlobHeader");
		}
		ReadExact(header_length_be, sizeof(int32_t));

		const auto header_length = ReadInt32BigEndian(header_length_be);

		// Sanity check
		if (header_length < 0 || offset + static_cast<idx_t>(header_length) > file_size) {
			throw ParserException("Unexpected end of file when reading BlobHeader");
		}

		// Read the BlobHeader
		auto header_buffer = make_unsafe_uniq_array<data_t>(MaxValue<idx_t>(1, header_length));
		ReadExact(header_buffer.get(), header_length);

		pz::pbf_reader reader(char_ptr_cast(header_buffer.get()), header_length);

		// 1 - type of the blob
		reader.next(1);
		auto type_str = reader.get_string();
		FileBlockType type;
		if (type_str == "OSMHeader") {
			type = FileBlockType::Header;
		} else if (type_str == "OSMData") {
			type = FileBlockType::Data;
		} else {
			throw ParserException("Unexpected fileblock type in Blob");
		}
		// 3 - size of the next blob
		reader.next(3);
		auto blob_length = reader.get_int32(); // size of the next blob

		// Sanity check
		if (blob_length < 0 || offset + static_cast<idx_t>(blob_length) > file_size) {
			throw ParserException("Unexpected end of file when reading Blob");
		}

		// Read the Blob
		auto blob_buffer = make_unsafe_uniq_array<data_t>(MaxValue<idx_t>(1, blob_length));
		ReadExact(blob_buffer.get(), blob_length);

		bytes_read = offset;

		return make_uniq<OsmBlob>(type, std::move(blob_buffer), blob_length, blob_index++);
	}
};

idx_t GetMaxThreads(cxx::Context &context) {
	ClientContext client(&context);
	Value threads;
	if (client.TryGetCurrentSetting("threads", threads) && !threads.IsNull()) {
		const auto count = threads.GetValue<int64_t>();
		if (count > 0) {
			return static_cast<idx_t>(count);
		}
	}
	return 1;
}

void InitGlobal(cxx::TableFunction::InitGlobalInput &input) {
	auto &bind_data = input.GetBindData<BindData>();
	auto &context = input.GetContext();
	CurrentFactoryGuard guard(&context.GetFactory());

	auto fs = context.GetFileSystem();
	// A shared lock keeps writers out while we read; it is advisory, a file system that cannot lock still opens
	auto handle = fs.OpenFile(bind_data.file_name, {cxx::FileFlags::READ, cxx::FileFlags::SHARED_LOCK});
	auto file_size = handle.Size();

	auto global_state = make_uniq<GlobalState>(std::move(handle), file_size);

	// Read the first blob to get the header
	auto blob = global_state->GetNextBlob();
	if (!blob || blob->type != FileBlockType::Header) {
		throw ParserException("First blob in file is not a header");
	}

	input.SetMaxThreads(GetMaxThreads(context));
	input.SetGlobalState<std::unique_ptr<GlobalState>>(std::move(global_state));
}

struct LocalState {
	unique_ptr<FileBlock> block;
	//! The index of the block the rows of the last chunk came from
	idx_t batch_index = 0;
	vector<string> string_table;
	int32_t granularity;
	int64_t lat_offset;
	int64_t lon_offset;

	LocalState() = default;

	void SetBlock(unique_ptr<FileBlock> block_p) {
		block = std::move(block_p);
		batch_index = block->block_idx;
		Reset();
	}

	void Reset() {
		string_table.clear();
		granularity = 100;
		lat_offset = 0;
		lon_offset = 0;

		block_reader = pz::pbf_reader(const_char_ptr_cast(block->data.get()), block->size);
		block_reader.next(1); // String table
		auto string_table_reader = block_reader.get_message();
		while (string_table_reader.next(1)) {
			string_table.push_back(string_table_reader.get_string());
		}

		// Need to read ahead without advancing block_reader
		auto reader_copy = block_reader;

		// Read the granularity and optional offsets
		if (reader_copy.next(17)) {
			granularity = reader_copy.get_int32();
		}
		if (reader_copy.next(19)) {
			lat_offset = reader_copy.get_int64();
		}
		if (reader_copy.next(20)) {
			lon_offset = reader_copy.get_int64();
		}

		state = ParseState::Block;
	}

	pz::pbf_reader block_reader;
	pz::pbf_reader group_reader;

	idx_t dense_node_index;
	vector<int64_t> dense_node_ids;
	vector<uint32_t> dense_node_tags;
	vector<list_entry_t> dense_node_tag_entries;
	vector<int64_t> dense_node_lats;
	vector<int64_t> dense_node_lons;

	enum class ParseState { Block, Group, DenseNodes, End };

	ParseState state = ParseState::Block;

	// Returns false if there is data left to read but we've reached the capacity
	// Returns true if block is empty and we are done
	bool TryRead(DataChunk &output, idx_t &index, idx_t capacity) {
		// Main finite state machine
		while (index < capacity) {
			switch (state) {
			case ParseState::Block:
				if (block_reader.next(2)) {
					group_reader = block_reader.get_message();
					state = ParseState::Group;
				} else {
					state = ParseState::End;
				}
				break;
			case ParseState::Group:
				if (group_reader.next()) {
					switch (group_reader.tag()) {
						// Nodes
					case 1: {
						ScanNode(output, index, capacity);
					} break;
						// Dense nodes
					case 2: {
						PrepareDenseNodes(output, index, capacity);
						state = ParseState::DenseNodes;
					} break;
						// Way
					case 3: {
						ScanWay(output, index, capacity);
					} break;
						// Relation
					case 4: {
						ScanRelation(output, index, capacity);
					} break;
						// Changeset
					case 5: {
						// Skip for now.
						group_reader.skip();
					} break;
					default: {
						group_reader.skip();
					} break;
					}
				} else {
					state = ParseState::Block;
				}
				break;
			case ParseState::DenseNodes: {
				auto done = ScanDenseNodes(output, index, capacity);
				if (done) {
					state = ParseState::Group;
				}
			} break;
			case ParseState::End:
			default:
				return true;
			}
		}
		return false;
	}

	void ScanNode(DataChunk &output, idx_t &index, idx_t capacity) {

		auto node = group_reader.get_message();

		pz::iterator_range<pz::const_varint_iterator<uint32_t>> key_iter;
		pz::iterator_range<pz::const_varint_iterator<uint32_t>> val_iter;

		while (node.next()) {
			switch (node.tag()) {
			case 1: { // ID
				auto id = node.get_int64();
				FlatVector::GetDataMutable<uint8_t>(output.data[0])[index] = 0;
				FlatVector::GetDataMutable<int64_t>(output.data[1])[index] = id;
			} break;
			case 2: { // Tag Keys
				key_iter = node.get_packed_uint32();
			} break;
			case 3: { // Tag Vals
				val_iter = node.get_packed_uint32();
			} break;
			case 8: { // Lat
				auto lat = node.get_sint64();
				FlatVector::GetDataMutable<double>(output.data[4])[index] = 0.000000001 * (lat_offset + (granularity * lat));
			} break;
			case 9: { // Lon
				auto lon = node.get_sint64();
				FlatVector::GetDataMutable<double>(output.data[5])[index] = 0.000000001 * (lon_offset + (granularity * lon));
			} break;
			default:
				node.skip();
			}
		}

		// Read tags
		if (!key_iter.empty() && !val_iter.empty()) {
			auto tag_count = key_iter.size();
			auto total_tags = ListVector::GetListSize(output.data[2]);
			ListVector::Reserve(output.data[2], total_tags + tag_count);
			ListVector::SetListSize(output.data[2], total_tags + tag_count);
			auto &tag_entry = FlatVector::GetDataMutable<list_entry_t>(output.data[2])[index];

			tag_entry.offset = total_tags;
			tag_entry.length = tag_count;

			auto &key_vector = MapKeys(output.data[2]);
			auto &value_vector = MapValues(output.data[2]);

			auto keys = key_iter.begin();
			auto vals = val_iter.begin();
			for (idx_t i = tag_entry.offset; i < tag_entry.offset + tag_count; i++) {
				FlatVector::GetDataMutable<string_t>(key_vector)[i] =
				    StringVector::AddString(key_vector, string_table[*keys++]);
				FlatVector::GetDataMutable<string_t>(value_vector)[i] =
				    StringVector::AddString(value_vector, string_table[*vals++]);
			}
		} else {
			FlatVector::SetNull(output.data[2], index, true);
		}

		// Node has no refs, ref_roles or ref_types
		FlatVector::SetNull(output.data[3], index, true);
		FlatVector::SetNull(output.data[6], index, true);
		FlatVector::SetNull(output.data[7], index, true);

		index++;
	}

	void PrepareDenseNodes(DataChunk &output, idx_t &index, idx_t capacity) {
		dense_node_index = 0;
		dense_node_ids.clear();
		dense_node_tags.clear();
		dense_node_tag_entries.clear();
		dense_node_lats.clear();
		dense_node_lons.clear();

		auto dense_nodes = group_reader.get_message();

		while (dense_nodes.next()) {
			switch (dense_nodes.tag()) {
			case 1: { // ID
				auto ids = dense_nodes.get_packed_sint64();
				int64_t last_id = 0;
				for (auto id : ids) {
					last_id += id;
					dense_node_ids.push_back(last_id);
				}
			} break;
			case 8: { // Lats
				auto lats = dense_nodes.get_packed_sint64();
				int64_t last_lat = 0;
				for (auto lat : lats) {
					last_lat += lat;
					dense_node_lats.push_back(last_lat);
				}
			} break;
			case 9: { // Lons
				auto lons = dense_nodes.get_packed_sint64();
				int64_t last_lon = 0;
				for (auto lon : lons) {
					last_lon += lon;
					dense_node_lons.push_back(last_lon);
				}
			} break;
			case 10: { // Tags
				auto tags = dense_nodes.get_packed_uint32();
				idx_t entry_offset = 0;
				for (auto tag : tags) {
					if (tag == 0) {
						auto len = dense_node_tags.size() - entry_offset;
						dense_node_tag_entries.push_back(list_entry_t {entry_offset, len});
						entry_offset = dense_node_tags.size();
					} else {
						dense_node_tags.push_back(tag);
					}
				}
			} break;
			default:
				dense_nodes.skip();
			}
		}
	}

	void ScanWay(DataChunk &output, idx_t &index, idx_t capacity) {
		auto way = group_reader.get_message();

		pz::iterator_range<pz::const_varint_iterator<uint32_t>> key_iter;
		pz::iterator_range<pz::const_varint_iterator<uint32_t>> val_iter;
		pz::iterator_range<pz::const_svarint_iterator<int64_t>> ref_iter;

		while (way.next()) {
			switch (way.tag()) {
			case 1: { // ID
				auto id = way.get_int64();
				FlatVector::GetDataMutable<uint8_t>(output.data[0])[index] = 1;
				FlatVector::GetDataMutable<int64_t>(output.data[1])[index] = id;
				FlatVector::SetNull(output.data[4], index, true);
				FlatVector::SetNull(output.data[5], index, true);
				FlatVector::SetNull(output.data[6], index, true);
				FlatVector::SetNull(output.data[7], index, true);
			} break;
			case 2: { // Tag Keys
				key_iter = way.get_packed_uint32();
			} break;
			case 3: { // Tag Vals
				val_iter = way.get_packed_uint32();
			} break;
			case 8: { // Refs
				ref_iter = way.get_packed_sint64();
			} break;
			default:
				way.skip();
			}
		}
		if (!key_iter.empty() && !val_iter.empty()) {
			auto tag_count = key_iter.size();
			auto total_tags = ListVector::GetListSize(output.data[2]);
			ListVector::Reserve(output.data[2], total_tags + tag_count);
			ListVector::SetListSize(output.data[2], total_tags + tag_count);
			auto &tag_entry = FlatVector::GetDataMutable<list_entry_t>(output.data[2])[index];

			tag_entry.offset = total_tags;
			tag_entry.length = tag_count;

			auto &key_vector = MapKeys(output.data[2]);
			auto &value_vector = MapValues(output.data[2]);

			auto keys = key_iter.begin();
			auto vals = val_iter.begin();
			for (idx_t i = tag_entry.offset; i < tag_entry.offset + tag_count; i++) {
				FlatVector::GetDataMutable<string_t>(key_vector)[i] =
				    StringVector::AddString(key_vector, string_table[*keys++]);
				FlatVector::GetDataMutable<string_t>(value_vector)[i] =
				    StringVector::AddString(value_vector, string_table[*vals++]);
			}
		} else {
			FlatVector::SetNull(output.data[2], index, true);
		}

		if (!ref_iter.empty()) {
			auto ref_count = ref_iter.size();
			auto total_refs = ListVector::GetListSize(output.data[3]);
			ListVector::Reserve(output.data[3], total_refs + ref_count);
			ListVector::SetListSize(output.data[3], total_refs + ref_count);
			auto &ref_entry = FlatVector::GetDataMutable<list_entry_t>(output.data[3])[index];
			auto &ref_vector = ListVector::GetChildMutable(output.data[3]);
			ref_entry.offset = total_refs;
			ref_entry.length = ref_count;

			auto ref_data = FlatVector::GetDataMutable<int64_t>(ref_vector);

			int64_t last_ref = 0;
			for (auto ref : ref_iter) {
				last_ref += ref;
				ref_data[total_refs++] = last_ref;
			}
		} else {
			FlatVector::SetNull(output.data[3], index, true);
		}

		index++;
	}

	void ScanRelation(DataChunk &output, idx_t &index, idx_t capacity) {
		auto relation = group_reader.get_message();

		pz::iterator_range<pz::const_varint_iterator<uint32_t>> key_iter;
		pz::iterator_range<pz::const_varint_iterator<uint32_t>> val_iter;
		pz::iterator_range<pz::const_varint_iterator<int32_t>> role_iter;
		pz::iterator_range<pz::const_svarint_iterator<int64_t>> ref_iter;
		pz::iterator_range<pz::const_varint_iterator<int32_t>> type_iter;

		while (relation.next()) {
			switch (relation.tag()) {
			case 1: { // ID
				auto id = relation.get_int64();
				FlatVector::GetDataMutable<uint8_t>(output.data[0])[index] = 2;
				FlatVector::GetDataMutable<int64_t>(output.data[1])[index] = id;
				FlatVector::SetNull(output.data[4], index, true);
				FlatVector::SetNull(output.data[5], index, true);
			} break;
			case 2: { // Tag Keys
				key_iter = relation.get_packed_uint32();
			} break;
			case 3: { // Tag Vals
				val_iter = relation.get_packed_uint32();
			} break;
			case 8: { // Roles
				role_iter = relation.get_packed_int32();
			} break;
			case 9: { // Refs
				ref_iter = relation.get_packed_sint64();
			} break;
			case 10: { // Types
				type_iter = relation.get_packed_int32();
			} break;
			default:
				relation.skip();
			}
		}

		// Read tags
		if (!key_iter.empty() && !val_iter.empty()) {
			auto tag_count = key_iter.size();

			auto total_tags = ListVector::GetListSize(output.data[2]);
			ListVector::Reserve(output.data[2], total_tags + tag_count);
			ListVector::SetListSize(output.data[2], total_tags + tag_count);
			auto &tag_entry = FlatVector::GetDataMutable<list_entry_t>(output.data[2])[index];

			tag_entry.offset = total_tags;
			tag_entry.length = tag_count;

			auto &key_vector = MapKeys(output.data[2]);
			auto &value_vector = MapValues(output.data[2]);

			auto keys = key_iter.begin();
			auto vals = val_iter.begin();
			for (idx_t i = tag_entry.offset; i < tag_entry.offset + tag_count; i++) {
				FlatVector::GetDataMutable<string_t>(key_vector)[i] =
				    StringVector::AddString(key_vector, string_table[*keys++]);
				FlatVector::GetDataMutable<string_t>(value_vector)[i] =
				    StringVector::AddString(value_vector, string_table[*vals++]);
			}
		} else {
			FlatVector::SetNull(output.data[2], index, true);
		}

		// Roles
		if (!role_iter.empty()) {
			auto role_count = role_iter.size();

			auto total_roles = ListVector::GetListSize(output.data[6]);
			ListVector::Reserve(output.data[6], total_roles + role_count);
			ListVector::SetListSize(output.data[6], total_roles + role_count);
			auto &role_entry = FlatVector::GetDataMutable<list_entry_t>(output.data[6])[index];
			auto &role_vector = ListVector::GetChildMutable(output.data[6]);
			role_entry.offset = total_roles;
			role_entry.length = role_count;

			auto roles = role_iter.begin();
			for (idx_t i = role_entry.offset; i < role_entry.offset + role_count; i++) {
				auto &role_str = string_table[*roles++];
				if (role_str.empty()) {
					FlatVector::SetNull(role_vector, i, true);
				} else {
					FlatVector::GetDataMutable<string_t>(role_vector)[i] = StringVector::AddString(role_vector, role_str);
				}
			}
		} else {
			FlatVector::SetNull(output.data[6], index, true);
		}

		// Refs
		if (!ref_iter.empty()) {
			auto ref_count = ref_iter.size();

			auto total_refs = ListVector::GetListSize(output.data[3]);
			ListVector::Reserve(output.data[3], total_refs + ref_count);
			ListVector::SetListSize(output.data[3], total_refs + ref_count);
			auto &ref_entry = FlatVector::GetDataMutable<list_entry_t>(output.data[3])[index];
			auto &ref_vector = ListVector::GetChildMutable(output.data[3]);
			ref_entry.offset = total_refs;
			ref_entry.length = ref_count;

			auto ref_data = FlatVector::GetDataMutable<int64_t>(ref_vector);

			int64_t last_ref = 0;
			for (auto ref : ref_iter) {
				last_ref += ref;
				ref_data[total_refs++] = last_ref;
			}
		} else {
			FlatVector::SetNull(output.data[3], index, true);
		}

		// Types
		if (!type_iter.empty()) {
			auto type_count = type_iter.size();

			auto total_types = ListVector::GetListSize(output.data[7]);
			ListVector::Reserve(output.data[7], total_types + type_count);
			ListVector::SetListSize(output.data[7], total_types + type_count);
			auto &type_entry = FlatVector::GetDataMutable<list_entry_t>(output.data[7])[index];
			auto &type_vector = ListVector::GetChildMutable(output.data[7]);
			type_entry.offset = total_types;
			type_entry.length = type_count;

			auto type_data = FlatVector::GetDataMutable<uint8_t>(type_vector);
			for (auto type : type_iter) {
				type_data[total_types++] = (uint8_t)type;
			}
		} else {
			FlatVector::SetNull(output.data[7], index, true);
		}

		index++;
	}

	// Returns true if done (all dense nodes have been read)
	bool ScanDenseNodes(DataChunk &output, idx_t &index, idx_t capacity) {
		// Write multiple nodes at once as long as we have capacity
		auto nodes_to_write = capacity - index;
		auto nodes_to_read = std::min(nodes_to_write, dense_node_ids.size() - dense_node_index);

		auto kind_data = FlatVector::GetDataMutable<uint8_t>(output.data[0]);
		auto id_data = FlatVector::GetDataMutable<int64_t>(output.data[1]);
		auto lat_data = FlatVector::GetDataMutable<double>(output.data[4]);
		auto lon_data = FlatVector::GetDataMutable<double>(output.data[5]);

		for (idx_t i = 0; i < nodes_to_read; i++) {
			auto id = dense_node_ids[dense_node_index];

			id_data[index] = id;
			kind_data[index] = 0;
			lat_data[index] = 0.000000001 * (lat_offset + (granularity * dense_node_lats[dense_node_index]));
			lon_data[index] = 0.000000001 * (lon_offset + (granularity * dense_node_lons[dense_node_index]));

			// Do we have tags in this block?
			if (!dense_node_tags.empty()) {
				auto entry = dense_node_tag_entries[dense_node_index];
				if (entry.length != 0) {
					// Dense nodes tags are stored as a list of key/value pairs,
					// therefore we need to divide the length by 2 to get the number of tags
					auto tag_count = entry.length / 2;

					auto total_tags = ListVector::GetListSize(output.data[2]);
					ListVector::Reserve(output.data[2], total_tags + tag_count);
					ListVector::SetListSize(output.data[2], total_tags + tag_count);
					auto &tag_entry = FlatVector::GetDataMutable<list_entry_t>(output.data[2])[index];

					tag_entry.offset = total_tags;
					tag_entry.length = tag_count;

					auto &key_vector = MapKeys(output.data[2]);
					auto &value_vector = MapValues(output.data[2]);

					idx_t t = entry.offset;
					idx_t r = tag_entry.offset;
					for (idx_t i = 0; i < tag_count; i++) {

						auto key_id = dense_node_tags[t];
						auto val_id = dense_node_tags[t + 1];

						FlatVector::GetDataMutable<string_t>(key_vector)[r] =
						    StringVector::AddString(key_vector, string_table[key_id]);
						FlatVector::GetDataMutable<string_t>(value_vector)[r] =
						    StringVector::AddString(value_vector, string_table[val_id]);

						t += 2;
						r += 1;
					}
				} else {
					FlatVector::SetNull(output.data[2], index, true);
				}
			} else {
				FlatVector::SetNull(output.data[2], index, true);
			}
			FlatVector::SetNull(output.data[3], index, true);

			// No ref types or roles for dense nodes
			FlatVector::SetNull(output.data[6], index, true);
			FlatVector::SetNull(output.data[7], index, true);

			dense_node_index++;
			index++;
		}
		if (dense_node_index >= dense_node_ids.size()) {
			return true;
		}
		return false;
	}
};

void InitLocal(cxx::TableFunction::InitLocalInput &input) {
	input.SetLocalState<LocalState>();
}

void Execute(cxx::TableFunction::ExecInput &input) {
	auto &context = input.GetContext();
	CurrentFactoryGuard guard(&context.GetFactory());
	auto &global_state = *input.GetGlobalState<std::unique_ptr<GlobalState>>();
	auto &local_state = input.GetLocalState<LocalState>();

	DataChunk output;
	output.InitializeOutput(input.GetOutputChunk());

	idx_t row_id = 0;
	const idx_t capacity = MinValue<idx_t>(output.GetCapacity(), STANDARD_VECTOR_SIZE);

	while (row_id < capacity) {
		if (!local_state.block) {
			// A chunk only holds rows of one block, so that its batch index puts it in order
			if (row_id > 0) {
				break;
			}
			auto next = global_state.GetNextBlob();
			if (!next) {
				break;
			}
			context.InterruptCheck();
			local_state.SetBlock(DecompressBlob(*next));
		}
		const bool done = local_state.TryRead(output, row_id, capacity);
		if (done) {
			local_state.block.reset();
		}
	}
	output.SetCardinality(row_id);
	output.FinalizeOutput();
}

void Progress(cxx::TableFunction::ProgressInput &input) {
	auto state = input.TryGetGlobalState<std::unique_ptr<GlobalState>>();
	if (!state || !*state) {
		return;
	}
	input.SetProgress((*state)->GetProgress());
}

void GetPartitionData(cxx::TableFunction::PartitionDataInput &input) {
	if (input.RequiresPartitionColumns()) {
		throw InternalException("ST_ReadOSM::GetPartitionData: partition columns not supported");
	}
	input.SetBatchIndex(input.GetLocalState<LocalState>().batch_index);
}

void ReadOsmPBFReplacementScan(cxx::ReplacementScan::Input &input) {
	const auto name = input.GetName();
	if (name.GetPartCount() != 1) {
		return;
	}
	const string table_name(name.GetName());
	// Check if the table name ends with .osm.pbf
	if (!StringUtil::EndsWith(StringUtil::Lower(table_name), ".osm.pbf")) {
		return;
	}
	auto &factory = input.GetContext().GetFactory();
	input.SetFunctionName("ST_ReadOSM");
	input.AddArgument(Value(table_name).ToCxx(factory));
}

//------------------------------------------------------------------------------
// Documentation
//------------------------------------------------------------------------------

// static constexpr DocTag DOC_TAGS[] = {{"ext", "spatial"}};

constexpr const char *DOC_DESCRIPTION = R"(
    The `ST_ReadOsm()` table function enables reading compressed OpenStreetMap data directly from a `.osm.pbf` file.

    This function uses multithreading and zero-copy protobuf parsing which makes it a lot faster than using the `ST_Read()` OSM driver, however it only outputs the raw OSM data (Nodes, Ways, Relations), without constructing any geometries. For simple node entities (like PoI's) you can trivially construct POINT geometries, but it is also possible to construct LINESTRING and POLYGON geometries by manually joining refs and nodes together in SQL, although with available memory usually being a limiting factor.
    The `ST_ReadOSM()` function also provides a "replacement scan" to enable reading from a file directly as if it were a table. This is just syntax sugar for calling `ST_ReadOSM()` though. Example:

    ```sql
    SELECT * FROM 'tmp/data/germany.osm.pbf' LIMIT 5;
    ```
)";

constexpr const char *DOC_EXAMPLE = R"(
    SELECT *
    FROM ST_ReadOSM('tmp/data/germany.osm.pbf')
    WHERE tags['highway'] != []
    LIMIT 5;
    ----
    ┌──────────────────────┬────────┬──────────────────────┬─────────┬────────────────────┬────────────┬───────────┬────────────────────────┐
    │         kind         │   id   │         tags         │  refs   │        lat         │    lon     │ ref_roles │       ref_types        │
    │ enum('node', 'way'…  │ int64  │ map(varchar, varch…  │ int64[] │       double       │   double   │ varchar[] │ enum('node', 'way', …  │
    ├──────────────────────┼────────┼──────────────────────┼─────────┼────────────────────┼────────────┼───────────┼────────────────────────┤
    │ node                 │ 122351 │ {bicycle=yes, butt…  │         │         53.5492951 │   9.977553 │           │                        │
    │ node                 │ 122397 │ {crossing=no, high…  │         │ 53.520990100000006 │ 10.0156924 │           │                        │
    │ node                 │ 122493 │ {TMC:cid_58:tabcd_…  │         │ 53.129614600000004 │  8.1970173 │           │                        │
    │ node                 │ 123566 │ {highway=traffic_s…  │         │ 54.617268200000005 │  8.9718171 │           │                        │
    │ node                 │ 125801 │ {TMC:cid_58:tabcd_…  │         │ 53.070685000000005 │  8.7819939 │           │                        │
    └──────────────────────┴────────┴──────────────────────┴─────────┴────────────────────┴────────────┴───────────┴────────────────────────┘
)";

} // namespace

//------------------------------------------------------------------------------
//  Register
//------------------------------------------------------------------------------
void RegisterOSMModule(ExtensionLoader &loader) {
	auto &factory = loader.GetFactory();

	auto read = cxx::TableFunction::Create(factory);
	read.SetName("ST_ReadOSM");
	read.WithSignature([&](cxx::FunctionSignature &sig) {
		sig.AddParameter("path", LogicalType(LogicalType::VARCHAR).ToCxx(factory),
		                 cxx::FunctionParameterKind::POSITIONAL_ONLY);
	});
	read.SetBindCallback(Bind);
	read.SetInitGlobalCallback(InitGlobal);
	read.SetInitLocalCallback(InitLocal);
	read.SetExecCallback(Execute);
	read.SetPartitionDataCallback(GetPartitionData);
	read.SetProgressCallback(Progress);

	auto docs = read.GetDocs();
	docs.SetDescription(FunctionBuilder::RemoveIndentAndTrailingWhitespace(DOC_DESCRIPTION));
	docs.AddExample("", FunctionBuilder::RemoveIndentAndTrailingWhitespace(DOC_EXAMPLE));

	loader.GetExtension().Register(read);

	// Replacement scan
	auto scan = cxx::ReplacementScan::Create(factory);
	scan.SetCallback(ReadOsmPBFReplacementScan);
	loader.GetExtension().Register(scan);
}

} // namespace spatial
