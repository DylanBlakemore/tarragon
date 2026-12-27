/**************************************************************************/
/*  tarragon_owner_refactor.cpp                                           */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 3 of the owner: moving, copying and deleting project files with every
// reference to them followed, and noticing a move that was made in a shell.
//
// The editor's own move rewrites [ext_resource] lines and a few project
// settings. It leaves paths in scripts, in string properties, in export
// presets and in plugin and translation lists as they were. Here every
// reference comes from TarragonIndex and is rewritten in the text, so a file
// changes in those places and nowhere else.

#include "tarragon_owner.h"

#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_importer.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_saver.h"
#include "core/os/os.h"
#include "editor/docks/filesystem_dock.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/file_system/editor_file_system.h"
#include "editor/settings/editor_settings.h"
#include "scene/main/node.h"

static const int LISTED_MAX = 400;

/* Helpers */

String TarragonOwner::_res_path(const Variant &p_value) {
	String path = String(p_value).replace("\\", "/").strip_edges();
	if (path.is_empty()) {
		return String();
	}
	if (!path.begins_with("res://")) {
		path = "res://" + path.trim_prefix("./").trim_prefix("/");
	}
	path = path.simplify_path();
	while (path.length() > 6 && path.ends_with("/")) {
		path = path.left(path.length() - 1);
	}
	return path;
}

// Where p_path is after a move: itself when it was moved, the same place
// under the new folder when a folder above it was, or unchanged.
String TarragonOwner::_map_path(const String &p_path, const HashMap<String, String> &p_files, const HashMap<String, String> &p_folders) {
	const String *file = p_files.getptr(p_path);
	if (file) {
		return *file;
	}
	String folder = p_path;
	while (folder.length() > 6) {
		const String *to = p_folders.getptr(folder);
		if (to) {
			return *to + p_path.substr(folder.length());
		}
		const int slash = folder.rfind_char('/');
		if (slash < 6) {
			break;
		}
		folder = folder.left(slash);
	}
	return p_path;
}

Dictionary TarragonOwner::_site_entry(const String &p_holder, const TarragonIndex::Site &p_site) {
	Dictionary item;
	item["path"] = p_holder;
	item["line"] = p_site.line;
	item["kind"] = TarragonIndex::role_name(p_site.role);
	item["text"] = p_site.raw;
	if (!p_site.where.is_empty()) {
		item["where"] = p_site.where;
	}
	if (p_site.dynamic) {
		item["dynamic"] = true;
	}
	return item;
}

Dictionary TarragonOwner::_refusal(const String &p_message) {
	Dictionary result;
	result["ok"] = false;
	result["message"] = p_message;
	return result;
}

// Every file and folder under p_dir as it is on disk. Sidecars are left out:
// they go wherever their file goes.
void TarragonOwner::_list_folder(const String &p_dir, Vector<String> &r_files, Vector<String> &r_folders) const {
	Ref<DirAccess> dir = DirAccess::open(p_dir);
	if (dir.is_null()) {
		return;
	}
	dir->set_include_hidden(true);
	dir->list_dir_begin();
	for (String name = dir->get_next(); !name.is_empty(); name = dir->get_next()) {
		if (name == "." || name == "..") {
			continue;
		}
		const String path = p_dir.path_join(name);
		if (dir->current_is_dir()) {
			r_folders.push_back(path);
			_list_folder(path, r_files, r_folders);
		} else if (!name.ends_with(".import") && !name.ends_with(".uid")) {
			r_files.push_back(path);
		}
	}
	dir->list_dir_end();
}

bool TarragonOwner::_unsaved_in_editor(const String &p_path) const {
	if (role != ROLE_GUI) {
		return false;
	}
	const int index_in_editor = EditorNode::get_editor_data().get_edited_scene_from_path(p_path);
	return index_in_editor >= 0 && EditorNode::get_singleton()->is_scene_unsaved(index_in_editor);
}

void TarragonOwner::_add_edit(Rewrite &r_rewrite, const String &p_file, int p_start, int p_end, const String &p_text, int p_line, const String &p_kind, const String &p_from) {
	TarragonScan::Edit edit;
	edit.start = p_start;
	edit.end = p_end;
	edit.text = p_text;
	r_rewrite.edits[p_file].push_back(edit);

	Dictionary item;
	item["path"] = p_file;
	item["line"] = p_line;
	item["kind"] = p_kind;
	item["from"] = p_from;
	item["to"] = p_text;
	r_rewrite.listed.push_back(item);
}

// The edits of a command, grouped by file for the answer.
Array TarragonOwner::_rewrite_summary(const Rewrite &p_rewrite, int &r_count) const {
	Vector<String> order;
	HashMap<String, Array> by_file;
	r_count = p_rewrite.listed.size();
	for (int i = 0; i < p_rewrite.listed.size(); i++) {
		Dictionary item = Dictionary(p_rewrite.listed[i]).duplicate();
		const String path = item["path"];
		item.erase("path");
		if (!by_file.has(path)) {
			order.push_back(path);
		}
		if (i < LISTED_MAX) {
			by_file[path].push_back(item);
		} else if (!by_file.has(path)) {
			by_file[path] = Array();
		}
	}
	order.sort();
	Array out;
	for (const String &path : order) {
		Dictionary file;
		file["path"] = path;
		file["edits"] = by_file[path];
		out.push_back(file);
	}
	return out;
}

