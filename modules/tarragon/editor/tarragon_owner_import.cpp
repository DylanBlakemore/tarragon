/**************************************************************************/
/*  tarragon_owner_import.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 6 of the owner: import settings as a table. A row is an imported file,
// or a node, mesh, material or animation inside a model. An edit changes the
// .import file, and the scan that follows imports the asset again.

#include "tarragon_owner.h"

#include "tarragon_rows.h"

#include "core/config/project_settings.h"
#include "core/io/file_access.h"
#include "core/io/resource_importer.h"
#include "core/variant/variant_parser.h"
#include "editor/import/3d/resource_importer_scene.h"
#include "scene/3d/importer_mesh_instance_3d.h"
#include "scene/3d/node_3d.h"
#include "scene/3d/skeleton_3d.h"
#include "scene/animation/animation_player.h"
#include "scene/resources/3d/importer_mesh.h"

static const int MODELS_READ_MAX = 400;
static const char *PART_KINDS[] = { "nodes", "meshes", "materials", "animations" };

static bool _keeps_file(const String &p_importer) {
	return p_importer == "keep" || p_importer == "skip";
}

static String _written(const Variant &p_value) {
	String text;
	VariantWriter::write_to_string(p_value, text, true);
	return text;
}

class TarragonImportRows : public TarragonRows {
public:
	struct Options {
		Vector<PropertyInfo> list;
		HashMap<String, int> rank;
		HashMap<String, Variant> defaults;
	};
	struct Part {
		String kind; // nodes, meshes, materials, animations.
		String id;
		int category = 0;
	};
	struct File {
		String path;
		String text;
		String md5;
		bool bom = false;
		String importer_name;
		Ref<ResourceImporter> importer;
		HashMap<StringName, Variant> values;
		Dictionary parts_set; // _subresources.
		Vector<Part> parts;
	};
	Vector<File> files;

private:
	HashMap<String, Options> options;
	Options none;

	static void _take(Options &r_options, const List<ResourceImporter::ImportOption> &p_list) {
		for (const ResourceImporter::ImportOption &option : p_list) {
			if (option.option.name.begins_with("_") || r_options.rank.has(option.option.name)) {
				continue;
			}
			r_options.rank[option.option.name] = r_options.list.size();
			r_options.list.push_back(option.option);
			r_options.defaults[option.option.name] = option.default_value;
		}
	}

	static TarragonScan::TextFile _scan(const String &p_text, int &r_remap, int &r_params) {
		const TarragonScan::TextFile scan = TarragonScan::text(p_text);
		r_remap = -1;
		r_params = -1;
		for (int i = 0; i < scan.sections.size(); i++) {
			if (scan.sections[i].tag == "remap") {
				r_remap = i;
			} else if (scan.sections[i].tag == "params") {
				r_params = i;
			}
		}
		return scan;
	}

public:
	const Options &options_of(const File &p_file) {
		if (p_file.importer.is_null()) {
			return none;
		}
		const String key = p_file.importer_name + "|" + p_file.path.get_extension().to_lower();
		if (const Options *known = options.getptr(key)) {
			return *known;
		}
		Options made;
		List<ResourceImporter::ImportOption> list;
		p_file.importer->get_import_options(p_file.path, &list);
		_take(made, list);
		// What the project gives to newly imported files.
		const String setting = "importer_defaults/" + p_file.importer_name;
		if (ProjectSettings::get_singleton()->has_setting(setting)) {
			const Dictionary custom = GLOBAL_GET(setting);
			for (const KeyValue<Variant, Variant> &E : custom) {
				if (made.defaults.has(E.key)) {
					made.defaults[E.key] = E.value;
				}
			}
		}
		options[key] = made;
		return options[key];
	}

	const Options &options_of_part(const File &p_file, int p_category) {
		const ResourceImporterScene *scene = Object::cast_to<ResourceImporterScene>(p_file.importer.ptr());
		if (!scene || p_category < 0) {
			return none;
		}
		const String key = p_file.importer_name + "#" + itos(p_category);
		if (const Options *known = options.getptr(key)) {
			return *known;
		}
		Options made;
		List<ResourceImporter::ImportOption> list;
		scene->get_internal_import_options(ResourceImporterScene::InternalImportCategory(p_category), &list);
		_take(made, list);
		options[key] = made;
		return options[key];
	}

	virtual TarragonTable::Cell cell(const Row &p_row, const String &p_column) override {
		TarragonTable::Cell cell;
		const File &file = files[p_row.file];
		const Options &known = p_row.part < 0 ? options_of(file) : options_of_part(file, file.parts[p_row.part].category);
		const int *rank = known.rank.getptr(p_column);
		if (!rank) {
			if (_keeps_file(file.importer_name)) {
				cell.error = vformat("The file is not imported (%s), so it has no options.", file.importer_name);
			}
			return cell;
		}
		cell.info = known.list[*rank];
		cell.fallback = known.defaults[p_column];
		cell.value = cell.fallback;
		cell.state = TarragonTable::Cell::DEFAULT;
		if (p_row.part < 0) {
			if (const Variant *value = file.values.getptr(p_column)) {
				cell.value = *value;
				// Every option is written, so a value counts as set when it differs.
				cell.state = TarragonTable::same(*value, cell.fallback) ? TarragonTable::Cell::DEFAULT : TarragonTable::Cell::SET;
			}
		} else {
			const Part &part = file.parts[p_row.part];
			const Dictionary of_kind = file.parts_set.get(part.kind, Dictionary());
			const Dictionary own = of_kind.get(part.id, Dictionary());
			if (own.has(p_column)) {
				cell.value = own[p_column];
				cell.state = TarragonTable::Cell::SET;
			}
		}
		if (cell.info.type == Variant::FLOAT && cell.value.get_type() == Variant::INT) {
			cell.value = double(int64_t(cell.value));
		}
		return cell;
	}

	virtual void list_columns(const Row &p_row, bool p_all, Vector<PropertyInfo> &r_columns) override {
		const File &file = files[p_row.file];
		r_columns = (p_row.part < 0 ? options_of(file) : options_of_part(file, file.parts[p_row.part].category)).list;
	}

	virtual String cell_key(const Row &p_row, const String &p_column, const TarragonTable::Cell &p_cell) override {
		return p_row.id + "|" + p_column;
	}

	bool read(const String &p_source, String &r_error) {
		File file;
		file.path = p_source;
		if (!TarragonIndex::read_text(p_source + ".import", file.text, &file.md5, &file.bom)) {
			r_error = vformat("%s has no import settings.", p_source);
			return false;
		}
		int remap = -1;
		int params = -1;
		const TarragonScan::TextFile scan = _scan(file.text, remap, params);
		file.importer_name = scan.string(remap, "importer");
		file.importer = ResourceFormatImporter::get_singleton()->get_importer_by_name(file.importer_name);
		if (params >= 0) {
			TarragonTable reader;
			const TarragonScan::TextSection &section = scan.sections[params];
			for (int i = section.first_entry; i < section.first_entry + section.entry_count; i++) {
				const TarragonScan::TextEntry &entry = scan.entries[i];
				Variant value;
				String ignored;
				if (reader.parse(nullptr, file.text.substr(entry.value_start, entry.value_end - entry.value_start), value, ignored)) {
					file.values[entry.key] = value;
				}
			}
			if (file.values.has("_subresources")) {
				file.parts_set = file.values["_subresources"];
			}
		}
		files.push_back(file);
		return true;
	}

	void add_row(int p_file, int p_part, const String &p_name, const String &p_type) {
		Row row;
		row.path = files[p_file].path;
		row.id = row.path;
		row.file = p_file;
		row.part = p_part;
		row.name = p_name;
		row.type = p_type;
		if (p_part >= 0) {
			const Part &part = files[p_file].parts[p_part];
			row.id += "::" + part.kind + "/" + part.id;
		}
		rows.push_back(row);
	}

	// The settings file with another importer and that importer's defaults.
	bool change_importer(File &r_file, const String &p_importer, String &r_text, String &r_error) {
		if (_keeps_file(p_importer)) {
			r_file.importer_name = p_importer;
			r_file.importer = Ref<ResourceImporter>();
			r_file.values.clear();
			r_file.parts_set = Dictionary();
			r_text = "[remap]\n\nimporter=\"" + p_importer + "\"\n";
			return true;
		}
		List<Ref<ResourceImporter>> fitting;
		ResourceFormatImporter::get_singleton()->get_importers_for_file(r_file.path, &fitting);
		PackedStringArray known;
		Ref<ResourceImporter> chosen;
		for (const Ref<ResourceImporter> &importer : fitting) {
			known.push_back(importer->get_importer_name());
			if (importer->get_importer_name() == p_importer) {
				chosen = importer;
			}
		}
		if (chosen.is_null()) {
			r_error = vformat("%s cannot be imported as \"%s\". Possible: %s, keep, skip.", r_file.path, p_importer, String(", ").join(known));
			return false;
		}
		int remap = -1;
		int params = -1;
		const TarragonScan::TextFile scan = _scan(r_file.text, remap, params);
		const String uid = scan.string(remap, "uid");
		r_file.importer_name = p_importer;
		r_file.importer = chosen;
		r_file.values.clear();
		r_file.parts_set = Dictionary();
		r_text = "[remap]\n\nimporter=\"" + p_importer + "\"\n" + (uid.is_empty() ? String() : "uid=\"" + uid + "\"\n") + "\n[deps]\n\nsource_file=" + _written(r_file.path) + "\n\n[params]\n\n";
		const Options &defaults = options_of(r_file);
		for (const PropertyInfo &info : defaults.list) {
			r_file.values[info.name] = defaults.defaults[info.name];
			r_text += info.name + "=" + _written(defaults.defaults[info.name]) + "\n";
		}
		return true;
	}

	static void put(String &r_text, const String &p_section, const String &p_key, const String &p_value) {
		int remap = -1;
		int params = -1;
		const TarragonScan::TextFile scan = _scan(r_text, remap, params);
		const int section = p_section == "remap" ? remap : params;
		if (section < 0) {
			r_text = r_text.strip_edges(false, true) + "\n\n[" + p_section + "]\n\n" + p_key + "=" + p_value + "\n";
			return;
		}
		if (const TarragonScan::TextEntry *entry = scan.find(section, p_key)) {
			r_text = r_text.left(entry->value_start) + p_value + r_text.substr(entry->value_end);
			return;
		}
		const TarragonScan::TextSection &found = scan.sections[section];
		const int count = found.entry_count;
		const int at = count > 0 ? scan.entries[found.first_entry + count - 1].value_end : found.header_end;
		r_text = r_text.left(at) + (count > 0 ? "\n" : "\n\n") + p_key + "=" + p_value + r_text.substr(at);
	}
};

/* The parts of a model */

