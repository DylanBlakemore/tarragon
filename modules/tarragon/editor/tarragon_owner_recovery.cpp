/**************************************************************************/
/*  tarragon_owner_recovery.cpp                                           */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Stage 4c: crashes and recovery mode.
//
// When an owner crashes while it starts, the tarragon client writes
// .godot/tarragon/recovery.json and starts the next one with --recovery-mode, which
// leaves out tool scripts, editor plugins and extensions. That owner adds a digest
// of every file that can run inside the editor. Once one of them changes it quits,
// and the client starts a normal owner in its place.

#include "tarragon_owner.h"

#include "tarragon_crash.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/tarragon_hooks.h"
#include "core/os/os.h"
#include "editor/file_system/editor_file_system.h"

#include <cstdio>
#include <cstdlib>

// The project is taken to have started well this long after it settled. The editor
// window restores its scenes after the first scan.
static const uint64_t SETTLED_MSEC = 2000;

static const char *LEAVE_TEXT = "Fix the cause and run any command: the engine starts normally once project.godot, an extension, a plugin or a script that runs in the editor has changed. \"tarragon stop\" makes the next command try a normal start as it is.";

static Dictionary _read_dictionary(const String &p_path) {
	if (!FileAccess::exists(p_path)) {
		return Dictionary();
	}
	const Variant parsed = JSON::parse_string(FileAccess::get_file_as_string(p_path));
	return parsed.get_type() == Variant::DICTIONARY ? Dictionary(parsed) : Dictionary();
}

// Runs before this process has written anything but its lock.
void TarragonOwner::_begin_recovery() {
	recovery = Engine::get_singleton()->is_recovery_mode_hint();
	recovery_path = data_dir.path_join("recovery.json");
	if (!recovery) {
		return;
	}
	recovery_info = _read_dictionary(recovery_path);
	if (!TarragonHooks::unattended) {
		return; // Somebody chose recovery mode for a window of their own.
	}
	const Dictionary files = recovery_info.get("files", Dictionary());
	for (const KeyValue<Variant, Variant> &E : files) {
		const String path = E.key;
		if (!FileAccess::exists(path) || FileAccess::get_md5(path) != String(E.value)) {
			OS::get_singleton()->printerr("tarragon: %s changed since the crash. A normal start is due.\n", path.utf8().get_data());
			DirAccess::remove_absolute(recovery_path);
			fflush(stderr);
			std::_Exit(TarragonServer::EXIT_START_NORMALLY);
		}
	}
}

// What every answer carries while the engine is in recovery mode.
Dictionary TarragonOwner::_recovery_notice() const {
	Dictionary notice;
	notice["reason"] = recovery_info.get("reason", "The engine was started with --recovery-mode.");
	if (recovery_info.has("exit")) {
		notice["exit"] = recovery_info["exit"];
	}
	notice["off"] = "Tool scripts, editor plugins and extensions are off. Errors about types they define can come from that.";
	notice["leave"] = role == ROLE_GUI ? String("Fix the cause, then close the window and open it again.") : String(LEAVE_TEXT);
	if (recovery_info.has("log")) {
		notice["log"] = recovery_info["log"];
	}
	return notice;
}

bool TarragonOwner::_is_tool_script(const String &p_path) {
	const bool *known = tool_scripts.getptr(p_path);
	if (known) {
		return *known;
	}
	const String source = FileAccess::get_file_as_string(p_path);
	bool tool = false;
	if (p_path.has_extension("cs")) {
		tool = source.contains("[Tool");
	} else {
		for (const String &line : source.split("\n")) {
			if (line.strip_edges().begins_with("@tool")) {
				tool = true;
				break;
			}
		}
	}
	tool_scripts[p_path] = tool;
	return tool;
}

// Every file that can take part in the editor's start: the project settings,
// extensions, plugins, tool scripts, and whatever those use.
Dictionary TarragonOwner::_editor_files() {
	HashSet<String> found;
	List<String> open;
	const auto add = [&](const String &p_path) {
		if (!found.has(p_path) && FileAccess::exists(p_path)) {
			found.insert(p_path);
			open.push_back(p_path);
		}
	};
	add("res://project.godot");
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		if (E.key.get_file() == "plugin.cfg" || E.key.has_extension("gdextension") || (_language_for(E.key) && _is_tool_script(E.key))) {
			add(E.key);
		}
	}
	while (!open.is_empty()) {
		const String path = open.front()->get();
		open.pop_front();
		if (path == "res://project.godot") {
			continue; // It names the whole game. Its own content is what counts.
		}
		const TarragonIndex::File *file = index.get_file(path);
		if (file) {
			for (const TarragonIndex::Site &site : file->sites) {
				add(TarragonIndex::resolve(site));
			}
		}
		const ScriptFacts *facts = script_facts.getptr(path);
		if (facts) {
			for (const String &used : facts->used) {
				add(used);
			}
		}
	}

	Vector<String> order;
	for (const String &path : found) {
		order.push_back(path);
	}
	order.sort();
	Dictionary out;
	for (const String &path : order) {
		const String *known = editor_file_md5.getptr(path);
		if (!known) {
			editor_file_md5[path] = FileAccess::get_md5(path);
			known = editor_file_md5.getptr(path);
		}
		out[path] = *known;
	}
	return out;
}