// Writes the edits. Every file is read and checked first, so that either the
// whole set is known to apply or nothing is written.
bool TarragonOwner::_apply_rewrite(const Rewrite &p_rewrite, Vector<Written> &r_written, String &r_error) {
	struct Ready {
		String path;
		String before;
		String after;
		bool bom = false;
	};
	Vector<Ready> ready;

	for (const KeyValue<String, Vector<TarragonScan::Edit>> &E : p_rewrite.edits) {
		Ready item;
		item.path = E.key;
		String md5;
		if (!TarragonIndex::read_text(E.key, item.before, &md5, &item.bom)) {
			r_error = vformat("%s could not be read as text.", E.key);
			return false;
		}
		const String *expected = p_rewrite.expect.getptr(E.key);
		if (!expected) {
			const TarragonIndex::File *known = index.get_file(E.key);
			expected = known ? &known->md5 : nullptr;
		}
		if (!expected || *expected != md5) {
			r_error = vformat("%s changed on disk while the command was being prepared. Nothing was written. Run the command again.", E.key);
			return false;
		}
		if (_unsaved_in_editor(E.key)) {
			r_error = vformat("%s is open in the editor with unsaved changes and the command has to rewrite it. Nothing was written. Save or reload the scene first.", E.key);
			return false;
		}
		if (!TarragonScan::apply(item.before, E.value, item.after)) {
			r_error = vformat("Two edits to %s overlap. Nothing was written.", E.key);
			return false;
		}
		ready.push_back(item);
	}

	for (const Ready &item : ready) {
		if (item.after == item.before) {
			continue;
		}
		// Listed first: a write that fails may have emptied the file.
		Written written;
		written.path = item.path;
		written.text = item.before;
		written.bom = item.bom;
		r_written.push_back(written);
		const Error err = TarragonIndex::write_text(item.path, item.after, item.bom);
		if (err != OK) {
			r_error = vformat("%s could not be written (error %d).", item.path, int(err));
			return false;
		}
		index.invalidate(item.path);
		_mark_dirty(item.path);
		if (item.path == TarragonGuard::config_path(TarragonGuard::CONFIG_PROJECT)) {
			config_dirty[TarragonGuard::CONFIG_PROJECT] = true;
		} else if (item.path == TarragonGuard::config_path(TarragonGuard::CONFIG_EXPORT_PRESETS)) {
			config_dirty[TarragonGuard::CONFIG_EXPORT_PRESETS] = true;
		}
	}
	follow_disk_requested = true;

	for (const KeyValue<String, HashMap<String, String>> &E : p_rewrite.binary) {
		const Error err = ResourceLoader::rename_dependencies(E.key, E.value);
		if (err != OK) {
			r_error = vformat("The engine could not rewrite the dependencies of %s (error %d).", E.key, int(err));
			return false;
		}
		index.invalidate(E.key);
		_mark_dirty(E.key);
	}
	return true;
}

void TarragonOwner::_restore(const Vector<Written> &p_written) {
	for (const Written &written : p_written) {
		TarragonIndex::write_text(written.path, written.text, written.bom);
		index.invalidate(written.path);
		_mark_dirty(written.path);
	}
}

void TarragonOwner::_forget_paths(const Vector<String> &p_paths) {
	for (const String &path : p_paths) {
		script_errors.erase(path);
		script_warnings.erase(path);
		lost_paths.insert(path); // The next scan checks the scripts that used it.
		resource_states.erase(path);
		conflicts.erase(path);
		import_md5.erase(path);
		own_writes.erase(path);
	}
}

// What the engine holds in memory follows the files to their new paths. This is
// the part of the FileSystem dock's move that concerns memory and the window.
void TarragonOwner::_files_moved(const HashMap<String, String> &p_files, const HashMap<String, String> &p_folders) {
	List<Ref<Resource>> cached;
	ResourceCache::get_cached_resources(&cached);
	for (Ref<Resource> &resource : cached) {
		String base = resource->get_path();
		String extra;
		const int separator = base.find("::");
		if (separator >= 0) {
			extra = base.substr(separator);
			base = base.left(separator);
		}
		const String *to = p_files.getptr(base);
		if (to) {
			resource->set_path(*to + extra);
		}
	}

	Vector<String> old_paths;
	for (const KeyValue<String, String> &E : p_files) {
		TarragonGuard::moved(E.key, E.value);
		old_paths.push_back(E.key);
	}
	_forget_paths(old_paths);

	EditorData &editor_data = EditorNode::get_editor_data();
	for (int i = 0; i < editor_data.get_edited_scene_count(); i++) {
		const String *to = p_files.getptr(editor_data.get_scene_path(i));
		if (to && editor_data.get_edited_scene_root(i)) {
			// Both the root's path and the editor's own record of the tab.
			editor_data.set_scene_path(i, *to);
			EditorNode::get_singleton()->save_editor_layout_delayed();
		}
	}

	// Script tabs, the inspector, audio bus layouts and translation lists listen to these.
	FileSystemDock *dock = FileSystemDock::get_singleton();
	if (dock) {
		for (const KeyValue<String, String> &E : p_files) {
			dock->emit_signal(SNAME("files_moved"), E.key, E.value);
		}
		for (const KeyValue<String, String> &E : p_folders) {
			dock->emit_signal(SNAME("folder_moved"), E.key + "/", E.value);
		}
	}

	if (EditorSettings::get_singleton()) {
		const Vector<String> favorites = EditorSettings::get_singleton()->get_favorites();
		Vector<String> updated;
		bool changed = false;
		for (const String &favorite : favorites) {
			const String plain = favorite.ends_with("/") && favorite.length() > 6 ? favorite.left(favorite.length() - 1) : favorite;
			String to = _map_path(plain, p_files, p_folders);
			if (to != plain) {
				changed = true;
				updated.push_back(favorite.ends_with("/") ? to + "/" : to);
			} else {
				updated.push_back(favorite);
			}
		}
		if (changed) {
			EditorSettings::get_singleton()->set_favorites(updated);
		}
	}
}

/* Noticing what changed outside */

// A file renamed in a shell leaves its .uid or .import behind. The scan would
// then give the file a new identity and delete the old one, which breaks every
// uid:// reference to it. When exactly one new file has the content of a file
// that is gone, the sidecars are moved to it before the scan runs.
void TarragonOwner::_adopt_sidecars() {
	if (!index.is_built() || dirty_paths.is_empty()) {
		return;
	}
	Vector<String> gone;
	Vector<String> fresh;
	for (const String &path : dirty_paths) {
		if (path.ends_with(".import") || path.ends_with(".uid")) {
			continue;
		}
		const bool known = index.get_file(path) != nullptr;
		if (FileAccess::exists(path)) {
			if (!known) {
				fresh.push_back(path);
			}
		} else if (known && (FileAccess::exists(path + ".uid") || FileAccess::exists(path + ".import"))) {
			gone.push_back(path);
		}
	}
	if (gone.is_empty() || fresh.is_empty()) {
		return;
	}

	for (const String &old_path : gone) {
		const String old_md5 = _md5_when_known(old_path);
		if (old_md5.is_empty()) {
			continue;
		}
		String match;
		int matches = 0;
		for (const String &candidate : fresh) {
			if (candidate.get_extension() != old_path.get_extension() || FileAccess::exists(candidate + ".uid") || FileAccess::exists(candidate + ".import")) {
				continue;
			}
			if (FileAccess::get_md5(candidate) == old_md5) {
				match = candidate;
				matches++;
			}
		}
		if (matches != 1) {
			continue;
		}
		_move_sidecars(old_path, match);
		fresh.erase(match);
	}
}

