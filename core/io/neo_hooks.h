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

	// When set, the text resource saver writes its next file here in place of
	// the path it was given, while naming the given path in the content.
	static String text_save_redirect;

	// The text of project.godot as it was read at startup, which is before any
	// module exists to take config_loading.
	static String project_text_at_load;
	static bool project_text_at_load_valid;

	static void report_load_issue(const String &p_file, const char *p_kind, const String &p_where, const String &p_detail) {
		if (load_issue) {
			load_issue(p_file, p_kind, p_where, p_detail);
		}
	}
};

// What ResourceSaver::save returns when the resource_saving hook refuses.
#define NEO_ERR_SAVE_REFUSED ERR_FILE_ALREADY_IN_USE

#define NEO_LOSS_UNKNOWN_PROPERTY "unknown_property"
#define NEO_LOSS_VANISHED_NODE "vanished_node"
#define NEO_LOSS_VANISHED_PARENT "vanished_parent"
#define NEO_LOSS_NAME_CLASH "name_clash"
#define NEO_LOSS_MISSING_DEPENDENCY "missing_dependency"
