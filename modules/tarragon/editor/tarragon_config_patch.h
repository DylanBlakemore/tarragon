/**************************************************************************/
/*  tarragon_config_patch.h                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/templates/vector.h"
#include "core/variant/variant.h"

// Key-level edits of settings files in the engine's text format
// (project.godot, export_presets.cfg). The engine writes these files whole
// from memory. This turns such a write into a change of the keys that differ,
// applied to the file as it is on disk, so comments, order and keys changed by
// someone else stay as they are.
class TarragonConfigPatch {
public:
	struct Entry {
		String section;
		String key;
		String raw; // The value as written.
		String normal; // The value as the engine would write it, for comparison.
		int start = 0; // First character of the assignment.
		int value_start = 0;
		int value_end = 0; // One past the value.
		int line_end = 0; // One past the newline that ends the assignment.
	};

	struct Section {
		String name;
		int header_start = 0;
		int header_end = 0; // One past the newline after the header.
	};

	struct Document {
		Vector<Entry> entries;
		Vector<Section> sections;
		String newline = "\n";

		const Entry *find(const String &p_section, const String &p_key) const;
	};

	// False when the text is not in the format, with the reason in r_error.
	static bool scan(const String &p_text, Document &r_document, String &r_error);

	// Applies to p_disk every key that differs between p_base and p_new.
	// p_base is what this process last read from or wrote to the file and p_new
	// is what it would write now. r_changed lists "section/key" for each change.
	//
	// A key that p_base has and p_new lacks is deleted from the file, unless
	// p_was_removed is given and says no. The project file needs that: the
	// engine leaves out every value that equals its default, so a key missing
	// from p_new was only removed by this process if its value in memory differs
	// from the one in p_base.
	typedef bool (*WasRemoved)(const String &p_section, const String &p_key, const String &p_base_normal);
	static bool patch(const String &p_disk, const String &p_base, const String &p_new, String &r_out, PackedStringArray &r_changed, String &r_error, WasRemoved p_was_removed = nullptr);

	struct Difference {
		String section;
		String key;
		bool removed = false;
		Variant value;
		bool value_valid = false; // False when the value did not parse on its own.
	};

	// The keys whose value in p_to differs from p_from, and the keys only p_from has.
	static bool diff(const String &p_from, const String &p_to, Vector<Difference> &r_differences, String &r_error);
};