// The MD5 of a file as it was when the index or the importer last read it.
String TarragonOwner::_md5_when_known(const String &p_path) const {
	const TarragonIndex::File *file = index.get_file(p_path);
	if (!file) {
		return String();
	}
	if (!file->md5.is_empty()) {
		return file->md5;
	}
	// An imported asset. The importer wrote down the hash of what it imported.
	const String record = ResourceFormatImporter::get_singleton()->get_import_base_path(p_path) + ".md5";
	if (FileAccess::exists(record)) {
		const String text = FileAccess::get_file_as_string(record);
		const int at = text.find("source_md5=\"");
		if (at >= 0) {
			return text.substr(at + 12, 32);
		}
	}
	return String();
}

bool TarragonOwner::_has_sidecar(const String &p_path) {
	return FileAccess::exists(p_path + ".uid") || FileAccess::exists(p_path + ".import");
}

void TarragonOwner::_move_sidecars(const String &p_from, const String &p_to) {
	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	for (const String &suffix : { String(".uid"), String(".import") }) {
		if (FileAccess::exists(p_from + suffix)) {
			access->rename(p_from + suffix, p_to + suffix);
		}
	}
}

void TarragonOwner::_hook_scan_identity(const String &p_path, bool p_removed) {
	TarragonOwner *owner = serving_owner;
	if (owner && !p_removed) {
		MutexLock lock(owner->ignored_mutex);
		owner->new_files.insert(p_path);
	}
	if (owner && owner->serving && owner->scan_in_flight && owner->index.is_built() && owner->watcher.is_running()) {
		owner->_adopt_during_scan(p_path, p_removed);
	}
}

// _adopt_sidecars() sees what had moved when the scan started. A file that moves
// while the scan walks the folders is met here. The main thread changes neither
// the index nor inflight_paths while a scan is under way.
//
// A move between folders is two events, first "removed" and then "added", and
// both can arrive after the change is visible on disk. A new file therefore waits
// for its own event, by which time the other one is in. A file that is gone waits
// until its new place is found. All waits of one scan share one allowance, which
// a file that was simply deleted during the scan uses up.
void TarragonOwner::_adopt_during_scan(const String &p_path, bool p_removed) {
	if (FileAccess::exists(p_path) == p_removed || _has_sidecar(p_path) != p_removed) {
		return;
	}
	if (!p_removed && inflight_paths.has(p_path)) {
		return; // Looked at before the scan started.
	}
	const String plain = p_path.trim_prefix("res://");
	const bool may_wait = !p_removed || !scan_missing.has(p_path);
	while (true) {
		const bool complete = !p_removed && watcher.has_recorded(plain);
		if (_match_during_scan(p_path, p_removed) || complete || !may_wait || scan_wait_left <= 0) {
			return;
		}
		OS::get_singleton()->delay_usec(5000);
		scan_wait_left -= 5;
	}
}

bool TarragonOwner::_match_during_scan(const String &p_path, bool p_removed) {
	HashSet<String> moved;
	for (const String &path : watcher.get_recorded()) {
		moved.insert("res://" + path);
	}
	for (const String &path : inflight_paths) {
		moved.insert(path);
	}

	const String extension = p_path.get_extension();
	HashMap<String, String> &known = p_removed ? scan_fresh : scan_gone;
	for (const String &path : moved) {
		if (path.get_extension() != extension || known.has(path)) {
			continue;
		}
		if (p_removed) {
			if (!index.get_file(path) && FileAccess::exists(path) && !_has_sidecar(path)) {
				known[path] = FileAccess::get_md5(path);
			}
		} else if (index.get_file(path) && !FileAccess::exists(path) && _has_sidecar(path)) {
			known[path] = _md5_when_known(path);
		}
	}
	if (known.is_empty()) {
		return false;
	}

	const String md5 = p_removed ? _md5_when_known(p_path) : FileAccess::get_md5(p_path);
	String match;
	int matches = 0;
	for (const KeyValue<String, String> &E : known) {
		if (!md5.is_empty() && E.value == md5 && E.key.get_extension() == extension && _has_sidecar(E.key) != p_removed) {
			match = E.key;
			matches++;
		}
	}
	if (matches != 1) {
		return false;
	}
	const String from = p_removed ? p_path : match;
	const String to = p_removed ? match : p_path;
	_move_sidecars(from, to);
	// The scan may meet only one of the two places. The report needs both.
	scan_moves[from] = to;
	return true;
}

// Runs at the end of a scan, after the stage 2 work.
void TarragonOwner::_after_scan_stage3() {
	for (const String &path : inflight_paths) {
		index.invalidate(path);
	}
	const bool was_built = index.is_built();
	Vector<TarragonIndex::Gone> gone;
	Vector<String> added;
	index.refresh(&gone, &added);
	if (!was_built) {
		return;
	}

	if (!gone.is_empty()) {
		HashMap<String, Vector<String>> added_by_content;
		for (const String &path : added) {
			const TarragonIndex::File *file = index.get_file(path);
			if (file && !file->md5.is_empty()) {
				added_by_content[file->md5 + "." + path.get_extension()].push_back(path);
			}
		}

		HashSet<String> gone_paths;
		for (const TarragonIndex::Gone &item : gone) {
			if (FileAccess::exists(item.path)) {
				continue; // Still on disk. It only left the scanner's list.
			}
			gone_paths.insert(item.path);

			// The same file under another name: the engine has its uid at a new
			// path, or one new file has its exact content.
			String to;
			if (item.uid != ResourceUID::INVALID_ID && ResourceUID::get_singleton()->has_id(item.uid)) {
				const String now = ResourceUID::get_singleton()->get_id_path(item.uid);
				if (now != item.path && FileAccess::exists(now)) {
					to = now;
				}
			}
			if (to.is_empty() && !item.md5.is_empty()) {
				const Vector<String> *same = added_by_content.getptr(item.md5 + "." + item.path.get_extension());
				if (same && same->size() == 1) {
					to = (*same)[0];
				}
			}
			const String *seen = scan_moves.getptr(item.path);
			if (to.is_empty() && seen && FileAccess::exists(*seen)) {
				to = *seen;
			}
			scan_moves.erase(item.path);
			if (!to.is_empty()) {
				for (KeyValue<String, String> &E : observed_moves) {
					if (E.value == item.path) {
						E.value = to;
					}
				}
				observed_moves[item.path] = to;
				_journal("moved", item.path, to);
			}
		}

		// Whatever names a file that is gone is checked again, so that the engine
		// says what broke.
		for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
			for (const TarragonIndex::Site &site : E.value.sites) {
				if (site.kind == TarragonIndex::Site::PATH && gone_paths.has(site.target)) {
					if (_language_for(E.key)) {
						_queue_validation(E.key);
					} else if (_is_text_resource(E.key)) {
						_queue_resource(E.key);
					}
					break;
				}
			}
		}
		Vector<String> forgotten;
		for (const String &path : gone_paths) {
			forgotten.push_back(path);
		}
		_forget_paths(forgotten);
	}

	Vector<String> settled;
	for (const KeyValue<String, String> &E : observed_moves) {
		if (FileAccess::exists(E.key) || !FileAccess::exists(E.value)) {
			settled.push_back(E.key);
		}
	}
	for (const String &path : settled) {
		observed_moves.erase(path);
	}
}

