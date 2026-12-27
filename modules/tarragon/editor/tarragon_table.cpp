/**************************************************************************/
/*  tarragon_table.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_table.h"

#include "tarragon_index.h"

#include "core/io/config_file.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/io/resource_uid.h"
#include "core/math/color.h"
#include "core/math/math_funcs.h"
#include "core/object/class_db.h"
#include "core/variant/variant_parser.h"
#include "editor/file_system/editor_file_system.h"

static const int DEPTH_MAX = 16;

/* Small helpers */

static String _unquoted(const String &p_text) {
	if (p_text.length() >= 2 && p_text.begins_with("\"") && p_text.ends_with("\"")) {
		return p_text.substr(1, p_text.length() - 2).c_unescape();
	}
	return p_text;
}

static const TarragonScan::TextEntry *_header(const TarragonTable::File &p_file, int p_section, const String &p_key) {
	if (p_section < 0 || p_section >= p_file.scan.sections.size()) {
		return nullptr;
	}
	const TarragonScan::TextSection &section = p_file.scan.sections[p_section];
	for (int i = section.first_entry; i < section.first_entry + section.entry_count; i++) {
		if (p_file.scan.entries[i].header && p_file.scan.entries[i].key == p_key) {
			return &p_file.scan.entries[i];
		}
	}
	return nullptr;
}

static String _entry_text(const TarragonTable::File &p_file, const TarragonScan::TextEntry *p_entry) {
	return p_entry ? p_file.text.substr(p_entry->value_start, p_entry->value_end - p_entry->value_start) : String();
}

static String _attribute(const TarragonTable::File &p_file, int p_section, const String &p_key) {
	return _unquoted(_entry_text(p_file, _header(p_file, p_section, p_key)));
}

// The id inside ExtResource("id") or SubResource("id"). Empty for anything else.
static String _id_in(const String &p_raw, const String &p_call) {
	const String raw = p_raw.strip_edges();
	if (!raw.begins_with(p_call + "(") || !raw.ends_with(")")) {
		return String();
	}
	return _unquoted(raw.substr(p_call.length() + 1, raw.length() - p_call.length() - 2).strip_edges());
}

static Ref<Resource> _stand_in(const String &p_path) {
	Ref<Resource> resource;
	resource.instantiate();
	resource->set_path_cache(p_path);
	return resource;
}

static String _path_of(const Variant &p_value) {
	const Ref<Resource> resource = p_value;
	return resource.is_valid() ? resource->get_path() : String();
}

/* Reading files */

const TarragonScan::TextEntry *TarragonTable::entry(const File &p_file, int p_section, const String &p_property) {
	if (p_section < 0 || p_section >= p_file.scan.sections.size()) {
		return nullptr;
	}
	const String key = p_property.property_name_encode();
	const TarragonScan::TextSection &section = p_file.scan.sections[p_section];
	for (int i = section.first_entry; i < section.first_entry + section.entry_count; i++) {
		const TarragonScan::TextEntry &each = p_file.scan.entries[i];
		if (!each.header && (each.key == key || each.key == p_property)) {
			return &each;
		}
	}
	return nullptr;
}

String TarragonTable::attribute(const File &p_file, int p_section, const String &p_key) {
	return _attribute(p_file, p_section, p_key);
}

void TarragonTable::node_type(const File &p_file, int p_section, StringName &r_type, String &r_script, String &r_instance) {
	r_type = _attribute(p_file, p_section, "type");
	const Reference *script = p_file.references.getptr(_id_in(_entry_text(p_file, entry(p_file, p_section, "script")), "ExtResource"));
	r_script = script ? script->path : String();
	const Reference *instance = p_file.references.getptr(_id_in(_entry_text(p_file, _header(p_file, p_section, "instance")), "ExtResource"));
	r_instance = instance ? instance->path : String();
}

void TarragonTable::_scan(File &r_file) {
	r_file.scan = TarragonScan::text(r_file.text);
	r_file.references.clear();
	r_file.parts.clear();
	r_file.nodes.clear();
	r_file.main = -1;
	for (int i = 0; i < r_file.scan.sections.size(); i++) {
		const String &tag = r_file.scan.sections[i].tag;
		if (tag == "ext_resource") {
			Reference reference;
			reference.section = i;
			reference.type = _attribute(r_file, i, "type");
			const String uid = _attribute(r_file, i, "uid");
			// The engine follows the uid when it knows it.
			reference.path = uid.is_empty() ? String() : TarragonIndex::uid_path(uid);
			if (reference.path.is_empty()) {
				reference.path = _attribute(r_file, i, "path");
				if (!reference.path.contains("://")) {
					reference.path = r_file.path.get_base_dir().path_join(reference.path).simplify_path();
				}
			}
			r_file.references[_attribute(r_file, i, "id")] = reference;
		} else if (tag == "sub_resource") {
			r_file.parts[_attribute(r_file, i, "id")] = i;
		} else if (tag == "resource") {
			r_file.main = i;
		} else if (tag == "node") {
			const TarragonScan::TextEntry *parent = _header(r_file, i, "parent");
			const String name = _attribute(r_file, i, "name");
			if (!parent) {
				r_file.nodes["."] = i;
				r_file.main = i;
			} else {
				const String under = _attribute(r_file, i, "parent");
				r_file.nodes[under == "." ? name : under + "/" + name] = i;
			}
		}
	}
	if (r_file.main < 0 && r_file.error.is_empty()) {
		r_file.error = r_file.scene ? "The scene has no root node." : "The file has no [resource] section.";
	}
}

TarragonTable::File *TarragonTable::open(const String &p_path, bool p_whole) {
	File *known = files.getptr(p_path);
	if (known && (known->whole || !p_whole)) {
		return known;
	}
	File file;
	file.path = p_path;
	const String extension = p_path.get_extension().to_lower();
	file.scene = extension == "tscn";
	file.whole = p_whole || !file.scene;
	if (extension != "tscn" && extension != "tres") {
		file.error = "It is not a text resource (.tres or .tscn).";
	} else if (file.whole) {
		if (!TarragonIndex::read_text(p_path, file.text, &file.md5, &file.bom)) {
			file.error = "It could not be read as text.";
		}
	} else {
		// A scene can be large, and its root is near the start.
		Ref<FileAccess> reader = FileAccess::open(p_path, FileAccess::READ);
		if (reader.is_null()) {
			file.error = "It could not be read.";
		} else {
			bool in_root = false;
			PackedStringArray lines;
			while (!reader->eof_reached()) {
				const String line = reader->get_line();
				const bool is_node = line.begins_with("[node ");
				if (in_root && (is_node || line.begins_with("[connection ") || line.begins_with("[editable "))) {
					break;
				}
				in_root = in_root || is_node;
				lines.push_back(line);
			}
			file.text = String("\n").join(lines);
		}
	}
	if (file.error.is_empty()) {
		_scan(file);
	}
	files[p_path] = file;
	return files.getptr(p_path);
}

/* Classes */

