/**************************************************************************/
/*  tarragon_owner_table.cpp                                              */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 6 of the owner: many resources or scenes as one table, and edits to
// their cells. TarragonTable reads and writes the files, TarragonRows does what every
// table does. Here are the rows, and what makes an edit safe: all files or
// none, and an undo that gives back the same bytes.

#include "tarragon_owner.h"

#include "tarragon_rows.h"

#include "core/io/file_access.h"
#include "core/io/resource.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "editor/file_system/editor_file_system.h"

static const int UNDO_KEPT = 30;

/* Rows of resources and nodes */

class TarragonTableRows : public TarragonRows {
	TarragonTable &table;

public:
	virtual TarragonTable::Cell cell(const Row &p_row, const String &p_column) override {
		return table.cell(p_row.place, p_column);
	}

	virtual void list_columns(const Row &p_row, bool p_all, Vector<PropertyInfo> &r_columns) override {
		const TarragonTable::Class &type = *p_row.place.type;
		const int script = type.rank["script"];
		HashSet<String> listed;
		for (int i = 0; i < type.properties.size(); i++) {
			const PropertyInfo &info = type.properties[i];
			if (info.name == "script" || info.name == "resource_local_to_scene" || info.name.begins_with("metadata/")) {
				continue;
			}
			// What the project's own script declares, or for a class of the engine
			// everything. The rest shows up when a file sets it.
			const bool own = i > script || type.script.is_null();
			if (p_all || own || TarragonTable::entry(*p_row.place.file, p_row.place.section, info.name)) {
				r_columns.push_back(info);
				listed.insert(info.name);
			}
		}
		// Properties that depend on the object, such as shader parameters.
		const TarragonTable::File &file = *p_row.place.file;
		const TarragonScan::TextSection &section = file.scan.sections[p_row.place.section];
		for (int i = section.first_entry; i < section.first_entry + section.entry_count; i++) {
			const String key = file.scan.entries[i].key.trim_prefix("\"").trim_suffix("\"");
			if (!file.scan.entries[i].header && !type.rank.has(key) && !listed.has(key) && !key.begins_with("metadata/_")) {
				r_columns.push_back(table.cell(p_row.place, key).info);
				listed.insert(key);
			}
		}
	}

	virtual String cell_key(const Row &p_row, const String &p_column, const TarragonTable::Cell &p_cell) override {
		return p_cell.place.file->path + "|" + itos(p_cell.place.section) + "|" + p_cell.info.name;
	}

	bool add(const TarragonTable::Place &p_place, const String &p_id, const String &p_name) {
		if (!p_place.is_valid()) {
			return false;
		}
		Row row;
		row.id = p_id;
		row.path = p_id.contains("::") ? p_id.left(p_id.find("::")) : p_id;
		row.name = p_name;
		row.type = p_place.type->name;
		row.place = p_place;
		rows.push_back(row);
		return true;
	}

	TarragonTableRows(TarragonTable &p_table) :
			table(p_table) {}
};

// What the root of a scene is, with the scenes it inherits followed.
TarragonOwner::SceneType TarragonOwner::_scene_type(const String &p_path, int p_depth) {
	const TarragonIndex::File *known = index.get_file(p_path);
	const String md5 = known ? known->md5 : String();
	SceneType *cached = scene_types.getptr(p_path);
	if (!cached || md5.is_empty() || cached->md5 != md5) {
		SceneType made;
		made.md5 = md5;
		TarragonTable reader;
		const TarragonTable::File *file = reader.open(p_path, false);
		if (!file->error.is_empty()) {
			TarragonTable::imported_type(p_path, made.type, made.script);
		} else {
			TarragonTable::node_type(*file, file->main, made.type, made.script, made.base);
		}
		scene_types[p_path] = made;
		cached = scene_types.getptr(p_path);
	}
	SceneType type = *cached;
	if (!type.base.is_empty() && p_depth < 16) {
		const SceneType base = _scene_type(type.base, p_depth + 1);
		type.type = type.type == StringName() ? base.type : type.type;
		type.script = type.script.is_empty() ? base.script : type.script;
	}
	return type;
}

// Whether a script is, or extends, the one that is asked for.
struct ScriptMatch {
	const TarragonTable::Target &target;
	HashMap<String, bool> known;

