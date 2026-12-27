/**************************************************************************/
/*  tarragon_import_store.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_import_store.h"

#include "tarragon_system.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_importer.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/io/tarragon_hooks.h"
#include "core/object/class_db.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/mutex.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/variant/variant_parser.h"
#include "core/version.h"
#include "editor/file_system/editor_paths.h"
#include "editor/import/3d/resource_importer_scene.h"
#include "editor/import/editor_import_plugin.h"

#include "modules/modules_enabled.gen.h" // For gltf.
#ifdef MODULE_GLTF_ENABLED
#include "modules/gltf/gltf_document.h"
#endif

// Part of every key. To be raised when the engine's importers produce something
// else from the same inputs without a new format version of their own.
static const char *KEY_FORMAT = "tarragon-import-1";
static const int64_t DEFAULT_LIMIT_GB = 20;
static const uint64_t DISK_LEFT_MIN = uint64_t(5) << 30;
static const uint64_t TOUCH_AFTER_SEC = 24 * 60 * 60;
static const uint64_t UNUSED_BLOB_SEC = 60 * 60;
static const int PATHS_SHOWN = 5;
static const int IMPORTS_SHOWN = 20;
static const char *ABSENT = "absent";

namespace {

struct Reason {
	int count = 0;
	Vector<String> paths;
};

struct State {
	Mutex mutex;
	String dir; // <store>/v1.
	String off; // Why there is no store.
	uint64_t limit = 0;

	int restored = 0;
	int copied = 0;
	int imported = 0;
	Vector<String> last_imported;
	int stored = 0;
	uint64_t added_bytes = 0; // Since the size file was written.
	int added_blobs = 0;
	uint64_t known_bytes = 0;
	bool batch_checked = false;
	String batch_refusal; // Nothing is stored for the rest of the batch.
	HashMap<String, Reason> not_stored;

	struct Hashed {
		uint64_t time = 0;
		uint64_t size = 0;
		String value;
	};
	HashMap<String, Hashed> hashes; // By absolute path.

	bool checkouts_found = false;
	Vector<String> checkouts; // This project in the other checkouts of its repository.

	WorkerThreadPool::TaskID cleanup = WorkerThreadPool::INVALID_TASK_ID;
	SafeNumeric<uint32_t> next_temp;
};

struct Trace {
	String source;
	String source_md5;
	HashMap<String, String> inputs; // "<kind> <name>" -> what it was.
	String refusal; // Why the outputs cannot be used again.
	Trace *outer = nullptr; // An import can run in the middle of another one.
	int outer_held = 0;
};

State *state = nullptr;
thread_local Trace *current = nullptr;
thread_local int held = 0;
ErrorHandlerList error_handler;

struct Held {
	Held() { held++; }
	~Held() { held--; }
};

String _abs(const String &p_path) {
	return ProjectSettings::get_singleton()->globalize_path(p_path);
}

String _text(const Variant &p_value) {
	String text;
	VariantWriter::write_to_string(p_value, text, true);
	return text;
}

String _data_path() {
	return ProjectSettings::get_singleton()->get_project_data_path();
}

/* Hashes */

struct Hasher {
	CryptoCore::MD5Context context;
	Hasher() { context.start(); }
	void add(const uint8_t *p_bytes, uint64_t p_size) { context.update(p_bytes, p_size); }
	String finish() {
		unsigned char hash[16];
		context.finish(hash);
		return String::hex_encode_buffer(hash, 16);
	}
};

// Reads p_from to the end and writes it to p_to when that is given. The hash of the
// content, or an empty string when a file cannot be read or written.
String _pass(const String &p_from, const String &p_to, Hasher *p_total, uint64_t *r_size = nullptr) {
	Ref<FileAccess> from = FileAccess::open(p_from, FileAccess::READ);
	if (from.is_null()) {
		return String();
	}
	Ref<FileAccess> to;
	if (!p_to.is_empty()) {
		to = FileAccess::open(p_to, FileAccess::WRITE);
		if (to.is_null()) {
			return String();
		}
	}
	Hasher hasher;
	LocalVector<uint8_t> buffer;
	buffer.resize(1 << 18);
	uint64_t size = 0;
	while (true) {
		const uint64_t got = from->get_buffer(buffer.ptr(), buffer.size());
		if (got > 0) {
			hasher.add(buffer.ptr(), got);
			if (p_total) {
				p_total->add(buffer.ptr(), got);
			}
			if (to.is_valid() && !to->store_buffer(buffer.ptr(), got)) {
				return String();
			}
			size += got;
		}
		if (got < buffer.size()) {
			break;
		}
	}
	if (to.is_valid()) {
		to->close();
	}
	if (r_size) {
		*r_size = size;
	}
	return hasher.finish();
}

// The hash of a file that is read by many imports is taken once. File times are in
// whole seconds, so a file that was written just now is read again each time.
String _hash(const String &p_absolute) {
	if (!FileAccess::exists(p_absolute)) {
		return ABSENT;
	}
	const uint64_t time = FileAccess::get_modified_time(p_absolute);
	const uint64_t size = FileAccess::get_size(p_absolute);
	{
		MutexLock lock(state->mutex);
		const State::Hashed *known = state->hashes.getptr(p_absolute);
		if (known && known->time == time && known->size == size) {
			return known->value;
		}
	}
	State::Hashed hashed;
	hashed.time = time;
	hashed.size = size;
	hashed.value = _pass(p_absolute, String(), nullptr);
	if (hashed.value.is_empty()) {
		return "unreadable";
	}
	if (time + 3 < uint64_t(Time::get_singleton()->get_unix_time_from_system())) {
		MutexLock lock(state->mutex);
		state->hashes[p_absolute] = hashed;
	}
	return hashed.value;
}

/* Inputs */