// A reference that still names the old path of a file that was moved outside
// tarragon. Nothing is rewritten by a sync; "doctor" with "fix" does that.
void TarragonOwner::_append_reference_errors(Array &r_errors) {
	if (observed_moves.is_empty()) {
		return;
	}
	Vector<String> holders;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		holders.push_back(E.key);
	}
	holders.sort();

	HashSet<String> still_named;
	for (const String &holder : holders) {
		for (const TarragonIndex::Site &site : index.get_file(holder)->sites) {
			if (site.kind != TarragonIndex::Site::PATH) {
				continue;
			}
			const String *to = observed_moves.getptr(site.target);
			if (!to) {
				continue;
			}
			still_named.insert(site.target);
			if (site.role == TarragonIndex::Site::MENTION && !index.get_file(holder)->rewrite_mentions) {
				continue;
			}
			if (FileAccess::exists(TarragonIndex::resolve(site))) {
				continue; // An ext_resource whose uid still finds the file.
			}
			Dictionary item;
			item["kind"] = "reference";
			item["path"] = holder;
			item["line"] = site.line;
			item["column"] = -1;
			item["message"] = vformat("\"%s\" was moved to \"%s\" and this %s still names the old path. \"tarragon doctor --fix\" rewrites it.", site.target, *to, TarragonIndex::role_name(site.role));
			r_errors.push_back(item);
		}
	}
	Vector<String> done;
	for (const KeyValue<String, String> &E : observed_moves) {
		if (!still_named.has(E.key)) {
			done.push_back(E.key);
		}
	}
	for (const String &path : done) {
		observed_moves.erase(path);
	}
}

/* Commands */

Dictionary TarragonOwner::_run_operation(PendingSync &r_sync) {
	index.refresh();
	bool wrote = false;
	Dictionary result;
	if (r_sync.op == "refs") {
		result = _op_refs(r_sync.op_params);
	} else if (r_sync.op == "mv") {
		result = _op_move(r_sync.op_params, wrote);
	} else if (r_sync.op == "cp") {
		result = _op_copy(r_sync.op_params, wrote);
	} else if (r_sync.op == "rm") {
		result = _op_remove(r_sync.op_params, wrote);
	} else if (r_sync.op == "doctor") {
		result = _op_doctor(r_sync.op_params, wrote);
	} else if (r_sync.op == "rename") {
		result = _op_rename(r_sync.op_params, wrote);
	} else if (r_sync.op == "check") {
		result = _op_check_tree(r_sync);
	} else if (r_sync.op == "run") {
		result = _op_run(r_sync);
	} else if (r_sync.op == "test") {
		result = _op_test(r_sync);
	} else if (r_sync.op == "render.anim" || r_sync.op == "render.scene") {
		result = _op_render(r_sync, r_sync.op == "render.anim");
	} else if (r_sync.op == "table") {
		result = _op_table(r_sync.op_params);
	} else if (r_sync.op == "table.set") {
		result = _op_table_set(r_sync.op_params, wrote);
	} else if (r_sync.op == "import") {
		result = _op_import(r_sync.op_params);
	} else if (r_sync.op == "import.set") {
		result = _op_import_set(r_sync.op_params, wrote);
	} else if (r_sync.op == "bake") {
		result = _op_bake(r_sync);
	} else if (r_sync.op == "export") {
		result = _op_export(r_sync);
	} else if (r_sync.op == "gym.list") {
		result = _op_gym_list();
	} else if (r_sync.op == "play.verbs") {
		result = _op_play_verbs();
	} else {
		result = _refusal(vformat("Unknown command \"%s\".", r_sync.op));
	}
	r_sync.op_wrote = wrote;
	return result;
}

// Who names a file or anything under a folder, and what a file names.
Dictionary TarragonOwner::_op_refs(const Dictionary &p_params) {
	const String path = _res_path(p_params.get("path", ""));
	if (path.is_empty()) {
		return _refusal("\"path\" is required: the res:// path of a file or folder.");
	}
	const bool is_folder = DirAccess::exists(path);
	const String under = path + "/";

	Array references;
	HashSet<String> holders;
	Vector<String> order;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		order.push_back(E.key);
	}
	order.sort();

	for (const String &holder : order) {
		if (holder == path || holder == path + ".import" || (is_folder && holder.begins_with(under))) {
			continue; // What a file says about itself is no reference to it.
		}
		for (const TarragonIndex::Site &site : index.get_file(holder)->sites) {
			const String target = TarragonIndex::resolve(site);
			const bool by_path = site.kind == TarragonIndex::Site::PATH && (site.target == path || site.target.begins_with(under));
			const bool by_uid = !target.is_empty() && (target == path || (is_folder && target.begins_with(under)));
			if (!by_path && !by_uid) {
				continue;
			}
			Dictionary item = _site_entry(holder, site);
			item["target"] = by_uid ? target : site.target;
			if (site.kind == TarragonIndex::Site::UID || (by_uid && !by_path)) {
				item["via"] = "uid";
			}
			references.push_back(item);
			holders.insert(holder);
		}
	}

	Dictionary result;
	result["ok"] = true;
	result["path"] = path;
	result["exists"] = is_folder || FileAccess::exists(path);
	result["references"] = references;
	result["count"] = references.size();
	result["files"] = holders.size();

	if (!is_folder) {
		const TarragonIndex::File *file = index.get_file(path);
		if (file && file->uid != ResourceUID::INVALID_ID) {
			result["uid"] = ResourceUID::get_singleton()->id_to_text(file->uid);
		}
		Array uses;
		if (file) {
			for (const TarragonIndex::Site &site : file->sites) {
				Dictionary item = _site_entry(path, site);
				item.erase("path");
				const String target = TarragonIndex::resolve(site);
				item["target"] = target.is_empty() ? site.target : target;
				item["exists"] = !target.is_empty() && (FileAccess::exists(target) || DirAccess::exists(target));
				uses.push_back(item);
			}
		}
		result["uses"] = uses;
	}
	return result;
}