	bool operator()(const String &p_script) {
		if (p_script.is_empty() || target.script_path.is_empty()) {
			return false;
		}
		if (p_script == target.script_path) {
			return true;
		}
		if (const bool *answer = known.getptr(p_script)) {
			return *answer;
		}
		bool matches = false;
		int at = -1;
		EditorFileSystemDirectory *dir = EditorFileSystem::get_singleton()->find_file(p_script, &at);
		const String name = dir && at >= 0 ? dir->get_file_script_class_name(at) : String();
		if (!name.is_empty() && ScriptServer::is_global_class(target.name)) {
			matches = TarragonTable::name_is_a(name, target.name);
		} else if (ResourceLoader::exists(p_script)) {
			for (Ref<Script> script = ResourceLoader::load(p_script); script.is_valid() && !matches; script = script->get_base_script()) {
				matches = script->get_path() == target.script_path;
			}
		}
		known[p_script] = matches;
		return matches;
	}

	ScriptMatch(const TarragonTable::Target &p_target) :
			target(p_target) {}
};

static void _count(Dictionary &r_skipped, const String &p_what) {
	r_skipped[p_what] = int(r_skipped.get(p_what, 0)) + 1;
}

template <typename F>
static void _each_file(EditorFileSystemDirectory *p_dir, const F &p_visit) {
	if (!p_dir) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		p_visit(p_dir, i);
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_each_file(p_dir->get_subdir(i), p_visit);
	}
}

void TarragonOwner::_table_rows(TarragonTable &r_table, const TarragonTable::Target &p_target, const PackedStringArray &p_within, bool p_inside, TarragonRows &r_rows, Dictionary &r_skipped) {
	TarragonTableRows &rows = static_cast<TarragonTableRows &>(r_rows);
	ScriptMatch script_matches(p_target);
	const bool by_script = !p_target.script_path.is_empty();
	const bool named = ScriptServer::is_global_class(p_target.name);
	EditorFileSystemDirectory *root = EditorFileSystem::get_singleton()->get_filesystem();

	auto scene_matches = [&](const String &p_path) {
		const SceneType type = _scene_type(p_path);
		return by_script ? script_matches(type.script) : (type.type != StringName() && ClassDB::is_parent_class(type.type, p_target.native));
	};

	if (!p_inside) {
		_each_file(root, [&](EditorFileSystemDirectory *p_dir, int p_at) {
			const String path = p_dir->get_file_path(p_at);
			if (!TarragonRows::within(path, p_within)) {
				return;
			}
			const String extension = path.get_extension().to_lower();
			const StringName type = p_dir->get_file_type(p_at);
			if (p_target.is_node) {
				if (extension == "tscn") {
					if (scene_matches(path)) {
						if (!rows.add(r_table.main_place(path), path, path.get_file().get_basename())) {
							_count(r_skipped, "unreadable");
						}
					}
				} else if (type == SNAME("PackedScene") && by_script == false && ClassDB::is_parent_class(SNAME("Node3D"), p_target.native)) {
					_count(r_skipped, "imported_or_binary_scenes");
				}
				return;
			}
			if (type == StringName() || !ClassDB::class_exists(type) || !ClassDB::is_parent_class(type, p_target.native)) {
				return;
			}
			if (type == SNAME("PackedScene") || ClassDB::is_parent_class(type, SNAME("Script"))) {
				return; // Their content is no set of properties.
			}
			const String script_class = p_dir->get_file_resource_script_class(p_at);
			bool matches = !by_script;
			if (by_script && !script_class.is_empty() && named) {
				matches = TarragonTable::name_is_a(script_class, p_target.name);
			} else if (by_script && extension == "tres") {
				const TarragonTable::Place place = r_table.main_place(path);
				matches = place.is_valid() && TarragonTable::is_a(*place.type, p_target);
			}
			if (!matches) {
				return;
			}
			if (extension != "tres") {
				_count(r_skipped, FileAccess::exists(path + ".import") ? "imported" : "binary");
				return;
			}
			if (!rows.add(r_table.main_place(path), path, path.get_file().get_basename())) {
				_count(r_skipped, "unreadable");
			}
		});
		return;
	}

	// Inside other files. Only a file that names the script, or a scene of the
	// class, can hold one.
	Vector<String> files;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		const String extension = E.key.get_extension().to_lower();
		if ((extension != "tscn" && (extension != "tres" || p_target.is_node)) || !TarragonRows::within(E.key, p_within)) {
			continue;
		}
		bool candidate = !by_script;
		for (int i = 0; i < E.value.sites.size() && !candidate; i++) {
			const TarragonIndex::Site &site = E.value.sites[i];
			if (site.role != TarragonIndex::Site::EXT_RESOURCE) {
				continue;
			}
			const String names = TarragonIndex::resolve(site);
			candidate = names.ends_with(".tscn") ? p_target.is_node && scene_matches(names) : script_matches(names);
		}
		if (candidate) {
			files.push_back(E.key);
		}
	}
	files.sort();
	for (const String &path : files) {
		const bool was_open = r_table.has(path);
		TarragonTable::File *file = r_table.open(path);
		bool any = false;
		if (file->error.is_empty()) {
			for (int i = 0; i < file->scan.sections.size(); i++) {
				const String &tag = file->scan.sections[i].tag;
				if (tag != (p_target.is_node ? "node" : "sub_resource") || i == file->main) {
					continue;
				}
				const TarragonTable::Place place = r_table.place_of_section(file, i);
				if (!place.is_valid() || !TarragonTable::is_a(*place.type, p_target)) {
					continue;
				}
				String name;
				if (p_target.is_node) {
					const String parent = TarragonTable::attribute(*file, i, "parent");
					name = TarragonTable::attribute(*file, i, "name");
					name = parent == "." ? name : parent + "/" + name;
				} else {
					name = TarragonTable::attribute(*file, i, "id");
				}
				any = rows.add(place, path + "::" + name, name) || any;
			}
		}
		if (!any && !was_open) {
			r_table.close(path);
		}
	}
}