// The file that a name stands for, as a path in the project where it is in it.
String _resolve(const String &p_name) {
	String path = p_name;
	if (path.begins_with("uid://")) {
		const ResourceUID::ID id = ResourceUID::get_singleton()->text_to_id(path);
		return id != ResourceUID::INVALID_ID && ResourceUID::get_singleton()->has_id(id) ? ResourceUID::get_singleton()->get_id_path(id) : String();
	}
	if (path.begins_with("user://") || path.begins_with("pipe://")) {
		return path;
	}
	return ProjectSettings::get_singleton()->localize_path(path).simplify_path();
}

// What the input p_kind of that name is now.
String _input_value(const String &p_kind, const String &p_name) {
	if (p_kind == "setting") {
		ProjectSettings *settings = ProjectSettings::get_singleton();
		return settings->has_setting(p_name) ? _text(settings->get_setting_with_override(p_name)) : String(ABSENT);
	}
	const String path = _resolve(p_name);
	const String prefix = p_name.begins_with("uid://") ? path + " " : String();
	if (path.is_empty() || !FileAccess::exists(path)) {
		return prefix + ABSENT;
	}
	if (p_kind == "exists") {
		return prefix + "present";
	}
	if (p_kind == "refers") {
		return prefix + ResourceLoader::get_resource_type(path) + " " + ResourceUID::get_singleton()->id_to_text(ResourceLoader::get_resource_uid(path));
	}
	String value = prefix + _hash(_abs(path));
	if (p_kind == "loads" && FileAccess::exists(path + ".import")) {
		value += " " + _hash(_abs(path + ".import"));
	}
	return value;
}

void _refuse(Trace *p_trace, const String &p_reason) {
	if (p_trace->refusal.is_empty()) {
		p_trace->refusal = p_reason;
	}
}

void _add_input(Trace *p_trace, const String &p_kind, const String &p_name) {
	const String key = p_kind + " " + p_name;
	if (!p_trace->inputs.has(key)) {
		p_trace->inputs[key] = _input_value(p_kind, p_name);
	}
}

void _on_path(TarragonInputs::Kind p_kind, const String &p_path) {
	if (p_kind == TarragonInputs::FOLDER_LISTED) {
		return;
	}
	Trace *trace = current;
	if (!trace || held > 0 || p_path.is_empty()) {
		return;
	}
	Held hold;
	if (p_kind == TarragonInputs::OTHER_IMPORT) {
		_refuse(trace, "imports other files");
		return;
	}
	const String path = _resolve(p_path);
	const bool writes = p_kind == TarragonInputs::FILE_WRITTEN;
	if (path.begins_with(_data_path() + "/")) {
		return; // Outputs, of this import or of a resource it loads.
	}
	if (!path.is_empty() && !path.begins_with("res://")) {
		// The editor's own folders hold caches and thumbnails.
		const EditorPaths *paths = EditorPaths::get_singleton();
		if (paths && (path.begins_with(paths->get_cache_dir()) || path.begins_with(paths->get_data_dir()) || path.begins_with(paths->get_config_dir()) || path.begins_with(paths->get_temp_dir()))) {
			return;
		}
		_refuse(trace, writes ? "writes outside the project" : "reads outside the project");
		return;
	}
	if (writes) {
		_refuse(trace, "writes into the project");
		return;
	}
	if (path == trace->source || path == trace->source + ".import") {
		return; // Both are in the key.
	}
	const String name = p_path.begins_with("uid://") ? p_path : path;
	switch (p_kind) {
		case TarragonInputs::FILE_READ:
			_add_input(trace, "reads", name);
			break;
		case TarragonInputs::FILE_PROBED:
			_add_input(trace, "exists", name);
			break;
		case TarragonInputs::RESOURCE_LOADED:
			_add_input(trace, "loads", name);
			break;
		case TarragonInputs::RESOURCE_REFERRED:
			_add_input(trace, "refers", name);
			break;
		default:
			break;
	}
}

void _on_setting(const StringName &p_name, const Variant &p_value) {
	if (current && held == 0) {
		Held hold;
		const String key = "setting " + String(p_name);
		if (!current->inputs.has(key)) {
			current->inputs[key] = _text(p_value);
		}
	}
}

void _on_held(bool p_held) {
	held += p_held ? 1 : -1;
}

void _on_error(void *p_self, const char *p_func, const char *p_file, int p_line, const char *p_error, const char *p_explanation, bool p_notify, ErrorHandlerType p_type) {
	if (current && p_type != ERR_HANDLER_WARNING) {
		// Whoever imports the file next is to see it too.
		_refuse(current, "reports an error");
	}
}

/* What is never stored */

bool _is_scene_kind(const ResourceImporter *p_importer) {
	return Object::cast_to<ResourceImporterScene>(p_importer) != nullptr;
}

bool _custom_scene_code() {
	if (ResourceImporterScene::has_custom_code()) {
		return true;
	}
#ifdef MODULE_GLTF_ENABLED
	for (const Ref<GLTFDocumentExtension> &extension : GLTFDocument::get_all_gltf_document_extensions()) {
		if (ResourceImporterScene::is_custom_code(extension.ptr())) {
			return true;
		}
	}
#endif
	return false;
}

