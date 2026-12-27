/**************************************************************************/
/*  tarragon_owner.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_owner.h"

#include "tarragon_import_store.h"
#include "tarragon_tables_dock.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/io/tarragon_hooks.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/object/editor_language.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "core/variant/variant_parser.h"
#include "editor/docks/editor_dock_manager.h"
#include "editor/docks/filesystem_dock.h"
#include "editor/editor_node.h"
#include "editor/file_system/editor_file_system.h"
#include "main/main.h"
#include "scene/gui/tree.h"
#include "scene/main/scene_tree.h"
#include "servers/display/display_server.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

// Quiet time after the last file event before an unrequested scan starts, and the
// longest a steady stream of events may postpone it.
static const uint64_t DEBOUNCE_MSEC = 60;
static const uint64_t MAX_DEBOUNCE_MSEC = 400;
// How long a sync waits for its flush marker to come back from the watcher.
static const uint64_t FLUSH_TIMEOUT_MSEC = 2000;
static const uint64_t DEFAULT_SYNC_TIMEOUT_MSEC = 10 * 60 * 1000;
// Scan interval when the platform has no native watcher.
static const uint64_t POLL_INTERVAL_MSEC = 1000;
// Script validation time per frame, so the server stays responsive during a check.
static const uint64_t VALIDATE_BUDGET_USEC = 8000;
static const uint64_t VALIDATE_BUDGET_WAITING_USEC = 100000;
static const int JOURNAL_MAX = 20000;
static const int ENGINE_ERRORS_SHOWN = 50;
static const int WARNINGS_SHOWN = 500;

static const char *FLUSH_PREFIX = ".godot/tarragon/flush-";

// Held until the process ends. The editor still writes under .godot/ while it
// shuts down, after this plugin is gone, so the lock must outlive the plugin.
static TarragonProjectLock process_lock;

#ifdef WINDOWS_ENABLED
// Declared here to keep <windows.h> and its macros out of this file.
extern "C" __declspec(dllimport) int __stdcall FreeConsole();
#endif

static uint64_t _now_msec() {
	return OS::get_singleton()->get_ticks_msec();
}

/* Ownership */

TarragonOwner::TarragonOwner() {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	root_dir = ps->get_resource_path().trim_suffix("/");
	data_dir = ps->globalize_path(ps->get_project_data_path()).path_join("tarragon");
	DirAccess::make_dir_recursive_absolute(data_dir);

	if (Main::is_cmdline_tool()) {
		role = ROLE_TOOL;
	} else if (DisplayServer::get_singleton()->window_can_draw()) {
		role = ROLE_GUI;
	} else {
		role = ROLE_HEADLESS;
	}

	if (!_acquire_or_take_over()) {
		_refuse(_read_endpoint());
	}

	if (role != ROLE_TOOL) {
		_begin_recovery();
		_read_restart_note();
	}
	TarragonGuard::install();

	if (role != ROLE_TOOL) {
		_start_serving();
	}
	if (role == ROLE_GUI) {
		tables_dock = memnew(TarragonTablesDock(this));
		EditorDockManager::get_singleton()->add_dock(tables_dock);
	}
}

void TarragonOwner::call_local(const String &p_method, const Dictionary &p_params, const Callable &p_then) {
	server.call_local(p_method, p_params, p_then);
}

TarragonOwner::~TarragonOwner() {
	_shutdown();
}

bool TarragonOwner::_acquire_or_take_over() {
	const String lock_path = data_dir.path_join("owner.lock");
	if (process_lock.acquire(lock_path)) {
		return true;
	}
	if (role != ROLE_GUI) {
		return false;
	}

	// The editor window takes over from a headless owner. The headless owner
	// answers "busy" while a scan is running, so keep asking for a while.
	const uint64_t deadline = _now_msec() + 20000;
	while (_now_msec() < deadline) {
		const Dictionary endpoint = _read_endpoint();
		if (String(endpoint.get("mode", "")) == "gui") {
			return false; // Another editor window owns the project.
		}
		if (endpoint.has("port")) {
			_blocking_request(endpoint["port"], endpoint.get("token", ""), "handover", 2000);
		}
		OS::get_singleton()->delay_usec(150 * 1000);
		if (process_lock.acquire(lock_path)) {
			return true;
		}
	}
	return false;
}

void TarragonOwner::_refuse(const Dictionary &p_endpoint) {
	String who = "another process";
	if (p_endpoint.has("pid")) {
		who = vformat("process %d (%s)", int(p_endpoint["pid"]), String(p_endpoint.get("mode", "unknown")));
	}
	const String message = vformat("tarragon: this project is owned by %s. One process at a time may own a project's .godot folder. Use the \"tarragon\" client to work with the project, or stop the owner with \"tarragon stop\".", who);
	OS::get_singleton()->printerr("%s\n", message.utf8().get_data());
	if (role == ROLE_GUI) {
		OS::get_singleton()->alert(message, "Tarragon");
	}
	_err_flush_stdout();
	fflush(stdout);
	fflush(stderr);
	// Nothing under .godot/ has been written by this process yet. Leave at once,
	// without running the editor's shutdown, which would write there.
	std::_Exit(TarragonServer::EXIT_UNAVAILABLE);
}

void TarragonOwner::_start_serving() {
	uint8_t bytes[16];
	OS::get_singleton()->get_entropy(bytes, sizeof(bytes));
	token = String::hex_encode_buffer(bytes, sizeof(bytes));

	_forget_git_environment();
	_register_tools();
	if (server.listen(token) != OK) {
		ERR_PRINT("tarragon: could not open a loopback port. The tarragon client will not reach this process.");
		return;
	}

	TarragonCrash::begin(data_dir, role == ROLE_GUI ? "gui" : "headless", recovery, last_crash);
	if (!last_crash.is_empty()) {
		_journal("crash", last_crash.get("path", ""), last_crash.get("message", ""));
		print_line("tarragon: " + String(last_crash["message"]));
	}
	if (recovery) {
		server.set_recovery_notice(_recovery_notice());
	}

	Dictionary static_status;
	static_status["pid"] = OS::get_singleton()->get_process_id();
	static_status["mode"] = role == ROLE_GUI ? "gui" : "headless";
	static_status["project"] = root_dir;
	static_status["port"] = server.get_port();
	static_status["engine"] = Engine::get_singleton()->get_version_info().get("string", "");
	server.set_static_status(static_status);

	if (watcher.start(root_dir) != OK) {
		print_line("tarragon: no native file watcher here, polling once a second instead.");
	}

	error_handler.errfunc = _error_handler;
	error_handler.userdata = this;
	add_error_handler(&error_handler);

#ifdef WINDOWS_ENABLED
	// The engine attaches to the console of the process that started it. An owner
	// started by the tarragon client must outlive that terminal.
	if (role == ROLE_HEADLESS && OS::get_singleton()->has_environment("TARRAGON_DETACHED")) {
		FreeConsole();
	}
#endif

	// A headless owner has nobody to answer a dialog. The editor window keeps
	// its dialogs and lets the owner deal with files that change on disk.
	serving_owner = this;
	TarragonGuard::set_unattended(role == ROLE_HEADLESS);
	TarragonHooks::scan_identity = _hook_scan_identity;
	_read_ignored_folders(true);
	TarragonHooks::skip_folder = _hook_skip_folder;
	if (role == ROLE_GUI) {
		TarragonHooks::editor_external_changes = _hook_external_changes;
	}

	_write_endpoint();
	serving = true;
	set_process(true);
	print_line(vformat("tarragon: owner pid %d serving on 127.0.0.1:%d (%s).", OS::get_singleton()->get_process_id(), server.get_port(), role == ROLE_GUI ? "gui" : "headless"));
}

void TarragonOwner::_shutdown() {
	if (!serving) {
		return;
	}
	serving = false;
	set_process(false);

	_stop_bakes();
	for (const ExportCheck &check : export_checks) {
		OS::get_singleton()->kill(check.pid);
		server.reply_error(check.client, check.id, TarragonServer::RPC_REFUSED, "The owner is shutting down. The export was written and not checked.", TarragonServer::EXIT_UNAVAILABLE);
	}
	export_checks.clear();
	_stop_all_runs();
	remove_error_handler(&error_handler);
	watcher.stop();
	if (serving_owner == this) {
		serving_owner = nullptr;
		TarragonHooks::editor_external_changes = nullptr;
		TarragonHooks::scan_identity = nullptr;
		TarragonHooks::skip_folder = nullptr;
	}

	for (const PendingSync &sync : pending) {
		if (sync.op_wrote) {
			server.reply_error(sync.client, sync.id, TarragonServer::RPC_REFUSED, vformat("\"%s\" was carried out. The owner is shutting down before it could check the project. Run sync for the errors.", sync.op), TarragonServer::EXIT_UNAVAILABLE);
		} else if (restart_expected) {
			_send_again(sync.client, sync.id);
		} else {
			server.reply_error(sync.client, sync.id, TarragonServer::RPC_REFUSED, "The owner is shutting down.", TarragonServer::EXIT_UNAVAILABLE);
		}
	}
	pending.clear();
	server.stop();

	const String endpoint_path = data_dir.path_join("endpoint.json");
	if (FileAccess::exists(endpoint_path)) {
		DirAccess::remove_absolute(endpoint_path);
	}
	TarragonCrash::end();
}

