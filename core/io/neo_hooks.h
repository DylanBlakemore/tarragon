/**************************************************************************/
/*  neo_hooks.h                                                           */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/error/error_list.h"
#include "core/string/ustring.h"

class Object;
class Resource;

// The places where engine code calls into the neo module (modules/neo).
// Every pointer is null until the module installs it, and a null pointer
// leaves the stock behavior in place.
struct NeoHooks {
	// A resource file is about to be read. p_path is the file that is opened,
	// after remaps. Called from loader threads as well as the main thread.
	static void (*resource_loading)(const String &p_path);

	// A resource is about to be written to p_path. Any result but OK refuses
	// the save, and ResourceSaver::save returns that result.
	static Error (*resource_saving)(const Resource *p_resource, const String &p_path);
	static void (*resource_saved)(const String &p_path);

	// Loading met data that the next save of p_file would drop. p_kind is one
	// of the NEO_LOSS_* names, p_where is a node path or a resource id inside
	// the file, p_detail names the property, node or dependency.
	static void (*load_issue)(const String &p_file, const char *p_kind, const String &p_where, const String &p_detail);

	// A settings file (project.godot, export_presets.cfg) is about to be
	// written whole. r_text holds the full text the engine would write. The
	// hook may replace it with the text to write. False refuses the save.
	static bool (*config_saving)(const String &p_path, String &r_text);
	// A settings file is about to be read.
	static void (*config_loading)(const String &p_path);

	// A window is about to be shown. True means the hook dealt with it and the
	// window stays hidden.
	static bool (*window_showing)(Object *p_window);

	// The editor is about to look for scenes and settings that changed on disk
	// and ask the user about them. True means the hook has dealt with them.
	static bool (*editor_external_changes)();

	// The editor is about to show a message dialog. True means the hook took
	// the message and no dialog opens.
	static bool (*editor_message)(const String &p_title, const String &p_text);

	// The user chose to overwrite the file on disk with what the editor holds.
	static void (*overwrite_allowed)(const String &p_path);

	// The scene at p_path is about to be instantiated.
	static void (*scene_instantiating)(const String &p_path);

	// The editor's file scan met a file it did not know, before it reads the
	// file's identity, or is about to delete the sidecars of a file that is gone
	// (p_removed). The first is called from the scan thread.
	static void (*scan_identity)(const String &p_path, bool p_removed);

	// When set, the text resource saver writes its next file here in place of
	// the path it was given, while naming the given path in the content.
	static String text_save_redirect;

	// The text of project.godot as it was read at startup, which is before any
	// module exists to take config_loading.
	static String project_text_at_load;
	static bool project_text_at_load_valid;

	/* Crashes (modules/neo/editor/neo_crash.h) */

	// The process starts (p_begin) or ends work on one file whose content could
	// crash it. p_kind is "scan", "import", "check" or "resource". The answer to a
	// start is false when the file crashed the engine before and is to be left
	// alone. Called from any thread, and nested on one thread.
	static bool (*file_work)(const String &p_path, const char *p_kind, bool p_begin);
	// The process is crashing. Called first thing by the crash handler.
	static void (*crashed)(uint32_t p_code);
	// Nobody is there to answer a message box: what it would say is printed, and
	// a crash ends the process at once. Set by --neo-serve, --neo-window and --neo-run.
	static bool unattended;

	/* Runs (modules/neo/runtime). These are set from the command line of a game process. */

	// --neo-hidden: the main window is created and never shown, and the real
	// renderer draws into it. Nothing takes focus, grabs the mouse or changes
	// the cursor.
	static bool hidden_window;
	// --neo-user-dir <dir>: what user:// is, in place of the project's own folder.
	static String user_dir;
	static String cache_dir; // Shader and pipeline caches that runs share, when set.
	// --neo-run <file>: the description of the run this process is.
	static String run_spec;
	// Called during startup of a game process, with one of the NEO_STAGE_* values.
	static void (*game_stage)(int p_stage);

	static void report_load_issue(const String &p_file, const char *p_kind, const String &p_where, const String &p_detail) {
		if (load_issue) {
			load_issue(p_file, p_kind, p_where, p_detail);
		}
	}
};

// Marks the work on one file for as long as it lives.
class NeoFileWork {
	const String path;
	const char *kind = nullptr;
	bool allowed = true;

public:
	bool is_allowed() const { return allowed; }

	NeoFileWork(const String &p_path, const char *p_kind) :
			path(p_path), kind(p_kind) {
		allowed = !NeoHooks::file_work || NeoHooks::file_work(path, kind, true);
	}
	~NeoFileWork() {
		if (allowed && NeoHooks::file_work) {
			NeoHooks::file_work(path, kind, false);
		}
	}
	NeoFileWork(const NeoFileWork &) = delete;
	NeoFileWork &operator=(const NeoFileWork &) = delete;
};

// What ResourceSaver::save returns when the resource_saving hook refuses.
#define NEO_ERR_SAVE_REFUSED ERR_FILE_ALREADY_IN_USE

// The engine is up. No script of the project has run yet.
#define NEO_STAGE_BEGIN 2
// The main loop exists. No autoload has been created yet.
#define NEO_STAGE_MAIN_LOOP 0
// Autoloads and the main scene are instantiated, and nothing has entered the tree.
#define NEO_STAGE_STARTED 1

#define NEO_LOSS_UNKNOWN_PROPERTY "unknown_property"
#define NEO_LOSS_VANISHED_NODE "vanished_node"
#define NEO_LOSS_VANISHED_PARENT "vanished_parent"
#define NEO_LOSS_NAME_CLASH "name_clash"
#define NEO_LOSS_MISSING_DEPENDENCY "missing_dependency"
