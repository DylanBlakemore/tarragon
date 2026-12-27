/**************************************************************************/
/*  tarragon_owner_restart.cpp                                            */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 9: files that only a new process can take up.
//
// An editor plugin runs its setup once, and a native library stays loaded. When a
// plugin, a script it uses or a library changes, the old version goes on running.
// A headless owner with nothing in hand makes way for another as soon as a command
// comes in, before it scans, so that a changed importer imports the files that
// changed with it. An owner that cannot do that says so in the sync.
//
// The scripts of a plugin are the ones it reaches inside its own folder, and tool
// scripts elsewhere that one of those preloads or extends. Other tool scripts are
// replaced in place.

#include "tarragon_owner.h"

#include "core/config/project_settings.h"
#include "core/extension/gdextension_library_loader.h"
#include "core/extension/gdextension_manager.h"
#include "core/io/config_file.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/os/os.h"
#include "editor/file_system/editor_file_system.h"

static String _note_path(const String &p_data_dir) {
	return p_data_dir.path_join("restart.json");
}

static Array _enabled_plugins() {
	const Variant enabled = ProjectSettings::get_singleton()->get_setting("editor_plugins/enabled", PackedStringArray());
	Array out = enabled;
	out.sort();
	return out;
}

// The library an extension file names for this engine. Empty when there is none.
static String _library_of(const String &p_extension) {
	Ref<ConfigFile> config;
	config.instantiate();
	if (config->load(p_extension) != OK) {
		return String();
	}
	String library = GDExtensionLibraryLoader::find_extension_library(p_extension, config, [](const String &p_feature) { return OS::get_singleton()->has_feature(p_feature); });
	if (!library.is_empty() && !library.is_resource_file() && !library.is_absolute_path()) {
		library = p_extension.get_base_dir().path_join(library);
	}
	return library;
}

static String _library_stamp(const String &p_extension, const String &p_library) {
	return itos(FileAccess::get_modified_time(p_extension)) + ":" + itos(FileAccess::get_modified_time(p_library));
}

// Runs before the first scan, which adds new extensions to the engine's list.
void TarragonOwner::_read_restart_note() {
	Ref<FileAccess> list = FileAccess::open(GDExtension::get_extension_list_config_file(), FileAccess::READ);
	while (list.is_valid() && !list->eof_reached()) {
		extensions_listed.insert(list->get_line().strip_edges());
	}

	const String path = _note_path(data_dir);
	if (!FileAccess::exists(path)) {
		return;
	}
	const Variant parsed = JSON::parse_string(FileAccess::get_file_as_string(path));
	DirAccess::remove_absolute(path);
	if (parsed.get_type() != Variant::ARRAY) {
		return;
	}
	for (const Variant &item : Array(parsed)) {
		if (item.get_type() != Variant::DICTIONARY) {
			continue;
		}
		Dictionary entry = Dictionary(item).duplicate();
		restarted_for[entry.get("path", "")] = entry.get("stamp", "");
		entry.erase("stamp");
		restarted_report.push_back(entry);
	}
}

// What the plugins of this process consist of, once the first check is over.
void TarragonOwner::_find_plugin_files() {
	plugins_known = true;
	plugins_enabled = _enabled_plugins();

	HashSet<String> folders;
	HashSet<String> found;
	List<String> open;
	const auto inside = [&](const String &p_path) {
		for (const String &folder : folders) {
			if (p_path.begins_with(folder)) {
				return true;
			}
		}
		return false;
	};
	const auto add = [&](const String &p_path) {
		if (!p_path.is_empty() && !found.has(p_path) && FileAccess::exists(p_path)) {
			found.insert(p_path);
			open.push_back(p_path);
		}
	};
	for (const Variant &plugin : plugins_enabled) {
		const String config_path = plugin;
		folders.insert(config_path.get_base_dir() + "/");
	}
	for (const Variant &plugin : plugins_enabled) {
		const String config_path = plugin;
		Ref<ConfigFile> config;
		config.instantiate();
		if (config->load(config_path) == OK) {
			add(config_path);
			add(config_path.get_base_dir().path_join(config->get_value("plugin", "script", "")));
		}
	}
	while (!open.is_empty()) {
		const String path = open.front()->get();
		open.pop_front();
		if (!inside(path)) {
			continue;
		}
		const TarragonIndex::File *file = index.get_file(path);
		if (file) {
			for (const TarragonIndex::Site &site : file->sites) {
				const String used = TarragonIndex::resolve(site);
				const bool loaded = site.role == TarragonIndex::Site::PRELOAD || site.role == TarragonIndex::Site::EXTENDS || site.role == TarragonIndex::Site::EXT_RESOURCE;
				if (inside(used) || (loaded && _language_for(used) && _is_tool_script(used))) {
					add(used);
				}
			}
		}
		const ScriptFacts *facts = script_facts.getptr(path);
		if (facts) {
			for (const String &used : facts->used) {
				if (inside(used)) {
					add(used);
				}
			}
		}
	}
	for (const String &path : found) {
		if (path.get_file() == "plugin.cfg" || _language_for(path)) {
			plugin_files[path] = FileAccess::get_md5(path);
		}
	}
}

