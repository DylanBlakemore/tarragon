/**************************************************************************/
/*  tarragon_owner.h                                                      */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "tarragon_crash.h"
#include "tarragon_guard.h"
#include "tarragon_index.h"
#include "tarragon_project_lock.h"
#include "tarragon_read_ahead.h"
#include "tarragon_script_check.h"
#include "tarragon_server.h"
#include "tarragon_shader_check.h"
#include "tarragon_table.h"
#include "tarragon_watcher.h"

#include "../runtime/tarragon_bake.h"

#include "core/error/error_macros.h"
#include "core/templates/hash_set.h"
#include "core/templates/list.h"
#include "editor/plugins/editor_plugin.h"

class ConfirmationDialog;
class EditorExportPreset;
class EditorFileSystemDirectory;
class TarragonRows;
class TarragonTablesDock;
class Node;
class ScriptLanguage;

// The one process per project that owns the derived state under .godot/.
//
// Every editor-build process creates a TarragonOwner. It takes the project lock or the
// process refuses to start. Editors (with a window, or headless through
// --tarragon-serve) also serve the "tarragon" client over loopback TCP and watch the project
// folder, so that imports, class registration and reloads follow the files with no
// window focus involved.
class TarragonOwner : public EditorPlugin {
	GDCLASS(TarragonOwner, EditorPlugin);

	enum Role {
		ROLE_TOOL, // --import, --export-*: holds the lock, serves nothing.
		ROLE_HEADLESS, // --tarragon-serve.
		ROLE_GUI, // The editor window.
	};

	struct JournalEntry {
		uint64_t seq = 0;
		String kind;
		String path;
		String detail;
		String file; // For an engine error: what was being loaded, checked or imported.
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
		bool check_resources_queued = false; // Once the scripts are done, as they decide which.
		int scripts_queued = 0; // By a check. The rest had one that still stands.
		int resources_queued = 0;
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
		bool op_async = false; // The command answers by itself later (run, test).
		bool mcp = false;
		Dictionary op_result;
		uint64_t needs_gen = 0;
		uint64_t flush_deadline_msec = 0;
		uint64_t deadline_msec = 0;
	};

	Role role = ROLE_TOOL;
	String root_dir; // Absolute OS path of the project, no trailing slash.
	String data_dir; // Absolute OS path of .godot/tarragon.
	String token;

	TarragonServer server;
	TarragonWatcher watcher;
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

	// What the last check of each script found out about it. A script is checked
	// again when one it uses changes in a way it can see.
	struct ScriptFacts {
		uint32_t interface_hash = 0; // Of the last version that could be used.
		bool unusable = false; // The version on disk does not parse. The scripts that use it wait for one that does.
		HashSet<String> used;
		HashSet<String> bases;
		uint32_t scene_hash = 0;
		bool is_tool = false;
		uint64_t modified = 0;
	};
	TarragonScriptCheck script_check;
	HashMap<String, ScriptFacts> script_facts;
	HashSet<String> unusable_scripts;
	HashSet<String> waiting_scripts; // Due for a check, and one of the above is in the way.
	HashSet<String> changed_scripts; // Changed on disk and not checked since.
	HashSet<String> lost_paths; // Gone since the last scan.
	HashMap<String, int> notices; // How often a script made others be checked since the last scan.
	uint64_t scripts_validated = 0;
	// For "status": where the time went.
	uint64_t first_scan_msec = 0;
	uint64_t index_msec = 0;
	uint64_t check_started_msec = 0;
	uint64_t check_started_count = 0;
	uint64_t last_check_msec = 0;
	uint64_t last_check_count = 0;
	bool inflight_blind = false; // The scan was not told which files changed.

	// Shaders that do not compile, by the .gdshader file.
	HashMap<String, TarragonShaderCheck::Result> shader_errors;
	HashSet<String> shader_queue;
	bool shaders_known = false; // All of them were queued once.
	void _queue_shaders();
	void _after_scan_shaders();
	void _process_shaders();
	void _append_shader_errors(Array &r_errors) const;