// A digest of what a file uses, near and far.
String TarragonOwner::_uses_digest(const String &p_path, uint64_t &r_newest) const {
	r_newest = 0;
	HashSet<String> found;
	List<String> open;
	open.push_back(p_path);
	found.insert(p_path);
	while (!open.is_empty()) {
		const String path = open.front()->get();
		open.pop_front();
		const TarragonIndex::File *file = index.get_file(path);
		if (!file) {
			continue;
		}
		for (const TarragonIndex::Site &site : file->sites) {
			const String used = TarragonIndex::resolve(site);
			if (!found.has(used) && FileAccess::exists(used)) {
				found.insert(used);
				open.push_back(used);
			}
		}
	}
	found.erase(p_path);
	if (FileAccess::exists(p_path + ".import")) {
		// The options an asset is imported with. The engine writes the rest of the
		// file itself, so only the options count.
		found.insert(p_path + ".import");
	}
	Vector<String> order;
	for (const String &path : found) {
		order.push_back(path);
	}
	order.sort();
	String all;
	for (const String &path : order) {
		if (path == p_path + ".import") {
			const String options = FileAccess::get_file_as_string(path);
			const int params = options.find("[params]");
			all += params >= 0 ? options.substr(params).md5_text() : String();
		} else {
			all += path + FileAccess::get_md5(path);
			r_newest = MAX(r_newest, FileAccess::get_modified_time(path));
		}
	}
	return all.md5_text();
}

// Files that crashed the engine get another chance once something they use is
// different.
void TarragonOwner::_release_skips() {
	for (const TarragonCrash::Skip &skip : TarragonCrash::get_skips()) {
		uint64_t newest = 0;
		const String uses = _uses_digest(skip.path, newest);
		if (TarragonCrash::release_if_changed(skip, uses, newest)) {
			_mark_dirty(skip.path);
		}
	}
}

void TarragonOwner::_retry_skips() {
	for (const TarragonCrash::Skip &skip : TarragonCrash::get_skips()) {
		_mark_dirty(skip.path);
	}
	TarragonCrash::release_all();
}

void TarragonOwner::_append_crash_errors(Array &r_errors) const {
	for (const TarragonCrash::Skip &skip : TarragonCrash::get_skips()) {
		Dictionary item;
		item["kind"] = "crash";
		item["path"] = skip.path;
		item["line"] = -1;
		item["column"] = -1;
		item["message"] = skip.message;
		r_errors.push_back(item);
	}
}

void TarragonOwner::_after_scan_recovery() {
	for (const String &path : inflight_paths) {
		tool_scripts.erase(path);
		editor_file_md5.erase(path);
	}
	_release_skips();
	recovery_look = true;
	if (inflight_blind) {
		for (const KeyValue<String, String> &E : plugin_files) {
			plugin_files_touched.insert(E.key);
		}
	}
}

// Each frame, before the waiting syncs are answered.
void TarragonOwner::_process_recovery() {
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	const bool settled = first_scan_done && !scan_in_flight && !efs->is_scanning() && !efs->is_importing() && validate_queue.is_empty();
	if (!settled) {
		settled_msec = 0;
		return;
	}
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	if (settled_msec == 0) {
		settled_msec = now;
	}

	if (!recovery) {
		if (!start_confirmed && now - settled_msec >= SETTLED_MSEC) {
			start_confirmed = true;
			if (FileAccess::exists(recovery_path)) {
				DirAccess::remove_absolute(recovery_path);
			}
		}
		if (!plugins_known) {
			_find_plugin_files();
		}
		if (recovery_look) {
			recovery_look = false;
			if (pending.is_empty()) {
				_find_needed_restarts(); // Whoever asks next gets the restart.
			} else {
				_restart_if_needed();
			}
		}
		return;
	}

	if (recovery_look) {
		recovery_look = false;
		const Dictionary files = _editor_files();
		if (recovery_files.is_empty()) {
			recovery_files = files;
			if (!recovery_info.is_empty()) {
				recovery_info["files"] = files;
				Ref<FileAccess> file = FileAccess::open(recovery_path, FileAccess::WRITE);
				if (file.is_valid()) {
					file->store_string(JSON::stringify(recovery_info, "\t") + "\n");
				}
			}
		} else if (role == ROLE_HEADLESS && files != recovery_files) {
			leave_recovery = true;
		}
	}
	if (!leave_recovery || restart_expected) {
		return;
	}
	for (const KeyValue<String, Run> &E : runs) {
		if (E.value.state != "done" && E.value.kind == "run") {
			return; // It would end with this process.
		}
	}
	if (!run_waiters.is_empty() || !test_requests.is_empty()) {
		return;
	}
	for (const PendingSync &sync : pending) {
		if (sync.op_done) {
			return; // Its answer still has to go out.
		}
	}
	print_line("tarragon: a file that runs in the editor changed. Making way for a normal start.");
	DirAccess::remove_absolute(recovery_path);
	restart_expected = true;
	quit_countdown = 0;
}

// Tells a client that its request was never started and is to be sent to the owner
// that comes next.
void TarragonOwner::_send_again(uint64_t p_client, const Variant &p_id) {
	server.reply_error(p_client, p_id, TarragonServer::RPC_RESTARTING, handing_over ? "The owner is making way for an editor window. Send the request again." : "The owner is making way for a new one. Send the request again.", TarragonServer::EXIT_UNAVAILABLE);
}
