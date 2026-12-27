/**************************************************************************/
/*  tarragon_exported.h                                                   */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/templates/vector.h"

// A run that finds the project as an exported game does ("tarragon run --as-exported").
//
// The owner lists the files that an export would hold and what they are called in it.
// They are put into PackedData as the files of a pack are, and each is read where it
// lies in the project. So folder listings, .remap files, missing sources and the refusal
// of writes come from the code that serves a pack. The features are those of a debug
// template, and the process runs outside the project folder.
class TarragonExported {
	static bool active;
	static String project_dir;
	static String run_dir;

public:
	_FORCE_INLINE_ static bool is_active() { return active; }

	// Turns the source of a script into what the export stores for it. Set by the
	// GDScript module.
	static Vector<uint8_t> (*script_tokens)(const Vector<uint8_t> &p_source);

	// p_dir holds "files.txt". Each line is a letter and tab-separated fields:
	//   F path             the file of the project, under its own name
	//   A path place       the file at another place in the project, under this name
	//   S path source      a script as tokens
	//   R path target      a .remap file that leads to target
	//   C feature          a custom feature of the preset
	// To be called before the project's settings are read.
	static bool begin(const String &p_dir);
	// To be called once they are read, and before anything else of the project is.
	static void apply();

	// Tells the script that asked that an export cannot do this.
	static void refuse_write(const String &p_path, const char *p_what);
	// The value of a feature that differs from the one of an editor build.
	static bool decides_feature(const String &p_feature, bool &r_has);
	// An export has native libraries beside the program. A run takes them from the project.
	static String library_path(const String &p_path, const String &p_globalized);
};
