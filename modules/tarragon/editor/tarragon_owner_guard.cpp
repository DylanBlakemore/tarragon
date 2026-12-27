/**************************************************************************/
/*  tarragon_owner_guard.cpp                                              */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 2 of the owner: what it does so that no process writes over a file it
// has an old copy of, so that data a load drops is reported, and so that the
// project's text files have one form whoever wrote them.

#include "tarragon_owner.h"

#include "tarragon_system.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/input/input_map.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/io/tarragon_hooks.h"
#include "core/object/callable_mp.h"
#include "core/os/memory.h"
#include "core/os/os.h"
#include "core/variant/variant_parser.h"
#include "editor/editor_data.h"
#include "editor/editor_interface.h"
#include "editor/editor_node.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/export/editor_export.h"
#include "editor/export/editor_export_platform.h"
#include "editor/export/editor_export_preset.h"
#include "editor/file_system/editor_file_system.h"
#include "scene/gui/dialogs.h"
#include "scene/main/node.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/resource_format_text.h"

// Time per frame spent checking resources, as for script validation.
static const uint64_t RESOURCE_BUDGET_USEC = 8000;
static const uint64_t RESOURCE_BUDGET_WAITING_USEC = 100000;
// What the files held during a check may take, in MiB: a quarter of the memory
// that is free as it starts, between these two.
static const int64_t HELD_MIN_MB = 512;
static const int64_t HELD_MAX_MB = 4096;
static const int64_t FREE_MIN_MB = 2048; // Nothing is held while the system has less.
static const int REFUSALS_SHOWN = 8;

TarragonOwner *TarragonOwner::serving_owner = nullptr;

// A line that starts with ";" outside a string is a comment. The engine reads
// past it and its saver never writes one.
static bool _has_comment_lines(const String &p_text) {
	bool in_string = false;
	bool line_start = true;
	for (int i = 0; i < p_text.length(); i++) {
		const char32_t c = p_text[i];
		if (in_string) {
			if (c == '\\') {
				i++;
			} else if (c == '"') {
				in_string = false;
			}
			continue;
		}
		if (c == '\n') {
			line_start = true;
		} else if (c == '"') {
			in_string = true;
			line_start = false;
		} else if (c == ';' && line_start) {
			return true;
		} else if (c != ' ' && c != '\t' && c != '\r') {
			line_start = false;
		}
	}
	return false;
}

static Vector<uint8_t> _without_carriage_returns(const Vector<uint8_t> &p_bytes) {
	Vector<uint8_t> out;
	out.resize(p_bytes.size());
	int size = 0;
	for (const uint8_t byte : p_bytes) {
		if (byte != '\r') {
			out.write[size++] = byte;
		}
	}
	out.resize(size);
	return out;
}

static void _add_issue(Vector<TarragonGuard::Issue> &r_issues, const String &p_file, const String &p_kind, const String &p_where, const String &p_detail) {
	for (const TarragonGuard::Issue &known : r_issues) {
		if (known.kind == p_kind && known.where == p_where && known.detail == p_detail) {
			return;
		}
	}
	TarragonGuard::Issue issue;
	issue.file = p_file;
	issue.kind = p_kind;
	issue.where = p_where;
	issue.detail = p_detail;
	r_issues.push_back(issue);
}

bool TarragonOwner::_is_text_resource(const String &p_path) {
	const String extension = p_path.get_extension().to_lower();
	return extension == "tscn" || extension == "tres";
}

void TarragonOwner::_queue_resource(const String &p_path) {
	if (!resource_queued.has(p_path)) {
		resource_queued.insert(p_path);
		resource_queue.push_back(p_path);
	}
}

void TarragonOwner::_collect_text_resources(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const {
	if (!p_dir) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		const String path = p_dir->get_file_path(i);
		if (_is_text_resource(path)) {
			r_paths.push_back(path);
		}
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_collect_text_resources(p_dir->get_subdir(i), r_paths);
	}
}

/* Checking one file */