void TarragonOwner::_write_endpoint() {
	Dictionary endpoint;
	endpoint["pid"] = OS::get_singleton()->get_process_id();
	endpoint["port"] = server.get_port();
	endpoint["token"] = token;
	endpoint["mode"] = role == ROLE_GUI ? "gui" : "headless";
	endpoint["project"] = root_dir;
	endpoint["engine"] = Engine::get_singleton()->get_version_info().get("string", "");

	Ref<FileAccess> file = FileAccess::open(data_dir.path_join("endpoint.json"), FileAccess::WRITE);
	ERR_FAIL_COND_MSG(file.is_null(), "tarragon: could not write .godot/tarragon/endpoint.json.");
	file->store_string(JSON::stringify(endpoint, "", false) + "\n");
}

Dictionary TarragonOwner::_read_endpoint() const {
	const String path = data_dir.path_join("endpoint.json");
	if (!FileAccess::exists(path)) {
		return Dictionary();
	}
	Error err = OK;
	const String text = FileAccess::get_file_as_string(path, &err);
	JSON json;
	if (err != OK || json.parse(text) != OK || json.get_data().get_type() != Variant::DICTIONARY) {
		return Dictionary();
	}
	return json.get_data();
}

Dictionary TarragonOwner::_blocking_request(int p_port, const String &p_token, const String &p_method, uint64_t p_timeout_msec) const {
	Ref<StreamPeerTCP> peer;
	peer.instantiate();
	if (peer->connect_to_host(IPAddress("127.0.0.1"), p_port) != OK) {
		return Dictionary();
	}

	const uint64_t deadline = _now_msec() + p_timeout_msec;
	while (true) {
		peer->poll();
		if (peer->get_status() != StreamPeerTCP::STATUS_CONNECTING || _now_msec() >= deadline) {
			break;
		}
		OS::get_singleton()->delay_usec(2000);
	}
	if (peer->get_status() != StreamPeerTCP::STATUS_CONNECTED) {
		return Dictionary();
	}

	Dictionary hello;
	hello["tarragon"] = 1;
	hello["token"] = p_token;
	Dictionary request;
	request["jsonrpc"] = "2.0";
	request["id"] = 1;
	request["method"] = p_method;
	const CharString out = (JSON::stringify(hello, "", false) + "\n" + JSON::stringify(request, "", false) + "\n").utf8();
	if (peer->put_data((const uint8_t *)out.get_data(), out.length()) != OK) {
		return Dictionary();
	}

	// Two lines come back: the hello reply, then the response.
	Vector<uint8_t> received;
	int newlines = 0;
	while (newlines < 2 && _now_msec() < deadline) {
		peer->poll();
		if (peer->get_status() != StreamPeerTCP::STATUS_CONNECTED) {
			break;
		}
		const int available = peer->get_available_bytes();
		if (available > 0) {
			const int old_size = received.size();
			received.resize(old_size + available);
			int got = 0;
			peer->get_partial_data(received.ptrw() + old_size, available, got);
			received.resize(old_size + got);
			newlines = 0;
			for (const uint8_t byte : received) {
				if (byte == '\n') {
					newlines++;
				}
			}
		} else {
			OS::get_singleton()->delay_usec(2000);
		}
	}
	peer->disconnect_from_host();
	if (newlines < 2) {
		return Dictionary();
	}

	const PackedStringArray lines = String::utf8((const char *)received.ptr(), received.size()).split("\n", false);
	JSON json;
	if (lines.size() < 2 || json.parse(lines[1]) != OK || json.get_data().get_type() != Variant::DICTIONARY) {
		return Dictionary();
	}
	const Dictionary response = json.get_data();
	const Variant result = response.get("result", Dictionary());
	return result.get_type() == Variant::DICTIONARY ? Dictionary(result) : Dictionary();
}

/* Journal */

void TarragonOwner::_journal(const String &p_kind, const String &p_path, const String &p_detail, const String &p_file) {
	JournalEntry entry;
	entry.seq = next_seq++;
	entry.kind = p_kind;
	entry.path = p_path;
	entry.detail = p_detail;
	entry.file = p_file;
	journal.push_back(entry);
	if (journal.size() > JOURNAL_MAX) {
		journal = journal.slice(JOURNAL_MAX / 2);
	}
}

void TarragonOwner::_error_handler(void *p_self, const char *p_func, const char *p_file, int p_line, const char *p_error, const char *p_errorexp, bool p_editor_notify, ErrorHandlerType p_type) {
	// Runs on whichever thread reported the error, inside the error printer. It
	// must not report an error itself.
	TarragonOwner *self = static_cast<TarragonOwner *>(p_self);
	JournalEntry entry;
	entry.kind = p_type == ERR_HANDLER_WARNING ? "engine_warning" : "engine_error";
	entry.path = String::utf8(p_file) + ":" + itos(p_line);
	entry.detail = (p_errorexp && p_errorexp[0]) ? String::utf8(p_errorexp) : String::utf8(p_error);
	entry.file = TarragonCrash::current_file();

	MutexLock lock(self->staged_mutex);
	if (self->staged_errors.size() < 2000) {
		self->staged_errors.push_back(entry);
	}
}

void TarragonOwner::_drain_staged_errors() {
	Vector<JournalEntry> staged;
	{
		MutexLock lock(staged_mutex);
		staged = staged_errors;
		staged_errors.clear();
	}
	for (const JournalEntry &entry : staged) {
		_journal(entry.kind, entry.path, entry.detail, entry.file);
	}
}

/* Watching and scanning */

void TarragonOwner::_drain_watcher() {
	Vector<String> paths;
	bool overflowed = false;
	watcher.drain(paths, overflowed);
	const uint64_t now = _now_msec();

	for (const String &path : paths) {
		if (path.begins_with(FLUSH_PREFIX)) {
			const uint64_t flush_id = path.trim_prefix(FLUSH_PREFIX).to_int();
			for (PendingSync &sync : pending) {
				if (sync.flush_id == flush_id && !sync.flushed) {
					sync.flushed = true;
					const String marker = data_dir.path_join("flush-" + itos(flush_id));
					if (FileAccess::exists(marker)) {
						DirAccess::remove_absolute(marker);
					}
				}
			}
			continue;
		}

		// The scanner ignores every file and folder whose name starts with a dot
		// (.godot, .git, editor temp files), so their events mean nothing to it.
		bool hidden = false;
		for (const String &part : path.split("/")) {
			if (part.begins_with(".")) {
				hidden = true;
				break;
			}
		}
		// Programs that save through a temporary file leave short-lived names behind.
		if (hidden || path.to_lower().ends_with(".tmp") || path.ends_with("~")) {
			continue;
		}

		if (path.ends_with(".import") || path.ends_with(".uid")) {
			pending_sidecars.insert("res://" + path);
		} else if (_is_own_write("res://" + path)) {
			continue;
		} else {
			_mark_dirty("res://" + path);
		}
	}

	if (overflowed) {
		// Events were dropped, flush markers possibly among them. A scan of the
		// whole tree by timestamp covers whatever was lost.
		for (PendingSync &sync : pending) {
			if (!sync.flushed) {
				sync.flushed = true;
				sync.full_scan = true;
			}
		}
		dirty_overflow = true;
		last_event_msec = now;
		if (first_event_msec == 0) {
			first_event_msec = now;
		}
	}
}

void TarragonOwner::_mark_dirty(const String &p_path) {
	const uint64_t now = _now_msec();
	dirty_paths.insert(p_path);
	if (plugin_files.has(p_path)) {
		plugin_files_touched.insert(p_path);
	}
	last_event_msec = now;
	if (first_event_msec == 0) {
		first_event_msec = now;
	}
}

void TarragonOwner::_classify_sidecars() {
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	for (const String &sidecar : pending_sidecars) {
		const String source = sidecar.get_basename();
		bool own_write = false;
		if (sidecar.ends_with(".import")) {
			const String *known = import_md5.getptr(source);
			own_write = known && FileAccess::exists(sidecar) && FileAccess::get_md5(sidecar) == *known;
		} else {
			const ResourceUID::ID uid = efs->get_file_uid(source);
			if (uid != ResourceUID::INVALID_ID && FileAccess::exists(sidecar)) {
				own_write = FileAccess::get_file_as_string(sidecar).strip_edges() == ResourceUID::get_singleton()->id_to_text(uid);
			}
		}
		if (!own_write) {
			_mark_dirty(sidecar);
		}
	}
	pending_sidecars.clear();
}