bool TarragonTable::name_is_a(const String &p_name, const String &p_parent) {
	String name = p_name;
	for (int i = 0; i < 64 && !name.is_empty(); i++) {
		if (name == p_parent) {
			return true;
		}
		if (ScriptServer::is_global_class(name)) {
			name = ScriptServer::get_global_class_base(name);
		} else {
			return ClassDB::is_parent_class(name, p_parent);
		}
	}
	return false;
}

bool TarragonTable::find_target(const String &p_name, Target &r_target, String &r_error) {
	r_target = Target();
	r_target.name = p_name;
	if (p_name.contains("://") || p_name.get_extension() == "gd") {
		String path = p_name;
		if (!path.contains("://")) {
			path = "res://" + path;
		}
		if (path.begins_with("uid://")) {
			path = TarragonIndex::uid_path(path);
		}
		const Ref<Script> script = ResourceLoader::exists(path) ? Ref<Script>(ResourceLoader::load(path)) : Ref<Script>();
		if (script.is_null()) {
			r_error = vformat("%s is not a script of the project.", p_name);
			return false;
		}
		r_target.script_path = path;
		r_target.native = script->get_instance_base_type();
	} else if (ScriptServer::is_global_class(p_name)) {
		r_target.script_path = ScriptServer::get_global_class_path(p_name);
		r_target.native = ScriptServer::get_global_class_native_base(p_name);
	} else if (ClassDB::class_exists(p_name)) {
		r_target.native = p_name;
	} else {
		LocalVector<StringName> known;
		ScriptServer::get_global_class_list(known);
		Vector<String> similar;
		const String wanted = p_name.to_lower();
		for (const StringName &name : known) {
			const String candidate = String(name).to_lower();
			if (candidate.contains(wanted) || candidate.similarity(wanted) > 0.6) {
				similar.push_back(name);
			}
		}
		similar.sort();
		similar.resize(MIN(similar.size(), 12));
		r_error = vformat("There is no class \"%s\". %s", p_name, similar.is_empty() ? String("\"tarragon table\" lists the classes that have rows.") : "Similar: " + String(", ").join(similar) + ".");
		return false;
	}
	r_target.is_node = ClassDB::is_parent_class(r_target.native, SNAME("Node"));
	if (!r_target.is_node && !ClassDB::is_parent_class(r_target.native, SNAME("Resource"))) {
		r_error = vformat("%s is neither a Resource nor a Node, so no file holds one.", p_name);
		return false;
	}
	return true;
}

bool TarragonTable::is_a(const Class &p_class, const Target &p_target) {
	if (p_target.script_path.is_empty()) {
		return ClassDB::is_parent_class(p_class.native, p_target.native);
	}
	for (Ref<Script> script = p_class.script; script.is_valid(); script = script->get_base_script()) {
		if (script->get_path() == p_target.script_path) {
			return true;
		}
	}
	return false;
}

const TarragonTable::Class *TarragonTable::_class_for(const StringName &p_native, const String &p_script_path) {
	const String key = String(p_native) + "|" + p_script_path;
	if (const Class *known = classes.getptr(key)) {
		return known;
	}
	Class made;
	made.native = p_native;
	made.name = p_native;

	auto add = [&made](const PropertyInfo &p_info, const Variant &p_default) {
		if (made.rank.has(p_info.name)) {
			return;
		}
		made.rank[p_info.name] = made.properties.size();
		made.properties.push_back(p_info);
		made.defaults[p_info.name] = p_default;
	};

	// The order is that of Object::get_property_list(): the base class first,
	// then "script", then the script's properties with those of its base first.
	Vector<StringName> chain;
	for (StringName name = p_native; name != StringName(); name = ClassDB::get_parent_class(name)) {
		chain.push_back(name);
	}
	for (int i = chain.size() - 1; i >= 0; i--) {
		List<PropertyInfo> list;
		ClassDB::get_property_list(chain[i], &list, true);
		for (const PropertyInfo &info : list) {
			if ((info.usage & PROPERTY_USAGE_STORAGE) && info.name != "script") {
				add(info, ClassDB::class_get_default_property_value(p_native, info.name));
			}
		}
	}
	add(PropertyInfo(Variant::OBJECT, "script", PROPERTY_HINT_RESOURCE_TYPE, "Script"), Variant());

	if (!p_script_path.is_empty()) {
		if (ResourceLoader::exists(p_script_path)) {
			made.script = ResourceLoader::load(p_script_path);
		}
		if (made.script.is_valid()) {
			made.name = made.script->get_global_name() == StringName() ? p_script_path : String(made.script->get_global_name());
			made.script->update_exports();
			List<PropertyInfo> list;
			made.script->get_script_property_list(&list);
			Vector<Vector<PropertyInfo>> groups; // One for each script, the derived one first.
			groups.push_back(Vector<PropertyInfo>());
			for (const PropertyInfo &info : list) {
				if (info.usage & PROPERTY_USAGE_CATEGORY) {
					groups.push_back(Vector<PropertyInfo>());
				} else if (info.usage & PROPERTY_USAGE_STORAGE) {
					groups.write[groups.size() - 1].push_back(info);
				}
			}
			for (int i = groups.size() - 1; i >= 0; i--) {
				for (const PropertyInfo &info : groups[i]) {
					Variant value;
					made.script->get_property_default_value(info.name, value);
					add(info, value);
				}
			}
		} else {
			made.name = p_script_path;
		}
	}
	classes[key] = made;
	return classes.getptr(key);
}

/* Places */

String TarragonTable::_node_of(const File &p_file, int p_section) const {
	for (const KeyValue<String, int> &E : p_file.nodes) {
		if (E.value == p_section) {
			return E.key;
		}
	}
	return String();
}

// Where the values of a node come from that this file does not give: the root
// of the scene it instances, or the same node in the scene this one inherits.
TarragonTable::Place TarragonTable::_base_place(const Place &p_place) {
	File *file = p_place.file;
	if (!file || !file->scene || p_place.section < 0 || file->scan.sections[p_place.section].tag != "node" || depth > DEPTH_MAX) {
		return Place();
	}
	const TarragonScan::TextEntry *instance = _header(*file, p_place.section, "instance");
	if (instance) {
		const Reference *reference = file->references.getptr(_id_in(_entry_text(*file, instance), "ExtResource"));
		return reference ? main_place(reference->path) : Place();
	}
	if (p_place.section != file->main && !_header(*file, p_place.section, "type") && file->main >= 0) {
		const TarragonScan::TextEntry *root = _header(*file, file->main, "instance");
		const Reference *reference = root ? file->references.getptr(_id_in(_entry_text(*file, root), "ExtResource")) : nullptr;
		if (reference) {
			return node_place(open(reference->path), _node_of(*file, p_place.section));
		}
	}
	return Place();
}