// Works out every text edit that keeps references pointing at the same files
// once the files in p_files and the folders in p_folders are at their new paths.
void TarragonOwner::_plan_paths(const HashMap<String, String> &p_files, const HashMap<String, String> &p_folders, Rewrite &r_rewrite, Array &r_mentions, Array &r_unverified) {
	Vector<String> holders;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		holders.push_back(E.key);
	}
	holders.sort();

	for (const String &holder : holders) {
		const TarragonIndex::File &file = *index.get_file(holder);
		// A .import file goes where its asset goes.
		const String holder_after = holder.ends_with(".import") ? _map_path(holder.trim_suffix(".import"), p_files, p_folders) + ".import" : _map_path(holder, p_files, p_folders);

		for (const TarragonIndex::Site &site : file.sites) {
			if (site.kind != TarragonIndex::Site::PATH) {
				continue; // A uid follows the file by itself.
			}
			const String target_after = _map_path(site.target, p_files, p_folders);
			const String spelled = TarragonIndex::spell(site, holder_after, target_after);
			const bool changes = site.relative ? spelled != site.raw : target_after != site.target;

			if (!changes) {
				// A piece of a path that is put together at run time, such as
				// "res://levels/level_", cannot be followed. Say where it is.
				if (site.dynamic && !FileAccess::exists(site.target) && !DirAccess::exists(site.target)) {
					for (const KeyValue<String, String> &E : p_files) {
						if (E.key.begins_with(site.target)) {
							Dictionary item = _site_entry(holder, site);
							item["reason"] = vformat("This text is the start of the path of \"%s\", which is moving. The path is put together at run time, so it was left as it is.", E.key);
							r_unverified.push_back(item);
							break;
						}
					}
				}
				continue;
			}

			if (site.role == TarragonIndex::Site::MENTION && !file.rewrite_mentions) {
				r_mentions.push_back(_site_entry(holder, site));
				continue;
			}
			if (site.start < 0) {
				if (site.role == TarragonIndex::Site::BINARY) {
					r_rewrite.binary[holder][site.target] = target_after;
					Dictionary item;
					item["path"] = holder;
					item["line"] = 0;
					item["kind"] = "binary";
					item["from"] = site.target;
					item["to"] = target_after;
					r_rewrite.listed.push_back(item);
				} else {
					Dictionary item = _site_entry(holder, site);
					item["reason"] = "The path is written with escape sequences, so it was left as it is.";
					r_unverified.push_back(item);
				}
				continue;
			}
			_add_edit(r_rewrite, holder, site.start, site.end, spelled, site.line, TarragonIndex::role_name(site.role), site.raw);
		}
	}
}

Dictionary TarragonOwner::_op_move(const Dictionary &p_params, bool &r_wrote) {
	Vector<String> sources;
	const Variant from = p_params.get("from", Variant());
	if (from.get_type() == Variant::ARRAY) {
		for (const Variant &item : Array(from)) {
			sources.push_back(_res_path(item));
		}
	} else {
		sources.push_back(_res_path(from));
	}
	const String to = _res_path(p_params.get("to", ""));
	const bool dry_run = p_params.get("dry_run", false);
	if (sources.is_empty() || sources[0].is_empty() || to.is_empty()) {
		return _refusal("\"from\" and \"to\" are required: res:// paths of a file or folder and of where it goes.");
	}

	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	const bool into = sources.size() > 1 || access->dir_exists(to);

	struct Item {
		String from;
		String to;
		bool folder = false;
	};
	Vector<Item> items;
	HashMap<String, String> files;
	HashMap<String, String> folders;

	for (const String &source : sources) {
		Item item;
		item.from = source;
		item.folder = access->dir_exists(source);
		item.to = into ? to.path_join(source.get_file()) : to;

		if (source == "res://" || source == "res:/" || source == "res://project.godot") {
			return _refusal(vformat("%s cannot be moved.", source));
		}
		if (source.ends_with(".import") || source.ends_with(".uid")) {
			return _refusal(vformat("%s is a sidecar. Move the file it belongs to and it follows.", source));
		}
		if (!item.folder && !access->file_exists(source)) {
			return _refusal(vformat("%s does not exist.", source));
		}
		if (item.to == source) {
			return _refusal(vformat("%s is already there.", source));
		}
		if (item.folder && (item.to + "/").begins_with(source + "/")) {
			return _refusal(vformat("%s cannot be moved into itself.", source));
		}
		const bool case_only = item.to.to_lower() == source.to_lower();
		if (!case_only && (access->file_exists(item.to) || access->dir_exists(item.to))) {
			return _refusal(vformat("%s already exists. Nothing was moved.", item.to));
		}
		for (const Item &other : items) {
			if (other.to == item.to) {
				return _refusal(vformat("Two sources would both become %s.", item.to));
			}
		}
		items.push_back(item);

		if (item.folder) {
			Vector<String> inside_files;
			Vector<String> inside_folders;
			_list_folder(source, inside_files, inside_folders);
			folders[source] = item.to;
			for (const String &folder : inside_folders) {
				folders[folder] = item.to + folder.substr(source.length());
			}
			for (const String &file : inside_files) {
				files[file] = item.to + file.substr(source.length());
			}
		} else {
			files[source] = item.to;
		}
	}

	for (const KeyValue<String, String> &E : files) {
		if (_unsaved_in_editor(E.key)) {
			return _refusal(vformat("%s is open in the editor with unsaved changes. Save or reload it first. Nothing was moved.", E.key));
		}
	}

	Rewrite rewrite;
	Array mentions;
	Array unverified;
	_plan_paths(files, folders, rewrite, mentions, unverified);

	Array moved;
	for (const Item &item : items) {
		Dictionary entry;
		entry["from"] = item.from;
		entry["to"] = item.to;
		moved.push_back(entry);
	}
	int reference_count = 0;
	Dictionary result;
	result["ok"] = true;
	result["dry_run"] = dry_run;
	result["moved"] = moved;
	result["files"] = files.size();
	result["rewritten"] = _rewrite_summary(rewrite, reference_count);
	result["references"] = reference_count;
	result["mentions"] = mentions;
	result["unverified"] = unverified;
	if (dry_run) {
		return result;
	}

	Vector<Written> written;
	String error;
	if (!_apply_rewrite(rewrite, written, error)) {
		_restore(written);
		return _refusal(error);
	}

	Vector<Item> done;
	for (const Item &item : items) {
		Error err = access->make_dir_recursive(item.to.get_base_dir());
		if (err == OK) {
			TarragonCrash::wrote(vformat("moved %s to %s", item.from, item.to));
			err = access->rename(item.from, item.to);
		}
		if (err == OK && !item.folder) {
			for (const String &suffix : { String(".import"), String(".uid") }) {
				if (FileAccess::exists(item.from + suffix)) {
					access->rename(item.from + suffix, item.to + suffix);
				}
			}
		}
		if (err != OK) {
			// Put back what was done, so that the project is as it was.
			for (int i = done.size() - 1; i >= 0; i--) {
				access->rename(done[i].to, done[i].from);
				if (!done[i].folder) {
					for (const String &suffix : { String(".import"), String(".uid") }) {
						if (FileAccess::exists(done[i].to + suffix)) {
							access->rename(done[i].to + suffix, done[i].from + suffix);
						}
					}
				}
			}
			_restore(written);
			TarragonCrash::wrote("put everything back");
			return _refusal(vformat("%s could not be moved to %s (error %d). Nothing was changed.", item.from, item.to, int(err)));
		}
		done.push_back(item);
	}

	_files_moved(files, folders);
	for (const KeyValue<String, String> &E : files) {
		index.invalidate(E.key);
		index.invalidate(E.value);
		_mark_dirty(E.key);
		_mark_dirty(E.value);
	}
	for (const Item &item : items) {
		_mark_dirty(item.from);
		_mark_dirty(item.to);
	}
	r_wrote = true;
	return result;
}