void TarragonOwner::_schedule() {
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	const bool efs_idle = !efs->is_scanning() && !efs->is_importing();
	const uint64_t now = _now_msec();

	if (!first_scan_done) {
		if (efs->doing_first_scan() || !efs_idle) {
			return;
		}
		// The editor's own first scan has finished. Everything it registered is new.
		first_scan_done = true;
		first_scan_msec = now;
		_update_classes();
		// A new owner knows nothing about the scripts yet. Validate them all once,
		// so that the first sync can say whether the project has errors.
		_queue_all_scripts();
		const uint64_t index_started = _now_msec();
		index.refresh();
		index_msec = _now_msec() - index_started;
		_find_unused_imports();
		TarragonCrash::set_phase("serving");
		_release_skips();
	}

	if (scan_in_flight) {
		if (!scan_finished_signal || !efs_idle) {
			return;
		}
		_finish_scan();
	}

	if (!efs_idle) {
		return;
	}
	_classify_sidecars();

	const bool native = watcher.is_running() && !watcher.has_failed();

	bool asked = false; // A command that was waiting for the watcher can go on.
	for (PendingSync &sync : pending) {
		if (sync.resolved) {
			continue;
		}
		if (!sync.flushed) {
			if (!native) {
				sync.flushed = true;
				sync.full_scan = true;
			} else if (now >= sync.flush_deadline_msec) {
				sync.flushed = true;
				sync.full_scan = true;
				sync.watcher_timed_out = true;
			} else {
				continue;
			}
		}
		if (sync.full_scan || !dirty_paths.is_empty() || dirty_overflow) {
			if (requested_gen == inflight_gen) {
				requested_gen++;
			}
			sync.needs_gen = requested_gen;
		} else {
			// Nothing changed since the last completed scan.
			sync.needs_gen = completed_gen;
		}
		sync.resolved = true;
		asked = true;
	}
	if (asked && _restart_if_needed()) {
		return;
	}

	// Changes nobody asked about still get applied, after a short quiet period.
	if (requested_gen == inflight_gen) {
		const bool has_changes = !dirty_paths.is_empty() || dirty_overflow;
		if (has_changes && (now - last_event_msec >= DEBOUNCE_MSEC || now - first_event_msec >= MAX_DEBOUNCE_MSEC)) {
			requested_gen++;
		} else if (!native && now - last_poll_scan_msec >= POLL_INTERVAL_MSEC) {
			last_poll_scan_msec = now;
			requested_gen++;
		}
	}

	if (requested_gen > inflight_gen && efs_idle) {
		if (role == ROLE_HEADLESS && !plugin_files_touched.is_empty()) {
			bool ready = false; // A command that has only just come in still waits for the watcher.
			for (const PendingSync &sync : pending) {
				ready = ready || sync.resolved;
			}
			if (ready) {
				if (_restart_if_needed()) {
					return;
				}
			} else {
				_find_needed_restarts();
				if (!needed_restarts.is_empty() && _restart_blocker().is_empty()) {
					return; // The next command restarts the owner. A scan before that would import with the old plugin.
				}
			}
		}
		_start_scan();
	}
}

void TarragonOwner::_start_scan() {
	scan_gone.clear();
	scan_fresh.clear();
	scan_missing.clear();
	scan_wait_left = 200;
	_refresh_ignored_folders();
	watcher.record(true); // Before the look at the files below, so that nothing falls between.
	_adopt_sidecars();

	Vector<String> paths;
	for (const String &path : dirty_paths) {
		paths.push_back(path);
		if (!FileAccess::exists(path)) {
			scan_missing.insert(path);
		}
	}
	EditorFileSystem::get_singleton()->tarragon_mark_dirty(paths);

	inflight_paths = dirty_paths;
	inflight_blind = dirty_overflow || !watcher.is_running() || watcher.has_failed();
	for (const PendingSync &sync : pending) {
		inflight_blind = inflight_blind || (sync.full_scan && sync.resolved && sync.needs_gen == requested_gen);
	}
	dirty_paths.clear();
	dirty_overflow = false;
	first_event_msec = 0;

	inflight_gen = requested_gen;
	scan_in_flight = true;
	scan_finished_signal = false;
	scans_run++;
	EditorFileSystem::get_singleton()->scan_changes();
}

void TarragonOwner::_on_sources_changed(bool p_exist) {
	scan_finished_signal = true;
}

void TarragonOwner::_on_resources_reimported(const Vector<String> &p_resources) {
	for (const String &path : p_resources) {
		if (TarragonCrash::is_skipped(path, "import")) {
			continue;
		}
		_journal("imported", path);
		file_changes++;
		changed_since_checks.insert(path);
		reload_resources.insert(path); // For the runs that are live.
		const String sidecar = path + ".import";
		if (FileAccess::exists(sidecar)) {
			import_md5[path] = FileAccess::get_md5(sidecar);
		}
	}
}

void TarragonOwner::_finish_scan() {
	scan_in_flight = false;
	completed_gen = inflight_gen;
	watcher.record(false);
	notices.clear();
	if (inflight_blind) {
		_find_unreported_scripts();
		checks_outdated = true;
	}
	for (const String &path : inflight_paths) {
		if (path == "res://project.godot" || path.has_extension("gdextension")) {
			checks_outdated = true;
		} else if (!DirAccess::exists(path) && !(TarragonScriptCheck::handles(path) && FileAccess::exists(path))) {
			changed_since_checks.insert(path); // _validate() decides about scripts.
		}
	}

	// Before anything is loaded or checked again with the help of an old version.
	for (const String &path : inflight_paths) {
		if (TarragonScriptCheck::handles(path)) {
			script_check.forget(path);
		}
	}

	bool only_plain = !inflight_paths.is_empty();
	for (const String &path : inflight_paths) {
		only_plain = only_plain && (DirAccess::exists(path) || _is_plain_write(path));
	}

	HashSet<String> changed_resources;
	for (const String &path : inflight_paths) {
		const bool exists = FileAccess::exists(path) || DirAccess::exists(path);
		// A folder is reported as changed whenever a file in it is, which says nothing.
		if (!DirAccess::exists(path)) {
			_journal(exists ? "changed" : "removed", path);
			file_changes++;
		}

		if (!_language_for(path)) {
			changed_resources.insert(path);
			continue;
		}
		if (!exists) {
			script_errors.erase(path);
			script_warnings.erase(path);
			lost_paths.insert(path);
			continue;
		}
		changed_scripts.insert(path);
		// The editor reloads changed scripts as part of updating their
		// documentation, which it skips when it has no window. Without this a
		// headless owner would keep running the old code.
		if (EditorNode::is_cmdline_mode() && !plugin_files.has(path)) { // A plugin's scripts wait for the restart.
			Ref<Script> script = ResourceCache::get_ref(path);
			if (script.is_valid()) {
				script->reload_from_file();
			}
		}
		_queue_validation(path);
	}
	_after_scan_stage2(only_plain);
	_after_scan_stage3();
	_after_scan_shaders();
	_after_scan_stage4();
	_after_scan_recovery();
	_find_unused_imports();
	inflight_paths.clear();

	for (const String &path : lost_paths) {
		script_check.forget(path);
		_queue_dependents(path);
		script_facts.erase(path);
		changed_scripts.erase(path);
		unusable_scripts.erase(path);
		waiting_scripts.erase(path);
	}
	lost_paths.clear();
	if (!changed_resources.is_empty() && !only_plain) {
		_queue_scripts_preloading(changed_resources);
	}

	// A fix in one script can clear an error reported in another.
	if (!only_plain) {
		_queue_waiting_scripts();
	}

	_update_classes();
}

void TarragonOwner::_update_classes() {
	LocalVector<StringName> names;
	ScriptServer::get_global_class_list(names);

	HashMap<StringName, String> current;
	for (const StringName &name : names) {
		current[name] = ScriptServer::get_global_class_path(name);
	}

	HashSet<String> names_changed;
	for (const KeyValue<StringName, String> &E : current) {
		const String *old_path = known_classes.getptr(E.key);
		if (!old_path || *old_path != E.value) {
			_journal("class_added", E.value, E.key);
			hosts_stale = true; // A process learns the global classes when it starts.
			names_changed.insert(E.key);
		}
	}
	for (const KeyValue<StringName, String> &E : known_classes) {
		if (!current.has(E.key)) {
			_journal("class_removed", E.value, E.key);
			hosts_stale = true;
			names_changed.insert(E.key);
		}
	}
	const bool first_time = known_classes.is_empty() && script_facts.is_empty();
	known_classes = current;
	// A new global name can also clash with a name inside another script.
	if (!first_time && !names_changed.is_empty()) {
		_queue_scripts_naming(names_changed);
	}
}

/* Script diagnostics */

ScriptLanguage *TarragonOwner::_language_for(const String &p_path) {
	return ScriptServer::get_language_for_extension(p_path.get_extension().to_lower());
}

void TarragonOwner::_queue_validation(const String &p_path) {
	if (!validate_queued.has(p_path)) {
		validate_queued.insert(p_path);
		validate_queue.push_back(p_path);
	}
}

void TarragonOwner::_queue_all_scripts() {
	Vector<String> scripts;
	_collect_scripts(EditorFileSystem::get_singleton()->get_filesystem(), scripts);
	for (const String &path : scripts) {
		_queue_validation(path);
	}
}