TarragonTable::Place TarragonTable::place_of_section(File *p_file, int p_section) {
	Place place;
	if (!p_file || !p_file->error.is_empty() || p_section < 0 || depth > DEPTH_MAX) {
		return place;
	}
	place.file = p_file;
	place.section = p_section;

	String script_path;
	if (const TarragonScan::TextEntry *script = entry(*p_file, p_section, "script")) {
		const Reference *reference = p_file->references.getptr(_id_in(_entry_text(*p_file, script), "ExtResource"));
		script_path = reference ? reference->path : String();
	}
	// The type of the main resource stands in the header of the file.
	const int typed = p_file->scan.sections[p_section].tag == "resource" ? 1 : p_section;
	const String type = _attribute(*p_file, typed, "type");
	if (type.is_empty()) {
		depth++;
		const Place base = _base_place(place);
		depth--;
		if (base.type) {
			place.type = script_path.is_empty() ? base.type : _class_for(base.type->native, script_path);
		} else {
			// An imported model: its nodes are in no file that can be read here.
			StringName own;
			String own_script;
			String instance;
			StringName native;
			String script;
			node_type(*p_file, p_section, own, own_script, instance);
			if (!instance.is_empty() && imported_type(instance, native, script)) {
				place.type = _class_for(native, script_path.is_empty() ? script : script_path);
			}
		}
	} else if (ClassDB::class_exists(type)) {
		place.type = _class_for(type, script_path);
	} else {
		place.type = _class_for(p_file->scene ? SNAME("Node") : SNAME("Resource"), script_path);
	}
	return place;
}

bool TarragonTable::imported_type(const String &p_path, StringName &r_type, String &r_script) {
	const String extension = p_path.get_extension().to_lower();
	if (extension == "tscn" || extension == "tres" || !FileAccess::exists(p_path + ".import")) {
		return false;
	}
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->load(p_path + ".import") != OK || String(config->get_value("remap", "type", "")) != "PackedScene") {
		return false;
	}
	const String wanted = config->get_value("params", "nodes/root_type", "");
	r_type = ClassDB::class_exists(wanted) ? StringName(wanted) : SNAME("Node3D");
	const Ref<Script> script = config->get_value("params", "nodes/root_script", Variant());
	r_script = script.is_valid() ? script->get_path() : String();
	return true;
}

TarragonTable::Place TarragonTable::main_place(const String &p_path, bool p_whole) {
	File *file = open(p_path, p_whole);
	return place_of_section(file, file->main);
}

TarragonTable::Place TarragonTable::part_place(File *p_file, const String &p_id) {
	const int *section = p_file ? p_file->parts.getptr(p_id) : nullptr;
	return section ? place_of_section(p_file, *section) : Place();
}

TarragonTable::Place TarragonTable::node_place(File *p_file, const String &p_node) {
	if (!p_file || !p_file->error.is_empty() || depth > DEPTH_MAX) {
		return Place();
	}
	if (const int *section = p_file->nodes.getptr(p_node)) {
		return place_of_section(p_file, *section);
	}
	// A node this scene has from the one it inherits.
	const TarragonScan::TextEntry *root = _header(*p_file, p_file->main, "instance");
	const Reference *reference = root ? p_file->references.getptr(_id_in(_entry_text(*p_file, root), "ExtResource")) : nullptr;
	if (!reference) {
		return Place();
	}
	depth++;
	const Place place = node_place(open(reference->path), p_node);
	depth--;
	return place;
}

/* Values */

struct ParseContext {
	const TarragonTable::File *file = nullptr;
};

static Error _parse_reference(void *p_self, VariantParser::Stream *p_stream, Ref<Resource> &r_resource, int &r_line, String &r_error, int p_kind) {
	const TarragonTable::File *file = static_cast<ParseContext *>(p_self)->file;
	VariantParser::Token token;
	VariantParser::get_token(p_stream, token, r_line, r_error);
	if (token.type != VariantParser::TK_STRING && token.type != VariantParser::TK_NUMBER) {
		r_error = "Expected an id or a path.";
		return ERR_PARSE_ERROR;
	}
	const String id = token.value;
	if (p_kind == 0) { // Resource("uid://...", "res://...")
		String path = id;
		VariantParser::get_token(p_stream, token, r_line, r_error);
		while (token.type == VariantParser::TK_COMMA) {
			VariantParser::get_token(p_stream, token, r_line, r_error);
			if (!String(token.value).begins_with("uid://")) {
				path = token.value;
			}
			VariantParser::get_token(p_stream, token, r_line, r_error);
		}
		if (path.begins_with("uid://")) {
			path = TarragonIndex::uid_path(path);
		}
		r_resource = _stand_in(path);
	} else {
		if (p_kind == 1) {
			const TarragonTable::Reference *reference = file ? file->references.getptr(id) : nullptr;
			if (reference) {
				r_resource = _stand_in(reference->path);
			}
		} else if (file && file->parts.has(id)) {
			r_resource = _stand_in(file->path + "::" + id);
		}
		VariantParser::get_token(p_stream, token, r_line, r_error);
	}
	if (token.type != VariantParser::TK_PARENTHESIS_CLOSE) {
		r_error = "Expected ')'.";
		return ERR_PARSE_ERROR;
	}
	return OK;
}

static Error _parse_resource(void *p_self, VariantParser::Stream *p_stream, Ref<Resource> &r_resource, int &r_line, String &r_error) {
	return _parse_reference(p_self, p_stream, r_resource, r_line, r_error, 0);
}
static Error _parse_external(void *p_self, VariantParser::Stream *p_stream, Ref<Resource> &r_resource, int &r_line, String &r_error) {
	return _parse_reference(p_self, p_stream, r_resource, r_line, r_error, 1);
}
static Error _parse_internal(void *p_self, VariantParser::Stream *p_stream, Ref<Resource> &r_resource, int &r_line, String &r_error) {
	return _parse_reference(p_self, p_stream, r_resource, r_line, r_error, 2);
}

// The part of Array[Type]([...]) in front of the "(", or an empty string.
static String _container_prefix(const String &p_raw) {
	if (!p_raw.begins_with("Array[") && !p_raw.begins_with("Dictionary[")) {
		return String();
	}
	bool quoted = false;
	int open = 0;
	for (int i = p_raw.find_char('['); i < p_raw.length(); i++) {
		const char32_t c = p_raw[i];
		if (quoted) {
			if (c == '\\') {
				i++;
			} else if (c == '"') {
				quoted = false;
			}
		} else if (c == '"') {
			quoted = true;
		} else if (c == '[') {
			open++;
		} else if (c == ']' && --open == 0) {
			return p_raw.left(i + 1);
		}
	}
	return String();
}