	/* Stage 2: safe writes and canonical form (tarragon_owner_guard.cpp) */

	// What is known about one .tscn or .tres after it was last checked.
	struct ResourceState {
		Vector<TarragonGuard::Issue> issues; // Data the file holds that a save would drop.
		bool unformatted = false;
	};

	// What loading one .tscn or .tres and writing it back would do.
	struct ResourceReport {
		Vector<TarragonGuard::Issue> issues;
		bool has_comments = false; // The saver cannot keep ";" comments.
		bool has_canonical = false;
		bool canonical = false; // The file already is what the saver would write.
		Vector<uint8_t> canonical_bytes;
		String disk_md5;
	};

	List<String> resource_queue;
	HashSet<String> resource_queued;
	List<Ref<Resource>> resources_held; // Files that were checked, with all they load. See _process_resources().
	uint64_t held_memory_before = 0;
	uint64_t held_memory_max = 0;
	// Files whose last check still stands, and what has changed since those checks.
	// The changes are followed to the files they reach when a check asks.
	HashSet<String> resources_checked;
	HashSet<String> changed_since_checks;
	HashMap<String, uint32_t> scene_hash_at_checks; // Of the scripts that were checked again since.
	bool checks_outdated = false; // All of them.
	TarragonReadAhead read_ahead;
	void _read_resources_ahead();
	void _hold_resource(const Ref<Resource> &p_resource);
	void _release_resources();
	void _drop_outdated_checks();
	HashMap<String, ResourceState> resource_states;
	// Files the owner wrote itself while formatting. Their watcher events are not changes.
	HashMap<String, String> own_writes;
	// Files in which a table edit changed plain values and nothing else, with the
	// checksum it left. The sync before the edit checked them, and each value was
	// checked against its class, so they and what refers to them are not checked again.
	HashMap<String, String> plain_writes;
	bool _is_plain_write(const String &p_path);
	bool config_dirty[TarragonGuard::CONFIG_MAX] = {};
	bool follow_disk_requested = false;
	Vector<String> changed_scenes; // Scenes a scan found changed and that still need applying.
	HashSet<String> conflicts; // Open scenes with unsaved edits whose file changed.
	ConfirmationDialog *refusal_dialog = nullptr;
	Vector<TarragonGuard::Refusal> refusals_shown;
	static TarragonOwner *serving_owner;