// Loads the file apart from the copy the engine may hold, the way the editor
// would to edit it, and works out what an editor save would write back. For a
// scene that means instancing it and packing the nodes again, which is where
// the engine quietly drops what no longer fits.
void TarragonOwner::_inspect_resource(const String &p_path, ResourceReport &r_report) {
	TarragonFileWork work(p_path, "resource");
	if (!work.is_allowed()) {
		_add_issue(r_report.issues, p_path, "crash", "resource", "The engine crashed while loading this file, so it is skipped until it changes.");
		return;
	}
	Error err = OK;
	const Vector<uint8_t> disk = FileAccess::get_file_as_bytes(p_path, &err);
	if (err != OK) {
		_add_issue(r_report.issues, p_path, "load_failed", "resource", "The file could not be read.");
		return;
	}
	uint8_t digest[16];
	CryptoCore::md5(disk.ptr(), disk.size(), digest);
	r_report.disk_md5 = String::hex_encode_buffer(digest, 16); // As FileAccess::get_md5() gives it.
	r_report.has_comments = _has_comment_lines(String::utf8((const char *)disk.ptr(), disk.size()));

	int errors_before = 0;
	{
		MutexLock lock(staged_mutex);
		errors_before = staged_errors.size();
	}

	TarragonGuard::begin_collect(p_path);

	Ref<Resource> resource = ResourceLoader::load(p_path, "", ResourceFormatLoader::CACHE_MODE_IGNORE, &err);
	_hold_resource(resource);
	Ref<Resource> to_save = resource;
	Vector<TarragonGuard::Issue> dropped;

	Ref<PackedScene> scene = resource;
	if (scene.is_valid()) {
		to_save = Ref<Resource>();
		Node *root = scene->can_instantiate() ? scene->instantiate(PackedScene::GEN_EDIT_STATE_MAIN) : nullptr;
		if (root) {
			root->set_scene_file_path(p_path);
			Ref<PackedScene> repacked;
			repacked.instantiate();
			if (repacked->pack(root) == OK) {
				to_save = repacked;

				Ref<SceneState> before = scene->get_state();
				Ref<SceneState> after = repacked->get_state();

				// A node entry that is not written back is a loss when it changes a
				// node inside an instanced scene whose children are not editable.
				// Any other missing entry only repeated what the instanced scene says.
				HashSet<String> kept_nodes;
				for (int i = 0; i < after->get_node_count(); i++) {
					kept_nodes.insert(String(after->get_node_path(i)));
				}
				for (int i = 0; i < before->get_node_count(); i++) {
					const NodePath node_path = before->get_node_path(i);
					if (kept_nodes.has(String(node_path))) {
						continue;
					}
					Node *node = root->get_node_or_null(node_path);
					if (!node || node == root) {
						continue; // A node that is gone was reported by the load.
					}
					Node *owner = node->get_owner();
					if (owner && owner != root && !root->is_editable_instance(owner)) {
						_add_issue(dropped, p_path, "dropped_node", String(node_path).trim_prefix("./"), String(root->get_path_to(owner)));
					}
				}

				HashSet<String> kept_connections;
				for (int i = 0; i < after->get_connection_count(); i++) {
					kept_connections.insert(String(after->get_connection_source(i)) + "|" + String(after->get_connection_signal(i)) + "|" + String(after->get_connection_target(i)) + "|" + String(after->get_connection_method(i)));
				}
				for (int i = 0; i < before->get_connection_count(); i++) {
					const NodePath source = before->get_connection_source(i);
					const NodePath target = before->get_connection_target(i);
					const String key = String(source) + "|" + String(before->get_connection_signal(i)) + "|" + String(target) + "|" + String(before->get_connection_method(i));
					if (kept_connections.has(key)) {
						continue;
					}
					if (!root->get_node_or_null(source) || !root->get_node_or_null(target)) {
						_add_issue(dropped, p_path, "dropped_connection", String(source).trim_prefix("./"), vformat("%s.%s -> %s.%s", String(source), before->get_connection_signal(i), String(target), before->get_connection_method(i)));
					}
				}
			}
			memdelete(root);
		}
	}

	const Vector<TarragonGuard::Issue> collected = TarragonGuard::end_collect();
	for (const TarragonGuard::Issue &issue : collected) {
		// Loading one file loads others. Their problems are reported when they
		// are checked themselves.
		if (issue.file == p_path) {
			_add_issue(r_report.issues, p_path, issue.kind, issue.where, issue.detail);
		}
	}
	r_report.issues.append_array(dropped);
	TarragonScan::TextFile parsed;
	for (TarragonGuard::Issue &issue : r_report.issues) {
		if (issue.kind == TARRAGON_LOSS_NULL_VALUE) {
			if (parsed.sections.is_empty()) {
				parsed = TarragonScan::text(String::utf8((const char *)disk.ptr(), disk.size()));
			}
			const TarragonScan::TextEntry *entry = TarragonScan::find_property(parsed, issue.where, issue.detail.get_slice(": ", 0));
			issue.line = entry ? entry->line : -1;
		}
	}

	if (to_save.is_null()) {
		String cause;
		{
			MutexLock lock(staged_mutex);
			for (int i = errors_before; i < staged_errors.size(); i++) {
				if (staged_errors[i].kind == "engine_error") {
					cause = staged_errors[i].detail;
					break;
				}
			}
		}
		const String what = resource.is_null() ? "The file does not load." : "The scene loads and cannot be instantiated.";
		_add_issue(r_report.issues, p_path, "load_failed", "resource", cause.is_empty() ? what : what + " " + cause);
		return;
	}

	if (!ResourceFormatSaverText::singleton) {
		return;
	}
	// The saver is called directly: this is a question about the file, and
	// nothing that follows a save in the editor applies to it.
	LocalVector<uint8_t> text;
	TarragonHooks::text_save_buffer = &text;
	const Error save_err = ResourceFormatSaverText::singleton->save(to_save, p_path, 0);
	TarragonHooks::text_save_buffer = nullptr;
	if (save_err == OK) {
		r_report.canonical_bytes = Vector<uint8_t>(text);
		r_report.has_canonical = true;
		// A checkout that turned line ends into CRLF holds the same file.
		r_report.canonical = r_report.has_canonical && r_report.canonical_bytes == _without_carriage_returns(disk);
	}
}

bool TarragonOwner::_write_canonical(const String &p_path, const ResourceReport &p_report, String &r_error) {
	if (FileAccess::get_md5(p_path) != p_report.disk_md5) {
		r_error = "The file changed while it was being formatted.";
		return false;
	}
	// When the copy in memory matches the file now, it matches the formatted
	// file as well, since formatting changes how the file says it and nothing else.
	const bool memory_was_current = !TarragonGuard::is_stale(p_path);

	{
		Error err = OK;
		Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::WRITE, &err);
		if (file.is_null()) {
			r_error = "The file could not be opened for writing.";
			return false;
		}
		TarragonCrash::wrote("wrote " + p_path);
		file->store_buffer(p_report.canonical_bytes.ptr(), p_report.canonical_bytes.size());
	}

	own_writes[p_path] = FileAccess::get_md5(p_path);
	if (memory_was_current) {
		TarragonGuard::adopt(p_path);
	}
	// The header may hold a uid now that the file index has to learn.
	EditorFileSystem::get_singleton()->update_file(p_path);
	_journal("formatted", p_path);
	return true;
}