static bool _parse_value(const TarragonTable::File *p_file, const String &p_raw, Variant &r_value, String &r_error) {
	// A typed container would refuse the stand-ins, so its type is left out.
	String raw = p_raw.strip_edges();
	const String prefix = _container_prefix(raw);
	if (!prefix.is_empty()) {
		raw = raw.substr(prefix.length()).strip_edges();
		if (raw.begins_with("(") && raw.ends_with(")")) {
			raw = raw.substr(1, raw.length() - 2);
		}
	}
	ParseContext context;
	context.file = p_file;
	VariantParser::ResourceParser parser;
	parser.userdata = &context;
	parser.func = _parse_resource;
	parser.ext_func = _parse_external;
	parser.sub_func = _parse_internal;
	VariantParser::StreamString stream;
	stream.s = raw;
	int line = 1;
	if (VariantParser::parse(&stream, r_value, r_error, line, &parser) != OK) {
		return false;
	}
	// "12 apples" is no number.
	VariantParser::Token rest;
	String ignored;
	VariantParser::get_token(&stream, rest, line, ignored);
	if (rest.type != VariantParser::TK_EOF) {
		r_error = "There is something after the value.";
		return false;
	}
	return true;
}

bool TarragonTable::parse(File *p_file, const String &p_raw, Variant &r_value, String &r_error) {
	return _parse_value(p_file, p_raw, r_value, r_error);
}

TarragonTable::Cell TarragonTable::_own_cell(const Place &p_place, const String &p_property) {
	Cell cell;
	cell.place = p_place;
	const int *rank = p_place.type->rank.getptr(p_property);
	if (rank) {
		cell.info = p_place.type->properties[*rank];
		cell.fallback = p_place.type->defaults[p_property];
		cell.state = Cell::DEFAULT;
	}
	if (depth < DEPTH_MAX) {
		depth++;
		const Place base = _base_place(p_place);
		if (base.is_valid()) {
			const Cell from = _own_cell(base, p_property);
			if (from.state == Cell::SET || from.state == Cell::INHERITED) {
				cell.fallback = from.value;
				cell.state = Cell::INHERITED;
				if (!rank) {
					cell.info = from.info;
				}
			}
		}
		depth--;
	}
	cell.value = cell.fallback;

	const TarragonScan::TextEntry *found = entry(*p_place.file, p_place.section, p_property);
	if (found) {
		cell.state = Cell::SET;
		cell.raw = _entry_text(*p_place.file, found);
		cell.value = Variant();
		if (!parse(p_place.file, cell.raw, cell.value, cell.error)) {
			cell.error = "The value could not be read: " + cell.error;
		} else if (cell.info.type == Variant::FLOAT && cell.value.get_type() == Variant::INT) {
			cell.value = double(int64_t(cell.value));
		}
		if (cell.info.name.is_empty()) {
			// A property that depends on the object, such as a shader parameter.
			cell.info = PropertyInfo(cell.value.get_type(), p_property);
		}
	}
	return cell;
}

TarragonTable::Place TarragonTable::_follow(const Place &p_place, const Variant &p_value, String &r_error) {
	String path;
	if (p_value.get_type() == Variant::OBJECT) {
		path = _path_of(p_value);
	} else if (p_value.is_string()) {
		path = p_value;
		if (path.begins_with("uid://")) {
			path = TarragonIndex::uid_path(path);
		}
	}
	if (path.is_empty()) {
		return Place();
	}
	const int part = path.find("::");
	const String file_path = part >= 0 ? path.left(part) : path;
	const String extension = file_path.get_extension().to_lower();
	if (extension != "tres" && extension != "tscn") {
		r_error = vformat("%s is not a text resource, so its properties are not in a file that can be edited.", file_path);
		return Place();
	}
	if (!FileAccess::exists(file_path)) {
		r_error = vformat("%s does not exist.", file_path);
		return Place();
	}
	return part >= 0 ? part_place(open(file_path), path.substr(part + 2)) : main_place(file_path);
}

TarragonTable::Cell TarragonTable::cell(const Place &p_place, const String &p_column) {
	Place place = p_place;
	const PackedStringArray steps = p_column.split(".", false);
	Cell missing;
	String locked;
	for (int i = 0; i < steps.size(); i++) {
		if (!place.is_valid()) {
			return missing;
		}
		if (steps[i].begins_with("$")) {
			// A node below this one.
			if (!place.file->scene) {
				missing.error = "\"$\" names a node, and this is a resource.";
				return missing;
			}
			const String from = _node_of(*place.file, place.section);
			const String wanted = steps[i].substr(1);
			const int section = place.section;
			File *file = open(place.file->path);
			place = node_place(file, from == "." || section == file->main ? wanted : from + "/" + wanted);
			if (!place.is_valid()) {
				missing.error = vformat("%s has no node %s.", file->path, wanted);
			} else if (place.file != file) {
				locked = vformat("The node %s comes from %s, and %s holds no change to it. Edit it there.", wanted, place.file->path, file->path);
			}
			continue;
		}
		Cell own = _own_cell(place, steps[i]);
		own.locked = locked;
		if (i == steps.size() - 1 || own.state == Cell::MISSING) {
			return i == steps.size() - 1 ? own : missing;
		}
		place = _follow(place, own.value, missing.error);
		locked = String();
	}
	return missing;
}

/* Hints */

TarragonTable::Range TarragonTable::range_of(const PropertyInfo &p_info) {
	Range range;
	const PackedStringArray parts = p_info.hint_string.split(",");
	if (p_info.hint == PROPERTY_HINT_RANGE && parts.size() >= 2) {
		range.valid = true;
		range.min = parts[0].to_float();
		range.max = parts[1].to_float();
		range.step = parts.size() > 2 && parts[2].strip_edges().is_valid_float() ? parts[2].to_float() : 0.0;
	}
	if (p_info.hint == PROPERTY_HINT_RANGE || p_info.hint == PROPERTY_HINT_NONE) {
		for (const String &part : parts) {
			const String word = part.strip_edges();
			if (word == "or_greater") {
				range.or_greater = true;
			} else if (word == "or_less") {
				range.or_less = true;
			} else if (word == "radians_as_degrees" || word == "radians") {
				range.degrees = true;
				range.unit = String::chr(0xB0);
			} else if (word == "degrees") {
				range.unit = String::chr(0xB0);
			} else if (word.begins_with("suffix:")) {
				range.unit = word.substr(7).strip_edges();
			}
		}
	}
	return range;
}

Vector<Pair<String, Variant>> TarragonTable::names_of(const PropertyInfo &p_info) {
	Vector<Pair<String, Variant>> names;
	const bool is_text = p_info.type == Variant::STRING || p_info.type == Variant::STRING_NAME;
	if (p_info.hint == PROPERTY_HINT_ENUM || p_info.hint == PROPERTY_HINT_ENUM_SUGGESTION) {
		int64_t next = 0;
		for (const String &option : p_info.hint_string.split(",")) {
			const PackedStringArray parts = option.split(":");
			if (is_text) {
				names.push_back(Pair<String, Variant>(option.strip_edges(), option.strip_edges()));
				continue;
			}
			if (parts.size() > 1) {
				next = parts[1].to_int();
			}
			names.push_back(Pair<String, Variant>(parts[0].strip_edges(), next++));
		}
	} else if (p_info.hint == PROPERTY_HINT_FLAGS) {
		const PackedStringArray options = p_info.hint_string.split(",");
		for (int i = 0; i < options.size(); i++) {
			const PackedStringArray parts = options[i].split(":");
			const int64_t value = parts.size() > 1 ? parts[1].to_int() : int64_t(1) << i;
			if (!parts[0].strip_edges().is_empty() && value != 0) {
				names.push_back(Pair<String, Variant>(parts[0].strip_edges(), value));
			}
		}
	}
	return names;
}