// Why an import with these settings is left out, or an empty string.
String _never(const TarragonImportJob &p_job) {
	const auto is_on = [&](const char *p_name) {
		const Variant *value = p_job.params->getptr(p_name);
		return value && value->booleanize();
	};
	if (Object::cast_to<EditorImportPlugin>(p_job.importer)) {
		return "imported by an editor plugin";
	}
	if (!p_job.group_file.is_empty() || p_job.importer->get_importer_name() == "texture_atlas") {
		return "belongs to a texture atlas";
	}
	if (is_on("editor/scale_with_editor_scale") || is_on("editor/convert_colors_with_editor_theme")) {
		return "depends on the settings of the editor";
	}
	if (_is_scene_kind(p_job.importer)) {
		const String extension = p_job.source.get_extension().to_lower();
		if (extension == "blend") {
			return "imported with Blender";
		}
		const Variant *fbx = p_job.params->getptr("fbx/importer");
		if (extension == "fbx" && fbx && int(*fbx) == 1) {
			return "imported with FBX2glTF";
		}
		if (extension == "escn") {
			return "a scene in the .escn format";
		}
		if (_custom_scene_code()) {
			return "an editor plugin takes part in importing scenes";
		}
	}
	return String();
}

// Resources that a setting names by path, such as a bone map in its own file.
void _find_resources(const String &p_text, Vector<String> &r_names) {
	int at = 0;
	while ((at = p_text.find("Resource(\"", at)) != -1) {
		at += 10;
		const int end = p_text.find_char('"', at);
		if (end == -1) {
			break;
		}
		const String name = p_text.substr(at, end - at);
		if (!r_names.has(name)) {
			r_names.push_back(name);
		}
	}
}

/* Keys and records */

String _key(const TarragonImportJob &p_job, const String &p_source_md5, Vector<String> &r_resources) {
	Vector<String> lines;
	lines.push_back(KEY_FORMAT);
	lines.push_back(vformat("%d.%d %s", GODOT_VERSION_MAJOR, GODOT_VERSION_MINOR, GODOT_VERSION_STATUS));
	lines.push_back(p_job.importer->get_importer_name() + " " + itos(p_job.importer->get_format_version()));
	lines.push_back(p_job.source);
	lines.push_back(p_job.base_path);
	lines.push_back(p_source_md5);
	lines.push_back(itos(p_job.uid));
	lines.push_back(_text(p_job.generator_parameters));
	Vector<String> settings;
	for (const KeyValue<StringName, Variant> &E : *p_job.params) {
		if (p_job.foreign_params->has(E.key)) {
			continue; // On the first import of a file these are not there.
		}
		const String text = _text(E.value);
		if (E.value.get_type() != Variant::STRING) {
			_find_resources(text, r_resources);
		}
		settings.push_back(String(E.key) + "=" + text);
	}
	settings.sort();
	lines.append_array(settings);
	return String("\n").join(lines).sha256_text();
}

String _entry_dir(const String &p_key) {
	return state->dir.path_join("entries").path_join(p_key.left(2)).path_join(p_key);
}

String _blob_path(const String &p_blob) {
	return state->dir.path_join("blobs").path_join(p_blob.left(2)).path_join(p_blob);
}

String _temp_path() {
	return state->dir.path_join("temp").path_join(vformat("%d-%d", OS::get_singleton()->get_process_id(), state->next_temp.increment()));
}

bool _make_dir(const String &p_dir) {
	return DirAccess::dir_exists_absolute(p_dir) || DirAccess::make_dir_recursive_absolute(p_dir) == OK || DirAccess::dir_exists_absolute(p_dir);
}

// Moves a finished temporary file to its name. Somebody else may have put the same
// file there in the meantime.
bool _put(const String &p_temp, const String &p_path) {
	if (_make_dir(p_path.get_base_dir()) && !FileAccess::exists(p_path) && DirAccess::rename_absolute(p_temp, p_path) == OK) {
		return true;
	}
	if (FileAccess::exists(p_temp)) {
		DirAccess::remove_absolute(p_temp);
	}
	return FileAccess::exists(p_path);
}

bool _write_file(const String &p_path, const String &p_text) {
	const String temp = _temp_path();
	{
		Ref<FileAccess> file = FileAccess::open(temp, FileAccess::WRITE);
		if (file.is_null() || !file->store_string(p_text)) {
			return false;
		}
	}
	if (FileAccess::exists(p_path)) {
		DirAccess::remove_absolute(p_path);
	}
	return _put(temp, p_path);
}

Dictionary _read_record(const String &p_path) {
	const String text = FileAccess::exists(p_path) ? FileAccess::get_file_as_string(p_path) : String();
	Ref<JSON> json;
	json.instantiate();
	// A half-written or damaged record is none.
	return !text.is_empty() && json->parse(text) == OK && json->get_data().get_type() == Variant::DICTIONARY ? Dictionary(json->get_data()) : Dictionary();
}

void _fill_job(TarragonImportJob &r_job, const Array &p_variants, const Array &p_gen_files, const Variant &p_metadata) {
	for (const Variant &variant : p_variants) {
		r_job.variants->push_back(variant);
	}
	for (const Variant &file : p_gen_files) {
		r_job.gen_files->push_back(file);
	}
	*r_job.metadata = p_metadata;
}

bool _restore_record(TarragonImportJob &r_job, const String &p_record_path) {
	const Dictionary record = _read_record(p_record_path);
	const Array inputs = record.get("inputs", Array());
	const Array outputs = record.get("outputs", Array());
	if (outputs.is_empty()) {
		return false;
	}
	for (const Variant &item : inputs) {
		const Array input = item;
		if (input.size() != 3 || _input_value(input[0], input[1]) != String(input[2])) {
			return false;
		}
	}
	Variant metadata;
	const String metadata_text = record.get("metadata", "");
	if (!metadata_text.is_empty()) {
		VariantParser::StreamString stream;
		stream.s = metadata_text;
		String error;
		int line = 0;
		if (VariantParser::parse(&stream, metadata, error, line) != OK) {
			return false;
		}
	}
	if (!r_job.importer->are_import_settings_valid(r_job.source, metadata)) {
		return false;
	}
	for (const Variant &item : outputs) {
		const Array output = item;
		if (output.size() != 2 || !String(output[0]).begins_with(r_job.base_path)) {
			return false;
		}
		const String blob = output[1];
		const String blob_path = _blob_path(blob);
		if (!FileAccess::exists(blob_path)) {
			return false;
		}
		if (_pass(blob_path, output[0], nullptr) != blob.get_slicec('-', 0)) {
			// Damaged. The import that follows puts a good one there.
			DirAccess::remove_absolute(blob_path);
			return false;
		}
	}
	_fill_job(r_job, record.get("variants", Array()), record.get("gen_files", Array()), metadata);
	r_job.dest_md5 = record.get("dest_md5", "");

	// The time of the record says when it was last of use.
	if (FileAccess::get_modified_time(p_record_path) + TOUCH_AFTER_SEC < uint64_t(Time::get_singleton()->get_unix_time_from_system())) {
		_write_file(p_record_path, FileAccess::get_file_as_string(p_record_path));
	}
	return true;
}

