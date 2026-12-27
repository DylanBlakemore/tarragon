/**************************************************************************/
/*  tarragon_hooks.h                                                      */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/error/error_list.h"
#include "core/string/ustring.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/list.h"
#include "core/templates/local_vector.h"
#include "core/templates/safe_refcount.h"
#include "core/variant/variant.h"

class Object;
class Resource;
class ResourceImporter;

// One import of one file, as the store of imports sees it (modules/tarragon/editor/tarragon_import_store.h).
struct TarragonImportJob {
	String source;
	String base_path; // Outputs start with this.
	String group_file;
	ResourceImporter *importer = nullptr;
	int64_t uid = -1;
	const HashMap<StringName, Variant> *params = nullptr;
	const HashSet<StringName> *foreign_params = nullptr; // Added for old files of other formats, and never saved.
	Variant generator_parameters;

	// What the importer gives back. A restore fills these in.
	List<String> *variants = nullptr;
	List<String> *gen_files = nullptr;
	Variant *metadata = nullptr;

	// Hashes that are known without reading the files again. Empty when they are not.
	String source_md5;
	String dest_md5;

	void *trace = nullptr;
};

// The places where engine code calls into the tarragon module (modules/tarragon).
// Every pointer is null until the module installs it, and a null pointer
// leaves the stock behavior in place.
struct TarragonHooks {
	// A resource file is about to be read. p_path is the file that is opened,
	// after remaps. Called from loader threads as well as the main thread.
	static void (*resource_loading)(const String &p_path);

	// A resource is about to be written to p_path. Any result but OK refuses
	// the save, and ResourceSaver::save returns that result.
	static Error (*resource_saving)(const Resource *p_resource, const String &p_path);
	static void (*resource_saved)(const String &p_path);

	// Loading met data that the next save of p_file would drop. p_kind is one
	// of the TARRAGON_LOSS_* names, p_where is a node path or a resource id inside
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
	// The scan met a folder. True leaves it out, as a .gdignore file in it does.
	// Called from the scan thread.
	static bool (*skip_folder)(const String &p_path);

	// When set, the text resource saver appends to this in place of writing the
	// path it was given. The text is the one that path would get.
	static LocalVector<uint8_t> *text_save_buffer;

	// The text of project.godot as it was read at startup, which is before any
	// module exists to take config_loading.
	static String project_text_at_load;
	static bool project_text_at_load_valid;

	/* Crashes (modules/tarragon/editor/tarragon_crash.h) */

	// The process starts (p_begin) or ends work on one file whose content could
	// crash it. p_kind is "scan", "import", "check" or "resource". The answer to a
	// start is false when the file crashed the engine before and is to be left
	// alone. Called from any thread, and nested on one thread.
	static bool (*file_work)(const String &p_path, const char *p_kind, bool p_begin);
	// The process is crashing. Called first thing by the crash handler.
	static void (*crashed)(uint32_t p_code);
	// Nobody is there to answer a message box: what it would say is printed, and
	// a crash ends the process at once. Set by --tarragon-serve, --tarragon-window and --tarragon-run.
	static bool unattended;

	/* Runs (modules/tarragon/runtime). These are set from the command line of a game process. */

	// --tarragon-hidden: the main window is created and never shown, and the real
	// renderer draws into it. Nothing takes focus, grabs the mouse or changes
	// the cursor.
	static bool hidden_window;
	// --tarragon-user-dir <dir>: what user:// is, in place of the project's own folder.
	static String user_dir;
	static String cache_dir; // Shader and pipeline caches that runs share, when set.
	// --tarragon-run <file>: the description of the run this process is.
	static String run_spec;
	// --tarragon-tree <dir>: this process checks a commit or the git index, and ends
	// (modules/tarragon/editor/tarragon_tree_check.h).
	static String tree_dir;
	// Files that are read from another place than their own, by res:// path and by
	// the absolute path of project.godot. A file that is to seem missing leads to a
	// path that does not exist. Filled before anything is read, and not changed after.
	static HashMap<String, String> *file_view;
	static bool load_file_view(const String &p_path);
	// What scripts get as the command line of the process, when not empty. Suites of
	// a test addon run in a warm process, and games ask here whether a script runs them.
	static Vector<String> arguments_shown;
	// Called during startup of a game process, with one of the TARRAGON_STAGE_* values.
	static void (*game_stage)(int p_stage);

	/* Leaks (modules/tarragon/runtime/tarragon_leaks.h) */