// "24/17:ItemDef": a type, a hint, and the hint's text.
static PropertyInfo _info_from_type_string(const String &p_text) {
	PropertyInfo info;
	const int colon = p_text.find_char(':');
	const String type = colon >= 0 ? p_text.left(colon) : p_text;
	const int slash = type.find_char('/');
	info.type = Variant::Type(CLAMP((slash >= 0 ? type.left(slash) : type).to_int(), 0, Variant::VARIANT_MAX - 1));
	info.hint = slash >= 0 ? PropertyHint(type.substr(slash + 1).to_int()) : PROPERTY_HINT_NONE;
	info.hint_string = colon >= 0 ? p_text.substr(colon + 1) : String();
	return info;
}

PropertyInfo TarragonTable::element_of(const PropertyInfo &p_info) {
	PropertyInfo info;
	if (p_info.hint_string.is_empty()) {
		return info;
	}
	if (p_info.hint == PROPERTY_HINT_TYPE_STRING) {
		return _info_from_type_string(p_info.hint_string);
	}
	if (p_info.hint == PROPERTY_HINT_ARRAY_TYPE) {
		if (p_info.hint_string.contains_char(':')) {
			return _info_from_type_string(p_info.hint_string);
		}
		for (int i = 1; i < Variant::VARIANT_MAX; i++) {
			if (Variant::get_type_name(Variant::Type(i)) == p_info.hint_string) {
				info.type = Variant::Type(i);
				return info;
			}
		}
		info.type = Variant::OBJECT;
		info.hint = PROPERTY_HINT_RESOURCE_TYPE;
		info.hint_string = p_info.hint_string;
	}
	return info;
}

/* Checking values */

static String _short(const Variant &p_value) {
	if (p_value.get_type() == Variant::NIL) {
		return "null";
	}
	if (p_value.get_type() == Variant::OBJECT) {
		return _path_of(p_value);
	}
	String text;
	if (p_value.is_string()) {
		text = "\"" + String(p_value) + "\"";
	} else {
		VariantWriter::write_to_string(p_value, text);
	}
	return text.length() > 80 ? text.left(77) + "..." : text;
}

static bool _check_range(const PropertyInfo &p_info, double p_value, String &r_error) {
	const TarragonTable::Range range = TarragonTable::range_of(p_info);
	if (!range.valid) {
		return true;
	}
	const double value = range.degrees ? Math::rad_to_deg(p_value) : p_value;
	const double slack = MAX(Math::abs(range.min), Math::abs(range.max)) * 1e-6;
	if ((value < range.min - slack && !range.or_less) || (value > range.max + slack && !range.or_greater)) {
		r_error = vformat("%s is outside the range %s to %s%s.", String::num(value), String::num(range.min), String::num(range.max), range.unit.is_empty() ? String() : " " + range.unit);
		return false;
	}
	return true;
}

static bool _find_resource(const PropertyInfo &p_info, const String &p_given, Variant &r_value, String &r_error) {
	String path = p_given.strip_edges();
	if (path.is_empty() || path == "null" || path == "<null>") {
		r_value = Variant();
		return true;
	}
	if (path.begins_with("uid://")) {
		const String found = TarragonIndex::uid_path(path);
		if (found.is_empty()) {
			r_error = vformat("No file has the uid %s.", path);
			return false;
		}
		path = found;
	}
	if (path.contains("::")) {
		// Whether the file has it is known when the text is written.
		r_value = _stand_in(path);
		return true;
	}
	if (!path.contains("://")) {
		path = "res://" + path;
	}
	if (!ResourceLoader::exists(path)) {
		r_error = vformat("%s is not a resource of the project.", path);
		return false;
	}
	if (p_info.hint == PROPERTY_HINT_RESOURCE_TYPE && !p_info.hint_string.is_empty()) {
		String type = EditorFileSystem::get_singleton()->get_file_type(path);
		String script_class;
		int index = -1;
		if (EditorFileSystemDirectory *dir = EditorFileSystem::get_singleton()->find_file(path, &index)) {
			script_class = index >= 0 ? String(dir->get_file_resource_script_class(index)) : String();
		}
		if (type.is_empty()) {
			type = ResourceLoader::get_resource_type(path);
		}
		bool fits = false;
		for (const String &each : p_info.hint_string.split(",", false)) {
			const String wanted = each.strip_edges();
			fits = fits || (!wanted.begins_with("-") && (TarragonTable::name_is_a(type, wanted) || (!script_class.is_empty() && TarragonTable::name_is_a(script_class, wanted))));
		}
		if (!fits) {
			r_error = vformat("%s is a %s, and the property holds a %s.", path, script_class.is_empty() ? type : script_class, p_info.hint_string);
			return false;
		}
	}
	r_value = _stand_in(path);
	return true;
}