struct PartWalk {
	Array out;
	Node *root = nullptr;
	HashSet<String> seen;
	HashMap<Ref<Material>, String> unnamed;
	HashSet<Ref<ImporterMesh>> meshes;
	int materials = 0;

	void add(const String &p_kind, const String &p_id, const String &p_name, const String &p_type, int p_category) {
		if (seen.has(p_kind + "/" + p_id)) {
			return;
		}
		seen.insert(p_kind + "/" + p_id);
		Dictionary part;
		part["kind"] = p_kind;
		part["id"] = p_id;
		part["name"] = p_name;
		part["type"] = p_type;
		part["category"] = p_category;
		out.push_back(part);
	}

	// The ids are those of the Advanced Import Settings window.
	void walk(Node *p_node) {
		const String id = p_node->has_meta("import_id") ? String(p_node->get_meta("import_id")) : "PATH:" + String(root->get_path_to(p_node));
		ImporterMeshInstance3D *mesh_node = Object::cast_to<ImporterMeshInstance3D>(p_node);
		AnimationPlayer *player = Object::cast_to<AnimationPlayer>(p_node);
		if (p_node != root) {
			ResourceImporterScene::InternalImportCategory category = ResourceImporterScene::INTERNAL_IMPORT_CATEGORY_NODE;
			String type = p_node->get_class();
			if (mesh_node) {
				category = ResourceImporterScene::INTERNAL_IMPORT_CATEGORY_MESH_3D_NODE;
				type = "MeshInstance3D";
			} else if (player) {
				category = ResourceImporterScene::INTERNAL_IMPORT_CATEGORY_ANIMATION_NODE;
			} else if (Object::cast_to<Skeleton3D>(p_node)) {
				category = ResourceImporterScene::INTERNAL_IMPORT_CATEGORY_SKELETON_3D_NODE;
			}
			add("nodes", id, p_node->get_name(), type, category);
		}
		if (player) {
			for (const StringName &name : player->get_sorted_animation_list()) {
				add("animations", name, name, "Animation", ResourceImporterScene::INTERNAL_IMPORT_CATEGORY_ANIMATION);
			}
		}
		for (int i = 0; i < p_node->get_child_count(); i++) {
			walk(p_node->get_child(i));
		}
		const Ref<ImporterMesh> mesh = mesh_node ? mesh_node->get_mesh() : Ref<ImporterMesh>();
		if (mesh.is_null()) {
			return;
		}
		const String mesh_id = mesh->has_meta("import_id") ? String(mesh->get_meta("import_id")) : (mesh->get_name().is_empty() ? "@MESH:" + itos(meshes.size()) : mesh->get_name());
		meshes.insert(mesh);
		add("meshes", mesh_id, mesh->get_name(), "Mesh", ResourceImporterScene::INTERNAL_IMPORT_CATEGORY_MESH);
		for (int i = 0; i < mesh->get_surface_count(); i++) {
			const Ref<Material> material = mesh->get_surface_material(i);
			if (material.is_null()) {
				continue;
			}
			String material_id;
			if (material->has_meta("import_id")) {
				material_id = material->get_meta("import_id");
			} else if (!material->get_name().is_empty()) {
				material_id = material->get_name();
			} else if (unnamed.has(material)) {
				material_id = unnamed[material];
			} else {
				material_id = "@MATERIAL:" + itos(materials);
				unnamed[material] = material_id;
			}
			if (!seen.has("materials/" + material_id)) {
				materials++;
			}
			add("materials", material_id, material->get_name(), material->get_class(), ResourceImporterScene::INTERNAL_IMPORT_CATEGORY_MATERIAL);
		}
	}
};