/* Other checkouts of the same repository */

String _read_line(const String &p_path) {
	return FileAccess::exists(p_path) ? FileAccess::get_file_as_string(p_path).get_slicec('\n', 0).strip_edges() : String();
}

String _join(const String &p_dir, const String &p_path) {
	return (p_path.is_absolute_path() ? p_path : p_dir.path_join(p_path)).replace_char('\\', '/').simplify_path();
}

void _find_checkouts() {
	const String project = _abs("res://").trim_suffix("/");
	String top = project;
	while (!FileAccess::exists(top.path_join(".git")) && !DirAccess::dir_exists_absolute(top.path_join(".git"))) {
		const String parent = top.get_base_dir();
		if (parent == top || parent.is_empty()) {
			return;
		}
		top = parent;
	}
	const String inside = project.substr(top.length()).trim_prefix("/");

	String common = top.path_join(".git");
	if (FileAccess::exists(common)) { // A worktree has a file here.
		const String line = _read_line(common);
		if (!line.begins_with("gitdir:")) {
			return;
		}
		const String own = _join(top, line.trim_prefix("gitdir:").strip_edges());
		const String to_common = _read_line(own.path_join("commondir"));
		if (to_common.is_empty()) {
			return; // A submodule.
		}
		common = _join(own, to_common);
	}

	Vector<String> tops;
	if (common.get_file() == ".git") {
		tops.push_back(common.get_base_dir());
	}
	const String worktrees = common.path_join("worktrees");
	if (DirAccess::dir_exists_absolute(worktrees)) {
		for (const String &name : DirAccess::get_directories_at(worktrees)) {
			const String git_file = _read_line(worktrees.path_join(name).path_join("gitdir"));
			if (!git_file.is_empty()) {
				tops.push_back(_join(worktrees.path_join(name), git_file).get_base_dir());
			}
		}
	}
	for (const String &other : tops) {
		const String root = inside.is_empty() ? other : other.path_join(inside);
		if (root.to_lower() != project.to_lower() && FileAccess::exists(root.path_join("project.godot"))) {
			state->checkouts.push_back(root);
		}
	}
}

// Whether a .glb holds everything it is made of, and no pictures that the importer
// would write into the project.
bool _is_self_contained(const String &p_path, bool p_extracts_images) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null() || file->get_32() != 0x46546C67) {
		return false;
	}
	file->get_32(); // Version.
	file->get_32(); // Length.
	const uint32_t size = file->get_32();
	if (file->get_32() != 0x4E4F534A || size > file->get_length()) {
		return false;
	}
	Vector<uint8_t> bytes;
	bytes.resize(size);
	if (file->get_buffer(bytes.ptrw(), size) != size) {
		return false;
	}
	const uint8_t *text = bytes.ptr();
	for (uint32_t i = 0; i + 8 < size; i++) {
		if (text[i] != '"') {
			continue;
		}
		if (memcmp(text + i, "\"uri\"", 5) == 0) {
			uint32_t at = i + 5;
			while (at < size && (text[at] == ' ' || text[at] == ':' || text[at] == '\n' || text[at] == '\r' || text[at] == '\t')) {
				at++;
			}
			if (at + 6 > size || memcmp(text + at, "\"data:", 6) != 0) {
				return false;
			}
		} else if (p_extracts_images && memcmp(text + i, "\"images\"", 8) == 0) {
			return false;
		}
	}
	return true;
}

// The inputs of an import that nobody traced, told from the file and its settings.
// False when they cannot be told.
bool _known_inputs(const TarragonImportJob &p_job, Vector<String> &r_same_content, Vector<String> &r_same_presence) {
	static const char *PLAIN[] = { "texture", "2d_array_texture", "3d_texture", "cubemap_texture", "cubemap_array_texture", "image", "bitmap", "wav", "mp3", "oggvorbisstr", "font_data_dynamic" };
	const String name = p_job.importer->get_importer_name();
	for (const char *plain : PLAIN) {
		if (name == plain) {
			const Variant *normal_map = p_job.params->getptr("roughness/src_normal");
			return !normal_map || String(*normal_map).is_empty();
		}
	}
	if (!_is_scene_kind(p_job.importer) || p_job.source.get_extension().to_lower() != "glb") {
		return false;
	}
	const auto param = [&](const char *p_name) {
		const Variant *value = p_job.params->getptr(p_name);
		return value ? *value : Variant();
	};
	const auto param_text = [&](const char *p_name) {
		const Variant *value = p_job.params->getptr(p_name);
		return value && value->is_string() ? String(*value) : String();
	};
	const String root_type = param_text("nodes/root_type");
	if (!param_text("import_script/path").is_empty() || param("nodes/root_script").booleanize() || (!root_type.is_empty() && !ClassDB::class_exists(root_type))) {
		return false; // A script takes part.
	}
	if (int(param("meshes/light_baking")) == 2 || int(param("materials/extract")) != 0) {
		return false; // Writes beside the source.
	}
	const Dictionary parts = param("_subresources");
	if (_text(parts).contains("\"save_to_file/enabled\": true")) {
		return false;
	}
	const Dictionary materials = parts.get("materials", Dictionary());
	for (const KeyValue<Variant, Variant> &E : materials) {
		const Dictionary material = E.value;
		if (bool(material.get("use_external/enabled", false))) {
			for (const char *key : { "use_external/path", "use_external/fallback_path" }) {
				const String path = _resolve(material.get(key, ""));
				if (!path.is_empty() && !r_same_presence.has(path)) {
					r_same_presence.push_back(path);
				}
			}
		}
	}
	r_same_presence.push_back(p_job.source + ".unwrap_cache");
	return _is_self_contained(p_job.source, int(param("gltf/embedded_image_handling")) == 1);
}