void TarragonOwner::_check_resource(const String &p_path) {
	resources_checked.erase(p_path);
	if (!FileAccess::exists(p_path)) {
		resource_states.erase(p_path);
		return;
	}
	ResourceReport report;
	_inspect_resource(p_path, report);
	if (TarragonCrash::is_skipped(p_path, "resource")) {
		resource_states.erase(p_path); // _append_crash_errors() reports it.
		return;
	}

	if (changed_since_checks.is_empty()) { // Otherwise a later look would not know which version it saw.
		resources_checked.insert(p_path);
	}
	ResourceState state;
	state.issues = report.issues;
	state.unformatted = report.issues.is_empty() && report.has_canonical && !report.canonical;
	if (state.issues.is_empty() && !state.unformatted) {
		resource_states.erase(p_path);
	} else {
		resource_states[p_path] = state;
	}
}

// The engine frees what a file loaded as soon as nothing uses it. Most files of a
// project use the same scripts, scenes and textures, so a check that let go of
// them would load each many times. Files that were checked are held until the
// queue is done, and the oldest go when they take too much memory.
void TarragonOwner::_hold_resource(const Ref<Resource> &p_resource) {
	if (p_resource.is_null() || resource_queue.is_empty()) {
		return;
	}
	if (resources_held.is_empty()) {
		held_memory_before = Memory::get_mem_usage();
		held_memory_max = uint64_t(CLAMP(TarragonSystem::free_memory_mb() / 4, HELD_MIN_MB, HELD_MAX_MB)) << 20;
	}
	resources_held.push_back(p_resource);
	if (resources_held.size() % 32 == 0) {
		const int64_t free_mb = TarragonSystem::free_memory_mb();
		if (free_mb >= 0 && free_mb < FREE_MIN_MB) {
			_release_resources();
			return;
		}
	}
	if (Memory::get_mem_usage() > held_memory_before + held_memory_max) {
		// Down to three quarters, so that the next file does not lead here again.
		while (!resources_held.is_empty() && Memory::get_mem_usage() > held_memory_before + held_memory_max / 4 * 3) {
			resources_held.pop_front();
		}
	}
}

void TarragonOwner::_release_resources() {
	read_ahead.stop();
	resources_held.clear();
}

// Has the files in the queue read, with what they load, in the order of the queue.
void TarragonOwner::_read_resources_ahead() {
	Vector<String> order;
	HashSet<String> seen;
	for (const String &queued : resource_queue) {
		LocalVector<String> open;
		open.push_back(queued);
		while (!open.is_empty()) {
			const String path = open[open.size() - 1];
			open.resize(open.size() - 1);
			if (path.is_empty() || seen.has(path)) {
				continue;
			}
			seen.insert(path);
			order.push_back(path);
			const TarragonIndex::File *file = index.get_file(path);
			if (!file) {
				continue;
			}
			for (int i = file->sites.size() - 1; i >= 0; i--) {
				const TarragonIndex::Site &site = file->sites[i];
				if (site.role == TarragonIndex::Site::EXT_RESOURCE || site.role == TarragonIndex::Site::PRELOAD || site.role == TarragonIndex::Site::EXTENDS || site.role == TarragonIndex::Site::INCLUDE || site.role == TarragonIndex::Site::BINARY) {
					open.push_back(TarragonIndex::resolve(site));
				}
			}
		}
	}
	read_ahead.start(order);
}

// Takes back the checks of files that something changed under: the file, or
// anything it loads.
void TarragonOwner::_drop_outdated_checks() {
	if (checks_outdated) {
		resources_checked.clear();
	}
	if (!resources_checked.is_empty() && !changed_since_checks.is_empty()) {
		HashMap<String, LocalVector<String>> users;
		for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
			// What a script reads matters to a scene when it changes the script, and
			// then _validate() has put the script itself on the list.
			const ScriptFacts *facts = script_facts.getptr(E.key);
			if (facts && !facts->is_tool) {
				continue;
			}
			for (const TarragonIndex::Site &site : E.value.sites) {
				if (site.role == TarragonIndex::Site::STRING || site.role == TarragonIndex::Site::MENTION || site.role == TarragonIndex::Site::SETTING) {
					continue; // Not loaded with the file.
				}
				const String target = TarragonIndex::resolve(site);
				users[target].push_back(E.key);
				if (site.kind == TarragonIndex::Site::PATH && site.target != target) {
					users[site.target].push_back(E.key);
				}
			}
		}
		for (const KeyValue<String, ScriptFacts> &E : script_facts) {
			for (const String &used : E.value.is_tool ? E.value.used : E.value.bases) {
				users[used].push_back(E.key);
			}
		}
		LocalVector<String> open;
		for (const String &path : changed_since_checks) {
			open.push_back(path);
		}
		HashSet<String> seen;
		while (!open.is_empty()) {
			const String path = open[open.size() - 1];
			open.resize(open.size() - 1);
			if (seen.has(path)) {
				continue;
			}
			seen.insert(path);
			resources_checked.erase(path);
			if (path.has_extension("import")) {
				open.push_back(path.get_basename());
			}
			if (const LocalVector<String> *found = users.getptr(path)) {
				for (const String &user : *found) {
					open.push_back(user);
				}
			}
		}
	}
	changed_since_checks.clear();
	scene_hash_at_checks.clear();
	checks_outdated = false;
}