// Reads a model with its importer. The answer is kept until the model or its
// settings change.
Array TarragonOwner::_parts_of(const String &p_path, const String &p_stamp, const HashMap<StringName, Variant> &p_options) {
	const Dictionary known = import_parts.get(p_path, Dictionary());
	if (String(known.get("stamp", "")) == p_stamp) {
		return known["parts"];
	}
	PartWalk walk;
	Ref<ResourceImporterScene> scene_importer = ResourceFormatImporter::get_singleton()->get_importer_by_name("scene");
	if (scene_importer.is_valid()) {
		walk.root = scene_importer->pre_import(p_path, p_options);
		if (walk.root) {
			walk.walk(walk.root);
			memdelete(walk.root);
		}
	}
	Dictionary kept;
	kept["stamp"] = p_stamp;
	kept["parts"] = walk.out;
	import_parts[p_path] = kept;
	return walk.out;
}

/* Rows */

bool TarragonOwner::_import_rows(const Dictionary &p_params, TarragonRows &r_rows, Dictionary &r_info, String &r_error) {
	TarragonImportRows &rows = static_cast<TarragonImportRows &>(r_rows);
	PackedStringArray within = TarragonRows::strings(p_params.get("paths", Variant()));
	const String importer = p_params.get("importer", "");
	String kind = p_params.get("parts", "");

	// Rows named one by one.
	PackedStringArray ids = TarragonRows::strings(p_params.get("rows", Variant()));
	const Variant edits = p_params.get("edits", Array());
	if (ids.is_empty() && within.is_empty() && edits.is_array()) {
		for (const Variant &edit : Array(edits)) {
			const String id = edit.get_type() == Variant::DICTIONARY ? String(Dictionary(edit).get("row", "")) : String();
			if (!id.is_empty() && !ids.has(id)) {
				ids.push_back(id);
			}
		}
	}
	HashSet<String> kinds;
	HashSet<String> wanted;
	HashSet<String> wanted_files;
	for (const String &id : ids) {
		const int part = id.find("::");
		const String path = _res_path(part >= 0 ? id.left(part) : id);
		wanted.insert(part >= 0 ? path + id.substr(part) : path);
		if (!wanted_files.has(path)) {
			wanted_files.insert(path);
			within.push_back(path);
		}
		if (part >= 0) {
			kinds.insert(id.substr(part + 2).get_slicec('/', 0));
		}
	}
	if (!kind.is_empty()) {
		for (const String &each : kind.split(",", false)) {
			bool known = false;
			for (const char *name : PART_KINDS) {
				known = known || each.strip_edges() == name;
			}
			if (!known) {
				r_error = vformat("\"%s\" is no kind of part. Kinds: nodes, meshes, materials, animations.", each);
				return false;
			}
			kinds.insert(each.strip_edges());
		}
	}

	Vector<String> sources;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		if (E.key.ends_with(".import")) {
			const String source = E.key.trim_suffix(".import");
			if (TarragonRows::within(source, within)) {
				sources.push_back(source);
			}
		}
	}
	sources.sort();
	for (const String &path : wanted_files) {
		if (!sources.has(path)) {
			r_error = vformat("%s is not an imported file.", path);
			return false;
		}
	}
	for (const String &source : sources) {
		String ignored;
		if (rows.read(source, ignored) && !importer.is_empty() && rows.files[rows.files.size() - 1].importer_name != importer) {
			rows.files.resize(rows.files.size() - 1);
		}
	}
	if (rows.files.is_empty()) {
		r_error = importer.is_empty() ? "No imported file is there." : vformat("No file there is imported with \"%s\".", importer);
		return false;
	}

	int unread = 0;
	int models = 0;
	for (int i = 0; i < rows.files.size(); i++) {
		TarragonImportRows::File &file = rows.files.write[i];
		if (ids.is_empty() ? kinds.is_empty() : wanted.has(file.path)) {
			rows.add_row(i, -1, file.path.get_file(), file.importer_name);
		}
		if (kinds.is_empty() || !Object::cast_to<ResourceImporterScene>(file.importer.ptr())) {
			continue;
		}
		if (++models > MODELS_READ_MAX) {
			r_error = vformat("More than %d models are there, and each one has to be read for its parts. Name fewer paths.", MODELS_READ_MAX);
			return false;
		}
		HashMap<StringName, Variant> options(file.values);
		const TarragonImportRows::Options &defaults = rows.options_of(file);
		for (const PropertyInfo &info : defaults.list) {
			if (!options.has(info.name)) {
				options[info.name] = defaults.defaults[info.name];
			}
		}
		const Array parts = _parts_of(file.path, itos(FileAccess::get_modified_time(file.path)) + "|" + file.md5, options);
		if (parts.is_empty()) {
			unread++;
		}
		for (const Variant &entry : parts) {
			const Dictionary part = entry;
			if (!kinds.has(part["kind"])) {
				continue;
			}
			TarragonImportRows::Part made;
			made.kind = part["kind"];
			made.id = part["id"];
			made.category = part["category"];
			if (!ids.is_empty() && !wanted.has(file.path + "::" + made.kind + "/" + made.id)) {
				continue;
			}
			file.parts.push_back(made);
			rows.add_row(i, file.parts.size() - 1, part["name"], part["type"]);
		}
	}
	if (!kinds.is_empty() && models == 0) {
		r_error = "None of these files is a model, and only models have parts.";
		return false;
	}
	if (unread > 0) {
		r_info["unread_models"] = unread;
	}
	for (const String &id : wanted) {
		bool found = false;
		for (const TarragonRows::Row &row : rows.rows) {
			found = found || row.id == id;
		}
		if (!found) {
			r_error = vformat("There is no %s. \"tarragon import <model> --parts nodes\" lists what a model has.", id);
			return false;
		}
	}
	return true;
}