// The classes that have rows, each with the files of the classes that extend it.
Dictionary TarragonOwner::_table_list(const PackedStringArray &p_within) {
	HashMap<String, int> own;
	HashMap<String, bool> is_scene;
	TarragonTable reader;
	auto name_script = [](const String &p_script) {
		int at = -1;
		EditorFileSystemDirectory *dir = EditorFileSystem::get_singleton()->find_file(p_script, &at);
		const String name = dir && at >= 0 ? dir->get_file_script_class_name(at) : String();
		return name.is_empty() ? p_script : name;
	};
	_each_file(EditorFileSystem::get_singleton()->get_filesystem(), [&](EditorFileSystemDirectory *p_dir, int p_at) {
		const String path = p_dir->get_file_path(p_at);
		const String extension = path.get_extension().to_lower();
		if ((extension != "tres" && extension != "tscn") || !TarragonRows::within(path, p_within)) {
			return;
		}
		String name;
		if (extension == "tscn") {
			const SceneType type = _scene_type(path);
			name = type.script.is_empty() ? String() : name_script(type.script);
		} else {
			name = p_dir->get_file_resource_script_class(p_at);
			if (name.is_empty()) {
				name = p_dir->get_file_type(p_at);
				if (name == "Resource") {
					const TarragonTable::Place place = reader.main_place(path);
					name = place.is_valid() ? place.type->name : name;
				}
			}
		}
		if (!name.is_empty()) {
			own[name] = (own.has(name) ? own[name] : 0) + 1;
			is_scene[name] = extension == "tscn";
		}
	});

	HashMap<String, int> total;
	for (const KeyValue<String, int> &E : own) {
		String name = E.key;
		const bool scene = is_scene[name];
		for (int i = 0; i < 64 && !name.is_empty(); i++) {
			total[name] = (total.has(name) ? total[name] : 0) + E.value;
			is_scene[name] = scene;
			if (ScriptServer::is_global_class(name)) {
				name = ScriptServer::get_global_class_base(name);
			} else if (name.contains("://") && ResourceLoader::exists(name)) {
				// A script without a class_name can extend one that has it.
				const Ref<Script> script = ResourceLoader::load(name);
				const Ref<Script> base = script.is_valid() ? script->get_base_script() : Ref<Script>();
				name = base.is_null() ? String() : (base->get_global_name() == StringName() ? base->get_path() : String(base->get_global_name()));
			} else {
				name = String();
			}
			if (!ScriptServer::is_global_class(name) && !name.contains("://")) {
				break;
			}
		}
	}
	Vector<String> names;
	for (const KeyValue<String, int> &E : total) {
		names.push_back(E.key);
	}
	names.sort();
	Array classes;
	for (const String &name : names) {
		Dictionary item;
		item["class"] = name;
		item["rows"] = total[name];
		const int direct = own.has(name) ? own[name] : 0;
		if (direct != total[name]) {
			item["of_subclasses"] = total[name] - direct;
		}
		item["kind"] = is_scene[name] ? "scene" : "resource";
		if (ScriptServer::is_global_class(name)) {
			const StringName base = ScriptServer::get_global_class_base(name);
			if (ScriptServer::is_global_class(base)) {
				item["extends"] = String(base);
			}
		} else if (!name.contains("://")) {
			item["engine"] = true;
		}
		classes.push_back(item);
	}
	Dictionary result;
	result["ok"] = true;
	result["classes"] = classes;
	result["note"] = "Rows are resource files (.tres) and scenes whose root has the class. \"tarragon table <class> --inline\" shows the ones inside other files.";
	return result;
}