void TarragonOwner::_process_resources() {
	if (resource_queue.is_empty()) {
		return;
	}
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (efs->is_scanning() || efs->is_importing()) {
		_release_resources();
		return;
	}
	const uint64_t budget = pending.is_empty() ? RESOURCE_BUDGET_USEC : RESOURCE_BUDGET_WAITING_USEC;
	const uint64_t start = OS::get_singleton()->get_ticks_usec();
	while (!resource_queue.is_empty() && OS::get_singleton()->get_ticks_usec() - start < budget) {
		const String path = resource_queue.front()->get();
		resource_queue.pop_front();
		resource_queued.erase(path);
		_check_resource(path);
	}
	if (resource_queue.is_empty()) {
		_release_resources();
	}
}

void TarragonOwner::_append_resource_errors(Array &r_errors) const {
	Vector<String> paths;
	for (const KeyValue<String, ResourceState> &E : resource_states) {
		if (!E.value.issues.is_empty() && !TarragonCrash::is_skipped(E.key, "resource")) {
			paths.push_back(E.key);
		}
	}
	paths.sort();
	for (const String &path : paths) {
		for (const TarragonGuard::Issue &issue : resource_states[path].issues) {
			Dictionary item;
			const bool null_value = issue.kind == TARRAGON_LOSS_NULL_VALUE;
			item["kind"] = null_value ? TARRAGON_LOSS_NULL_VALUE : (issue.kind == "load_failed" ? "load" : "loss");
			item["path"] = path;
			item["line"] = issue.line;
			item["column"] = -1;
			item["message"] = issue.message();
			if (issue.kind != "load_failed") {
				if (!null_value) {
					item["loss"] = issue.kind;
				}
				item["where"] = issue.where;
				item["detail"] = issue.detail;
			}
			r_errors.push_back(item);
		}
	}
}

/* Following the disk */

bool TarragonOwner::_is_own_write(const String &p_path) {
	const String *written = own_writes.getptr(p_path);
	if (!written) {
		return false;
	}
	if (FileAccess::exists(p_path) && FileAccess::get_md5(p_path) == *written) {
		return true; // One write can send several events, so the entry stays.
	}
	own_writes.erase(p_path);
	return false;
}

bool TarragonOwner::_is_plain_write(const String &p_path) {
	const String *written = plain_writes.getptr(p_path);
	if (!written) {
		return false;
	}
	if (FileAccess::exists(p_path) && FileAccess::get_md5(p_path) == *written) {
		return true; // Stays, as in _is_own_write().
	}
	plain_writes.erase(p_path);
	return false;
}

// Runs at the end of a scan, over the paths the scan was started for.
void TarragonOwner::_after_scan_stage2(bool p_only_plain) {
	for (const String &path : inflight_paths) {
		if (path == TarragonGuard::config_path(TarragonGuard::CONFIG_PROJECT)) {
			config_dirty[TarragonGuard::CONFIG_PROJECT] = true;
		} else if (path == TarragonGuard::config_path(TarragonGuard::CONFIG_EXPORT_PRESETS)) {
			config_dirty[TarragonGuard::CONFIG_EXPORT_PRESETS] = true;
		}
		if (!_is_text_resource(path)) {
			continue;
		}
		if (!FileAccess::exists(path)) {
			resource_states.erase(path);
			conflicts.erase(path);
			continue;
		}
		if (!_is_plain_write(path)) {
			_queue_resource(path);
		}
		if (path.get_extension().to_lower() == "tscn") {
			changed_scenes.push_back(path);
		}
	}
	// A fix in one file can clear a problem reported in another.
	for (const KeyValue<String, ResourceState> &E : resource_states) {
		if (!p_only_plain && !E.value.issues.is_empty()) {
			_queue_resource(E.key);
		}
	}
	follow_disk_requested = true;
}