Dictionary TarragonOwner::_op_import(const Dictionary &p_params) {
	const bool overview = TarragonRows::strings(p_params.get("paths", Variant())).is_empty() && TarragonRows::strings(p_params.get("rows", Variant())).is_empty() && String(p_params.get("importer", "")).is_empty();
	TarragonImportRows rows;
	Dictionary info;
	String error;
	if (overview) {
		// What is imported, by importer.
		HashMap<String, int> counts;
		for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
			String text;
			if (E.key.ends_with(".import") && TarragonIndex::read_text(E.key, text)) {
				const int at = text.find("importer=\"");
				const String name = at < 0 ? String("?") : text.substr(at + 10, text.find_char('"', at + 10) - at - 10);
				counts[name] = (counts.has(name) ? counts[name] : 0) + 1;
			}
		}
		Vector<String> names;
		for (const KeyValue<String, int> &E : counts) {
			names.push_back(E.key);
		}
		names.sort();
		Array importers;
		for (const String &name : names) {
			Dictionary item;
			item["importer"] = name;
			item["files"] = counts[name];
			const Ref<ResourceImporter> importer = ResourceFormatImporter::get_singleton()->get_importer_by_name(name);
			if (importer.is_valid() && importer->get_preset_count() > 0) {
				Array presets;
				for (int i = 0; i < importer->get_preset_count(); i++) {
					presets.push_back(importer->get_preset_name(i));
				}
				item["presets"] = presets;
			}
			importers.push_back(item);
		}
		Dictionary result;
		result["ok"] = true;
		result["importers"] = importers;
		return result;
	}
	if (!_import_rows(p_params, rows, info, error)) {
		return _refusal(error);
	}
	Dictionary result = rows.answer(p_params);
	for (const KeyValue<Variant, Variant> &E : info) {
		result[E.key] = E.value;
	}
	return result;
}