// Queues the scripts whose last check read the given one.
void TarragonOwner::_queue_dependents(const String &p_path) {
	// Two scripts that keep changing each other's inferred types must not keep a
	// sync waiting for ever.
	int &count = notices[p_path];
	if (++count > 8) {
		return;
	}
	for (const KeyValue<String, ScriptFacts> &E : script_facts) {
		if (E.value.used.has(p_path)) {
			_queue_validation(E.key);
		}
	}
}

// Whether a script that was checked before uses one that cannot be used now,
// itself or through others.
bool TarragonOwner::_waits_for_another(const String &p_path) const {
	if (unusable_scripts.is_empty() || !script_facts.has(p_path)) {
		return false;
	}
	HashSet<String> seen;
	LocalVector<String> open;
	open.push_back(p_path);
	while (!open.is_empty()) {
		const String path = open[open.size() - 1];
		open.resize(open.size() - 1);
		const ScriptFacts *facts = script_facts.getptr(path);
		if (!facts) {
			continue;
		}
		if (path != p_path && facts->unusable && !changed_scripts.has(path) && FileAccess::exists(path)) {
			return true;
		}
		for (const String &used : facts->used) {
			if (!seen.has(used)) {
				seen.insert(used);
				open.push_back(used);
			}
		}
	}
	return false;
}

// Those that waited, and those that were looked at meanwhile and have an error.
void TarragonOwner::_queue_waiting_scripts() {
	for (const String &path : waiting_scripts) {
		_queue_validation(path);
	}
	waiting_scripts.clear();
	for (const KeyValue<String, Vector<Diagnostic>> &E : script_errors) {
		if (!E.value.is_empty()) {
			_queue_validation(E.key);
		}
	}
}

// How many scripts use one that cannot be used now, and were last checked with
// a version that could.
int TarragonOwner::_count_waiting_users(const String &p_path) const {
	const ScriptFacts *facts = script_facts.getptr(p_path);
	int count = 0;
	if (facts && facts->unusable) {
		for (const KeyValue<String, ScriptFacts> &E : script_facts) {
			const Vector<Diagnostic> *known = script_errors.getptr(E.key);
			count += E.value.used.has(p_path) && (!known || known->is_empty()) ? 1 : 0;
		}
	}
	return count;
}

// Queues the scripts that contain one of the given names as a whole word.
void TarragonOwner::_queue_scripts_naming(const HashSet<String> &p_names) {
	Vector<String> found;
	_find_scripts_naming(p_names, found);
	for (const String &path : found) {
		_queue_validation(path);
	}
}

void TarragonOwner::_find_scripts_naming(const HashSet<String> &p_names, Vector<String> &r_paths) const {
	Vector<CharString> names;
	for (const String &name : p_names) {
		if (!name.is_empty()) {
			names.push_back(name.utf8());
		}
	}
	const auto in_word = [](uint8_t p_char) {
		return is_ascii_identifier_char(p_char) || p_char >= 128;
	};
	Vector<String> scripts;
	_collect_scripts(EditorFileSystem::get_singleton()->get_filesystem(), scripts);
	for (const String &path : scripts) {
		if (validate_queued.has(path)) {
			continue; // Queued already. A command that asks finds the queue empty.
		}
		const Vector<uint8_t> bytes = FileAccess::get_file_as_bytes(path);
		const uint8_t *begin = bytes.ptr();
		const uint8_t *end = begin + bytes.size();
		for (const CharString &name : names) {
			const uint8_t *word = (const uint8_t *)name.get_data();
			const int length = name.length();
			bool found = false;
			const uint8_t *at = std::search(begin, end, word, word + length);
			while (at != end && !found) {
				found = (at == begin || !in_word(at[-1])) && (at + length == end || !in_word(at[length]));
				at = std::search(at + 1, end, word, word + length);
			}
			if (found) {
				r_paths.push_back(path);
				break;
			}
		}
	}
}

// A preloaded resource is loaded by the check, and its script gives the
// constant its type.
void TarragonOwner::_queue_scripts_preloading(const HashSet<String> &p_paths) {
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		if (!TarragonScriptCheck::handles(E.key)) {
			continue;
		}
		for (const TarragonIndex::Site &site : E.value.sites) {
			if (site.role == TarragonIndex::Site::PRELOAD && p_paths.has(TarragonIndex::resolve(site))) {
				_queue_validation(E.key);
				break;
			}
		}
	}
}

// Finds changed scripts by their time stamps, for a scan that ran because file
// events were lost or are not available.
void TarragonOwner::_find_unreported_scripts() {
	Vector<String> scripts;
	_collect_scripts(EditorFileSystem::get_singleton()->get_filesystem(), scripts);
	for (const String &path : scripts) {
		const ScriptFacts *facts = script_facts.getptr(path);
		if (!facts) {
			if (!validate_queued.has(path)) {
				inflight_paths.insert(path);
			}
		} else if (facts->modified != FileAccess::get_modified_time(path)) {
			inflight_paths.insert(path);
		}
	}
	for (const KeyValue<String, ScriptFacts> &E : script_facts) {
		if (!FileAccess::exists(E.key)) {
			inflight_paths.insert(E.key);
		}
	}
}

void TarragonOwner::_validate(const String &p_path) {
	const bool changed = changed_scripts.erase(p_path);
	ScriptLanguage *language = _language_for(p_path);
	if (!language || !FileAccess::exists(p_path)) {
		unusable_scripts.erase(p_path);
		script_errors.erase(p_path);
		script_warnings.erase(p_path);
		return;
	}
	const uint64_t modified = FileAccess::get_modified_time(p_path);
	TarragonFileWork work(p_path, "check");
	if (!work.is_allowed()) {
		// It crashed the engine. _append_crash_errors() reports it.
		script_errors.erase(p_path);
		script_warnings.erase(p_path);
		script_facts[p_path].modified = modified;
		return;
	}
	scripts_validated++;

	Vector<Diagnostic> errors;
	Vector<Diagnostic> warnings;

	Error read_error = OK;
	const String source = FileAccess::get_file_as_string(p_path, &read_error);
	if (read_error != OK) {
		Diagnostic diagnostic;
		diagnostic.message = "Could not read the file.";
		errors.push_back(diagnostic);
	} else {
		List<EditorLanguage::ScriptError> script_errors_found;
		List<EditorLanguage::Warning> warnings_found;
		bool valid = false;
		if (TarragonScriptCheck::handles(p_path)) {
			TarragonScriptCheck::Facts found;
			valid = script_check.check(source, p_path, &script_errors_found, &warnings_found, found);

			// A script that cannot be used would give every script that uses it an
			// error, each of which takes a new look at this file. The scripts keep
			// what their last check said, and are checked again once this one has
			// changed for them.
			const ScriptFacts *known = script_facts.getptr(p_path);
			const bool usable = found.interface_hash != 0;
			const bool visible = usable && (known ? known->interface_hash != found.interface_hash : changed);
			const bool keep = known && !usable;
			const bool mended = known && known->unusable && usable;
			ScriptFacts &facts = script_facts[p_path];
			const uint32_t *before = scene_hash_at_checks.getptr(p_path);
			if (!before) {
				scene_hash_at_checks[p_path] = known ? known->scene_hash : 0;
				before = scene_hash_at_checks.getptr(p_path);
			}
			if (*before != found.scene_hash) {
				changed_since_checks.insert(p_path);
			} else {
				changed_since_checks.erase(p_path); // Back to what the scenes were checked with.
			}
			facts.scene_hash = found.scene_hash;
			facts.is_tool = found.is_tool;
			if (!keep) {
				facts.interface_hash = found.interface_hash;
				facts.used = found.used;
				facts.bases = found.bases;
			}
			facts.unusable = !usable;
			if (usable) {
				unusable_scripts.erase(p_path);
			} else {
				unusable_scripts.insert(p_path);
			}
			facts.modified = modified;
			if (visible || (usable && found.was_outdated)) {
				script_check.forget(p_path);
				_queue_dependents(p_path);
			}
			if (mended) {
				_queue_waiting_scripts();
			}
		} else {
			valid = language->get_editor_language()->validate(source, p_path, &script_errors_found, &warnings_found, nullptr, nullptr);
			script_facts[p_path].modified = modified;
		}

		for (const EditorLanguage::ScriptError &E : script_errors_found) {
			Diagnostic diagnostic;
			diagnostic.line = E.start_line;
			diagnostic.column = E.start_column;
			// An error can sit in a file this script depends on.
			diagnostic.message = (E.path.is_empty() || E.path == p_path) ? E.message : vformat("%s (in %s)", E.message, E.path);
			errors.push_back(diagnostic);
		}
		if (!valid && errors.is_empty()) {
			Diagnostic diagnostic;
			diagnostic.message = "The script failed validation and the language reported no detail.";
			errors.push_back(diagnostic);
		}
		for (const EditorLanguage::Warning &W : warnings_found) {
			Diagnostic diagnostic;
			diagnostic.line = W.start_line;
			diagnostic.code = W.string_code;
			diagnostic.message = W.message;
			warnings.push_back(diagnostic);
		}
	}

	script_errors[p_path] = errors;
	script_warnings[p_path] = warnings;
}