void TarragonOwner::_find_needed_restarts() {
	needed_restarts.clear();
	if (!plugins_known || recovery) {
		return;
	}
	const auto need = [&](const String &p_path, const String &p_reason, const String &p_stamp) {
		const String *before = restarted_for.getptr(p_path);
		if (before && *before == p_stamp) {
			return; // This process was started for that. Another start would change nothing.
		}
		NeededRestart needed;
		needed.path = p_path;
		needed.reason = p_reason;
		needed.stamp = p_stamp;
		needed_restarts.push_back(needed);
	};

	Vector<String> same;
	for (const String &path : plugin_files_touched) {
		const String md5 = FileAccess::exists(path) ? FileAccess::get_md5(path) : String();
		if (md5 == plugin_files[path]) {
			same.push_back(path);
		} else {
			need(path, md5.is_empty() ? "An editor plugin that runs used this file, and it is gone." : "An editor plugin that runs uses this file.", md5);
		}
	}
	for (const String &path : same) {
		plugin_files_touched.erase(path);
	}

	const Array enabled = _enabled_plugins();
	if (enabled != plugins_enabled) {
		need("res://project.godot", "Editor plugins were turned on or off.", String::num_uint64(enabled.recursive_hash(0)));
	}

	GDExtensionManager *manager = GDExtensionManager::get_singleton();
	for (const String &path : manager->get_loaded_extensions()) {
		const Ref<GDExtension> extension = manager->get_extension(path);
		if (!path.begins_with("res://") || extension.is_null() || !extension->has_library_changed()) {
			continue;
		}
		const String library = _library_of(path);
		if (library.is_empty() || !FileAccess::exists(library)) {
			continue; // Gone, or about to be written.
		}
		String reason = "This native library is loaded, and the file is a newer one.";
		if (role == ROLE_GUI && extension->is_reloadable()) {
			reason += " It is marked as reloadable, so the window takes the new one when it gets the focus.";
		}
		need(library, reason, _library_stamp(path, library));
	}
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		if (!E.key.has_extension("gdextension") || manager->is_extension_loaded(E.key) || extensions_listed.has(E.key)) {
			continue;
		}
		const String library = _library_of(E.key);
		if (!library.is_empty() && FileAccess::exists(library)) {
			need(E.key, "This extension is new, and can only be loaded as the engine starts.", _library_stamp(E.key, library));
		}
	}
}

// Why this process cannot make way now. Empty when it can.
String TarragonOwner::_restart_blocker() const {
	if (role == ROLE_GUI) {
		return "The editor window keeps what it has loaded until it is closed and opened again.";
	}
	for (const KeyValue<String, Run> &E : runs) {
		if (E.value.state != "done" && E.value.kind == "run") {
			return vformat("Run %s (%s) belongs to this owner and is not over. The first command after it restarts the owner.", E.value.id, E.value.target);
		}
	}
	if (!run_waiters.is_empty() || !test_requests.is_empty()) {
		return "Tests or a preview are running. The first command after them restarts the owner.";
	}
	if (!tree_checks.is_empty()) {
		return "A commit is being checked. The first command after it restarts the owner.";
	}
	if (!bake_jobs.is_empty() || !export_checks.is_empty()) {
		return "A bake or an export is under way. The first command after it restarts the owner.";
	}
	for (const PendingSync &sync : pending) {
		if (sync.op_done) {
			return vformat("\"%s\" is being finished. The next command restarts the owner.", sync.op);
		}
	}
	return String();
}

void TarragonOwner::_make_way() {
	Array note;
	String names;
	for (const NeededRestart &needed : needed_restarts) {
		Dictionary entry;
		entry["path"] = needed.path;
		entry["reason"] = needed.reason;
		entry["stamp"] = needed.stamp;
		note.push_back(entry);
		names += (names.is_empty() ? "" : ", ") + needed.path;
	}
	Ref<FileAccess> file = FileAccess::open(_note_path(data_dir), FileAccess::WRITE);
	if (file.is_valid()) {
		file->store_string(JSON::stringify(note, "\t") + "\n");
	}
	print_line("tarragon: making way for a new owner, which loads " + names + ".");
	restart_expected = true;
	quit_countdown = 0;
}

// True when this process is making way, and nothing else is to be started.
bool TarragonOwner::_restart_if_needed() {
	if (restart_expected) {
		return true;
	}
	_find_needed_restarts();
	if (role != ROLE_HEADLESS || needed_restarts.is_empty() || !_restart_blocker().is_empty()) {
		return false;
	}
	_make_way();
	return true;
}

Array TarragonOwner::_needed_restarts_report() const {
	Array out;
	for (const NeededRestart &needed : needed_restarts) {
		Dictionary entry;
		entry["path"] = needed.path;
		entry["reason"] = needed.reason;
		out.push_back(entry);
	}
	return out;
}

void TarragonOwner::_append_restarts(Dictionary &r_result) {
	if (!needed_restarts.is_empty()) {
		r_result["restart_needed"] = _needed_restarts_report();
		const String blocker = _restart_blocker();
		r_result["restart"] = blocker.is_empty() ? String("The next command restarts the owner.") : blocker;
	}
	if (!restarted_report.is_empty()) {
		r_result["restarted_for"] = restarted_report;
	}
}