String _normal_text(const String &p_path) {
	return FileAccess::exists(p_path) ? FileAccess::get_file_as_string(p_path).remove_char('\r').strip_edges() : String();
}

bool _copy_from_checkout(TarragonImportJob &r_job, const String &p_source_md5, const Vector<String> &p_resources) {
	{
		MutexLock lock(state->mutex);
		if (!state->checkouts_found) {
			state->checkouts_found = true;
			_find_checkouts();
		}
		if (state->checkouts.is_empty()) {
			return false;
		}
	}
	const String own_import = _normal_text(r_job.source + ".import");
	Vector<String> same_content;
	Vector<String> same_presence;
	if (own_import.is_empty() || !_known_inputs(r_job, same_content, same_presence)) {
		return false;
	}
	for (const String &resource : p_resources) {
		same_content.push_back(_resolve(resource));
	}

	for (const String &root : state->checkouts) {
		const auto there = [&](const String &p_path) {
			return root.path_join(p_path.trim_prefix("res://"));
		};
		const String import_path = there(r_job.source + ".import");
		const String md5_path = there(r_job.base_path + ".md5");
		if (!FileAccess::exists(md5_path) || _normal_text(import_path) != own_import) {
			continue;
		}
		// The engine writes the .md5 file last. Settings that are newer have not been imported.
		if (FileAccess::get_modified_time(import_path) > FileAccess::get_modified_time(md5_path)) {
			continue;
		}
		bool same = true;
		for (const String &path : same_content) {
			same = same && path.begins_with("res://") && _hash(_abs(path)) == _hash(there(path)) && _hash(_abs(path + ".import")) == _hash(there(path + ".import"));
		}
		for (const String &path : same_presence) {
			same = same && path.begins_with("res://") && FileAccess::exists(path) == FileAccess::exists(there(path));
		}
		if (!same) {
			continue;
		}

		Ref<ConfigFile> sums;
		sums.instantiate();
		Ref<ConfigFile> config;
		config.instantiate();
		if (sums->load(md5_path) != OK || String(sums->get_value("", "source_md5", "")) != p_source_md5 || config->parse(own_import) != OK) {
			continue;
		}
		const String dest_md5 = sums->get_value("", "dest_md5", "");
		const Variant metadata = config->has_section_key("remap", "metadata") ? config->get_value("remap", "metadata") : Variant();
		if (dest_md5.is_empty() || int(config->get_value("remap", "importer_version", 0)) != r_job.importer->get_format_version() || !r_job.importer->are_import_settings_valid(r_job.source, metadata)) {
			continue;
		}
		Array variants;
		for (const String &key : config->get_section_keys("remap")) {
			if (key.begins_with("path.")) {
				variants.push_back(key.trim_prefix("path."));
			}
		}
		const Array outputs = config->get_value("deps", "dest_files", Array());
		Hasher total;
		bool copied = !outputs.is_empty();
		for (const Variant &output : outputs) {
			const String path = output;
			copied = copied && path.begins_with(r_job.base_path) && FileAccess::exists(there(path)) && !_pass(there(path), path, &total).is_empty();
		}
		if (!copied || total.finish() != dest_md5) {
			continue; // What was copied is overwritten by the import.
		}
		_fill_job(r_job, variants, config->has_section_key("deps", "files") ? Array(config->get_value("deps", "files")) : Array(), metadata);
		r_job.dest_md5 = dest_md5;
		return true;
	}
	return false;
}

/* Hooks */

bool _hook_restore(TarragonImportJob &r_job) {
	if (!state->off.is_empty()) {
		return false;
	}
	Held hold;
	if (!_never(r_job).is_empty()) {
		return false;
	}
	const String source_md5 = _pass(r_job.source, String(), nullptr);
	if (source_md5.is_empty()) {
		return false;
	}
	Vector<String> resources;
	const String entry = _entry_dir(_key(r_job, source_md5, resources));
	bool restored = false;
	bool copied = false;
	if (DirAccess::dir_exists_absolute(entry)) {
		for (const String &name : DirAccess::get_files_at(entry)) {
			if (_restore_record(r_job, entry.path_join(name))) {
				restored = true;
				break;
			}
		}
	}
	if (!restored) {
		copied = _copy_from_checkout(r_job, source_md5, resources);
	}
	if (restored || copied) {
		r_job.source_md5 = source_md5;
		MutexLock lock(state->mutex);
		(restored ? state->restored : state->copied)++;
	}
	return restored || copied;
}