bool TarragonTable::convert(const PropertyInfo &p_info, const Variant &p_given, bool p_any_range, Variant &r_value, String &r_error) {
	const Variant::Type wanted = p_info.type;
	Variant given = p_given;
	const bool is_text = wanted == Variant::STRING || wanted == Variant::STRING_NAME || wanted == Variant::NODE_PATH;

	if (wanted == Variant::OBJECT) {
		if (p_info.hint == PROPERTY_HINT_NODE_TYPE) {
			r_error = "It refers to a node. Set it in the scene.";
			return false;
		}
		if (given.get_type() == Variant::NIL) {
			r_value = Variant();
			return true;
		}
		if (given.get_type() == Variant::OBJECT) {
			const String path = _path_of(given);
			if (path.is_empty()) {
				r_value = given; // An object that has no file, such as a bone map in an import setting.
				return true;
			}
			return _find_resource(p_info, path, r_value, r_error);
		}
		if (!given.is_string()) {
			r_error = vformat("%s is not a resource. Give a res:// path, or null for none.", _short(given));
			return false;
		}
		const String text = given;
		if (text.begins_with("Object(") || text.begins_with("Resource(")) {
			return _parse_value(nullptr, text, r_value, r_error);
		}
		return _find_resource(p_info, text, r_value, r_error);
	}

	// The names of an enum or of flags.
	const Vector<Pair<String, Variant>> names = names_of(p_info);
	if (wanted == Variant::INT && !names.is_empty()) {
		PackedStringArray words;
		if (given.is_string()) {
			words = String(given).split(",", false);
		} else if (given.get_type() == Variant::ARRAY && p_info.hint == PROPERTY_HINT_FLAGS) {
			for (const Variant &word : Array(given)) {
				words.push_back(word);
			}
			if (words.is_empty()) {
				given = 0;
			}
		}
		if (!words.is_empty()) {
			int64_t value = 0;
			for (const String &each : words) {
				const String word = each.strip_edges();
				bool found = false;
				for (const Pair<String, Variant> &name : names) {
					if (name.first.nocasecmp_to(word) == 0 || name.first.replace(" ", "_").nocasecmp_to(word) == 0) {
						value = p_info.hint == PROPERTY_HINT_FLAGS ? value | int64_t(name.second) : int64_t(name.second);
						found = true;
						break;
					}
				}
				if (!found && word.is_valid_int()) {
					value = p_info.hint == PROPERTY_HINT_FLAGS ? value | word.to_int() : word.to_int();
					found = true;
				}
				if (!found) {
					PackedStringArray known;
					for (const Pair<String, Variant> &name : names) {
						known.push_back(name.first);
					}
					r_error = vformat("\"%s\" is not one of %s.", word, String(", ").join(known));
					return false;
				}
			}
			given = value;
		}
	}

	if (given.is_string() && !is_text && wanted != Variant::NIL) {
		const String text = String(given).strip_edges();
		if (wanted == Variant::COLOR && Color::html_is_valid(text)) {
			r_value = Color::html(text);
			return true;
		}
		if (wanted == Variant::COLOR && Color::find_named_color(text) >= 0) {
			r_value = Color::named(text);
			return true;
		}
		Variant parsed;
		if (text.is_empty() || !_parse_value(nullptr, text, parsed, r_error) || (parsed.get_type() == Variant::NIL && text != "null")) {
			r_error = vformat("\"%s\" is not a value of type %s.", text, Variant::get_type_name(wanted));
			return false;
		}
		given = parsed;
	}

	const Variant::Type type = given.get_type();
	String mismatch = vformat("%s is a %s, and the property holds a %s.", _short(given), Variant::get_type_name(type), Variant::get_type_name(wanted));

	switch (wanted) {
		case Variant::NIL: {
			r_value = given;
			return true;
		}
		case Variant::BOOL: {
			if (type != Variant::BOOL) {
				r_error = mismatch;
				return false;
			}
			r_value = given;
			return true;
		}
		case Variant::INT:
		case Variant::FLOAT: {
			if (type != Variant::INT && type != Variant::FLOAT) {
				r_error = mismatch;
				return false;
			}
			const double number = given;
			if (!Math::is_finite(number)) {
				r_error = "The value is not a finite number.";
				return false;
			}
			if (wanted == Variant::INT && number != Math::floor(number)) {
				r_error = vformat("%s is not a whole number.", String::num(number));
				return false;
			}
			if (!p_any_range && !_check_range(p_info, number, r_error)) {
				return false;
			}
			if (wanted == Variant::INT) {
				const int64_t value = type == Variant::INT ? int64_t(given) : int64_t(number);
				if (p_info.hint == PROPERTY_HINT_ENUM && !names.is_empty() && !p_any_range) {
					PackedStringArray known;
					bool found = false;
					for (const Pair<String, Variant> &name : names) {
						found = found || int64_t(name.second) == value;
						known.push_back(vformat("%s (%d)", name.first, int64_t(name.second)));
					}
					if (!found) {
						r_error = vformat("%d is not one of %s.", value, String(", ").join(known));
						return false;
					}
				}
				r_value = value;
			} else {
				r_value = number;
			}
			return true;
		}
		case Variant::STRING:
		case Variant::STRING_NAME:
		case Variant::NODE_PATH: {
			if (type != Variant::STRING && type != Variant::STRING_NAME && type != Variant::NODE_PATH) {
				r_error = mismatch;
				return false;
			}
			const String text = given;
			if (p_info.hint == PROPERTY_HINT_ENUM && !names.is_empty()) {
				bool found = false;
				PackedStringArray known;
				for (const Pair<String, Variant> &name : names) {
					found = found || String(name.second) == text;
					known.push_back(name.first);
				}
				if (!found) {
					r_error = vformat("\"%s\" is not one of %s.", text, String(", ").join(known));
					return false;
				}
			}
			if ((p_info.hint == PROPERTY_HINT_FILE || p_info.hint == PROPERTY_HINT_FILE_PATH) && !text.is_empty()) {
				const String path = text.begins_with("uid://") ? TarragonIndex::uid_path(text) : text;
				if (path.is_empty() || !FileAccess::exists(path)) {
					r_error = vformat("The file %s does not exist.", text);
					return false;
				}
			}
			if (wanted == Variant::STRING_NAME) {
				r_value = StringName(text);
			} else if (wanted == Variant::NODE_PATH) {
				r_value = NodePath(text);
			} else {
				r_value = text;
			}
			return true;
		}
		case Variant::ARRAY: {
			if (!given.is_array()) {
				r_error = mismatch;
				return false;
			}
			const PropertyInfo element = element_of(p_info);
			const Array items = given;
			Array out;
			for (int i = 0; i < items.size(); i++) {
				Variant value;
				if (!convert(element, items[i], p_any_range, value, r_error)) {
					r_error = vformat("Element %d: %s", i, r_error);
					return false;
				}
				out.push_back(value);
			}
			r_value = out;
			return true;
		}
		case Variant::DICTIONARY: {
			if (type != Variant::DICTIONARY) {
				r_error = mismatch;
				return false;
			}
			PropertyInfo key_info;
			PropertyInfo value_info;
			if ((p_info.hint == PROPERTY_HINT_TYPE_STRING || p_info.hint == PROPERTY_HINT_DICTIONARY_TYPE) && p_info.hint_string.contains_char(';')) {
				key_info = _info_from_type_string(p_info.hint_string.get_slicec(';', 0));
				value_info = _info_from_type_string(p_info.hint_string.get_slicec(';', 1));
			}
			const Dictionary items = given;
			Dictionary out;
			for (const KeyValue<Variant, Variant> &E : items) {
				Variant key;
				Variant value;
				if (!convert(key_info, E.key, p_any_range, key, r_error) || !convert(value_info, E.value, p_any_range, value, r_error)) {
					r_error = vformat("At key %s: %s", _short(E.key), r_error);
					return false;
				}
				out[key] = value;
			}
			r_value = out;
			return true;
		}
		default:
			break;
	}

	if (type == wanted) {
		r_value = given;
		return true;
	}
	if (type == Variant::ARRAY) {
		const Array items = given;
		if (wanted >= Variant::PACKED_BYTE_ARRAY) {
			Callable::CallError error;
			const Variant *argument = &given;
			Variant made;
			Variant::construct(wanted, made, &argument, 1, error);
			if (error.error == Callable::CallError::CALL_OK) {
				r_value = made;
				return true;
			}
		} else {
			// [1, 2] for a Vector2.
			PackedStringArray numbers;
			for (const Variant &item : items) {
				if (!item.is_num()) {
					r_error = mismatch;
					return false;
				}
				numbers.push_back(item.get_type() == Variant::INT ? itos(item) : String::num(double(item)));
			}
			if (wanted == Variant::COLOR && numbers.size() == 3) {
				numbers.push_back("1");
			}
			const String text = Variant::get_type_name(wanted) + "(" + String(", ").join(numbers) + ")";
			String ignored;
			if (_parse_value(nullptr, text, r_value, ignored) && r_value.get_type() == wanted) {
				return true;
			}
			r_error = vformat("%s is not a value of type %s.", text, Variant::get_type_name(wanted));
			return false;
		}
	}
	const bool number_like = (type == Variant::VECTOR2I && wanted == Variant::VECTOR2) || (type == Variant::VECTOR3I && wanted == Variant::VECTOR3) || (type == Variant::VECTOR4I && wanted == Variant::VECTOR4) || (type == Variant::RECT2I && wanted == Variant::RECT2);
	if (number_like) {
		Callable::CallError error;
		const Variant *argument = &given;
		Variant::construct(wanted, r_value, &argument, 1, error);
		return true;
	}
	r_error = mismatch;
	return false;
}

