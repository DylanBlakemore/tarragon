/**************************************************************************/
/*  tarragon_index.h                                                      */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "tarragon_scan.h"

#include "core/io/resource_uid.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"

class EditorFileSystemDirectory;

// Every place in the project that names another project file, with the
// position of the name in the file that holds it.
//
// The engine knows the dependencies of a resource and nothing of a path
// written in a script, in a string property, in project.godot or in an export
// preset. This index has all of them, so that a move, a copy or a delete can
// say who is affected and a move can rewrite each one.
class TarragonIndex {
public:
	struct Site {
		enum Kind {
			PATH, // A res:// path, or a path relative to the holder's folder.
			UID, // A uid:// text on its own.
		};
		enum Role {
			EXT_RESOURCE, // [ext_resource path=... uid=...] in a scene or resource.
			PRELOAD, // preload("...") in a script.
			EXTENDS, // extends "..." in a script.
			INCLUDE, // #include "..." in a shader.
			STRING, // Any other string in a script, scene or resource.
			SETTING, // A value in project.godot or another .cfg file.
			IMPORT, // An import option in a .import file.
			BINARY, // A dependency of a binary resource. It has no position.
			MENTION, // Text in a data or documentation file.
		};
		Kind kind = PATH;
		Role role = STRING;
		bool relative = false;
		bool dynamic = false; // The string is one piece of a path put together at run time.
		bool raw_string = false; // An r"..." literal: nothing is escaped.
		int start = -1; // The path text in the holder. -1 when there is no position.
		int end = -1;
		int line = 0;
		String raw; // The text at [start, end).
		String target; // PATH: the res:// path it resolves to, with no trailing slash. UID: the uid:// text.
		String where; // The ext_resource id, or the setting's key.
		// An ext_resource carries a uid next to its path. The engine follows the uid.
		String ext_uid;
		int ext_uid_start = -1;
		int ext_uid_end = -1;
		int ext_uid_attr_start = -1; // The whole uid="..." attribute, for removing it.
		int ext_uid_attr_end = -1;
	};

	struct Problem {
		int line = 0;
		String message;
	};

	struct File {
		uint64_t modified = 0;
		String md5;
		bool positions = false; // Sites have positions and can be rewritten in the text.
		bool rewrite_mentions = false; // A data file whose mentions a move rewrites.
		ResourceUID::ID uid = ResourceUID::INVALID_ID; // What the file itself declares.
		Vector<Site> sites;
		Vector<Problem> problems; // An id used twice inside the file.
		bool has_null = false; // A scene or resource in which some property is null.
		bool seen = false;
	};

	// A file the index knew that is no longer in the project.
	struct Gone {
		String path;
		ResourceUID::ID uid = ResourceUID::INVALID_ID;
		String md5;
	};

private:
	HashMap<String, File> files;
	HashSet<String> stale;
	bool built = false;
	int files_read = 0;

	void _visit(EditorFileSystemDirectory *p_dir, Vector<String> *r_added);
	static void _list(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths);
	bool _update(const String &p_path, ResourceUID::ID p_uid, uint64_t p_modified, bool p_imported = false);
	static void _scan(const String &p_path, const String &p_text, File &r_file);
	static void _scan_script(const String &p_path, const String &p_text, File &r_file);
	static void _scan_text_resource(const String &p_path, const String &p_text, File &r_file);
	static void _scan_settings(const String &p_path, const String &p_text, File &r_file, Site::Role p_role, const String &p_only_section);
	static void _scan_shader(const String &p_path, const String &p_text, File &r_file);
	static void _scan_mentions(const String &p_text, File &r_file);
	static void _scan_binary(const String &p_path, File &r_file);
	static bool _add_path(File &r_file, Site p_site, const String &p_holder, const String &p_value, int p_content_start, bool p_may_be_relative);

public:
	// Brings the index in line with the file list of the last scan. A file is
	// read again when the scan saw it change or when it was invalidated here.
	void refresh(Vector<Gone> *r_gone = nullptr, Vector<String> *r_added = nullptr);
	// Forgets what is known about one file, so that the next refresh reads it.
	void invalidate(const String &p_path);
	bool is_built() const { return built; }
	int get_files_read() const { return files_read; }

	const HashMap<String, File> &get_files() const { return files; }
	const File *get_file(const String &p_path) const { return files.getptr(p_path); }

	// The path a site leads to now: its own path, or for a uid the file the engine
	// has under that uid. Empty when it leads nowhere.
	static String resolve(const Site &p_site);
	static String uid_path(const String &p_uid_text);

	// The text to write at a site so that, held by p_holder, it names p_target.
	static String spell(const Site &p_site, const String &p_holder, const String &p_target);

	// The sites in a text that is not, or not yet, the content of p_path.
	static Vector<Site> scan_text(const String &p_path, const String &p_text);

	static String role_name(Site::Role p_role);
	static bool reads_as_text(const String &p_path);
	static bool read_text(const String &p_path, String &r_text, String *r_md5 = nullptr, bool *r_bom = nullptr);
	static Error write_text(const String &p_path, const String &p_text, bool p_bom = false);
};