Dictionary TarragonOwner::_op_copy(const Dictionary &p_params, bool &r_wrote) {
	const String from = _res_path(p_params.get("from", ""));
	String to = _res_path(p_params.get("to", ""));
	const bool dry_run = p_params.get("dry_run", false);
	if (from.is_empty() || to.is_empty()) {
		return _refusal("\"from\" and \"to\" are required: res:// paths of a file or folder and of the copy.");
	}

	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	const bool folder = access->dir_exists(from);
	if (!folder && !access->file_exists(from)) {
		return _refusal(vformat("%s does not exist.", from));
	}
	if (from.ends_with(".import") || from.ends_with(".uid")) {
		return _refusal(vformat("%s is a sidecar. Copy the file it belongs to.", from));
	}
	if (access->dir_exists(to)) {
		to = to.path_join(from.get_file());
	}
	if (access->file_exists(to) || access->dir_exists(to)) {
		return _refusal(vformat("%s already exists. Nothing was copied.", to));
	}
	if (folder && (to + "/").begins_with(from + "/")) {
		return _refusal(vformat("%s cannot be copied into itself.", from));
	}

	HashMap<String, String> files;
	HashMap<String, String> folders;
	Vector<String> order;
	if (folder) {
		Vector<String> inside_files;
		Vector<String> inside_folders;
		_list_folder(from, inside_files, inside_folders);
		folders[from] = to;
		for (const String &path : inside_folders) {
			folders[path] = to + path.substr(from.length());
		}
		for (const String &path : inside_files) {
			files[path] = to + path.substr(from.length());
			order.push_back(path);
		}
	} else {
		files[from] = to;
		order.push_back(from);
	}
	order.sort();

	// Each copy that has an identity gets its own.
	HashMap<String, String> uids; // Text of the original's uid to text of the copy's.
	HashMap<String, ResourceUID::ID> new_ids;
	for (const String &path : order) {
		const ResourceUID::ID old_id = ResourceLoader::get_resource_uid(path);
		if (old_id == ResourceUID::INVALID_ID) {
			continue;
		}
		ResourceUID::ID new_id = ResourceUID::INVALID_ID;
		if (!dry_run) {
			new_id = ResourceUID::get_singleton()->create_id_for_path(files[path]);
			ResourceUID::get_singleton()->add_id(new_id, files[path]);
			uids[ResourceUID::get_singleton()->id_to_text(old_id)] = ResourceUID::get_singleton()->id_to_text(new_id);
		}
		new_ids[path] = new_id;
	}

	Array copied;
	{
		Dictionary entry;
		entry["from"] = from;
		entry["to"] = to;
		copied.push_back(entry);
	}
	Dictionary result;
	result["ok"] = true;
	result["dry_run"] = dry_run;
	result["copied"] = copied;
	result["files"] = files.size();
	result["new_uids"] = new_ids.size();
	if (dry_run) {
		return result;
	}

	int retargeted = 0;
	Array problems;
	for (const KeyValue<String, String> &E : folders) {
		access->make_dir_recursive(E.value);
	}
	for (const String &path : order) {
		const String copy = files[path];
		access->make_dir_recursive(copy.get_base_dir());
		const TarragonIndex::File *known = index.get_file(path);
		const String uid_text = new_ids.has(path) ? ResourceUID::get_singleton()->id_to_text(new_ids[path]) : String();

		String text;
		String md5;
		bool bom = false;
		const bool as_text = known && known->positions && TarragonIndex::read_text(path, text, &md5, &bom) && known->md5 == md5;
		Error err = OK;
		if (as_text) {
			Vector<TarragonScan::Edit> edits;
			// References between the copied files lead to the copies. A relative
			// reference to a file outside is respelled from the new place.
			for (const TarragonIndex::Site &site : known->sites) {
				if (site.start < 0) {
					continue;
				}
				TarragonScan::Edit edit;
				edit.start = site.start;
				edit.end = site.end;
				if (site.kind == TarragonIndex::Site::UID) {
					const String *new_uid = uids.getptr(site.target);
					if (!new_uid) {
						continue;
					}
					edit.text = *new_uid;
				} else {
					const String target_after = _map_path(site.target, files, folders);
					edit.text = TarragonIndex::spell(site, copy, target_after);
					if (site.relative ? edit.text == site.raw : target_after == site.target) {
						edit.text = String();
					}
					const String *new_uid = site.ext_uid.is_empty() ? nullptr : uids.getptr(site.ext_uid);
					if (new_uid && site.ext_uid_start >= 0) {
						TarragonScan::Edit uid_edit;
						uid_edit.start = site.ext_uid_start;
						uid_edit.end = site.ext_uid_end;
						uid_edit.text = *new_uid;
						edits.push_back(uid_edit);
						retargeted++;
					}
					if (edit.text.is_empty()) {
						continue;
					}
				}
				edits.push_back(edit);
				retargeted++;
			}
			// The uid in the header of a scene or resource is the file's own.
			const String extension = path.get_extension().to_lower();
			if (!uid_text.is_empty() && (extension == "tscn" || extension == "tres")) {
				const TarragonScan::TextFile parsed = TarragonScan::text(text);
				for (int s = 0; s < parsed.sections.size(); s++) {
					if (parsed.sections[s].tag != "gd_scene" && parsed.sections[s].tag != "gd_resource") {
						continue;
					}
					const TarragonScan::TextEntry *uid = parsed.find(s, "uid");
					if (uid && uid->string_count == 1) {
						TarragonScan::Edit edit;
						edit.start = parsed.strings[uid->first_string].content_start;
						edit.end = parsed.strings[uid->first_string].content_end;
						edit.text = uid_text;
						edits.push_back(edit);
					}
					break;
				}
			}
			String out;
			if (!TarragonScan::apply(text, edits, out)) {
				out = text;
			}
			err = TarragonIndex::write_text(copy, out, bom);
		} else {
			TarragonCrash::wrote("wrote " + copy);
			err = access->copy(path, copy);
			if (err == OK && !uid_text.is_empty() && !FileAccess::exists(path + ".import") && !FileAccess::exists(path + ".uid")) {
				ResourceSaver::set_uid(copy, new_ids[path]); // A binary resource keeps its uid inside.
			}
		}
		if (err != OK) {
			Dictionary problem;
			problem["path"] = copy;
			problem["message"] = vformat("The copy could not be written (error %d).", int(err));
			problems.push_back(problem);
			continue;
		}

		// A script or shader keeps its uid in a file next to it.
		if (FileAccess::exists(path + ".uid") && !uid_text.is_empty()) {
			Ref<FileAccess> sidecar = FileAccess::open(copy + ".uid", FileAccess::WRITE);
			if (sidecar.is_valid()) {
				sidecar->store_line(uid_text);
			}
		}
		// An imported asset keeps its import options, with a uid of its own.
		if (FileAccess::exists(path + ".import")) {
			String options;
			bool options_bom = false;
			if (TarragonIndex::read_text(path + ".import", options, nullptr, &options_bom)) {
				Vector<TarragonScan::Edit> edits;
				const TarragonScan::TextFile parsed = TarragonScan::text(options);
				for (int s = 0; s < parsed.sections.size(); s++) {
					if (parsed.sections[s].tag != "remap") {
						continue;
					}
					const TarragonScan::TextEntry *uid = parsed.find(s, "uid");
					if (uid && uid->string_count == 1 && !uid_text.is_empty()) {
						TarragonScan::Edit edit;
						edit.start = parsed.strings[uid->first_string].content_start;
						edit.end = parsed.strings[uid->first_string].content_end;
						edit.text = uid_text;
						edits.push_back(edit);
					}
				}
				String out;
				if (!TarragonScan::apply(options, edits, out)) {
					out = options;
				}
				TarragonIndex::write_text(copy + ".import", out, options_bom);
			}
		}
		_mark_dirty(copy);
	}
	_mark_dirty(to);

	result["retargeted"] = retargeted;
	if (!problems.is_empty()) {
		result["ok"] = false;
		result["problems"] = problems;
	}
	r_wrote = true;
	return result;
}