bool TarragonTable::same(const Variant &p_a, const Variant &p_b) {
	if (p_a.is_num() && p_b.is_num()) {
		return p_a.get_type() == Variant::FLOAT || p_b.get_type() == Variant::FLOAT ? double(p_a) == double(p_b) : int64_t(p_a) == int64_t(p_b);
	}
	if (p_a.get_type() == Variant::OBJECT || p_b.get_type() == Variant::OBJECT) {
		if (p_a.is_null() || p_b.is_null()) {
			return p_a.is_null() && p_b.is_null();
		}
		const String path = _path_of(p_a);
		return p_a.get_type() == p_b.get_type() && !path.is_empty() && path == _path_of(p_b);
	}
	if (p_a.is_string() && p_b.is_string()) {
		return String(p_a) == String(p_b);
	}
	if (p_a.get_type() != p_b.get_type()) {
		return false;
	}
	if (p_a.get_type() == Variant::ARRAY) {
		const Array a = p_a;
		const Array b = p_b;
		if (a.size() != b.size()) {
			return false;
		}
		for (int i = 0; i < a.size(); i++) {
			if (!same(a[i], b[i])) {
				return false;
			}
		}
		return true;
	}
	if (p_a.get_type() == Variant::DICTIONARY) {
		const Dictionary a = p_a;
		const Dictionary b = p_b;
		if (a.size() != b.size()) {
			return false;
		}
		for (const KeyValue<Variant, Variant> &E : a) {
			if (!b.has(E.key) || !same(E.value, b[E.key])) {
				return false;
			}
		}
		return true;
	}
	return p_a == p_b;
}

/* Writing */

String TarragonTable::_type_for_saving(const String &p_path) {
	const String extension = p_path.get_extension().to_lower();
	if (extension == "tscn") {
		return "PackedScene";
	}
	if (extension == "tres") {
		const File *file = open(p_path);
		return file->scan.sections.size() > 1 ? _attribute(*file, 1, "type") : String("Resource");
	}
	const Ref<Resource> resource = ResourceLoader::load(p_path);
	return resource.is_valid() ? resource->get_save_class() : String("Resource");
}

struct EncodeContext {
	TarragonTable::File *file = nullptr;
	HashMap<String, String> *added = nullptr;
	String error;
};

static String _reference_id(EncodeContext &p_context, const String &p_path) {
	for (const KeyValue<String, TarragonTable::Reference> &E : p_context.file->references) {
		if (E.value.path == p_path) {
			return E.key;
		}
	}
	if (const String *id = p_context.added->getptr(p_path)) {
		return *id;
	}
	int highest = 0;
	for (const KeyValue<String, TarragonTable::Reference> &E : p_context.file->references) {
		highest = MAX(highest, int(E.key.to_int()));
		const int under = E.key.find_char('_');
		highest = MAX(highest, int((under > 0 ? E.key.left(under) : E.key).to_int()));
	}
	const String id = vformat("%d_%s", highest + p_context.added->size() + 1, Resource::generate_scene_unique_id());
	(*p_context.added)[p_path] = id;
	return id;
}

static String _encode_reference(void *p_self, const Ref<Resource> &p_resource) {
	EncodeContext &context = *static_cast<EncodeContext *>(p_self);
	const String path = p_resource->get_path();
	if (path.is_empty()) {
		return String();
	}
	const int part = path.find("::");
	if (part >= 0) {
		const String id = path.substr(part + 2);
		if (path.left(part) != context.file->path || !context.file->parts.has(id)) {
			context.error = vformat("%s is inside another file and can only be used there.", path);
		}
		return "SubResource(\"" + id + "\")";
	}
	return "ExtResource(\"" + _reference_id(context, path) + "\")";
}

String TarragonTable::_text_of(const Change &p_change, const String &p_raw, File *p_file, HashMap<String, String> &r_added) {
	EncodeContext context;
	context.file = p_file;
	context.added = &r_added;

	// The type of a typed container: as it stands in the file, or from the default.
	String prefix = _container_prefix(p_raw);
	const Variant *fallback = p_change.place.type->defaults.getptr(p_change.info.name);
	if (prefix.is_empty() && fallback) {
		auto type_text = [&context](uint32_t p_builtin, const StringName &p_class, const Variant &p_script) {
			const Ref<Script> script = p_script;
			if (script.is_valid()) {
				return "ExtResource(\"" + _reference_id(context, script->get_path()) + "\")";
			}
			if (p_class != StringName()) {
				return String(p_class);
			}
			return p_builtin == Variant::NIL ? String("Variant") : Variant::get_type_name(Variant::Type(p_builtin));
		};
		if (p_change.info.type == Variant::ARRAY && fallback->get_type() == Variant::ARRAY) {
			const Array typed = *fallback;
			if (typed.is_typed()) {
				prefix = "Array[" + type_text(typed.get_typed_builtin(), typed.get_typed_class_name(), typed.get_typed_script()) + "]";
			}
		} else if (p_change.info.type == Variant::DICTIONARY && fallback->get_type() == Variant::DICTIONARY) {
			const Dictionary typed = *fallback;
			if (typed.is_typed()) {
				prefix = "Dictionary[" + type_text(typed.get_typed_key_builtin(), typed.get_typed_key_class_name(), typed.get_typed_key_script()) + ", " + type_text(typed.get_typed_value_builtin(), typed.get_typed_value_class_name(), typed.get_typed_value_script()) + "]";
			}
		}
	}
	const bool compat = _attribute(*p_file, 1, "format").to_int() < 4;
	String text;
	VariantWriter::write_to_string(p_change.value, text, true, _encode_reference, &context, compat);
	if (!context.error.is_empty()) {
		return String();
	}
	return prefix.is_empty() ? text : prefix + "(" + text + ")";
}

// The saver lists the script of a typed array or dictionary even when the
// property is at its default and has no line.
bool TarragonTable::_types_a_container(File &r_file, const String &p_script) {
	auto is_it = [&p_script](const Variant &p_value) {
		const Ref<Script> script = p_value;
		return script.is_valid() && script->get_path() == p_script;
	};
	for (int i = 0; i < r_file.scan.sections.size(); i++) {
		const String &tag = r_file.scan.sections[i].tag;
		if (tag != "resource" && tag != "sub_resource") {
			continue;
		}
		const Place place = place_of_section(&r_file, i);
		if (!place.is_valid()) {
			continue;
		}
		for (const KeyValue<String, Variant> &E : place.type->defaults) {
			if (E.value.get_type() == Variant::ARRAY && is_it(Array(E.value).get_typed_script())) {
				return true;
			}
			if (E.value.get_type() == Variant::DICTIONARY && (is_it(Dictionary(E.value).get_typed_key_script()) || is_it(Dictionary(E.value).get_typed_value_script()))) {
				return true;
			}
		}
	}
	return false;
}

