/**************************************************************************/
/*  tarragon_guard.h                                                      */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/templates/vector.h"
#include "core/variant/variant.h"

// Keeps this process from writing a file it has a stale or lossy copy of.
//
// The files on disk are the source of truth and other programs change them at
// any time. The guard records what each file held when this process read it.
// A save over a file that holds something else by then is refused, as is a save
// of a resource whose load dropped data. It also turns whole-file writes of
// project.godot and export_presets.cfg into edits of the keys that changed.
//
// It is installed once per process through the TarragonHooks call sites and has no
// instance. Loads happen on worker threads, so the state sits behind a mutex.
class TarragonGuard {
public:
	struct Issue {
		String file;
		String kind;
		String where; // Node path, or "resource" / "sub_resource <id>".
		String detail; // Property, node or dependency name.
		int line = -1; // Where it is known.

		String message() const;
	};

	struct Refusal {
		String path;
		String reason;
	};

	struct Dialog {
		String title;
		String text;
	};

	enum ConfigFile {
		CONFIG_PROJECT,
		CONFIG_EXPORT_PRESETS,
		CONFIG_MAX,
	};

	static void install();
	static void uninstall();

	// In an unattended process a dialog is recorded and never opens.
	static void set_unattended(bool p_unattended);

	/* What this process has read */

	// True when the file holds something else than this process last read or wrote.
	static bool is_stale(const String &p_path);
	// True when the file holds exactly what this process last read or wrote.
	static bool is_current(const String &p_path);
	// Takes the file as it is on disk now for what this process knows.
	static void adopt(const String &p_path);
	// The file was moved. What this process read of it is known under the new path.
	static void moved(const String &p_from, const String &p_to);
	// Lets the next save of p_path through whatever the guard thinks of it. This
	// is for a person who has seen the reason and chosen to overwrite.
	static void allow_overwrite(const String &p_path);
	// A reason that refuses every save of p_path until it is cleared with an empty reason.
	static void set_block(const String &p_path, const String &p_reason);

	static Vector<Refusal> take_refusals();
	static Vector<Dialog> take_dialogs();

	/* Data a load could not keep */

	// Between these two calls every issue reported by a load is collected.
	// p_probe_path names a file that is loaded only to be looked at: that load
	// leaves alone what the guard knows about the copy of the file in memory.
	static void begin_collect(const String &p_probe_path);
	static Vector<Issue> end_collect();
	// The issues of the most recent load and instantiation of p_path.
	static Vector<Issue> get_live_issues(const String &p_path);

	/* Settings files */

	static const char *config_path(ConfigFile p_file);
	// True when the file on disk is what this process last wrote or read.
	static bool config_is_current(ConfigFile p_file);
	// Applies what changed in project.godot on disk to the settings in memory.
	static bool reload_project_settings(PackedStringArray &r_keys, String &r_error);
	// Records the text on disk as read, after export presets were loaded again.
	static void config_adopt(ConfigFile p_file);
};