// project.godot and export_presets.cfg keep lists of files: autoloads, enabled
// plugins, translations, the files of an export preset. When a delete is
// forced, an entry for a deleted file goes with it. A single value, such as
// the main scene, is left for a person to decide.
void TarragonOwner::_plan_list_cleanup(const String &p_file, const HashSet<String> &p_removed, const HashSet<String> &p_removed_folders, Rewrite &r_rewrite, Array &r_cleaned, HashSet<String> &r_handled) {
	String text;
	String md5;
	if (!FileAccess::exists(p_file) || !TarragonIndex::read_text(p_file, text, &md5)) {
		return;
	}
	const TarragonScan::TextFile parsed = TarragonScan::text(text);

	auto is_removed = [&](const String &p_value) -> String {
		String path = p_value.trim_prefix("*");
		const int sub = path.find("::");
		if (sub >= 0) {
			path = path.left(sub);
		}
		if (!path.begins_with("res://")) {
			return String();
		}
		if (p_removed.has(path)) {
			return path;
		}
		for (const String &folder : p_removed_folders) {
			if (path == folder || path.begins_with(folder + "/")) {
				return path;
			}
		}
		return String();
	};

	for (int e = 0; e < parsed.entries.size(); e++) {
		const TarragonScan::TextEntry &entry = parsed.entries[e];
		if (entry.header || entry.string_count == 0) {
			continue;
		}
		const String &tag = parsed.sections[entry.section].tag;
		const String key = tag.is_empty() ? entry.key : tag + "/" + entry.key;
		const String value = text.substr(entry.value_start, entry.value_end - entry.value_start);

		Vector<int> kept;
		Vector<String> dropped;
		for (int k = entry.first_string; k < entry.first_string + entry.string_count; k++) {
			const String removed = is_removed(parsed.strings[k].value);
			if (removed.is_empty()) {
				kept.push_back(k);
			} else {
				dropped.push_back(removed);
			}
		}
		if (dropped.is_empty()) {
			continue;
		}

		TarragonScan::Edit edit;
		const bool list = (value.begins_with("PackedStringArray(") || value.begins_with("[")) && !value.contains("{");
		if (tag == "autoload" && entry.string_count == 1) {
			// The whole line.
			edit.start = entry.key_start;
			edit.end = entry.value_end;
			while (edit.end < text.length() && text[edit.end] != '\n') {
				edit.end++;
			}
			if (edit.end < text.length()) {
				edit.end++;
			}
		} else if (list) {
			// What is left of the list, as it was written.
			const TarragonScan::TextString &first = parsed.strings[entry.first_string];
			const TarragonScan::TextString &last = parsed.strings[entry.first_string + entry.string_count - 1];
			edit.start = first.start - (first.prefix ? 1 : 0);
			edit.end = last.end;
			PackedStringArray parts;
			for (const int k : kept) {
				const TarragonScan::TextString &part = parsed.strings[k];
				const int start = part.start - (part.prefix ? 1 : 0);
				parts.push_back(text.substr(start, part.end - start));
			}
			edit.text = String(", ").join(parts);
		} else {
			continue;
		}
		r_rewrite.edits[p_file].push_back(edit);
		r_rewrite.expect[p_file] = md5;
		for (const String &path : dropped) {
			Dictionary item;
			item["path"] = p_file;
			item["key"] = key;
			item["removed"] = path;
			r_cleaned.push_back(item);
			r_handled.insert(p_file + "\n" + key + "\n" + path);
		}
	}
}