void _hook_started(TarragonImportJob &r_job) {
	Trace *trace = memnew(Trace);
	trace->outer = current;
	trace->outer_held = held;
	{
		Held hold;
		trace->source = r_job.source;
		trace->refusal = state->off.is_empty() ? _never(r_job) : state->off;
		if (trace->refusal.is_empty()) {
			trace->source_md5 = _pass(r_job.source, String(), nullptr);
			// Read where the setting is used, and by the parser before the import began.
			Vector<String> resources;
			_key(r_job, trace->source_md5, resources);
			for (const String &resource : resources) {
				_add_input(trace, "loads", resource);
			}
			if (_is_scene_kind(r_job.importer)) {
				// GLOBAL_GET_CACHED keeps these where no reading of them can be seen.
				for (const char *setting : { "rendering/lights_and_shadows/use_physical_light_units", "rendering/textures/lossless_compression/force_png" }) {
					trace->inputs[String("setting ") + setting] = _input_value("setting", setting);
				}
			}
		}
	}
	r_job.trace = trace;
	current = trace;
	held = 0;
	TarragonInputs::traces.increment();
}

void _hook_ended(TarragonImportJob &r_job, Error p_error) {
	Trace *trace = static_cast<Trace *>(r_job.trace);
	TarragonInputs::traces.decrement();
	current = trace->outer;
	held = trace->outer_held;
	MutexLock lock(state->mutex);
	state->imported++;
	state->last_imported.push_back(r_job.source);
	if (state->last_imported.size() > IMPORTS_SHOWN) {
		state->last_imported.remove_at(0);
	}
	if (p_error != OK) {
		memdelete(trace);
		r_job.trace = nullptr;
	}
}

// Whether the store takes more in this batch.
String _batch_refusal() {
	MutexLock lock(state->mutex);
	if (!state->batch_checked) {
		state->batch_checked = true;
		state->batch_refusal = String();
		if (!_make_dir(state->dir.path_join("temp"))) {
			state->batch_refusal = "the store's folder cannot be written";
		} else {
			Ref<DirAccess> dir = DirAccess::open(state->dir);
			if (dir.is_null() || dir->get_space_left() < DISK_LEFT_MIN) {
				state->batch_refusal = "the disk has less than 5 GB left";
			}
		}
	}
	if (state->batch_refusal.is_empty() && state->added_bytes > state->limit / 2) {
		state->batch_refusal = "half the store's limit was added at once";
	}
	return state->batch_refusal;
}

String _store(TarragonImportJob &r_job, Trace *p_trace, const Vector<String> &p_outputs) {
	for (const KeyValue<String, String> &E : p_trace->inputs) {
		const String kind = E.key.get_slicec(' ', 0);
		const String name = E.key.substr(kind.length() + 1);
		if (kind == "loads") {
			const String path = _resolve(name);
			if (!path.is_empty() && FileAccess::exists(path)) {
				if (ClassDB::is_parent_class(ResourceLoader::get_resource_type(path), "Script")) {
					return "runs a script";
				}
				List<String> others;
				ResourceLoader::get_dependencies(path, &others);
				if (!others.is_empty()) {
					return "loads a resource that is made of others";
				}
			}
		}
		if (_input_value(kind, name) != E.value) {
			return "an input changed during the import";
		}
	}
	if (p_trace->source_md5 != r_job.source_md5) {
		return "an input changed during the import";
	}
	if (p_outputs.is_empty()) {
		return "has no output file";
	}
	for (const String &path : p_outputs) {
		if (!path.begins_with(r_job.base_path)) {
			return "writes into the project";
		}
	}
	const String refusal = _batch_refusal();
	if (!refusal.is_empty()) {
		return refusal;
	}

	Array outputs;
	for (const String &path : p_outputs) {
		uint64_t size = 0;
		const String md5 = _pass(path, String(), nullptr, &size);
		if (md5.is_empty()) {
			return "an output file cannot be read";
		}
		const String blob = md5 + "-" + itos(size);
		const String blob_path = _blob_path(blob);
		if (!FileAccess::exists(blob_path) || uint64_t(FileAccess::get_size(blob_path)) != size) {
			if (FileAccess::exists(blob_path)) {
				DirAccess::remove_absolute(blob_path); // Cut short.
			}
			const String temp = _temp_path();
			if (_pass(path, temp, nullptr) != md5 || !_put(temp, blob_path)) {
				return "the store's folder cannot be written";
			}
			MutexLock lock(state->mutex);
			state->added_bytes += size;
			state->added_blobs++;
		}
		Array output;
		output.push_back(path);
		output.push_back(blob);
		outputs.push_back(output);
	}

	Vector<String> keys;
	for (const KeyValue<String, String> &E : p_trace->inputs) {
		keys.push_back(E.key);
	}
	keys.sort();
	Array inputs;
	String inputs_text;
	for (const String &key : keys) {
		const String kind = key.get_slicec(' ', 0);
		Array input;
		input.push_back(kind);
		input.push_back(key.substr(kind.length() + 1));
		input.push_back(p_trace->inputs[key]);
		inputs.push_back(input);
		inputs_text += key + "\n" + p_trace->inputs[key] + "\n";
	}
	Dictionary record;
	record["source"] = r_job.source;
	record["project"] = _abs("res://");
	record["inputs"] = inputs;
	record["outputs"] = outputs;
	Array variants;
	for (const String &variant : *r_job.variants) {
		variants.push_back(variant);
	}
	record["variants"] = variants;
	Array gen_files;
	for (const String &file : *r_job.gen_files) {
		gen_files.push_back(file);
	}
	record["gen_files"] = gen_files;
	record["metadata"] = *r_job.metadata == Variant() ? String() : _text(*r_job.metadata);
	record["dest_md5"] = r_job.dest_md5;

	Vector<String> resources;
	const String entry = _entry_dir(_key(r_job, p_trace->source_md5, resources));
	if (!_write_file(entry.path_join(inputs_text.md5_text().left(16) + ".json"), JSON::stringify(record))) {
		return "the store's folder cannot be written";
	}
	return String();
}