// Finds the rows a request is about: those of a class, or the ones it names.
bool TarragonOwner::_collect_table(TarragonTable &r_table, const Dictionary &p_params, TarragonRows &r_rows, Dictionary &r_info, String &r_error) {
	TarragonTableRows &rows = static_cast<TarragonTableRows &>(r_rows);
	String name = p_params.get("class", "");
	PackedStringArray ids = TarragonRows::strings(p_params.get("rows", Variant()));
	const String extension = name.get_slicec(':', name.begins_with("res:") ? 1 : 0).get_extension().to_lower();
	if (name.contains("::") || extension == "tres" || extension == "tscn") {
		ids.push_back(name);
		name = String();
	}
	if (name.is_empty() && ids.is_empty()) {
		const Variant edits = p_params.get("edits", Array());
		if (edits.is_array()) {
			for (const Variant &edit : Array(edits)) {
				const String id = edit.get_type() == Variant::DICTIONARY ? String(Dictionary(edit).get("row", "")) : String();
				if (!id.is_empty() && !ids.has(id)) {
					ids.push_back(id);
				}
			}
		}
	}

	if (!ids.is_empty()) {
		for (const String &id : ids) {
			const int part = id.find("::");
			const String path = _res_path(part >= 0 ? id.left(part) : id);
			if (!FileAccess::exists(path)) {
				r_error = vformat("%s does not exist.", path);
				return false;
			}
			TarragonTable::File *file = r_table.open(path, part >= 0);
			if (!file->error.is_empty()) {
				r_error = vformat("%s: %s", path, file->error);
				return false;
			}
			TarragonTable::Place place;
			if (part < 0) {
				place = r_table.main_place(path);
			} else {
				const String inside = id.substr(part + 2);
				place = file->parts.has(inside) ? r_table.part_place(file, inside) : (file->nodes.has(inside) ? r_table.node_place(file, inside) : TarragonTable::Place());
			}
			if (!rows.add(place, part < 0 ? path : path + id.substr(part), part < 0 ? path.get_file().get_basename() : id.substr(part + 2))) {
				r_error = vformat("%s holds no \"%s\".", path, part < 0 ? String("properties") : id.substr(part + 2));
				return false;
			}
		}
		return true;
	}

	if (name.is_empty()) {
		r_error = "Name a class, or the rows.";
		return false;
	}
	TarragonTable::Target target;
	if (!TarragonTable::find_target(name, target, r_error)) {
		return false;
	}
	const PackedStringArray within = TarragonRows::strings(p_params.get("in", Variant()));
	const bool inside = p_params.get("inline", false);
	Dictionary skipped;
	_table_rows(r_table, target, within, inside, r_rows, skipped);
	bool are_inside = inside;
	if (rows.rows.is_empty() && !inside) {
		_table_rows(r_table, target, within, true, r_rows, skipped);
		are_inside = !rows.rows.is_empty();
	}
	r_info["class"] = name;
	if (are_inside) {
		r_info["inline"] = true; // The rows are inside other files.
	}
	if (!skipped.is_empty()) {
		r_info["skipped"] = skipped;
		if (skipped.has("imported")) {
			r_info["hint"] = "Imported files have import settings instead of properties: use tarragon import.";
		}
	}
	return true;
}

Dictionary TarragonOwner::_op_table(const Dictionary &p_params) {
	if (String(p_params.get("class", "")).is_empty() && TarragonRows::strings(p_params.get("rows", Variant())).is_empty()) {
		return _table_list(TarragonRows::strings(p_params.get("in", Variant())));
	}
	TarragonTable table;
	TarragonTableRows rows(table);
	Dictionary info;
	String error;
	if (!_collect_table(table, p_params, rows, info, error)) {
		return _refusal(error);
	}
	Dictionary result = rows.answer(p_params);
	for (const KeyValue<Variant, Variant> &E : info) {
		result[E.key] = E.value;
	}
	return result;
}