void TarragonOwner::_process_validation() {
	if (validate_queue.is_empty()) {
		return;
	}
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (efs->is_scanning() || efs->is_importing()) {
		return;
	}

	// A waiting client matters more than a smooth frame.
	const uint64_t budget = pending.is_empty() ? VALIDATE_BUDGET_USEC : VALIDATE_BUDGET_WAITING_USEC;
	const uint64_t start = OS::get_singleton()->get_ticks_usec();
	if (check_started_msec == 0) {
		check_started_msec = _now_msec();
		check_started_count = scripts_validated;
	}
	while (!validate_queue.is_empty() && OS::get_singleton()->get_ticks_usec() - start < budget) {
		const String path = validate_queue.front()->get();
		validate_queue.pop_front();
		validate_queued.erase(path);
		if (!changed_scripts.has(path) && _waits_for_another(path)) {
			waiting_scripts.insert(path);
			continue;
		}
		_validate(path);
	}
	if (validate_queue.is_empty()) {
		script_check.release();
		last_check_msec = _now_msec() - check_started_msec;
		last_check_count = scripts_validated - check_started_count;
		check_started_msec = 0;
	}
}

/* Shaders */

void TarragonOwner::_queue_shaders() {
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		if (TarragonShaderCheck::handles(E.key)) {
			shader_queue.insert(E.key);
		}
	}
	shaders_known = true;
}

// Queues each shader that reaches a changed shader file through its includes.
// The index is up to date by now.
void TarragonOwner::_after_scan_shaders() {
	if (!shaders_known || inflight_blind) {
		for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
			if (TarragonShaderCheck::is_include(E.key)) {
				TarragonShaderCheck::refresh_include(E.key);
			}
		}
		_queue_shaders();
		return;
	}
	LocalVector<String> open;
	for (const String &path : inflight_paths) {
		if (TarragonShaderCheck::handles(path) || TarragonShaderCheck::is_include(path)) {
			open.push_back(path);
		}
	}
	if (open.is_empty()) {
		return;
	}
	HashMap<String, LocalVector<String>> users;
	for (const KeyValue<String, TarragonIndex::File> &E : index.get_files()) {
		if (!TarragonShaderCheck::handles(E.key) && !TarragonShaderCheck::is_include(E.key)) {
			continue;
		}
		for (const TarragonIndex::Site &site : E.value.sites) {
			if (site.role == TarragonIndex::Site::INCLUDE) {
				users[TarragonIndex::resolve(site)].push_back(E.key);
				if (site.kind == TarragonIndex::Site::PATH) {
					users[site.target].push_back(E.key);
				}
			}
		}
	}
	HashSet<String> seen;
	while (!open.is_empty()) {
		const String path = open[open.size() - 1];
		open.resize(open.size() - 1);
		if (seen.has(path)) {
			continue;
		}
		seen.insert(path);
		if (TarragonShaderCheck::is_include(path)) {
			TarragonShaderCheck::refresh_include(path);
		} else {
			shader_queue.insert(path);
		}
		if (const LocalVector<String> *found = users.getptr(path)) {
			for (const String &user : *found) {
				open.push_back(user);
			}
		}
	}
}

void TarragonOwner::_process_shaders() {
	if (shader_queue.is_empty() || EditorFileSystem::get_singleton()->is_scanning() || EditorFileSystem::get_singleton()->is_importing()) {
		return;
	}
	const uint64_t budget = pending.is_empty() ? VALIDATE_BUDGET_USEC : VALIDATE_BUDGET_WAITING_USEC;
	const uint64_t start = OS::get_singleton()->get_ticks_usec();
	while (!shader_queue.is_empty() && OS::get_singleton()->get_ticks_usec() - start < budget) {
		const String path = *shader_queue.begin();
		shader_queue.erase(path);
		shader_errors.erase(path);
		if (!FileAccess::exists(path)) {
			continue;
		}
		TarragonFileWork work(path, "check");
		if (!work.is_allowed()) {
			continue; // It crashed the engine. _append_crash_errors() reports it.
		}
		const TarragonShaderCheck::Result result = TarragonShaderCheck::check(path);
		if (!result.valid) {
			shader_errors[path] = result;
		}
	}
}

void TarragonOwner::_append_shader_errors(Array &r_errors) const {
	Vector<String> paths;
	for (const KeyValue<String, TarragonShaderCheck::Result> &E : shader_errors) {
		paths.push_back(E.key);
	}
	paths.sort();
	for (const String &path : paths) {
		const TarragonShaderCheck::Result &found = shader_errors[path];
		Dictionary item;
		item["kind"] = "shader";
		item["path"] = path;
		item["line"] = found.line;
		item["column"] = -1;
		item["message"] = found.text(path);
		if (found.source != path) {
			item["source"] = found.source;
			item["source_line"] = found.source_line;
		}
		r_errors.push_back(item);
	}
}

void TarragonOwner::_collect_scripts(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const {
	if (!p_dir) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		if (ClassDB::is_parent_class(p_dir->get_file_type(i), SNAME("Script"))) {
			r_paths.push_back(p_dir->get_file_path(i));
		}
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_collect_scripts(p_dir->get_subdir(i), r_paths);
	}
}

// Whether a file is told not to be imported ("keep", "skip").
bool TarragonOwner::_is_kept(const String &p_path) {
	const String text = FileAccess::exists(p_path + ".import") ? FileAccess::get_file_as_string(p_path + ".import") : String();
	return text.contains("importer=\"keep\"") || text.contains("importer=\"skip\"");
}

void TarragonOwner::_collect_invalid_imports(EditorFileSystemDirectory *p_dir, Array &r_paths) const {
	if (!p_dir) {
		return;
	}
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		if (!p_dir->get_file_import_is_valid(i) && !_is_kept(p_dir->get_file_path(i))) {
			r_paths.push_back(p_dir->get_file_path(i));
		}
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_collect_invalid_imports(p_dir->get_subdir(i), r_paths);
	}
}

int TarragonOwner::_count_files(EditorFileSystemDirectory *p_dir) const {
	if (!p_dir) {
		return 0;
	}
	int count = p_dir->get_file_count();
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		count += _count_files(p_dir->get_subdir(i));
	}
	return count;
}

/* Requests */

void TarragonOwner::_request_sync(const TarragonServer::Request &p_request, bool p_check_all) {
	const uint64_t now = _now_msec();

	PendingSync sync;
	sync.client = p_request.client;
	sync.id = p_request.id;
	sync.check_all = p_check_all;
	if (p_request.method == "fmt") {
		sync.format = true;
		sync.format_check = p_request.params.get("check", false);
		const Variant paths = p_request.params.get("paths", Array());
		if (paths.get_type() == Variant::ARRAY) {
			for (const Variant &path : Array(paths)) {
				sync.format_paths.push_back(String(path).trim_suffix("/"));
			}
		}
	} else if (p_request.method != "sync" && !p_check_all) {
		sync.op = p_request.method;
		sync.op_params = p_request.params;
		sync.mcp = p_request.mcp;
	}
	sync.full_scan = p_request.params.get("full", false);
	if (p_request.params.get("retry", false)) {
		_retry_skips();
	}
	sync.want_warnings = p_request.params.get("warnings", false);
	// Without "since" the report starts where the previous sync ended. That point
	// is fixed now, so that two syncs waiting together report the same changes.
	sync.has_since = true;
	sync.since = p_request.params.has("since") ? uint64_t(int64_t(p_request.params["since"])) : last_sync_cursor;
	const int64_t timeout = p_request.params.get("timeout_ms", int64_t(DEFAULT_SYNC_TIMEOUT_MSEC));
	sync.deadline_msec = now + uint64_t(CLAMP(timeout, int64_t(1000), int64_t(60 * 60 * 1000)));

	_arm_flush(sync);
	pending.push_back(sync);
}

// Writes a marker inside the watched tree. File events arrive in the order they
// happened, so once the watcher reports the marker it has reported every write
// made before this point.
void TarragonOwner::_arm_flush(PendingSync &r_sync) {
	r_sync.flushed = false;
	r_sync.resolved = false;
	r_sync.flush_id = next_flush_id++;
	r_sync.flush_deadline_msec = _now_msec() + FLUSH_TIMEOUT_MSEC;
	Ref<FileAccess> marker = FileAccess::open(data_dir.path_join("flush-" + itos(r_sync.flush_id)), FileAccess::WRITE);
	if (marker.is_valid()) {
		marker->store_string("1");
	} else {
		r_sync.flushed = true;
		r_sync.full_scan = true;
	}
}