	static bool _is_text_resource(const String &p_path);
	void _queue_resource(const String &p_path);
	void _collect_text_resources(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const;
	void _inspect_resource(const String &p_path, ResourceReport &r_report);
	bool _write_canonical(const String &p_path, const ResourceReport &p_report, String &r_error);
	void _check_resource(const String &p_path);
	void _process_resources();
	void _after_scan_stage2(bool p_only_plain);
	bool _is_own_write(const String &p_path);
	void _apply_disk_change(const String &p_path);
	void _follow_disk();
	void _apply_config_changes();
	void _drain_guard();
	static bool _hook_external_changes();
	void _show_refusals(const Vector<TarragonGuard::Refusal> &p_refusals);
	Array _resolve_refusals(bool p_overwrite);
	void _refusals_reload();
	void _refusals_custom(const StringName &p_action);
	Array _visible_dialogs() const;
	void _append_resource_errors(Array &r_errors) const;
	Dictionary _format(const PendingSync &p_sync);
	static bool _value_from_params(const Dictionary &p_params, Variant::Type p_wanted, Variant &r_value, String &r_error);

	void _project_command(const TarragonServer::Request &p_request);
	void _export_command(const TarragonServer::Request &p_request);
	void _scene_command(const TarragonServer::Request &p_request);
	void _debug_command(const TarragonServer::Request &p_request);

	/* Stage 3: identity and refactors (tarragon_owner_refactor.cpp, tarragon_owner_rename.cpp) */

	// What a command is about to write into project files.
	struct Rewrite {
		HashMap<String, Vector<TarragonScan::Edit>> edits; // By file, as the file is named before the command.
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

	TarragonIndex index;
	// Moves made outside Tarragon that left references to the old path: old to new.
	HashMap<String, String> observed_moves;

	void _arm_flush(PendingSync &r_sync);
	void _after_scan_stage3();
	void _adopt_sidecars();
	// The same for files that move while a scan runs. The caches last for one scan.
	HashMap<String, String> scan_gone; // Paths that are gone, with their content's MD5.
	HashMap<String, String> scan_fresh; // New files without sidecars, likewise.
	HashSet<String> scan_missing; // Dirty paths that were gone when the scan started.
	HashMap<String, String> scan_moves; // Old path to new. Kept until the move is reported.
	int scan_wait_left = 0; // Milliseconds.
	static void _hook_scan_identity(const String &p_path, bool p_removed);
	void _adopt_during_scan(const String &p_path, bool p_removed);
	bool _match_during_scan(const String &p_path, bool p_removed);
	String _md5_when_known(const String &p_path) const;
	static bool _has_sidecar(const String &p_path);
	static void _move_sidecars(const String &p_from, const String &p_to);
	void _append_reference_errors(Array &r_errors);
	Dictionary _run_operation(PendingSync &r_sync);

	static String _res_path(const Variant &p_value);
	static String _map_path(const String &p_path, const HashMap<String, String> &p_files, const HashMap<String, String> &p_folders);
	static Dictionary _site_entry(const String &p_holder, const TarragonIndex::Site &p_site);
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

	/* Stage 4: runs, gyms and tests (tarragon_owner_runs.cpp) */

	// A game process this owner started.
	struct Run {
		String id;
		String key; // Proves a poll comes from this run's process.
		String kind = "run"; // "run", or "host" for a test host.
		String owner_name;
		String target;
		String gym;
		String dir; // Absolute OS path of .godot/tarragon/runs/<id>.
		String state = "queued"; // queued, running, done.
		String host_mode; // For a host: "headless", "render", or "preview" for one that draws scenes.
		Dictionary spec;
		Vector<String> process_args;
		int64_t pid = 0;
		uint64_t queued_msec = 0;
		uint64_t started_msec = 0;
		uint64_t ended_msec = 0;
		uint64_t first_poll_msec = 0;
		uint64_t last_poll_msec = 0;
		uint64_t last_used_msec = 0;
		uint64_t kill_at_msec = 0; // Set once a stop was asked for.
		uint64_t result_seen_msec = 0;
		uint64_t memory_wait_msec = 0; // Since when it waits for memory that no run will give back.
		uint64_t memory_held_msec = 0; // Since when it waits for memory at all.
		uint64_t memory_waited_msec = 0; // How long it did.
		String memory_wait_text; // For what.
		int64_t reserved_mb = 0; // What its target used before. 0 when it never ran.
		int64_t needed_mb = 0; // To start.
		int64_t peak_mb = 0;
		int memory_slot = -1; // Its entry in TarragonMemory.
		double timeout_sec = 120.0;
		bool stop_requested = false;
		bool timed_out = false;
		bool connected = false; // Its process has polled at least once.
		bool waits_for_turn = false; // Too many others are starting, in this project or another.
		int start_place = -1; // While it starts (core/io/tarragon_turn.h).
		uint64_t place_until_msec = 0;
		bool restarted = false; // The first process died before the game began.
		int64_t tick = 0;
		String game_state;
		int game_errors = 0;
		Array commands; // Waiting for the process's next poll.
		uint64_t next_command = 1;
		uint64_t busy_command = 0; // For a host: the test command it is running.
		Dictionary result;
	};
	// A request that is answered when a run ends or when one of its commands is done.
	struct RunWaiter {
		uint64_t client = 0;
		Variant id;
		String run;
		uint64_t command = 0; // 0 waits for the run to end.
		uint64_t deadline_msec = 0;
		Dictionary extra; // Merged into the answer.
	};
	// A "test" or "render" request between arriving and being handed to a host.
	struct TestRequest {
		uint64_t client = 0;
		Variant id;
		String host_mode;
		Array files;
		Dictionary params;
		Array failures; // Files that cannot be run, found before the host is asked.
		uint64_t deadline_msec = 0;
		uint64_t started_msec = 0;
		bool started_host = false;
		String host_id; // The host it waits for.
		Dictionary preview; // The command, when it is to draw and not to test.
	};

	// Processes that wrote their result and are closing: pid, and when to stop waiting.
	Vector<Pair<int64_t, uint64_t>> leaving;
	HashMap<String, Run> runs;
	Vector<String> run_order;
	Vector<RunWaiter> run_waiters;
	Vector<TestRequest> test_requests;
	uint64_t next_run_number = 1;
	uint64_t last_runs_tick_msec = 0;
	bool old_runs_pruned = false;
	HashSet<String> reload_scripts;
	HashSet<String> reload_resources;
	bool hosts_stale = false;

	Dictionary _op_run(PendingSync &r_sync);
	Dictionary _op_test(PendingSync &r_sync);
	Dictionary _op_render(PendingSync &r_sync, bool p_animations); // tarragon_owner_render.cpp
	void _prune_renders(const String &p_folder) const;
	uint64_t next_render_number = 1;
	Dictionary _op_gym_list();
	Dictionary _op_play_verbs();
	void _diff_command(const TarragonServer::Request &p_request);
	bool _diff_folder(const String &p_given, String &r_dir, String &r_error) const;
	static bool _films_from_params(const Dictionary &p_params, const Ref<Resource> &p_gym, Array &r_films, String &r_error);
	bool _recording_from_params(const Dictionary &p_params, Dictionary &r_recording, String &r_error) const;
	String _os_path(const String &p_path) const;
	uint64_t next_diff_number = 1;
	void _run_command(const TarragonServer::Request &p_request);
	void _run_poll(const TarragonServer::Request &p_request);
	bool _resolve_run_target(const String &p_target, String &r_scene, String &r_gym, String &r_error);
	void _find_gyms(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const;
	Run *_create_run(const String &p_kind, const String &p_owner);
	bool _start_run(Run &r_run);
	void _end_run(Run &r_run, const String &p_fallback_reason);
	uint64_t _queue_run_command(Run &r_run, Dictionary p_command);
	Dictionary _run_summary(const Run &p_run) const;
	Run *_host_for(const String &p_mode, bool p_fresh, bool &r_started);
	void _process_runs();
	void _flush_reloads();
	void _process_test_requests(uint64_t p_now);
	void _after_scan_stage4();
	void _stop_all_runs();
	static String _client_name(const Dictionary &p_params, uint64_t p_client, bool p_mcp);
	static Array _log_tail(const String &p_path, int p_lines);

	/* Stage 6: tables and import settings (tarragon_owner_table.cpp, tarragon_owner_import.cpp) */

	// What an edit wrote, so that it can be taken back byte for byte.
	struct UndoSet {
		struct File {
			String path;
			String before;
			bool bom = false;
			String after_md5; // The file as the edit left it. Another content is not undone.
		};
		String id;
		bool plain = false; // See plain_writes.
		Vector<File> files;
	};
	// What the root node of a scene says about its class.
	struct SceneType {
		String md5;
		StringName type;
		String script;
		String base; // The scene it inherits.
	};
	Vector<UndoSet> undo_sets;
	uint64_t next_undo = 1;
	HashMap<String, SceneType> scene_types;
	Dictionary import_parts; // The nodes, meshes, materials and animations of models, by source file.

	SceneType _scene_type(const String &p_path, int p_depth = 0);
	bool _collect_table(TarragonTable &r_table, const Dictionary &p_params, TarragonRows &r_rows, Dictionary &r_info, String &r_error);
	void _table_rows(TarragonTable &r_table, const TarragonTable::Target &p_target, const PackedStringArray &p_within, bool p_inside, TarragonRows &r_rows, Dictionary &r_skipped);
	Dictionary _table_list(const PackedStringArray &p_within);
	Dictionary _op_table(const Dictionary &p_params);
	Dictionary _op_table_set(const Dictionary &p_params, bool &r_wrote);
	Dictionary _op_import(const Dictionary &p_params);
	Dictionary _op_import_set(const Dictionary &p_params, bool &r_wrote);
	Dictionary _op_undo(const String &p_id, bool &r_wrote);
	bool _write_edit(Rewrite &r_rewrite, Dictionary &r_answer, bool p_dry_run, bool &r_wrote, bool p_plain = false);
	void _finish_edit(Dictionary &r_answer);
	bool _import_rows(const Dictionary &p_params, TarragonRows &r_rows, Dictionary &r_info, String &r_error);
	Array _parts_of(const String &p_path, const String &p_stamp, const HashMap<StringName, Variant> &p_options);

	/* The page (tarragon_owner_ui.cpp) */

	// A picture or sound the page is reading piece by piece.
	struct PageFile {
		String key;
		String mime;
		Vector<uint8_t> bytes;
	};
	Vector<PageFile> page_files;
	TarragonTablesDock *tables_dock = nullptr; // In the editor window.
	uint64_t file_changes = 0;

	void _register_page();
	static Dictionary _page_meta(bool p_only_page);
	void _ui_command(const TarragonServer::Request &p_request);
	void _ui_file_command(const TarragonServer::Request &p_request);

	/* Stage 4c: crashes and recovery mode (tarragon_owner_recovery.cpp) */

	bool recovery = false;
	Dictionary recovery_info; // .godot/tarragon/recovery.json: why the last normal start failed.
	String recovery_path;
	Dictionary recovery_files; // What can run in the editor, with its content's MD5.
	HashMap<String, bool> tool_scripts;
	HashMap<String, String> editor_file_md5;
	bool recovery_look = true;
	bool leave_recovery = false;
	bool start_confirmed = false;
	uint64_t settled_msec = 0;
	bool restart_expected = false; // Another owner comes after this one, and takes its requests.
	bool handing_over = false; // That one is an editor window.
	Dictionary last_crash;

	void _begin_recovery();
	Dictionary _recovery_notice() const;
	bool _is_tool_script(const String &p_path);
	Dictionary _editor_files();
	String _uses_digest(const String &p_path, uint64_t &r_newest) const;
	void _release_skips();
	void _retry_skips();
	void _append_crash_errors(Array &r_errors) const;
	void _after_scan_recovery();
	void _process_recovery();
	void _send_again(uint64_t p_client, const Variant &p_id);

	// Files this process loaded and cannot replace: editor plugins with the scripts
	// they use, and native libraries (stage 9, tarragon_owner_restart.cpp).
	struct NeededRestart {
		String path;
		String reason;
		String stamp; // Names the version on disk.
	};
	bool plugins_known = false;
	Array plugins_enabled; // As the editor started with them.
	HashMap<String, String> plugin_files; // With the MD5 of what was loaded.
	HashSet<String> plugin_files_touched;
	HashSet<String> extensions_listed; // Extensions the engine tried to load as it started.
	Vector<NeededRestart> needed_restarts;
	HashMap<String, String> restarted_for; // What this process was started for. Not a second time.
	Array restarted_report; // The same, until a sync has said it.
	void _read_restart_note();
	void _find_plugin_files();
	void _find_needed_restarts();
	String _restart_blocker() const;
	bool _restart_if_needed();
	void _make_way();
	Array _needed_restarts_report() const;
	void _append_restarts(Dictionary &r_result);

	// Memory for runs (tarragon_owner_runs.cpp).
	int64_t free_mb = -1;
	int64_t free_physical_mb = -1;
	enum MemoryAnswer {
		MEMORY_ENOUGH,
		MEMORY_OTHERS_START, // There will be enough once other starts are over.
		MEMORY_RESERVED, // Runs that are live hold it, or are going to.
		MEMORY_SHORT, // No run gives it back.
	};
	MemoryAnswer _memory_for_run(Run &r_run, int p_starting);
	void _leave_start_place(Run &r_run);
	static String _memory_key(const Run &p_run);
	String _memory_text(const Run &p_run) const;
	static Dictionary _memory_status();

	/* Stage 10: checks of a commit or the git index (tarragon_owner_tree.cpp) */

	struct TreeCheck {
		uint64_t client = 0;
		Variant id;
		int64_t pid = 0; // 0 when no script or shader has to be checked again.
		String dir;
		uint64_t started_msec = 0;
		bool timed_out = false;
		Dictionary answer;
		Array reference_errors;
		Array warnings;
		HashSet<String> changed; // By the tree, against the one before it.
		HashSet<String> hidden; // On disk and not in the tree.
		HashSet<String> not_imported;
		// The tree before this one, to tell which errors it has as well.
		String base; // Empty for a first commit.
		String prefix; // Of the project in its repository.
		HashMap<String, char32_t> changes;
		HashMap<String, String> view; // Where the process reads a file whose version differs from the disk.
		Dictionary spec;
		HashSet<String> unknown_at_base;
		uint64_t asked_msec = 0;
		bool at_base = false;
		bool has_found = false;
		Dictionary found;
		Dictionary found_at_base;
		HashSet<String> names_gone; // Classes and autoloads that only the tree before it has.
	};
	Vector<TreeCheck> tree_checks;
	uint64_t next_tree_check = 1;
	static void _forget_git_environment();
	Dictionary _op_check_tree(PendingSync &r_sync);
	void _process_tree_checks();
	struct TreeError {
		String path;
		int line = -1;
		int column = -1;
		String message;
		bool ours = false;
		int users = 0;
	};
	void _collect_tree_errors(const TreeCheck &p_check, Vector<TreeError> &r_errors, Array &r_not_imported) const;
	bool _start_tree_process(TreeCheck &r_check, const String &p_dir, const Dictionary &p_spec);
	bool _start_base_check(TreeCheck &r_check);
	void _finish_tree_check(TreeCheck &r_check);

	/* Stage 12: bakes, exports and ignored folders (tarragon_owner_bake.cpp,
	   tarragon_owner_export.cpp, tarragon_owner_ignored.cpp) */

	// A checksum that holds as long as the file keeps its date and size.
	struct BakeHash {
		uint64_t modified = 0;
		int64_t size = 0;
		String hash;
	};
	// What a bake is and what has changed since it last ran.
	struct BakeState {
		String id;
		String path;
		Ref<TarragonBake> bake;
		String error; // It cannot be run.
		HashMap<String, String> inputs; // With their checksums.
		HashSet<String> found; // Inputs that it does not name.
		HashSet<String> outputs; // The ones that exist, and the ones it wrote last time.
		PackedStringArray reasons; // Why it is stale.
		PackedStringArray edited; // Outputs that something else changed.
	};
	struct BakeProgram;
	// One "bake" request. It goes back through a sync after each bake.
	struct BakeJob {
		uint64_t client = 0;
		Variant id;
		bool mcp = false;
		Dictionary params;
		BakeState current;
		String run; // What bakes: a run, or a program.
		BakeProgram *program = nullptr;
		HashSet<String> done;
		Array baked;
		Array failed;
		uint64_t started_msec = 0;
	};
	HashMap<String, BakeHash> bake_hashes;
	HashMap<int64_t, BakeJob> bake_jobs;
	int64_t next_bake_job = 1;
	String _bake_hash(const String &p_path);
	void _expand_bake_paths(const PackedStringArray &p_given, HashSet<String> &r_paths, PackedStringArray &r_missing) const;
	void _find_bakes(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const;
	BakeState _bake_state(const String &p_path);
	Dictionary _bake_entry(const BakeState &p_state) const;
	void _append_bakes(Dictionary &r_result);
	bool _write_bake_lock(const BakeState &p_state, const HashMap<String, String> &p_inputs, const PackedStringArray &p_found, const PackedStringArray &p_folders, const HashSet<String> &p_outputs);
	bool _bake_needs(const BakeState &p_state, const BakeState &p_other) const;
	bool _start_bake(BakeJob &r_job, const BakeState &p_state, String &r_error);
	bool _start_bake_program(BakeJob &r_job, const Ref<TarragonBake> &p_bake);
	bool _program_ended(BakeProgram *p_program, Dictionary &r_result);
	void _bake_ended(BakeJob &r_job, const Dictionary &p_result);
	Dictionary _op_bake(PendingSync &r_sync);
	void _process_bakes();
	void _stop_bakes();

	// An exported game that was started to see whether it opens.
	struct ExportCheck {
		uint64_t client = 0;
		Variant id;
		Dictionary answer;
		String dir;
		String log;
		int64_t pid = 0;
		bool hidden = false; // It draws, in a window that is not shown.
		double seconds = 5.0;
		uint64_t started_msec = 0;
	};
	Vector<ExportCheck> export_checks;
	int64_t next_export_check = 1;
	Ref<EditorExportPreset> _export_preset(const String &p_name, String &r_error) const;
	bool _list_exported_files(const String &p_dir, const String &p_preset, const Vector<String> &p_needed, Dictionary &r_info, String &r_error);
	Dictionary _op_export(PendingSync &r_sync);
	bool _start_exported(ExportCheck &r_check, const String &p_path);
	void _process_export_checks();

	bool skip_ignored = false; // git config tarragon.skipIgnored
	Mutex ignored_mutex; // For the two below. The scan thread uses them.
	HashSet<String> ignored_folders;
	HashSet<String> new_files; // Met by the scan for the first time.
	bool had_file_cache = false; // The project was opened before.
	static bool _hook_skip_folder(const String &p_path);
	void _read_ignored_folders(bool p_first);
	void _refresh_ignored_folders();
	void _find_unused_imports();

	bool _acquire_or_take_over();
	void _refuse(const Dictionary &p_endpoint);
	void _start_serving();
	void _shutdown();
	void _write_endpoint();
	Dictionary _read_endpoint() const;
	Dictionary _blocking_request(int p_port, const String &p_token, const String &p_method, uint64_t p_timeout_msec) const;

	void _journal(const String &p_kind, const String &p_path, const String &p_detail = String(), const String &p_file = String());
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
	void _queue_all_scripts();
	void _queue_dependents(const String &p_path);
	int _count_waiting_users(const String &p_path) const;
	bool _waits_for_another(const String &p_path) const;
	void _queue_waiting_scripts();
	void _find_scripts_naming(const HashSet<String> &p_names, Vector<String> &r_paths) const;
	void _queue_scripts_naming(const HashSet<String> &p_names);
	void _queue_scripts_preloading(const HashSet<String> &p_paths);
	void _find_unreported_scripts();
	void _validate(const String &p_path);
	void _collect_scripts(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths) const;
	static bool _is_kept(const String &p_path);
	void _collect_invalid_imports(EditorFileSystemDirectory *p_dir, Array &r_paths) const;
	int _count_files(EditorFileSystemDirectory *p_dir) const;

	void _handle(const TarragonServer::Request &p_request);
	void _request_sync(const TarragonServer::Request &p_request, bool p_check_all);
	Dictionary _build_sync_result(const PendingSync &p_sync);
	Dictionary _status() const;
	void _read_resource(const TarragonServer::Request &p_request);
	void _stat_file(const TarragonServer::Request &p_request);
	// The file system's lists are being rebuilt during a scan, so these wait.
	struct WaitingStat {
		TarragonServer::Request request;
		uint64_t deadline_msec = 0;
	};
	Vector<WaitingStat> waiting_stats;
	void _process_stats();
	void _class_info(const TarragonServer::Request &p_request);
	// Lists the owner methods that MCP clients see as tools (tarragon_owner_tools.cpp).
	void _register_tools();
	static Variant _to_json(const Variant &p_value, int p_depth = 0);

	void _on_sources_changed(bool p_exist);
	void _on_resources_reimported(const Vector<String> &p_resources);

protected:
	void _notification(int p_what);

public:
	virtual String get_plugin_name() const override { return "Tarragon"; }

	// The same as a request over the port, for the editor's own screens.
	void call_local(const String &p_method, const Dictionary &p_params, const Callable &p_then);

	TarragonOwner();
	~TarragonOwner();
};
