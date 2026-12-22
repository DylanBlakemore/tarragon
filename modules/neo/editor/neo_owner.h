/**************************************************************************/
/*  neo_owner.h                                                           */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "neo_project_lock.h"
#include "neo_server.h"
#include "neo_watcher.h"

#include "core/error/error_macros.h"
#include "core/templates/hash_set.h"
#include "core/templates/list.h"
#include "editor/plugins/editor_plugin.h"

class EditorFileSystemDirectory;
class ScriptLanguage;

// The one process per project that owns the derived state under .godot/.
//
// Every editor-build process creates a NeoOwner. It takes the project lock or the
// process refuses to start. Editors (with a window, or headless through
// --neo-serve) also serve the "neo" client over loopback TCP and watch the project
// folder, so that imports, class registration and reloads follow the files with no
// window focus involved.
class NeoOwner : public EditorPlugin {
	GDCLASS(NeoOwner, EditorPlugin);

	enum Role {
		ROLE_TOOL, // --import, --export-*: holds the lock, serves nothing.
		ROLE_HEADLESS, // --neo-serve.
		ROLE_GUI, // The editor window.
	};

	struct JournalEntry {
		uint64_t seq = 0;
		String kind;
		String path;
		String detail;
	};

	struct Diagnostic {
		int line = -1;
		int column = -1;
		String code;
		String message;
	};

	struct PendingSync {
		uint64_t client = 0;
		Variant id;
		bool has_since = false;
		uint64_t since = 0;
		bool full_scan = false;
		bool check_all = false;
		bool check_queued = false;
		bool want_warnings = false;
		uint64_t flush_id = 0;
		bool flushed = false; // The watcher has delivered everything written before this request.
		bool resolved = false; // needs_gen is decided.
		bool watcher_timed_out = false;
		uint64_t needs_gen = 0;
		uint64_t flush_deadline_msec = 0;
		uint64_t deadline_msec = 0;
	};

	Role role = ROLE_TOOL;
	String root_dir; // Absolute OS path of the project, no trailing slash.
	String data_dir; // Absolute OS path of .godot/neo.
	String token;

	NeoServer server;
	NeoWatcher watcher;
	bool serving = false;
	bool in_process = false;
	int quit_countdown = -1;
	int quit_exit_code = 0;

	// What happened, in order. Clients read it by cursor.
	Vector<JournalEntry> journal;
	uint64_t next_seq = 1;
	uint64_t last_sync_cursor = 0;

	// Engine errors arrive on any thread; they are staged here and moved into the
	// journal on the main thread.
	ErrorHandlerList error_handler;
	Mutex staged_mutex;
	Vector<JournalEntry> staged_errors;
	static void _error_handler(void *p_self, const char *p_func, const char *p_file, int p_line, const char *p_error, const char *p_errorexp, bool p_editor_notify, ErrorHandlerType p_type);

	// Scan scheduling. A "generation" is one scan_changes() pass. A sync waits for
	// the first generation that started after its flush marker came back from the
	// watcher, which proves every earlier file event has been seen.
	HashSet<String> dirty_paths;
	bool dirty_overflow = false;
	uint64_t last_event_msec = 0;
	uint64_t first_event_msec = 0;
	HashSet<String> inflight_paths;
	// The owner writes .import and .uid files itself while it scans. Events for
	// them wait here until the scan is over, then count as changes only when the
	// file differs from what the owner wrote.
	HashSet<String> pending_sidecars;
	HashMap<String, String> import_md5;
	bool first_scan_done = false;
	bool scan_in_flight = false;
	bool scan_finished_signal = false;
	uint64_t requested_gen = 0;
	uint64_t inflight_gen = 0;
	uint64_t completed_gen = 0;
	uint64_t next_flush_id = 1;
	uint64_t last_poll_scan_msec = 0;
	uint64_t scans_run = 0;
	Vector<PendingSync> pending;

	HashMap<StringName, String> known_classes;

	// Script diagnostics, kept for every script that has been validated.
	HashMap<String, Vector<Diagnostic>> script_errors;
	HashMap<String, Vector<Diagnostic>> script_warnings;
	List<String> validate_queue;
	HashSet<String> validate_queued;

	bool _acquire_or_take_over();
	void _refuse(const Dictionary &p_endpoint);
	void _start_serving();
	void _shutdown();
	void _write_endpoint();
	Dictionary _read_endpoint() const;
	Dictionary _blocking_request(int p_port, const String &p_token, const String &p_method, uint64_t p_timeout_msec) const;

	void _journal(const String &p_kind, const String &p_path, const String &p_detail = String());
	void _drain_staged_errors();
	void _drain_watcher();
	void _mark_dirty(const String &p_path);
	void _classify_sidecars();
	void _schedule();
	void _start_scan();
	void _finish_scan();
	void _update_classes();
	void _process_validation();
	void _complete_syncs();

	ScriptLanguage *_language_for(const String &p_path);
	void _queue_validation(const String &p_path);
	void _validate(const String &p_path);
	void _collect_scripts(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const;
	void _collect_invalid_imports(EditorFileSystemDirectory *p_dir, Array &r_paths) const;
	int _count_files(EditorFileSystemDirectory *p_dir) const;

	void _handle(const NeoServer::Request &p_request);
	void _request_sync(const NeoServer::Request &p_request, bool p_check_all);
	Dictionary _build_sync_result(const PendingSync &p_sync);
	Dictionary _status() const;
	void _read_resource(const NeoServer::Request &p_request);
	void _stat_file(const NeoServer::Request &p_request);
	void _class_info(const NeoServer::Request &p_request);
	// Lists the owner methods that MCP clients see as tools (neo_owner_tools.cpp).
	void _register_tools();
	static Variant _to_json(const Variant &p_value, int p_depth = 0);

	void _on_sources_changed(bool p_exist);
	void _on_resources_reimported(const Vector<String> &p_resources);

protected:
	void _notification(int p_what);

public:
	virtual String get_plugin_name() const override { return "Neo"; }

	NeoOwner();
	~NeoOwner();
};