Dictionary TarragonOwner::_op_remove(const Dictionary &p_params, bool &r_wrote) {
	Vector<String> targets;
	const Variant paths = p_params.get("paths", Variant());
	if (paths.get_type() == Variant::ARRAY) {
		for (const Variant &item : Array(paths)) {
			targets.push_back(_res_path(item));
		}
	}
	if (p_params.has("path")) {
		targets.push_back(_res_path(p_params["path"]));
	}
	const bool force = p_params.get("force", false);
	const bool dry_run = p_params.get("dry_run", false);
	const bool permanent = p_params.get("permanent", false);
	if (targets.is_empty()) {
		return _refusal("\"path\" is required: the res:// path of a file or folder.");
	}

	Ref<DirAccess> access = DirAccess::create(DirAccess::ACCESS_RESOURCES);
	HashSet<String> removed;
	HashSet<String> removed_folders;
	for (const String &target : targets) {
		if (target.is_empty() || target == "res://" || target == "res:/" || target == "res://project.godot") {
			return _refusal(vformat("\"%s\" cannot be deleted.", target));
		}
		if (access->dir_exists(target)) {
			Vector<String> inside_files;
			Vector<String> inside_folders;
			_list_folder(target, inside_files, inside_folders);
			removed_folders.insert(target);
			for (const String &path : inside_files) {
				removed.insert(path);
			}
		} else if (access->file_exists(target)) {
			removed.insert(target);
		} else {
			return _refusal(vformat("%s does not exist.", target));
		}
	}

	auto is_removed = [&](const String &p_path) {
		if (removed.has(p_path)) {
			return true;
		}
		for (const String &folder : removed_folders) {
			if (p_path == folder || p_path.begins_with(folder + "/")) {
				return true;
			}
		}
		return false;
	};

	// The lists that are cleaned along with the files. Without force an entry
	// in one of them is a reference like any other, and the delete is refused.
	Rewrite rewrite;
	Array cleaned;
	HashSet<String> handled;
	if (force) {
		_plan_list_cleanup(TarragonGuard::config_path(TarragonGuard::CONFIG_PROJECT), removed, removed_folders, rewrite, cleaned, handled);
		_plan_list_cleanup(TarragonGuard::config_path(TarragonGuard::CONFIG_EXPORT_PRESETS), removed, removed_folders, rewrite, cleaned, handled);
	}

	Array referrers;
	Array mentions;
	Vector<String> order;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		order.push_back(E.key);
	}
	order.sort();
	for (const String &holder : order) {
		if (is_removed(holder) || (holder.ends_with(".import") && is_removed(holder.trim_suffix(".import")))) {
			continue;
		}
		const TarragonIndex::File &file = *index.get_file(holder);
		for (const TarragonIndex::Site &site : file.sites) {
			const String target = TarragonIndex::resolve(site);
			const bool hit = (!target.is_empty() && is_removed(target)) || (site.kind == TarragonIndex::Site::PATH && is_removed(site.target));
			if (!hit) {
				continue;
			}
			if (handled.has(holder + "\n" + site.where + "\n" + site.target)) {
				continue; // A list entry that is removed with the file.
			}
			Dictionary item = _site_entry(holder, site);
			item["target"] = site.kind == TarragonIndex::Site::PATH ? site.target : target;
			if (site.role == TarragonIndex::Site::MENTION && !file.rewrite_mentions) {
				mentions.push_back(item);
			} else {
				referrers.push_back(item);
			}
		}
	}

	Array listed;
	for (const String &target : targets) {
		listed.push_back(target);
	}
	Dictionary result;
	result["dry_run"] = dry_run;
	result["files"] = removed.size();
	result["cleaned"] = cleaned;
	result["mentions"] = mentions;
	if (!referrers.is_empty() && !force) {
		result["ok"] = false;
		result["removed"] = Array();
		result["referrers"] = referrers;
		result["message"] = vformat("Nothing was deleted: %d references still name what would be removed. They are listed in \"referrers\". Change them, or pass force to delete anyway and leave them dangling.", referrers.size());
		return result;
	}
	result["ok"] = true;
	result["removed"] = listed;
	result["dangling"] = referrers;
	if (dry_run) {
		return result;
	}

	Vector<Written> written;
	String error;
	if (!_apply_rewrite(rewrite, written, error)) {
		_restore(written);
		return _refusal(error);
	}

	Array failed;
	for (const String &target : targets) {
		const bool folder = access->dir_exists(target);
		Vector<String> doomed;
		doomed.push_back(target);
		if (!folder) {
			for (const String &suffix : { String(".import"), String(".uid") }) {
				if (FileAccess::exists(target + suffix)) {
					doomed.push_back(target + suffix);
				}
			}
		}
		for (const String &path : doomed) {
			Error err = OK;
			TarragonCrash::wrote((permanent ? "deleted " : "moved to the trash: ") + path);
			if (permanent) {
				if (access->dir_exists(path)) {
					Ref<DirAccess> inside = DirAccess::open(path);
					err = inside.is_valid() ? inside->erase_contents_recursive() : ERR_CANT_OPEN;
					if (err == OK) {
						err = access->remove(path);
					}
				} else {
					err = access->remove(path);
				}
			} else {
				err = OS::get_singleton()->move_to_trash(ProjectSettings::get_singleton()->globalize_path(path));
			}
			if (err != OK) {
				Dictionary item;
				item["path"] = path;
				item["message"] = vformat(permanent ? "Could not be deleted (error %d)." : "Could not be moved to the trash (error %d). Pass permanent to delete it outright.", int(err));
				failed.push_back(item);
			}
		}
		_mark_dirty(target);
	}

	FileSystemDock *dock = FileSystemDock::get_singleton();
	Vector<String> forgotten;
	for (const String &path : removed) {
		forgotten.push_back(path);
		index.invalidate(path);
		_mark_dirty(path);
		if (dock && !FileAccess::exists(path)) {
			dock->emit_signal(SNAME("file_removed"), path);
		}
	}
	for (const String &folder : removed_folders) {
		if (dock && !DirAccess::exists(folder)) {
			dock->emit_signal(SNAME("folder_removed"), folder);
		}
	}
	_forget_paths(forgotten);

	result["trash"] = !permanent;
	if (!failed.is_empty()) {
		result["ok"] = false;
		result["failed"] = failed;
	}
	r_wrote = true;
	return result;
}