	// The scene tree is freed. The script languages and the classes are still there.
	static void (*leaving)();
	// The objects that are left when the object database closes. True means the hook
	// has told about them, and the engine's count is not printed.
	static bool (*objects_left)(const uint64_t *p_ids, uint32_t p_count);

	/* The store of imports (modules/tarragon/editor/tarragon_import_store.h). Called from any thread. */

	// Puts the outputs of an earlier import with the same inputs in place. False
	// when there is none, and then nothing has changed.
	static bool (*import_restore)(TarragonImportJob &r_job);
	// Around the call of the importer, on the same thread.
	static void (*import_started)(TarragonImportJob &r_job);
	static void (*import_ended)(TarragonImportJob &r_job, Error p_error);
	// The outputs and the .import file are on disk.
	static void (*import_done)(TarragonImportJob &r_job, const Vector<String> &p_outputs);
	static void (*import_batch_ended)();

	// A loader has set a property of p_object to the value p_file holds for it.
	// Reports a property that is not there, and null where the type has none.
	static void report_value_set(const String &p_file, Object *p_object, const String &p_where, const StringName &p_name, const Variant &p_value, bool p_valid);

	static void report_load_issue(const String &p_file, const char *p_kind, const String &p_where, const String &p_detail) {
		if (load_issue) {
			load_issue(p_file, p_kind, p_where, p_detail);
		}
	}
};

// Marks the work on one file for as long as it lives.
class TarragonFileWork {
	const String path;
	const char *kind = nullptr;
	bool allowed = true;

public:
	bool is_allowed() const { return allowed; }

	TarragonFileWork(const String &p_path, const char *p_kind) :
			path(p_path), kind(p_kind) {
		allowed = !TarragonHooks::file_work || TarragonHooks::file_work(path, kind, true);
	}
	~TarragonFileWork() {
		if (allowed && TarragonHooks::file_work) {
			TarragonHooks::file_work(path, kind, false);
		}
	}
	TarragonFileWork(const TarragonFileWork &) = delete;
	TarragonFileWork &operator=(const TarragonFileWork &) = delete;
};

// What an import reads besides its source file is noted while it runs, so that its
// outputs can be used again where all of that is the same.
struct TarragonInputs {
	enum Kind {
		FILE_READ,
		FILE_WRITTEN,
		FILE_PROBED, // Only whether it exists.
		RESOURCE_LOADED,
		RESOURCE_REFERRED, // Its content does not enter the output, only a reference to it.
		OTHER_IMPORT,
		FOLDER_LISTED, // By a script: the names in it.
	};
	static SafeNumeric<uint32_t> traces; // Imports being traced, on all threads.
	static void (*path_noted)(Kind p_kind, const String &p_path);
	static void (*setting_noted)(const StringName &p_name, const Variant &p_value);
	static void (*held)(bool p_held); // Until released, nothing on this thread is noted.

	_FORCE_INLINE_ static bool is_tracing() { return traces.get() > 0 && path_noted; }
	_FORCE_INLINE_ static void note(Kind p_kind, const String &p_path) {
		if (unlikely(is_tracing())) {
			path_noted(p_kind, p_path);
		}
	}
};

// Nothing is noted while it lives.
class TarragonInputsHeld {
	bool active;

public:
	TarragonInputsHeld() :
			active(TarragonInputs::is_tracing()) {
		if (active) {
			TarragonInputs::held(true);
		}
	}
	~TarragonInputsHeld() {
		if (active) {
			TarragonInputs::held(false);
		}
	}
	TarragonInputsHeld(const TarragonInputsHeld &) = delete;
	TarragonInputsHeld &operator=(const TarragonInputsHeld &) = delete;
};

// What ResourceSaver::save returns when the resource_saving hook refuses.
#define TARRAGON_ERR_SAVE_REFUSED ERR_FILE_ALREADY_IN_USE

// The engine is up. No script of the project has run yet.
#define TARRAGON_STAGE_BEGIN 2
// The main loop exists. No autoload has been created yet.
#define TARRAGON_STAGE_MAIN_LOOP 0
// Autoloads and the main scene are instantiated, and nothing has entered the tree.
#define TARRAGON_STAGE_STARTED 1

#define TARRAGON_LOSS_UNKNOWN_PROPERTY "unknown_property"
#define TARRAGON_LOSS_VANISHED_NODE "vanished_node"
#define TARRAGON_LOSS_VANISHED_PARENT "vanished_parent"
#define TARRAGON_LOSS_NAME_CLASH "name_clash"
#define TARRAGON_LOSS_MISSING_DEPENDENCY "missing_dependency"
#define TARRAGON_LOSS_NULL_VALUE "null_value" // p_detail is "name: type".
