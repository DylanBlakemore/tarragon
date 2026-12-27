/**************************************************************************/
/*  tarragon_script_check.h                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/object/editor_language.h"
#include "core/object/ref_counted.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"

class GDScriptParserRef;

// Checks GDScript files the way the script editor does, with two additions.
//
// The engine frees the parsed form of a script's dependencies when the check of
// that script ends, so checking a project parses a widely used script once for
// every script that uses it. Here the parsed dependencies stay in memory until
// release().
//
// A check also reports a hash of what other scripts can see of the script, and
// which scripts the check read. With both, a change to one script leads to the
// scripts it can break.
class TarragonScriptCheck {
public:
	struct Facts {
		uint32_t interface_hash = 0; // 0 when the file does not parse or its base does not resolve: nothing in it can be used.
		// Covers what the load of a scene or resource depends on: whether the script
		// compiles, and its variables. All of a tool script, whose code runs then.
		uint32_t scene_hash = 0;
		bool is_tool = false;
		HashSet<String> bases; // Paths of the scripts it extends, all the way up.
		HashSet<String> used; // Paths of the scripts whose content the check depended on.
		// The dependents checked so far saw an older version of this file.
		bool was_outdated = false;
	};

private:
	HashMap<GDScriptParserRef *, Ref<GDScriptParserRef>> held;
	uint64_t memory_before = 0;

	void _hold();

public:
	static bool handles(const String &p_path);

	bool check(const String &p_source, const String &p_path, List<EditorLanguage::ScriptError> *r_errors, List<EditorLanguage::Warning> *r_warnings, Facts &r_facts);

	// Drops what is known of a file whose content changed or that is gone, and
	// of every script parsed with its help.
	void forget(const String &p_path);
	void release();

	~TarragonScriptCheck() { release(); }
};
