/**************************************************************************/
/*  neo_owner.h                                                           */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "neo_guard.h"
#include "neo_index.h"
#include "neo_project_lock.h"
#include "neo_server.h"
#include "neo_watcher.h"

#include "core/error/error_macros.h"
#include "core/templates/hash_set.h"
#include "core/templates/list.h"
#include "editor/plugins/editor_plugin.h"

class ConfirmationDialog;
class EditorFileSystemDirectory;
class Node;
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
		bool format = false; // "fmt": rewrite the named files in canonical form once in sync.
		bool format_check = false;
		PackedStringArray format_paths;
		// A command that runs once the project is in sync: mv, cp, rm, rename,
		// doctor, refs. When it wrote files the sync runs a second time, so that
		// the answer describes the project as the command left it.
		String op;
		Dictionary op_params;
		bool op_done = false;
		bool op_wrote = false;
		Dictionary op_result;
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

	/* Stage 2: safe writes and canonical form (neo_owner_guard.cpp) */

	// What is known about one .tscn or .tres after it was last checked.
	struct ResourceState {
		Vector<NeoGuard::Issue> issues; // Data the file holds that a save would drop.
		bool unformatted = false;
	};

	// What loading one .tscn or .tres and writing it back would do.
	struct ResourceReport {
		Vector<NeoGuard::Issue> issues;
		bool has_comments = false; // The saver cannot keep ";" comments.
		bool has_canonical = false;
		bool canonical = false; // The file already is what the saver would write.
		Vector<uint8_t> canonical_bytes;
		String disk_md5;
	};

	List<String> resource_queue;
	HashSet<String> resource_queued;
	HashMap<String, ResourceState> resource_states;
	// Files the owner wrote itself while formatting. Their watcher events are not changes.
	HashMap<String, String> own_writes;
	bool config_dirty[NeoGuard::CONFIG_MAX] = {};
	bool follow_disk_requested = false;
	Vector<String> changed_scenes; // Scenes a scan found changed and that still need applying.
	HashSet<String> conflicts; // Open scenes with unsaved edits whose file changed.
	ConfirmationDialog *refusal_dialog = nullptr;
	Vector<NeoGuard::Refusal> refusals_shown;
	static NeoOwner *serving_owner;

	static bool _is_text_resource(const String &p_path);
	void _queue_resource(const String &p_path);
	void _collect_text_resources(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const;
	void _inspect_resource(const String &p_path, ResourceReport &r_report);
	bool _write_canonical(const String &p_path, const ResourceReport &p_report, String &r_error);
	void _check_resource(const String &p_path);
	void _process_resources();
	void _after_scan_stage2();
	bool _is_own_write(const String &p_path);
	void _apply_disk_change(const String &p_path);
	void _follow_disk();
	void _apply_config_changes();
	void _drain_guard();
	static bool _hook_external_changes();
	void _show_refusals(const Vector<NeoGuard::Refusal> &p_refusals);
	Array _resolve_refusals(bool p_overwrite);
	void _refusals_reload();
	void _refusals_custom(const StringName &p_action);
	Array _visible_dialogs() const;
	void _append_resource_errors(Array &r_errors) const;
	Dictionary _format(const PendingSync &p_sync);
	static bool _value_from_params(const Dictionary &p_params, Variant::Type p_wanted, Variant &r_value, String &r_error);

	void _project_command(const NeoServer::Request &p_request);
	void _export_command(const NeoServer::Request &p_request);
	void _scene_command(const NeoServer::Request &p_request);
	void _debug_command(const NeoServer::Request &p_request);

	/* Stage 3: identity and refactors (neo_owner_refactor.cpp, neo_owner_rename.cpp) */

	// What a command is about to write into project files.
	struct Rewrite {
		HashMap<String, Vector<NeoScan::Edit>> edits; // By file, as the file is named before the command.
		HashMap<String, String> expect; // The md5 of each file when its edits were worked out.
		HashMap<String, HashMap<String, String>> binary; // For a binary resource: dependency path, old to new.
		Array listed; // One entry for each edit, for the answer.
	};
	// A file as it was before a command wrote it, so that a command that fails
	// half way can put it back.
	struct Written {
		String path;
		String text;
		bool bom = false;
	};

	NeoIndex index;
	// Moves made outside neo that left references to the old path: old to new.
	HashMap<String, String> observed_moves;

	void _arm_flush(PendingSync &r_sync);
	void _after_scan_stage3();
	void _adopt_sidecars();
	void _append_reference_errors(Array &r_errors);
	Dictionary _run_operation(PendingSync &r_sync);

	static String _res_path(const Variant &p_value);
	static String _map_path(const String &p_path, const HashMap<String, String> &p_files, const HashMap<String, String> &p_folders);
	static Dictionary _site_entry(const String &p_holder, const NeoIndex::Site &p_site);
	static Dictionary _refusal(const String &p_message);
	void _list_folder(const String &p_dir, Vector<String> &r_files, Vector<String> &r_folders) const;
	bool _unsaved_in_editor(const String &p_path) const;
	void _add_edit(Rewrite &r_rewrite, const String &p_file, int p_start, int p_end, const String &p_text, int p_line, const String &p_kind, const String &p_from);
	bool _apply_rewrite(const Rewrite &p_rewrite, Vector<Written> &r_written, String &r_error);
	void _restore(const Vector<Written> &p_written);
	Array _rewrite_summary(const Rewrite &p_rewrite, int &r_count) const;
	void _files_moved(const HashMap<String, String> &p_files, const HashMap<String, String> &p_folders);
	void _forget_paths(const Vector<String> &p_paths);
	void _plan_paths(const HashMap<String, String> &p_files, const HashMap<String, String> &p_folders, Rewrite &r_rewrite, Array &r_mentions, Array &r_unverified);
	void _plan_list_cleanup(const String &p_file, const HashSet<String> &p_removed, const HashSet<String> &p_removed_folders, Rewrite &r_rewrite, Array &r_cleaned, HashSet<String> &r_handled);

	Dictionary _op_refs(const Dictionary &p_params);
	Dictionary _op_move(const Dictionary &p_params, bool &r_wrote);
	Dictionary _op_copy(const Dictionary &p_params, bool &r_wrote);
	Dictionary _op_remove(const Dictionary &p_params, bool &r_wrote);
	Dictionary _op_doctor(const Dictionary &p_params, bool &r_wrote);
	Dictionary _op_rename(const Dictionary &p_params, bool &r_wrote);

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