void TarragonOwner::_complete_syncs() {
	if (pending.is_empty()) {
		return;
	}
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	const bool efs_idle = !efs->is_scanning() && !efs->is_importing();
	const uint64_t now = _now_msec();

	bool said_restart = false;
	Vector<PendingSync> waiting;
	for (PendingSync &sync : pending) {
		bool ready = first_scan_done && efs_idle && sync.resolved && completed_gen >= sync.needs_gen;

		if (ready && sync.check_all && !sync.check_queued) {
			// What was checked and has not changed since, nor anything it uses, is as it was.
			Vector<String> scripts;
			_collect_scripts(efs->get_filesystem(), scripts);
			for (const String &path : scripts) {
				if (sync.full_scan || !script_facts.has(path)) {
					sync.scripts_queued++;
					_queue_validation(path);
				}
			}
			_queue_shaders();
			sync.check_queued = true;
		}
		if (ready && sync.check_queued && !sync.check_resources_queued && validate_queue.is_empty()) {
			_drop_outdated_checks();
			Vector<String> resources;
			_collect_text_resources(efs->get_filesystem(), resources);
			for (const String &path : resources) {
				if (sync.full_scan || !resources_checked.has(path)) {
					sync.resources_queued++;
					_queue_resource(path);
				}
			}
			_read_resources_ahead();
			sync.check_resources_queued = true;
		}
		ready = ready && (!sync.check_all || sync.check_resources_queued) && validate_queue.is_empty() && shader_queue.is_empty() && resource_queue.is_empty();

		if (ready && !sync.op.is_empty() && !sync.op_done) {
			const TarragonCrash::Command command(sync.client, sync.id, sync.op);
			sync.op_result = _run_operation(sync);
			sync.op_done = true;
			if (sync.op_async) {
				continue; // The command keeps the request and answers it later.
			}
			if (sync.op_wrote) {
				// What the command wrote is scanned before the answer goes out.
				sync.full_scan = true;
				_arm_flush(sync);
				waiting.push_back(sync);
				continue;
			}
		}

		if (ready) {
			Dictionary result;
			if (sync.format && !sync.format_check && recovery) {
				result = _refusal("fmt writes nothing while the engine is in recovery mode. It would drop the properties of types that extensions and tool scripts define.");
			} else if (sync.format) {
				const TarragonCrash::Command command(sync.client, sync.id, "fmt");
				result = _format(sync);
			} else if (!sync.op.is_empty()) {
				result = sync.op_result;
				if (sync.op_wrote) {
					// The state of the project after the command.
					const Dictionary state = _build_sync_result(sync);
					result["errors"] = state["errors"];
					result["imported"] = state["imported"];
					result["classes"] = state["classes"];
					result["cursor"] = state["cursor"];
					if (sync.op == "table.set" || sync.op == "import.set") {
						_finish_edit(result);
					}
				} else {
					result["cursor"] = next_seq - 1;
				}
			} else {
				result = _build_sync_result(sync);
				said_restart = true;
			}
			server.reply(sync.client, sync.id, result, bool(result["ok"]) ? TarragonServer::EXIT_OK : TarragonServer::EXIT_PROJECT_ERRORS);
		} else if (now >= sync.deadline_msec) {
			server.reply_error(sync.client, sync.id, TarragonServer::RPC_TIMEOUT, "Timed out waiting for the project to become idle. Call status to see what the owner is doing.", TarragonServer::EXIT_TIMEOUT);
		} else {
			waiting.push_back(sync);
		}
	}
	pending = waiting;
	if (said_restart) {
		restarted_report.clear();
	}
}

Dictionary TarragonOwner::_build_sync_result(const PendingSync &p_sync) {
	const uint64_t since = p_sync.has_since ? p_sync.since : last_sync_cursor;
	const uint64_t cursor = next_seq - 1;

	// The last thing that happened to a path is what the caller needs to know.
	HashMap<String, bool> path_exists;
	Vector<String> path_order;
	HashSet<String> imported_seen;
	Array imported;
	Array classes_added;
	Array classes_removed;
	Vector<Dictionary> engine;
	Array formatted;
	Array reloaded;
	Array conflicted;
	Array save_refused;
	Array dialogs;
	Array settings;
	Array moved;
	Array crashes;
	Array unused_imports;

	for (const JournalEntry &entry : journal) {
		if (entry.seq <= since) {
			continue;
		}
		if (entry.kind == "changed" || entry.kind == "removed") {
			if (!path_exists.has(entry.path)) {
				path_order.push_back(entry.path);
			}
			path_exists[entry.path] = entry.kind == "changed";
		} else if (entry.kind == "imported") {
			if (!imported_seen.has(entry.path)) {
				imported_seen.insert(entry.path);
				imported.push_back(entry.path);
			}
		} else if (entry.kind == "class_added" || entry.kind == "class_removed") {
			Dictionary item;
			item["name"] = entry.detail;
			item["path"] = entry.path;
			(entry.kind == "class_added" ? classes_added : classes_removed).push_back(item);
		} else if (entry.kind == "formatted" || entry.kind == "reloaded" || entry.kind == "conflict") {
			Array &list = entry.kind == "formatted" ? formatted : (entry.kind == "reloaded" ? reloaded : conflicted);
			if (!list.has(entry.path)) {
				list.push_back(entry.path);
			}
		} else if (entry.kind == "moved") {
			Dictionary item;
			item["from"] = entry.path;
			item["to"] = entry.detail;
			moved.push_back(item);
		} else if (entry.kind == "save_refused") {
			Dictionary item;
			item["path"] = entry.path;
			item["reason"] = entry.detail;
			save_refused.push_back(item);
		} else if (entry.kind == "crash") {
			Dictionary item;
			item["message"] = entry.detail;
			if (!entry.path.is_empty()) {
				item["path"] = entry.path;
			}
			crashes.push_back(item);
		} else if (entry.kind == "unused_imports") {
			Dictionary item = JSON::parse_string(entry.detail);
			item["files"] = int64_t(item["files"]);
			unused_imports.push_back(item);
		} else if (entry.kind == "dialog") {
			Dictionary item;
			item["title"] = entry.path;
			item["text"] = entry.detail;
			dialogs.push_back(item);
		} else if (entry.kind == "settings") {
			Dictionary item;
			item["path"] = entry.path;
			item["keys"] = entry.detail.is_empty() ? Array() : Array(Variant(entry.detail.split(",")));
			settings.push_back(item);
		} else if (entry.kind == "engine_error" || entry.kind == "engine_warning") {
			Dictionary item;
			item["type"] = entry.kind == "engine_warning" ? "warning" : "error";
			item["message"] = entry.detail;
			item["source"] = entry.path;
			if (!entry.file.is_empty()) {
				item["file"] = entry.file;
			}
			engine.push_back(item);
		}
	}

	Array changed;
	Array removed;
	for (const String &path : path_order) {
		(path_exists[path] ? changed : removed).push_back(path);
	}

	// Script errors, in path order so that two calls give the same text.
	Vector<String> error_paths;
	for (const KeyValue<String, Vector<Diagnostic>> &E : script_errors) {
		if (!E.value.is_empty()) {
			error_paths.push_back(E.key);
		}
	}
	error_paths.sort();

	Array errors;
	for (const String &path : error_paths) {
		int waiting = _count_waiting_users(path);
		for (const Diagnostic &diagnostic : script_errors[path]) {
			Dictionary item;
			item["kind"] = "script";
			item["path"] = path;
			item["line"] = diagnostic.line;
			item["column"] = diagnostic.column;
			item["message"] = diagnostic.message;
			if (waiting > 0) {
				item["users_not_checked"] = waiting;
				waiting = 0;
			}
			errors.push_back(item);
		}
	}

	Array invalid_imports;
	_collect_invalid_imports(EditorFileSystem::get_singleton()->get_filesystem(), invalid_imports);
	for (const Variant &path : invalid_imports) {
		if (TarragonCrash::is_skipped(path, "import")) {
			continue; // Listed below, with the reason.
		}
		Dictionary item;
		item["kind"] = "import";
		item["path"] = path;
		item["line"] = -1;
		item["column"] = -1;
		item["message"] = "The import failed or its imported files are missing. The cause is in engine_errors.";
		errors.push_back(item);
	}
	_append_shader_errors(errors);
	_append_resource_errors(errors);
	_append_reference_errors(errors);
	_append_crash_errors(errors);

	// Changed files that the engine would write differently. Nothing is wrong
	// with them, and "fmt" rewrites them.
	Array unformatted;
	int unformatted_count = 0;
	for (const KeyValue<String, ResourceState> &E : resource_states) {
		if (E.value.unformatted) {
			unformatted_count++;
			if (changed.has(E.key)) {
				unformatted.push_back(E.key);
			}
		}
	}
	unformatted.sort();

	int warning_count = 0;
	Array warnings;
	Vector<String> warning_paths;
	for (const KeyValue<String, Vector<Diagnostic>> &E : script_warnings) {
		if (!E.value.is_empty()) {
			warning_count += E.value.size();
			warning_paths.push_back(E.key);
		}
	}
	if (p_sync.want_warnings) {
		warning_paths.sort();
		for (const String &path : warning_paths) {
			for (const Diagnostic &diagnostic : script_warnings[path]) {
				if (warnings.size() >= WARNINGS_SHOWN) {
					break;
				}
				Dictionary item;
				item["path"] = path;
				item["line"] = diagnostic.line;
				item["code"] = diagnostic.code;
				item["message"] = diagnostic.message;
				warnings.push_back(item);
			}
		}
	}

	Array engine_errors;
	for (int i = MAX(0, engine.size() - ENGINE_ERRORS_SHOWN); i < engine.size(); i++) {
		engine_errors.push_back(engine[i]);
	}

	Dictionary classes;
	classes["added"] = classes_added;
	classes["removed"] = classes_removed;

	Dictionary result;
	result["ok"] = errors.is_empty();
	result["cursor"] = cursor;
	result["since"] = since;
	result["changed"] = changed;
	result["removed"] = removed;
	result["imported"] = imported;
	result["classes"] = classes;
	result["errors"] = errors;
	result["warning_count"] = warning_count;
	if (p_sync.want_warnings) {
		result["warnings"] = warnings;
	}
	result["engine_errors"] = engine_errors;
	result["engine_error_count"] = engine.size();
	result["scripts_checked"] = p_sync.check_all ? "all" : "changed and affected";
	result["resources_checked"] = p_sync.check_all ? "all" : "changed";
	if (p_sync.check_all) {
		// What had to be looked at now. The errors of the rest are from the last look.
		Dictionary now;
		now["scripts"] = p_sync.scripts_queued;
		now["resources"] = p_sync.resources_queued;
		result["checked_now"] = now;
	}
	result["unformatted"] = unformatted;
	result["unformatted_count"] = unformatted_count;
	// What follows is listed only when it happened.
	if (!formatted.is_empty()) {
		result["formatted"] = formatted;
	}
	if (!reloaded.is_empty()) {
		result["reloaded"] = reloaded;
	}
	if (!moved.is_empty()) {
		result["moved"] = moved;
	}
	if (!settings.is_empty()) {
		result["settings_reloaded"] = settings;
	}
	if (!conflicted.is_empty()) {
		result["conflicts"] = conflicted;
	}
	if (!save_refused.is_empty()) {
		result["save_refused"] = save_refused;
	}
	if (!dialogs.is_empty()) {
		result["dialogs"] = dialogs;
	}
	if (!crashes.is_empty()) {
		result["crashes"] = crashes;
	}
	if (!unused_imports.is_empty()) {
		result["unused_imports"] = unused_imports;
	}
	_append_bakes(result);
	_append_restarts(result);
	if (p_sync.watcher_timed_out) {
		result["note"] = "The file watcher did not confirm delivery within 2 s, so a full timestamp scan ran instead.";
	}

	last_sync_cursor = cursor;
	return result;
}