void _hook_done(TarragonImportJob &r_job, const Vector<String> &p_outputs) {
	Trace *trace = static_cast<Trace *>(r_job.trace);
	if (!trace) {
		return;
	}
	Held hold;
	const String reason = trace->refusal.is_empty() ? _store(r_job, trace, p_outputs) : trace->refusal;
	memdelete(trace);
	r_job.trace = nullptr;

	MutexLock lock(state->mutex);
	if (reason.is_empty()) {
		state->stored++;
	} else if (state->off.is_empty()) {
		Reason &entry = state->not_stored[reason];
		entry.count++;
		if (entry.paths.size() < PATHS_SHOWN && !entry.paths.has(r_job.source)) {
			entry.paths.push_back(r_job.source);
		}
	}
}

/* Size */

struct SizeOf {
	uint64_t bytes = 0;
	int files = 0;
};

uint64_t _blob_size(const String &p_name) {
	return p_name.get_slicec('-', 1).to_int();
}

SizeOf _measure() {
	SizeOf size;
	const String blobs = state->dir.path_join("blobs");
	if (DirAccess::dir_exists_absolute(blobs)) {
		for (const String &part : DirAccess::get_directories_at(blobs)) {
			for (const String &name : DirAccess::get_files_at(blobs.path_join(part))) {
				size.bytes += _blob_size(name);
				size.files++;
			}
		}
	}
	return size;
}

SizeOf _read_size() {
	const String path = state->dir.path_join("size.json");
	const Dictionary record = _read_record(path);
	if (!record.has("bytes")) {
		return _measure();
	}
	SizeOf size;
	size.bytes = uint64_t(double(record["bytes"]));
	size.files = record.get("files", 0);
	return size;
}

void _write_size(const SizeOf &p_size) {
	Dictionary record;
	record["bytes"] = p_size.bytes;
	record["files"] = p_size.files;
	_write_file(state->dir.path_join("size.json"), JSON::stringify(record));
}

String _lock_name() {
	return "imports-" + state->dir.to_lower().md5_text().left(12);
}

bool _lock(TarragonSystem::MachineLock &r_lock, int p_wait_ms) {
	for (int waited = 0; !r_lock.try_lock(_lock_name()); waited += 20) {
		if (waited >= p_wait_ms) {
			return false;
		}
		OS::get_singleton()->delay_usec(20000);
	}
	return true;
}

// Drops the records that were of use longest ago until the store is at four fifths
// of its limit, and then the files that no record names.
void _clean_up(void *p_unused) {
	TarragonSystem::MachineLock lock;
	if (!_lock(lock, 0)) {
		return; // Another process is at it.
	}
	struct Record {
		String path;
		uint64_t time = 0;
		Vector<String> blobs;
		bool operator<(const Record &p_other) const { return time > p_other.time; } // Newest first.
	};
	LocalVector<Record> records;
	const String entries = state->dir.path_join("entries");
	if (DirAccess::dir_exists_absolute(entries)) {
		for (const String &part : DirAccess::get_directories_at(entries)) {
			for (const String &key : DirAccess::get_directories_at(entries.path_join(part))) {
				const String dir = entries.path_join(part).path_join(key);
				for (const String &name : DirAccess::get_files_at(dir)) {
					Record record;
					record.path = dir.path_join(name);
					record.time = FileAccess::get_modified_time(record.path);
					const Array outputs = _read_record(record.path).get("outputs", Array());
					for (const Variant &item : outputs) {
						const Array output = item;
						if (output.size() == 2) {
							record.blobs.push_back(output[1]);
						}
					}
					records.push_back(record);
				}
			}
		}
	}
	records.sort();
	HashSet<String> used;
	uint64_t bytes = 0;
	bool full = false;
	for (const Record &record : records) {
		uint64_t more = 0;
		for (const String &blob : record.blobs) {
			more += used.has(blob) ? 0 : _blob_size(blob);
		}
		full = full || bytes + more > state->limit / 5 * 4;
		if (full || record.blobs.is_empty()) {
			DirAccess::remove_absolute(record.path);
			DirAccess::remove_absolute(record.path.get_base_dir()); // Fails while it holds another record.
			continue;
		}
		bytes += more;
		for (const String &blob : record.blobs) {
			used.insert(blob);
		}
	}
	const uint64_t now = Time::get_singleton()->get_unix_time_from_system();
	const String blobs = state->dir.path_join("blobs");
	if (DirAccess::dir_exists_absolute(blobs)) {
		for (const String &part : DirAccess::get_directories_at(blobs)) {
			for (const String &name : DirAccess::get_files_at(blobs.path_join(part))) {
				const String path = blobs.path_join(part).path_join(name);
				// The record of a file that has just come in may not be written yet.
				if (!used.has(name) && (full || FileAccess::get_modified_time(path) + UNUSED_BLOB_SEC < now)) {
					DirAccess::remove_absolute(path);
				}
			}
		}
	}
	const String temp = state->dir.path_join("temp");
	if (DirAccess::dir_exists_absolute(temp)) {
		for (const String &name : DirAccess::get_files_at(temp)) {
			if (FileAccess::get_modified_time(temp.path_join(name)) + UNUSED_BLOB_SEC < now) {
				DirAccess::remove_absolute(temp.path_join(name)); // Left by a process that crashed.
			}
		}
	}
	_write_size(_measure());
}