// Brings what the engine holds of one scene in line with its file.
void TarragonOwner::_apply_disk_change(const String &p_path) {
	if (!FileAccess::exists(p_path) || !TarragonGuard::is_stale(p_path)) {
		return; // Never loaded here, or written by this process.
	}

	const bool open_in_editor = role == ROLE_GUI && EditorNode::get_editor_data().get_edited_scene_from_path(p_path) >= 0;
	if (open_in_editor) {
		const int index = EditorNode::get_editor_data().get_edited_scene_from_path(p_path);
		if (EditorNode::get_singleton()->is_scene_unsaved(index)) {
			// Both sides changed. Nothing is thrown away: the guard refuses the
			// save, and the person at the window picks one.
			if (!conflicts.has(p_path)) {
				conflicts.insert(p_path);
				_journal("conflict", p_path, "The scene is open in the editor with unsaved changes and its file changed on disk. Saving it is refused until one of the two is chosen.");
			}
			return;
		}
		// The editor closes the tab before it loads the file, so make sure the
		// file loads first.
		TarragonGuard::begin_collect(p_path);
		Ref<PackedScene> probe = ResourceLoader::load(p_path, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
		TarragonGuard::end_collect();
		if (probe.is_null() || !probe->can_instantiate()) {
			return;
		}
		probe.unref();
		conflicts.erase(p_path);
		EditorNode::get_singleton()->reload_scene(p_path);
		_journal("reloaded", p_path);
		return;
	}

	Ref<PackedScene> cached = ResourceCache::get_ref(p_path);
	if (cached.is_null()) {
		return;
	}
	TarragonFileWork work(p_path, "resource");
	if (!work.is_allowed()) {
		return;
	}
	Ref<PackedScene> fresh = ResourceLoader::load(p_path, "", ResourceFormatLoader::CACHE_MODE_IGNORE);
	if (fresh.is_null()) {
		return;
	}
	// The state object is swapped and the old one left as it was. Nodes instanced
	// from the old one still compare themselves against it when they are packed.
	cached->set_last_modified_time(FileAccess::get_modified_time(p_path));
	cached->replace_state(fresh->get_state());
	_journal("reloaded", p_path);
}

void TarragonOwner::_follow_disk() {
	follow_disk_requested = false;

	Vector<String> scenes = changed_scenes;
	changed_scenes.clear();
	if (role == ROLE_GUI) {
		// Open scenes are checked every time. It costs one hash each and covers
		// an event the watcher lost.
		EditorData &data = EditorNode::get_editor_data();
		for (int i = 0; i < data.get_edited_scene_count(); i++) {
			const String path = data.get_scene_path(i);
			if (!path.is_empty() && !scenes.has(path)) {
				scenes.push_back(path);
			}
		}
	}
	for (const String &path : scenes) {
		_apply_disk_change(path);
	}
	_apply_config_changes();
}

void TarragonOwner::_apply_config_changes() {
	if (config_dirty[TarragonGuard::CONFIG_PROJECT] || role == ROLE_GUI) {
		config_dirty[TarragonGuard::CONFIG_PROJECT] = false;
		if (!TarragonGuard::config_is_current(TarragonGuard::CONFIG_PROJECT)) {
			PackedStringArray keys;
			String error;
			if (TarragonGuard::reload_project_settings(keys, error)) {
				for (const String &key : keys) {
					if (key.begins_with("input/")) {
						InputMap::get_singleton()->load_from_project_settings();
						break;
					}
				}
				HashSet<String> names;
				bool rules_changed = false;
				for (const String &key : keys) {
					if (key.begins_with("autoload")) {
						names.insert(key.get_slicec('/', 1));
					}
					rules_changed = rules_changed || key.begins_with("debug/gdscript/");
				}
				if (rules_changed) {
					_queue_all_scripts();
				} else if (!names.is_empty()) {
					_queue_scripts_naming(names);
				}
				if (!keys.is_empty()) {
					_journal("settings", TarragonGuard::config_path(TarragonGuard::CONFIG_PROJECT), String(",").join(keys));
				}
			} else {
				_journal("engine_error", TarragonGuard::config_path(TarragonGuard::CONFIG_PROJECT), "project.godot changed on disk and was not read back in. " + error);
			}
		}
	}
	if (config_dirty[TarragonGuard::CONFIG_EXPORT_PRESETS] || role == ROLE_GUI) {
		config_dirty[TarragonGuard::CONFIG_EXPORT_PRESETS] = false;
		if (EditorExport::get_singleton() && !TarragonGuard::config_is_current(TarragonGuard::CONFIG_EXPORT_PRESETS)) {
			EditorExport::get_singleton()->tarragon_reload_from_disk();
			_journal("settings", TarragonGuard::config_path(TarragonGuard::CONFIG_EXPORT_PRESETS));
		}
	}
}

bool TarragonOwner::_hook_external_changes() {
	if (!serving_owner || !serving_owner->serving) {
		return false;
	}
	serving_owner->follow_disk_requested = true;
	return true;
}

/* Refused saves and dialogs */

void TarragonOwner::_drain_guard() {
	const Vector<TarragonGuard::Refusal> refusals = TarragonGuard::take_refusals();
	for (const TarragonGuard::Refusal &refusal : refusals) {
		_journal("save_refused", refusal.path, refusal.reason);
	}
	if (role == ROLE_GUI && !refusals.is_empty()) {
		_show_refusals(refusals);
	}
	for (const TarragonGuard::Dialog &dialog : TarragonGuard::take_dialogs()) {
		_journal("dialog", dialog.title, dialog.text);
	}
}

void TarragonOwner::_show_refusals(const Vector<TarragonGuard::Refusal> &p_refusals) {
	for (const TarragonGuard::Refusal &refusal : p_refusals) {
		bool known = false;
		for (const TarragonGuard::Refusal &shown : refusals_shown) {
			known = known || shown.path == refusal.path;
		}
		if (!known) {
			refusals_shown.push_back(refusal);
		}
	}

	if (!refusal_dialog) {
		refusal_dialog = memnew(ConfirmationDialog);
		refusal_dialog->set_title("Not saved");
		refusal_dialog->set_ok_button_text("Reload from Disk");
		refusal_dialog->set_cancel_button_text("Decide Later");
		refusal_dialog->add_button("Overwrite Disk", true, "overwrite");
		refusal_dialog->connect(SceneStringName(confirmed), callable_mp(this, &TarragonOwner::_refusals_reload));
		refusal_dialog->connect("custom_action", callable_mp(this, &TarragonOwner::_refusals_custom));
		EditorInterface::get_singleton()->get_base_control()->add_child(refusal_dialog);
	}

	String text;
	for (int i = 0; i < MIN(refusals_shown.size(), REFUSALS_SHOWN); i++) {
		text += refusals_shown[i].path + "\n" + refusals_shown[i].reason + "\n\n";
	}
	if (refusals_shown.size() > REFUSALS_SHOWN) {
		text += vformat("And %d more files.\n\n", refusals_shown.size() - REFUSALS_SHOWN);
	}
	text += "Reload from Disk discards what the editor holds of these files. Overwrite Disk saves the editor's version over them.";
	refusal_dialog->set_text(text);
	if (!refusal_dialog->is_visible()) {
		refusal_dialog->popup_centered_clamped(Size2i(640, 0), 0.8);
	}
}

// Returns the paths it dealt with.
Array TarragonOwner::_resolve_refusals(bool p_overwrite) {
	const Vector<TarragonGuard::Refusal> refusals = refusals_shown;
	refusals_shown.clear();

	Array done;
	EditorNode *editor = EditorNode::get_singleton();
	for (const TarragonGuard::Refusal &refusal : refusals) {
		const String &path = refusal.path;
		const bool open_scene = EditorNode::get_editor_data().get_edited_scene_from_path(path) >= 0;
		Ref<Resource> cached = ResourceCache::get_ref(path);

		if (p_overwrite) {
			TarragonGuard::allow_overwrite(path);
			if (open_scene) {
				editor->save_scene_if_open(path);
			} else if (cached.is_valid()) {
				editor->save_resource(cached);
			}
		} else if (open_scene) {
			editor->reload_scene(path);
		} else if (cached.is_valid()) {
			cached->reload_from_file();
			cached->set_edited(false);
		}
		conflicts.erase(path);
		done.push_back(path);
	}
	return done;
}

void TarragonOwner::_refusals_reload() {
	_resolve_refusals(false);
}

void TarragonOwner::_refusals_custom(const StringName &p_action) {
	if (p_action == SNAME("overwrite")) {
		refusal_dialog->hide();
		_resolve_refusals(true);
	}
}

Array TarragonOwner::_visible_dialogs() const {
	Array dialogs;
	SceneTree *tree = SceneTree::get_singleton();
	if (!tree || !tree->get_root()) {
		return dialogs;
	}
	const TypedArray<Node> found = tree->get_root()->find_children("*", "AcceptDialog", true, false);
	for (int i = 0; i < found.size(); i++) {
		Object *object = found[i];
		AcceptDialog *dialog = Object::cast_to<AcceptDialog>(object);
		if (dialog && dialog->is_visible()) {
			Dictionary item;
			item["title"] = dialog->get_title();
			item["text"] = dialog->get_text();
			dialogs.push_back(item);
		}
	}
	return dialogs;
}

/* Canonical form */

Dictionary TarragonOwner::_format(const PendingSync &p_sync) {
	Vector<String> all;
	_collect_text_resources(EditorFileSystem::get_singleton()->get_filesystem(), all);

	Vector<String> targets;
	if (p_sync.format_paths.is_empty()) {
		targets = all;
	} else {
		for (const String &wanted : p_sync.format_paths) {
			const String folder = wanted.ends_with("/") ? wanted : wanted + "/";
			for (const String &path : all) {
				if ((path == wanted || path.begins_with(folder)) && !targets.has(path)) {
					targets.push_back(path);
				}
			}
		}
	}
	targets.sort();

	Array formatted;
	Array unformatted;
	Array skipped;
	int unchanged = 0;

	for (const String &path : targets) {
		ResourceReport report;
		_inspect_resource(path, report);

		ResourceState state;
		state.issues = report.issues;

		String reason;
		if (!report.issues.is_empty()) {
			reason = "It has problems that a rewrite would make permanent. They are listed in errors.";
		} else if (!report.has_canonical) {
			reason = "The engine could not write it out.";
		} else if (report.canonical) {
			unchanged++;
		} else if (report.has_comments) {
			reason = "It has comment lines, which the engine does not write back.";
		} else if (role == ROLE_GUI && conflicts.has(path)) {
			reason = "It is open in the editor with unsaved changes that conflict with the file.";
		} else if (p_sync.format_check) {
			unformatted.push_back(path);
			state.unformatted = true;
		} else {
			String error;
			if (_write_canonical(path, report, error)) {
				formatted.push_back(path);
				changed_scenes.push_back(path);
				follow_disk_requested = true;
			} else {
				reason = error;
			}
		}
		if (!reason.is_empty()) {
			Dictionary item;
			item["path"] = path;
			item["reason"] = reason;
			skipped.push_back(item);
			state.unformatted = report.has_canonical && !report.canonical;
		}

		if (state.issues.is_empty() && !state.unformatted) {
			resource_states.erase(path);
		} else {
			resource_states[path] = state;
		}
	}

	Array errors;
	for (const String &path : targets) {
		const ResourceState *state = resource_states.getptr(path);
		if (!state) {
			continue;
		}
		for (const TarragonGuard::Issue &issue : state->issues) {
			Dictionary item;
			item["kind"] = issue.kind == "load_failed" ? "load" : (issue.kind == "crash" ? "crash" : "loss");
			item["path"] = path;
			item["message"] = issue.message();
			errors.push_back(item);
		}
	}

	Dictionary result;
	result["ok"] = skipped.is_empty() && unformatted.is_empty();
	result["check"] = p_sync.format_check;
	result["files"] = targets.size();
	result["unchanged"] = unchanged;
	if (p_sync.format_check) {
		result["unformatted"] = unformatted;
	} else {
		result["formatted"] = formatted;
	}
	result["skipped"] = skipped;
	result["errors"] = errors;
	result["cursor"] = next_seq - 1;
	return result;
}

/* Settings and scenes by request */

// "value" is JSON and "text" is the engine's own notation, as in project.godot.
bool TarragonOwner::_value_from_params(const Dictionary &p_params, Variant::Type p_wanted, Variant &r_value, String &r_error) {
	if (p_params.has("text")) {
		VariantParser::StreamString stream;
		stream.s = String(p_params["text"]);
		int line = 0;
		if (VariantParser::parse(&stream, r_value, r_error, line) != OK) {
			r_error = "\"text\" is not a value in the engine's notation: " + r_error;
			return false;
		}
		return true;
	}
	if (!p_params.has("value")) {
		r_error = "Missing \"value\" (JSON) or \"text\" (the engine's notation, for example Vector2(1, 2)).";
		return false;
	}
	r_value = p_params["value"];
	// JSON has one number type.
	if (p_wanted == Variant::INT && r_value.get_type() == Variant::FLOAT && double(r_value) == Math::floor(double(r_value))) {
		r_value = int64_t(double(r_value));
	} else if (p_wanted == Variant::FLOAT && r_value.get_type() == Variant::INT) {
		r_value = double(int64_t(r_value));
	}
	return true;
}

void TarragonOwner::_project_command(const TarragonServer::Request &p_request) {
	ProjectSettings *settings = ProjectSettings::get_singleton();
	const String key = p_request.params.get("key", "");
	if (key.is_empty()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, "Missing \"key\" (a setting name such as application/config/name).", TarragonServer::EXIT_USAGE);
		return;
	}

	Dictionary result;
	result["key"] = key;

	if (p_request.method == "project.set") {
		Variant value;
		String error;
		const Variant::Type wanted = settings->has_setting(key) ? settings->get_setting(key).get_type() : Variant::NIL;
		if (!_value_from_params(p_request.params, wanted, value, error)) {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, error, TarragonServer::EXIT_USAGE);
			return;
		}
		// A null value takes the setting out of the file.
		settings->set_setting(key, value);
		TarragonCrash::wrote("wrote res://project.godot");
		const Error err = settings->save();
		if (err != OK) {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_REFUSED, vformat("project.godot was not saved (error %d). The reason is in engine_errors of the next sync.", int(err)), TarragonServer::EXIT_PROJECT_ERRORS);
			return;
		}
		result["saved"] = true;
		// The file may have held edits by others, which the save kept. Read them in.
		config_dirty[TarragonGuard::CONFIG_PROJECT] = true;
		_apply_config_changes();
	}

	result["exists"] = settings->has_setting(key);
	if (settings->has_setting(key)) {
		const Variant value = settings->get_setting(key);
		String text;
		VariantWriter::write_to_string(value, text);
		result["value"] = _to_json(value);
		result["text"] = text;
	}
	server.reply(p_request.client, p_request.id, result);
}