Dictionary TarragonOwner::_status() const {
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	TarragonWatcher &mutable_watcher = const_cast<TarragonWatcher &>(watcher);

	int scripts_with_errors = 0;
	for (const KeyValue<String, Vector<Diagnostic>> &E : script_errors) {
		if (!E.value.is_empty()) {
			scripts_with_errors++;
		}
	}

	Dictionary status;
	status["pid"] = OS::get_singleton()->get_process_id();
	status["mode"] = role == ROLE_GUI ? "gui" : "headless";
	status["project"] = root_dir;
	status["port"] = server.get_port();
	status["engine"] = Engine::get_singleton()->get_version_info().get("string", "");
	status["ready"] = first_scan_done;
	status["scanning"] = efs->is_scanning();
	status["importing"] = efs->is_importing();
	status["files"] = first_scan_done && !efs->is_scanning() ? _count_files(efs->get_filesystem()) : -1;
	status["classes"] = known_classes.size();
	status["watcher"] = !watcher.is_running() ? "polling" : (mutable_watcher.has_failed() ? "failed" : "native");
	status["cursor"] = next_seq - 1;
	status["scans"] = scans_run;
	status["clients"] = server.get_client_count();
	status["pending_syncs"] = pending.size();
	status["scripts_with_errors"] = scripts_with_errors;
	status["script_checks"] = scripts_validated;
	Dictionary timing;
	timing["first_scan_ms"] = first_scan_msec; // Since the process started.
	timing["index_ms"] = index_msec;
	timing["last_check_ms"] = last_check_msec;
	timing["last_check_scripts"] = last_check_count;
	status["timing"] = timing;
	status["import_cache"] = TarragonImportStore::get_counts();
	status["memory"] = _memory_status();
	if (!needed_restarts.is_empty()) {
		status["restart_needed"] = _needed_restarts_report();
	}
	int resources_with_problems = 0;
	for (const KeyValue<String, ResourceState> &E : resource_states) {
		if (!E.value.issues.is_empty()) {
			resources_with_problems++;
		}
	}
	status["resources_with_problems"] = resources_with_problems;
	Array open_conflicts;
	for (const String &path : conflicts) {
		open_conflicts.push_back(path);
	}
	status["conflicts"] = open_conflicts;
	// Dialogs waiting for an answer. A headless owner never has one.
	status["dialogs"] = role == ROLE_GUI ? _visible_dialogs() : Array();
	if (!last_crash.is_empty()) {
		status["last_crash"] = last_crash;
	}
	Array skipped;
	for (const TarragonCrash::Skip &skip : TarragonCrash::get_skips()) {
		Dictionary item;
		item["path"] = skip.path;
		item["message"] = skip.message;
		skipped.push_back(item);
	}
	if (!skipped.is_empty()) {
		status["skipped"] = skipped;
	}
	return status;
}

Variant TarragonOwner::_to_json(const Variant &p_value, int p_depth) {
	switch (p_value.get_type()) {
		case Variant::NIL:
		case Variant::BOOL:
		case Variant::INT:
		case Variant::FLOAT:
		case Variant::STRING:
			return p_value;
		case Variant::STRING_NAME:
		case Variant::NODE_PATH:
			return String(p_value);
		case Variant::ARRAY: {
			if (p_depth > 8) {
				return "<nested too deep>";
			}
			Array out;
			for (const Variant &item : Array(p_value)) {
				out.push_back(_to_json(item, p_depth + 1));
			}
			return out;
		}
		case Variant::DICTIONARY: {
			if (p_depth > 8) {
				return "<nested too deep>";
			}
			Dictionary out;
			const Dictionary in = p_value;
			for (const Variant &key : in.keys()) {
				out[String(key)] = _to_json(in[key], p_depth + 1);
			}
			return out;
		}
		case Variant::OBJECT: {
			Object *object = p_value;
			if (!object) {
				return Variant();
			}
			Resource *resource = Object::cast_to<Resource>(object);
			if (resource && !resource->get_path().is_empty()) {
				return resource->get_path();
			}
			return vformat("<%s>", object->get_class());
		}
		default: {
			// Vectors, colours, transforms and packed arrays, in the text form the
			// engine uses in .tres files.
			String text;
			VariantWriter::write_to_string(p_value, text);
			return text;
		}
	}
}

void TarragonOwner::_read_resource(const TarragonServer::Request &p_request) {
	const String path = p_request.params.get("path", "");
	if (path.is_empty()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, "Missing \"path\" (a res:// path).", TarragonServer::EXIT_USAGE);
		return;
	}
	if (!ResourceLoader::exists(path)) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("No resource at %s. If the file was just written, call sync first.", path), TarragonServer::EXIT_PROJECT_ERRORS);
		return;
	}

	TarragonFileWork work(path, "resource");
	if (!work.is_allowed()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("%s crashed the engine when it was loaded and is skipped until it changes. \"tarragon check --retry\" tries it again.", path), TarragonServer::EXIT_PROJECT_ERRORS);
		return;
	}
	Error load_error = OK;
	Ref<Resource> resource = ResourceLoader::load(path, "", ResourceFormatLoader::CACHE_MODE_REUSE, &load_error);
	if (resource.is_null()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("%s exists and did not load (error %d). Call check for the reason.", path, int(load_error)), TarragonServer::EXIT_PROJECT_ERRORS);
		return;
	}

	HashSet<String> wanted;
	const Variant wanted_param = p_request.params.get("properties", Array());
	if (wanted_param.get_type() == Variant::ARRAY) {
		for (const Variant &name : Array(wanted_param)) {
			wanted.insert(name);
		}
	}

	Dictionary properties;
	List<PropertyInfo> property_list;
	resource->get_property_list(&property_list);
	for (const PropertyInfo &info : property_list) {
		if (!(info.usage & PROPERTY_USAGE_STORAGE)) {
			continue;
		}
		if (!wanted.is_empty() && !wanted.has(info.name)) {
			continue;
		}
		properties[info.name] = _to_json(resource->get(info.name));
	}

	Dictionary result;
	result["path"] = path;
	result["class"] = resource->get_class();
	result["properties"] = properties;

	Ref<Script> script = resource;
	if (script.is_valid()) {
		result["valid"] = script->is_script_valid();
		result["source_code"] = script->get_source_code();
		HashMap<StringName, Variant> constants;
		script->get_constants(&constants);
		Dictionary constants_out;
		for (const KeyValue<StringName, Variant> &E : constants) {
			constants_out[String(E.key)] = _to_json(E.value);
		}
		result["constants"] = constants_out;
	}

	server.reply(p_request.client, p_request.id, result);
}