/* Edits */

Dictionary TarragonOwner::_op_table_set(const Dictionary &p_params, bool &r_wrote) {
	if (recovery) {
		return _refusal("Nothing is written while the engine is in recovery mode: the types that extensions and tool scripts define are missing.");
	}
	if (p_params.has("undo")) {
		return _op_undo(p_params["undo"], r_wrote);
	}
	TarragonTable table;
	TarragonTableRows rows(table);
	Dictionary result;
	String error;
	if (!_collect_table(table, p_params, rows, result, error)) {
		return _refusal(error);
	}
	const Vector<TarragonRows::Row> all = rows.rows;
	if (!rows.filter(p_params.get("where", ""), error)) {
		return _refusal(error);
	}
	Vector<TarragonRows::Edit> edits;
	Array problems;
	rows.gather(p_params, edits, problems);
	result["ok"] = problems.is_empty();
	result["rows"] = rows.rows.size();
	if (!rows.without_column.is_empty()) {
		result["without_column"] = rows.without_column;
	}
	if (!problems.is_empty()) {
		result["problems"] = problems;
		result["message"] = "Nothing was written. Every cell has to pass before one is changed.";
		return result;
	}
	Array changes = rows.describe_edits(edits);

	// A value in a file that several rows refer to changes for all of them.
	for (int i = 0; i < changes.size(); i++) {
		Dictionary item = changes[i];
		if (!item.has("file")) {
			continue;
		}
		const TarragonRows::Edit &edit = edits[i];
		const String key = rows.cell_key(rows.rows[edit.row], edit.column, edit.cell);
		Array also;
		for (const TarragonRows::Row &row : all) {
			if (row.id == rows.rows[edit.row].id) {
				continue;
			}
			const TarragonTable::Cell cell = rows.cell(row, edit.column);
			if (cell.state != TarragonTable::Cell::MISSING && rows.cell_key(row, edit.column, cell) == key) {
				also.push_back(row.id);
			}
		}
		if (!also.is_empty()) {
			item["also"] = also;
		}
	}

	bool plain = true;
	HashMap<String, Vector<TarragonTable::Change>> by_file;
	for (const TarragonRows::Edit &edit : edits) {
		TarragonTable::Change change;
		change.place = edit.cell.place;
		change.info = edit.cell.info;
		change.value = edit.value;
		change.fallback = edit.cell.fallback;
		// Everything else can hold a reference.
		plain = plain && change.info.type != Variant::NIL && change.info.type != Variant::OBJECT && change.info.type != Variant::ARRAY && change.info.type != Variant::DICTIONARY;
		by_file[edit.cell.place.file->path].push_back(change);
	}
	Rewrite rewrite;
	for (KeyValue<String, Vector<TarragonTable::Change>> &E : by_file) {
		TarragonTable::File *file = table.open(E.key); // The whole of it, with the sections as they were numbered.
		if (!file->error.is_empty()) {
			return _refusal(vformat("%s: %s", E.key, file->error));
		}
		String text;
		if (!table.plan(file, E.value, text, error)) {
			return _refusal(vformat("%s: %s Nothing was written.", E.key, error));
		}
		if (text == file->text) {
			continue;
		}
		TarragonScan::Edit whole;
		whole.start = 0;
		whole.end = file->text.length();
		whole.text = text;
		rewrite.edits[E.key].push_back(whole);
		rewrite.expect[E.key] = file->md5;
	}
	result["changed"] = changes;
	result["cells"] = edits.size();
	_write_edit(rewrite, result, p_params.get("dry_run", false), r_wrote, plain);
	return result;
}