void TarragonOwner::_export_command(const TarragonServer::Request &p_request) {
	EditorExport *exporter = EditorExport::get_singleton();
	if (!exporter) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_REFUSED, "Export presets are not loaded in this process.", TarragonServer::EXIT_UNAVAILABLE);
		return;
	}

	const String wanted = p_request.params.get("preset", "");
	Ref<EditorExportPreset> preset;
	Array presets;
	for (int i = 0; i < exporter->get_export_preset_count(); i++) {
		Ref<EditorExportPreset> candidate = exporter->get_export_preset(i);
		Dictionary item;
		item["name"] = candidate->get_name();
		item["platform"] = candidate->get_platform().is_valid() ? candidate->get_platform()->get_name() : String();
		item["export_path"] = candidate->get_export_path();
		presets.push_back(item);
		if (candidate->get_name() == wanted) {
			preset = candidate;
		}
	}

	Dictionary result;
	if (wanted.is_empty()) {
		result["presets"] = presets;
		server.reply(p_request.client, p_request.id, result);
		return;
	}
	if (preset.is_null()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("No export preset named \"%s\".", wanted), TarragonServer::EXIT_USAGE);
		return;
	}

	const String key = p_request.params.get("key", "");
	if (key.is_empty()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, "Missing \"key\" (export_path, or an option of the preset).", TarragonServer::EXIT_USAGE);
		return;
	}
	if (key != "export_path" && !preset->has(key)) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("The preset has no option \"%s\".", key), TarragonServer::EXIT_USAGE);
		return;
	}

	if (p_request.method == "export.set") {
		Variant value;
		String error;
		const Variant::Type type = key == "export_path" ? Variant::STRING : preset->get(key).get_type();
		if (!_value_from_params(p_request.params, type, value, error)) {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, error, TarragonServer::EXIT_USAGE);
			return;
		}
		if (key == "export_path") {
			preset->set_export_path(value);
		} else {
			preset->set(key, value);
		}
		TarragonCrash::wrote(String("wrote ") + TarragonGuard::config_path(TarragonGuard::CONFIG_EXPORT_PRESETS));
		exporter->tarragon_save_now();
		result["saved"] = true;
		if (!TarragonGuard::config_is_current(TarragonGuard::CONFIG_EXPORT_PRESETS)) {
			// The file held edits by others, which the save kept. Read them in.
			exporter->tarragon_reload_from_disk();
			_journal("settings", TarragonGuard::config_path(TarragonGuard::CONFIG_EXPORT_PRESETS));
			preset = Ref<EditorExportPreset>();
			for (int i = 0; i < exporter->get_export_preset_count(); i++) {
				if (exporter->get_export_preset(i)->get_name() == wanted) {
					preset = exporter->get_export_preset(i);
				}
			}
		}
	}

	result["preset"] = wanted;
	result["key"] = key;
	if (preset.is_valid()) {
		result["value"] = _to_json(key == "export_path" ? Variant(preset->get_export_path()) : preset->get(key));
	}
	server.reply(p_request.client, p_request.id, result);
}