/* Edits */

Dictionary TarragonOwner::_op_import_set(const Dictionary &p_params, bool &r_wrote) {
	if (recovery) {
		return _refusal("Nothing is imported while the engine is in recovery mode: importers that plugins and extensions add are missing.");
	}
	if (p_params.has("undo")) {
		return _op_undo(p_params["undo"], r_wrote);
	}
	TarragonImportRows rows;
	Dictionary result;
	String error;
	if (TarragonRows::strings(p_params.get("paths", Variant())).is_empty() && TarragonRows::strings(p_params.get("rows", Variant())).is_empty() && !p_params.has("edits")) {
		return _refusal("Name the files or folders: \"paths\". res:// stands for all.");
	}
	if (!_import_rows(p_params, rows, result, error) || !rows.filter(p_params.get("where", ""), error)) {
		return _refusal(error);
	}

	// Another importer first: the options that follow are options of that one.
	const String as = p_params.get("as", "");
	HashMap<int, String> texts; // By file, once it is changed.
	Array changes;
	if (!as.is_empty()) {
		for (const TarragonRows::Row &row : rows.rows) {
			if (row.part >= 0) {
				return _refusal("A part of a model has no importer of its own.");
			}
			TarragonImportRows::File &file = rows.files.write[row.file];
			if (file.importer_name == as) {
				continue;
			}
			Dictionary item;
			item["row"] = row.id;
			item["column"] = "importer";
			item["from"] = file.importer_name;
			item["to"] = as;
			String text;
			if (!rows.change_importer(file, as, text, error)) {
				return _refusal(error);
			}
			texts[row.file] = text;
			changes.push_back(item);
		}
	}

	Dictionary request = p_params;
	const Variant preset = p_params.get("preset", Variant());
	if (preset.get_type() != Variant::NIL) {
		// A preset is a value for every option. Options given with it come on top.
		Array cells;
		for (const TarragonRows::Row &row : rows.rows) {
			const TarragonImportRows::File &file = rows.files[row.file];
			if (row.part >= 0 || file.importer.is_null()) {
				return _refusal(vformat("%s has no presets.", row.id));
			}
			int chosen = -1;
			PackedStringArray known;
			for (int i = 0; i < file.importer->get_preset_count(); i++) {
				const String name = file.importer->get_preset_name(i);
				known.push_back(name);
				if (name.nocasecmp_to(String(preset)) == 0 || (String(preset).is_valid_int() && String(preset).to_int() == i)) {
					chosen = i;
				}
			}
			if (chosen < 0) {
				return _refusal(vformat("The importer \"%s\" has no preset \"%s\". It has: %s.", file.importer_name, String(preset), known.is_empty() ? String("none") : String(", ").join(known)));
			}
			List<ResourceImporter::ImportOption> list;
			file.importer->get_import_options(file.path, &list, chosen);
			const Dictionary on_top = p_params.get("set", Dictionary());
			const Dictionary formulas = p_params.get("expr", Dictionary());
			for (const ResourceImporter::ImportOption &option : list) {
				if (option.option.name.begins_with("_") || on_top.has(option.option.name) || formulas.has(option.option.name)) {
					continue;
				}
				Dictionary item;
				item["row"] = row.id;
				item["column"] = option.option.name;
				item["value"] = option.default_value;
				cells.push_back(item);
			}
		}
		request = p_params.duplicate();
		request["edits"] = cells;
	}

	Vector<TarragonRows::Edit> edits;
	Array problems;
	rows.gather(request, edits, problems);
	result["ok"] = problems.is_empty();
	result["rows"] = rows.rows.size();
	if (!problems.is_empty()) {
		result["problems"] = problems;
		result["message"] = "Nothing was written. Every cell has to pass before one is changed.";
		return result;
	}
	changes.append_array(rows.describe_edits(edits));

	HashMap<int, Dictionary> parts_set;
	for (const TarragonRows::Edit &edit : edits) {
		const TarragonRows::Row &row = rows.rows[edit.row];
		const TarragonImportRows::File &file = rows.files[row.file];
		if (!texts.has(row.file)) {
			texts[row.file] = file.text;
		}
		if (row.part < 0) {
			TarragonImportRows::put(texts[row.file], "params", edit.column, _written(edit.value));
			if (file.importer.is_valid() && edit.column == file.importer->get_option_group_file()) {
				TarragonImportRows::put(texts[row.file], "remap", "group_file", _written(edit.value));
			}
			continue;
		}
		if (!parts_set.has(row.file)) {
			parts_set[row.file] = file.parts_set.duplicate(true);
		}
		const TarragonImportRows::Part &part = file.parts[row.part];
		Dictionary &all = parts_set[row.file];
		Dictionary of_kind = all.get(part.kind, Dictionary());
		Dictionary own = of_kind.get(part.id, Dictionary());
		if (TarragonTable::same(edit.value, edit.cell.fallback)) {
			own.erase(edit.column);
		} else {
			own[edit.column] = edit.value;
		}
		// The importer writes every option of a part that has any. One with
		// defaults alone is a part without settings.
		const TarragonImportRows::Options &known = rows.options_of_part(file, part.category);
		bool only_defaults = true;
		for (const KeyValue<Variant, Variant> &E : own) {
			const Variant *fallback = known.defaults.getptr(E.key);
			only_defaults = only_defaults && fallback && TarragonTable::same(E.value, *fallback);
		}
		if (only_defaults) {
			of_kind.erase(part.id);
		} else {
			of_kind[part.id] = own;
		}
		if (of_kind.is_empty()) {
			all.erase(part.kind);
		} else {
			all[part.kind] = of_kind;
		}
	}
	for (const KeyValue<int, Dictionary> &E : parts_set) {
		TarragonImportRows::put(texts[E.key], "params", "_subresources", _written(E.value));
	}

	Rewrite rewrite;
	for (const KeyValue<int, String> &E : texts) {
		const TarragonImportRows::File &file = rows.files[E.key];
		if (E.value == file.text) {
			continue;
		}
		TarragonScan::Edit whole;
		whole.start = 0;
		whole.end = file.text.length();
		whole.text = E.value;
		rewrite.edits[file.path + ".import"].push_back(whole);
		rewrite.expect[file.path + ".import"] = file.md5;
	}
	result["changed"] = changes;
	result["cells"] = edits.size();
	_write_edit(rewrite, result, p_params.get("dry_run", false), r_wrote);
	return result;
}