void _hook_batch_ended() {
	if (!state->off.is_empty()) {
		return;
	}
	Held hold;
	SizeOf added;
	{
		MutexLock lock(state->mutex);
		state->batch_checked = false;
		state->hashes.clear();
		added.bytes = state->added_bytes;
		added.files = state->added_blobs;
		if (added.files == 0) {
			return;
		}
	}
	SizeOf size;
	{
		TarragonSystem::MachineLock lock;
		if (!_lock(lock, 200)) {
			return; // It is added with the next batch.
		}
		const bool counted = FileAccess::exists(state->dir.path_join("size.json"));
		size = _read_size();
		if (counted) {
			size.bytes += added.bytes;
			size.files += added.files;
		}
		_write_size(size);
	}
	MutexLock lock(state->mutex);
	state->added_bytes -= added.bytes;
	state->added_blobs -= added.files;
	if (size.bytes > state->limit) {
		WorkerThreadPool *pool = WorkerThreadPool::get_singleton();
		if (state->cleanup != WorkerThreadPool::INVALID_TASK_ID) {
			if (!pool->is_task_completed(state->cleanup)) {
				return;
			}
			pool->wait_for_task_completion(state->cleanup);
		}
		state->cleanup = pool->add_native_task(_clean_up, nullptr, false, "Clean up the store of imports");
	}
}

} // namespace

void TarragonImportStore::install() {
	if (state) {
		return;
	}
	state = memnew(State);
	const OS *os = OS::get_singleton();
	const String named = os->get_environment("TARRAGON_IMPORT_CACHE").strip_edges();
	const String home = os->get_environment("USERPROFILE").is_empty() ? os->get_environment("HOME") : os->get_environment("USERPROFILE");
	if (named == "0" || named.to_lower() == "off") {
		state->off = "turned off by TARRAGON_IMPORT_CACHE";
	} else if (!named.is_empty()) {
		state->dir = named.replace_char('\\', '/').simplify_path();
		if (!state->dir.is_absolute_path()) {
			state->off = "TARRAGON_IMPORT_CACHE is not an absolute path";
		}
	} else if (home.is_empty()) {
		state->off = "this user has no home folder";
	} else {
		state->dir = home.replace_char('\\', '/').path_join(".cache/tarragon/imports");
	}
	state->dir = state->dir.path_join("v1");
	const double limit_gb = os->get_environment("TARRAGON_IMPORT_CACHE_GB").to_float();
	state->limit = uint64_t((limit_gb > 0 ? limit_gb : double(DEFAULT_LIMIT_GB)) * double(uint64_t(1) << 30));

	TarragonInputs::path_noted = _on_path;
	TarragonInputs::setting_noted = _on_setting;
	TarragonInputs::held = _on_held;
	TarragonHooks::import_restore = _hook_restore;
	TarragonHooks::import_started = _hook_started;
	TarragonHooks::import_ended = _hook_ended;
	TarragonHooks::import_done = _hook_done;
	TarragonHooks::import_batch_ended = _hook_batch_ended;
	error_handler.errfunc = _on_error;
	add_error_handler(&error_handler);
}

void TarragonImportStore::uninstall() {
	if (!state) {
		return;
	}
	remove_error_handler(&error_handler);
	TarragonHooks::import_restore = nullptr;
	TarragonHooks::import_started = nullptr;
	TarragonHooks::import_ended = nullptr;
	TarragonHooks::import_done = nullptr;
	TarragonHooks::import_batch_ended = nullptr;
	TarragonInputs::path_noted = nullptr;
	TarragonInputs::setting_noted = nullptr;
	TarragonInputs::held = nullptr;
	if (state->cleanup != WorkerThreadPool::INVALID_TASK_ID) {
		WorkerThreadPool::get_singleton()->wait_for_task_completion(state->cleanup);
	}
	memdelete(state);
	state = nullptr;
}

Dictionary TarragonImportStore::get_counts() {
	Dictionary result;
	if (!state) {
		return result;
	}
	MutexLock lock(state->mutex);
	if (!state->off.is_empty()) {
		result["off"] = state->off;
	}
	result["restored"] = state->restored;
	result["copied_from_checkouts"] = state->copied;
	result["imported"] = state->imported;
	result["last_imported"] = state->last_imported;
	result["stored"] = state->stored;
	Array reasons;
	for (const KeyValue<String, Reason> &E : state->not_stored) {
		Dictionary reason;
		reason["reason"] = E.key;
		reason["count"] = E.value.count;
		reason["paths"] = E.value.paths;
		reasons.push_back(reason);
	}
	result["not_stored"] = reasons;
	return result;
}

Dictionary TarragonImportStore::describe() {
	Dictionary result;
	if (!state) {
		return result;
	}
	if (!state->off.is_empty()) {
		result["off"] = state->off;
		return result;
	}
	const SizeOf size = _read_size();
	result["folder"] = state->dir;
	result["mb"] = Math::snapped(double(size.bytes) / (1024.0 * 1024.0), 0.01);
	result["files"] = size.files;
	result["limit_mb"] = int64_t(state->limit >> 20);
	{
		MutexLock lock(state->mutex);
		if (!state->checkouts_found) {
			state->checkouts_found = true;
			_find_checkouts();
		}
		result["other_checkouts"] = state->checkouts;
	}
	return result;
}

Dictionary TarragonImportStore::clear() {
	Dictionary result;
	if (!state || !state->off.is_empty()) {
		result["error"] = "There is no store: " + (state ? state->off : String("it is not installed")) + ".";
		return result;
	}
	TarragonSystem::MachineLock lock;
	if (!_lock(lock, 5000)) {
		result["error"] = "Another process is cleaning the store up. Try again in a moment.";
		return result;
	}
	const SizeOf before = _measure();
	for (const char *part : { "entries", "blobs", "temp" }) {
		const String path = state->dir.path_join(part);
		Ref<DirAccess> dir = DirAccess::dir_exists_absolute(path) ? DirAccess::open(path) : Ref<DirAccess>();
		if (dir.is_valid()) {
			dir->erase_contents_recursive();
		}
	}
	const SizeOf after = _measure();
	_write_size(after);
	result["deleted_files"] = before.files - after.files;
	result["deleted_mb"] = Math::snapped(double(before.bytes - after.bytes) / (1024.0 * 1024.0), 0.01);
	return result;
}