// What a person does to a scene in the editor window, by request. Later stages
// build the scene tools on these. For now they let a test drive the window.
void TarragonOwner::_scene_command(const TarragonServer::Request &p_request) {
	if (role != ROLE_GUI) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_REFUSED, "This needs an editor window, and the owner is headless.", TarragonServer::EXIT_UNAVAILABLE);
		return;
	}
	const String &method = p_request.method;
	EditorNode *editor = EditorNode::get_singleton();
	EditorData &data = EditorNode::get_editor_data();

	if (method == "scene.resolve") {
		const String choice = p_request.params.get("choice", "");
		if (choice != "reload" && choice != "overwrite") {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, "\"choice\" is \"reload\" or \"overwrite\".", TarragonServer::EXIT_USAGE);
			return;
		}
		if (refusal_dialog) {
			refusal_dialog->hide();
		}
		Dictionary result;
		result["resolved"] = _resolve_refusals(choice == "overwrite");
		TarragonGuard::take_refusals();
		server.reply(p_request.client, p_request.id, result);
		return;
	}

	const String path = p_request.params.get("path", "");
	if (path.is_empty()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, "Missing \"path\" (a res:// path of a scene).", TarragonServer::EXIT_USAGE);
		return;
	}

	if (method == "scene.open") {
		const Error err = editor->load_scene(path);
		if (err != OK) {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("%s did not open (error %d).", path, int(err)), TarragonServer::EXIT_PROJECT_ERRORS);
			return;
		}
	}

	const int index = data.get_edited_scene_from_path(path);
	Dictionary result;
	result["path"] = path;
	result["open"] = index >= 0;
	if (index < 0) {
		if (method != "scene.state") {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("%s is not open in the editor.", path), TarragonServer::EXIT_PROJECT_ERRORS);
			return;
		}
		server.reply(p_request.client, p_request.id, result);
		return;
	}
	Node *root = data.get_edited_scene_root(index);

	if (method == "scene.set") {
		// An edit through the editor's undo history, which is what marks a scene unsaved.
		Node *node = root ? root->get_node_or_null(NodePath(String(p_request.params.get("node", ".")))) : nullptr;
		const String property = p_request.params.get("property", "");
		if (!node || property.is_empty()) {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, "\"node\" must be a node of the scene and \"property\" one of its properties.", TarragonServer::EXIT_USAGE);
			return;
		}
		Variant value;
		String error;
		if (!_value_from_params(p_request.params, node->get(property).get_type(), value, error)) {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, error, TarragonServer::EXIT_USAGE);
			return;
		}
		editor->load_scene(path); // Makes it the current tab, whose history takes the action.
		EditorUndoRedoManager *undo_redo = EditorUndoRedoManager::get_singleton();
		undo_redo->create_action("Set " + property, UndoRedo::MERGE_DISABLE, node);
		undo_redo->add_do_property(node, property, value);
		undo_redo->add_undo_property(node, property, node->get(property));
		undo_redo->commit_action();
	} else if (method == "scene.save") {
		TarragonGuard::take_refusals();
		TarragonCrash::wrote("wrote " + path);
		editor->save_scene_if_open(path);
		const Vector<TarragonGuard::Refusal> refusals = TarragonGuard::take_refusals();
		for (const TarragonGuard::Refusal &refusal : refusals) {
			_journal("save_refused", refusal.path, refusal.reason);
			if (refusal.path == path) {
				result["refused"] = refusal.reason;
			}
		}
		if (!refusals.is_empty()) {
			_show_refusals(refusals);
		}
		result["saved"] = !result.has("refused");
	} else if (method == "scene.reload") {
		editor->reload_scene(path);
		conflicts.erase(path);
	}

	const int index_now = data.get_edited_scene_from_path(path);
	root = index_now >= 0 ? data.get_edited_scene_root(index_now) : nullptr;
	result["open"] = index_now >= 0;
	result["unsaved"] = index_now >= 0 && editor->is_scene_unsaved(index_now);
	result["stale"] = TarragonGuard::is_stale(path);
	result["conflict"] = conflicts.has(path);
	if (root && p_request.params.has("property")) {
		Node *node = root->get_node_or_null(NodePath(String(p_request.params.get("node", "."))));
		if (node) {
			String text;
			VariantWriter::write_to_string(node->get(String(p_request.params["property"])), text);
			result["text"] = text;
		}
	}
	server.reply(p_request.client, p_request.id, result, result.has("refused") ? TarragonServer::EXIT_PROJECT_ERRORS : TarragonServer::EXIT_OK);
}

void TarragonOwner::_debug_command(const TarragonServer::Request &p_request) {
	const String title = p_request.params.get("title", "Tarragon");
	const String text = p_request.params.get("text", "");
	if (String(p_request.params.get("kind", "message")) == "window") {
		// A dialog of the kind an editor plugin opens on its own.
		AcceptDialog *dialog = memnew(AcceptDialog);
		dialog->set_title(title);
		dialog->set_text(text);
		EditorInterface::get_singleton()->get_base_control()->add_child(dialog);
		dialog->popup_centered();
		if (!dialog->is_visible()) {
			dialog->queue_free();
		}
	} else {
		EditorNode::get_singleton()->show_warning(text, title);
	}
	Dictionary result;
	result["shown"] = true;
	server.reply(p_request.client, p_request.id, result);
}