void TarragonOwner::_process_stats() {
	if (waiting_stats.is_empty()) {
		return;
	}
	const bool scanning = EditorFileSystem::get_singleton()->is_scanning();
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	for (int i = 0; i < waiting_stats.size(); i++) {
		if (!scanning || now >= waiting_stats[i].deadline_msec) {
			const TarragonServer::Request request = waiting_stats[i].request;
			waiting_stats.remove_at(i--);
			_stat_file(request);
		}
	}
}

void TarragonOwner::_stat_file(const TarragonServer::Request &p_request) {
	const String path = p_request.params.get("path", "");
	if (path.is_empty()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, "Missing \"path\" (a res:// path).", TarragonServer::EXIT_USAGE);
		return;
	}

	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	Dictionary result;
	result["path"] = path;
	result["exists"] = FileAccess::exists(path);
	result["scanning"] = efs->is_scanning();
	result["cached"] = ResourceCache::has(path);

	int index = -1;
	EditorFileSystemDirectory *dir = efs->is_scanning() ? nullptr : efs->find_file(path, &index);
	result["known"] = dir != nullptr && index >= 0;
	if (dir && index >= 0) {
		result["type"] = dir->get_file_type(index);
		const ResourceUID::ID uid = dir->get_file_uid(index);
		result["uid"] = uid == ResourceUID::INVALID_ID ? String() : ResourceUID::get_singleton()->id_to_text(uid);
		result["import_valid"] = dir->get_file_import_is_valid(index);
		result["script_class"] = dir->get_file_script_class_name(index);
	}

	// With a window: whether the FileSystem dock shows the file. In split mode the
	// dock lists files of the selected folder only, so false there means little.
	if (role == ROLE_GUI && FileSystemDock::get_singleton()) {
		bool in_dock = false;
		Tree *tree = FileSystemDock::get_singleton()->get_tree_control();
		for (TreeItem *item = tree ? tree->get_root() : nullptr; item; item = item->get_next_in_tree()) {
			if (item->get_metadata(0) == Variant(path)) {
				in_dock = true;
				break;
			}
		}
		result["in_dock"] = in_dock;
	}
	server.reply(p_request.client, p_request.id, result);
}

void TarragonOwner::_handle(const TarragonServer::Request &p_request) {
	const String &method = p_request.method;

	// These read what the last scan found, which may be waiting for a restart.
	if (!needed_restarts.is_empty() && (method == "resource.read" || method == "fs.stat" || method == "class.info" || method == "project.get" || method == "project.set" || method == "export.get" || method == "export.set")) {
		_restart_if_needed();
	}
	if (restart_expected && !method.begins_with("run.") && method != "handover" && method != "stop") {
		_send_again(p_request.client, p_request.id);
	} else if (method == "status") {
		server.reply(p_request.client, p_request.id, _status());
	} else if (method == "sync") {
		_request_sync(p_request, false);
	} else if (method == "check") {
		// A check of a commit reads what is known about the files on disk.
		_request_sync(p_request, !p_request.params.has("staged") && !p_request.params.has("commit"));
	} else if (method == "fmt" || method == "refs" || method == "mv" || method == "cp" || method == "rm" || method == "rename" || method == "doctor" || method == "run" || method == "test" || method == "render.anim" || method == "render.scene" || method == "gym.list" || method == "play.verbs" || method == "table" || method == "table.set" || method == "import" || method == "import.set" || method == "bake" || method == "export") {
		_request_sync(p_request, false);
	} else if (method == "ui") {
		_ui_command(p_request);
	} else if (method == "ui.file") {
		const TarragonCrash::Command command(p_request.client, p_request.id, method);
		_ui_file_command(p_request);
	} else if (method == "diff") {
		_diff_command(p_request);
	} else if (method.begins_with("run.")) {
		_run_command(p_request);
	} else if (method == "project.get" || method == "project.set") {
		const TarragonCrash::Command command(p_request.client, p_request.id, method);
		_project_command(p_request);
	} else if (method == "export.get" || method == "export.set") {
		const TarragonCrash::Command command(p_request.client, p_request.id, method);
		_export_command(p_request);
	} else if (method.begins_with("scene.")) {
		const TarragonCrash::Command command(p_request.client, p_request.id, method);
		_scene_command(p_request);
	} else if (method == "debug.tables") {
		Dictionary result;
		result["ok"] = false;
		result["message"] = "Only the editor window has the Tables screen.";
		server.reply_plain(p_request.client, p_request.id, tables_dock ? tables_dock->drive(p_request.params) : result);
	} else if (method == "debug.dialog") {
		_debug_command(p_request);
	} else if (method == "resource.read") {
		_read_resource(p_request);
	} else if (method == "fs.stat") {
		WaitingStat stat;
		stat.request = p_request;
		stat.deadline_msec = OS::get_singleton()->get_ticks_msec() + 30000;
		waiting_stats.push_back(stat);
	} else if (method == "class.info") {
		_class_info(p_request);
	} else if (method == "stop") {
		if (role == ROLE_GUI && !bool(p_request.params.get("force", false))) {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_REFUSED, "The owner is the editor window. Close the window, or pass --force to quit it without saving.", TarragonServer::EXIT_UNAVAILABLE);
			return;
		}
		Dictionary result;
		if (recovery && FileAccess::exists(recovery_path)) {
			DirAccess::remove_absolute(recovery_path); // The next owner tries a normal start.
		}
		result["stopping"] = true;
		result["pid"] = OS::get_singleton()->get_process_id();
		server.reply(p_request.client, p_request.id, result);
		quit_countdown = 2;
	} else if (method == "cache") {
		const Dictionary cache = bool(p_request.params.get("clear", false)) ? TarragonImportStore::clear() : TarragonImportStore::describe();
		if (cache.has("error")) {
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_REFUSED, cache["error"], TarragonServer::EXIT_UNAVAILABLE);
		} else {
			server.reply(p_request.client, p_request.id, cache);
		}
	} else if (method == "handover") {
		// Asked by an editor window that is starting on this project.
		Dictionary result;
		EditorFileSystem *efs = EditorFileSystem::get_singleton();
		if (role != ROLE_HEADLESS) {
			result["ok"] = false;
			result["reason"] = "gui";
		} else if (scan_in_flight || efs->is_scanning() || efs->is_importing()) {
			result["ok"] = false;
			result["reason"] = "busy";
		} else {
			result["ok"] = true;
			restart_expected = true;
			handing_over = true;
			quit_countdown = 2;
		}
		server.reply(p_request.client, p_request.id, result);
	} else {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_METHOD_NOT_FOUND, vformat("Unknown method \"%s\". Methods: status, sync, check, fmt, refs, mv, cp, rm, rename, doctor, run, run.list, run.status, run.wait, run.stop, run.capture, run.eval, run.input, run.restart, run.leaks, gym.list, test, table, table.set, import, import.set, resource.read, fs.stat, class.info, project.get, project.set, export.get, export.set, bake, export, cache, stop.", method), TarragonServer::EXIT_USAGE);
	}
}

void TarragonOwner::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_ENTER_TREE: {
			if (serving) {
				EditorFileSystem *efs = EditorFileSystem::get_singleton();
				efs->connect("sources_changed", callable_mp(this, &TarragonOwner::_on_sources_changed));
				efs->connect("resources_reimported", callable_mp(this, &TarragonOwner::_on_resources_reimported));
			}
		} break;

		case NOTIFICATION_PROCESS: {
			// Imports pump the main loop from inside a scan. Do not re-enter.
			if (!serving || in_process) {
				break;
			}
			in_process = true;

			Vector<TarragonServer::Request> requests;
			server.poll(requests);
			for (const TarragonServer::Request &request : requests) {
				_handle(request);
			}

			_drain_staged_errors();
			_drain_guard();
			_drain_watcher();
			_process_stats(); // Before anything starts another scan.
			if (quit_countdown < 0) {
				_schedule();
				_process_validation();
				_process_shaders();
				_process_resources();
				if (follow_disk_requested && first_scan_done && !scan_in_flight && !EditorFileSystem::get_singleton()->is_scanning() && !EditorFileSystem::get_singleton()->is_importing()) {
					_follow_disk();
				}
				_process_runs();
				_process_bakes();
				_process_export_checks();
				_process_tree_checks();
				_process_recovery();
				if (!restart_expected) {
					_complete_syncs();
				}
				if (tables_dock) {
					tables_dock->follow(file_changes);
				}
			}

			if (quit_countdown >= 0 && quit_countdown-- == 0) {
				_shutdown();
				get_tree()->quit(quit_exit_code);
			}

			in_process = false;
		} break;

		case NOTIFICATION_EXIT_TREE: {
			_shutdown();
		} break;
	}
}