bool TarragonTable::plan(File *p_file, const Vector<Change> &p_changes, String &r_text, String &r_error) {
	File work = *p_file; // Sections keep their number until the end.
	const String line_end = work.text.contains("\r\n") ? "\r\n" : "\n";
	HashMap<String, String> added; // Path to id.
	Vector<String> doubtful; // Ids that a replaced value named.

	auto collect = [&doubtful, &work](int p_from, int p_to) {
		// One that something else still uses may be looked at again later.
		for (const TarragonScan::TextString &each : work.scan.strings) {
			if (each.start >= p_from && each.end <= p_to && (each.wrapper == "ExtResource" || each.wrapper == "SubResource")) {
				doubtful.push_back(each.wrapper + "|" + each.value);
			}
		}
	};
	auto splice = [&work, this](int p_from, int p_to, const String &p_with) {
		work.text = work.text.left(p_from) + p_with + work.text.substr(p_to);
		_scan(work);
	};

	for (const Change &change : p_changes) {
		const String &name = change.info.name;
		const TarragonScan::TextEntry *found = entry(work, change.place.section, name);
		if (same(change.value, change.fallback)) {
			if (found) {
				collect(found->value_start, found->value_end);
				int end = found->value_end;
				while (end < work.text.length() && work.text[end] != '\n') {
					end++;
				}
				splice(found->key_start, MIN(end + 1, work.text.length()), String());
			}
			continue;
		}
		const String raw = _entry_text(work, found);
		String text = _text_of(change, raw, &work, added);
		if (text.is_empty()) {
			r_error = vformat("%s: the value refers to a resource inside another file.", name);
			return false;
		}
		text = text.replace("\r\n", "\n").replace("\n", line_end);
		if (found) {
			collect(found->value_start, found->value_end);
			splice(found->value_start, found->value_end, text);
			continue;
		}
		// Where the saver would write it.
		const int *own_rank = change.place.type->rank.getptr(name);
		const int rank = own_rank ? *own_rank : INT32_MAX;
		const TarragonScan::TextSection &section = work.scan.sections[change.place.section];
		int after = section.header_end;
		int before = -1;
		for (int i = section.first_entry; i < section.first_entry + section.entry_count && before < 0; i++) {
			const TarragonScan::TextEntry &each = work.scan.entries[i];
			if (each.header) {
				continue;
			}
			const int *each_rank = change.place.type->rank.getptr(_unquoted(each.key));
			if ((each_rank ? *each_rank : INT32_MAX) > rank) {
				before = each.key_start;
			} else {
				after = each.value_end;
			}
		}
		const String line = name.property_name_encode() + " = " + text;
		if (before >= 0) {
			splice(before, before, line + line_end);
		} else {
			splice(after, after, line_end + line);
		}
	}

	// References to other files. The engine writes them in the order of their ids.
	if (!added.is_empty()) {
		int at = work.scan.sections[1].header_end;
		String text = line_end;
		for (const TarragonScan::TextSection &section : work.scan.sections) {
			if (section.tag == "ext_resource") {
				at = section.header_end;
				text = String();
			}
		}
		for (const KeyValue<String, String> &E : added) {
			const ResourceUID::ID uid = ResourceSaver::get_resource_id_for_path(E.key, false);
			text += line_end + "[ext_resource type=\"" + _type_for_saving(E.key) + "\"" + (uid == ResourceUID::INVALID_ID ? String() : " uid=\"" + ResourceUID::get_singleton()->id_to_text(uid) + "\"") + " path=\"" + E.key + "\" id=\"" + E.value + "\"]";
		}
		splice(at, at, text);
	}

	// What only the old values named goes, as it would in a save.
	for (int i = 0; i < doubtful.size(); i++) {
		const String wrapper = doubtful[i].get_slicec('|', 0);
		const String id = doubtful[i].substr(wrapper.length() + 1);
		bool used = false;
		for (const TarragonScan::TextString &each : work.scan.strings) {
			used = used || (each.wrapper == wrapper && each.value == id);
		}
		if (used) {
			continue;
		}
		const Reference *reference = work.references.getptr(id);
		const int *part = work.parts.getptr(id);
		const int number = wrapper == "ExtResource" ? (reference ? reference->section : -1) : (part ? *part : -1);
		if (number < 0 || (reference && wrapper == "ExtResource" && _types_a_container(work, reference->path))) {
			continue;
		}
		const TarragonScan::TextSection section = work.scan.sections[number];
		collect(section.start, section.end);
		int end = section.end;
		if (wrapper == "ExtResource") {
			end = section.header_end;
			while (end < work.text.length() && work.text[end] != '\n') {
				end++;
			}
			end = MIN(end + 1, work.text.length());
			if (work.references.size() == 1) {
				end = section.end; // The empty line after the list goes with the last one.
			}
		}
		splice(section.start, end, String());
	}
	if (!work.error.is_empty()) {
		r_error = work.error;
		return false;
	}

	// What was planned has to come out when the text is read again. The section
	// numbers may have changed, so a place is found by what it is.
	File *kept = files.getptr(p_file->path);
	const File original = *kept;
	String wrong;
	*kept = work;
	for (const Change &change : p_changes) {
		int section = kept->main;
		if (change.place.section != original.main) {
			section = -1;
			for (const KeyValue<String, int> &E : original.parts) {
				if (E.value == change.place.section && kept->parts.has(E.key)) {
					section = kept->parts[E.key];
				}
			}
			for (const KeyValue<String, int> &E : original.nodes) {
				if (E.value == change.place.section && kept->nodes.has(E.key)) {
					section = kept->nodes[E.key];
				}
			}
		}
		if (section < 0) {
			continue; // The change before it took the resource out.
		}
		Place place = change.place;
		place.section = section;
		const Cell now = _own_cell(place, change.info.name);
		// The engine's reader can be off by the last bit: "1.4000000000000001" is read as 1.4.
		const bool last_bit = now.value.get_type() == Variant::FLOAT && change.value.is_num() && Math::abs(double(now.value) - double(change.value)) <= Math::abs(double(change.value)) * 1e-14;
		if (!now.error.is_empty() || (!last_bit && !same(now.value, change.value))) {
			wrong = vformat("%s of %s would come out as %s. This is a fault of Tarragon; nothing was written.", change.info.name, p_file->path, _short(now.value));
			break;
		}
	}
	*kept = original;
	if (!wrong.is_empty()) {
		r_error = wrong;
		return false;
	}
	r_text = work.text;
	return true;
}