// Writes the files of an edit and keeps what they were. Returns false, with the
// reason in the answer, when nothing was written.
bool TarragonOwner::_write_edit(Rewrite &r_rewrite, Dictionary &r_answer, bool p_dry_run, bool &r_wrote, bool p_plain) {
	Array files;
	for (const KeyValue<String, Vector<TarragonScan::Edit>> &E : r_rewrite.edits) {
		files.push_back(E.key);
	}
	files.sort();
	r_answer["files"] = files;
	if (p_dry_run) {
		r_answer["dry_run"] = true;
		return true;
	}
	if (files.is_empty()) {
		return true;
	}
	auto fail = [&r_answer](const String &p_message) {
		r_answer["ok"] = false;
		r_answer["message"] = p_message;
		r_answer.erase("changed");
		r_answer["files"] = Array();
		return false;
	};
	if (role == ROLE_GUI) {
		for (const Variant &path : files) {
			const Ref<Resource> open = ResourceCache::get_ref(path);
			if (open.is_valid() && open->is_edited()) {
				return fail(vformat("%s has unsaved changes in the editor. Nothing was written. Save it there first.", String(path)));
			}
		}
	}
	String error;
	Vector<Written> written;
	if (!_apply_rewrite(r_rewrite, written, error)) {
		_restore(written);
		r_wrote = !written.is_empty();
		return fail(error);
	}
	UndoSet undo;
	undo.id = "u" + itos(next_undo++);
	undo.plain = p_plain;
	for (const Written &each : written) {
		UndoSet::File file;
		file.path = each.path;
		file.before = each.text;
		file.bom = each.bom;
		undo.files.push_back(file);
		if (p_plain) {
			plain_writes[each.path] = FileAccess::get_md5(each.path);
		}
	}
	undo_sets.push_back(undo);
	if (undo_sets.size() > UNDO_KEPT) {
		undo_sets.remove_at(0);
	}
	r_answer["undo"] = undo.id;
	r_wrote = true;
	return true;
}

// Once the engine has taken in what an edit wrote.
void TarragonOwner::_finish_edit(Dictionary &r_answer) {
	UndoSet *undo = nullptr;
	const String id = r_answer.get("undo", "");
	for (UndoSet &each : undo_sets) {
		if (each.id == id) {
			undo = &each;
		}
	}
	if (!undo) {
		return;
	}
	HashSet<String> written;
	Array invalid;
	for (UndoSet::File &file : undo->files) {
		// An importer rewrites the settings file it was given.
		file.after_md5 = FileAccess::get_md5(file.path);
		written.insert(file.path);
		if (file.path.ends_with(".import")) {
			const String source = file.path.get_basename();
			written.insert(source);
			int at = -1;
			EditorFileSystemDirectory *dir = EditorFileSystem::get_singleton()->find_file(source, &at);
			if (dir && at >= 0 && !dir->get_file_import_is_valid(at) && !_is_kept(source)) {
				invalid.push_back(source);
			}
		}
	}
	int broken = 0;
	const Array errors = r_answer.get("errors", Array());
	for (const Variant &error : errors) {
		broken += error.get_type() == Variant::DICTIONARY && written.has(Dictionary(error).get("path", "")) ? 1 : 0;
	}
	if (broken > 0 || !invalid.is_empty()) {
		r_answer["ok"] = false;
		r_answer["message"] = vformat("The files were written and the engine reports a problem with them. See \"errors\". Undo with %s.", id);
		if (!invalid.is_empty()) {
			r_answer["failed_imports"] = invalid;
		}
	}
}

Dictionary TarragonOwner::_op_undo(const String &p_id, bool &r_wrote) {
	int found = -1;
	PackedStringArray known;
	for (int i = 0; i < undo_sets.size(); i++) {
		known.push_back(undo_sets[i].id);
		if (undo_sets[i].id == p_id) {
			found = i;
		}
	}
	if (found < 0) {
		return _refusal(vformat("There is no edit \"%s\" to undo. %s", p_id, known.is_empty() ? String("The engine process keeps them until it ends.") : "Known: " + String(", ").join(known) + "."));
	}
	const UndoSet undo = undo_sets[found];
	Rewrite rewrite;
	Array changed;
	for (const UndoSet::File &file : undo.files) {
		String text;
		String md5;
		if (!TarragonIndex::read_text(file.path, text, &md5)) {
			changed.push_back(file.path);
			continue;
		}
		if (md5 != file.after_md5) {
			changed.push_back(file.path);
			continue;
		}
		TarragonScan::Edit whole;
		whole.start = 0;
		whole.end = text.length();
		whole.text = file.before;
		rewrite.edits[file.path].push_back(whole);
		rewrite.expect[file.path] = md5;
	}
	if (!changed.is_empty()) {
		Dictionary result = _refusal("Some of the files have changed since that edit. Nothing was written.");
		result["changed_since"] = changed;
		return result;
	}
	Dictionary result;
	result["ok"] = true;
	result["undone"] = p_id;
	if (_write_edit(rewrite, result, false, r_wrote, undo.plain)) {
		for (int i = 0; i < undo_sets.size(); i++) {
			if (undo_sets[i].id == p_id) {
				undo_sets.remove_at(i);
				break;
			}
		}
	}
	return result;
}
