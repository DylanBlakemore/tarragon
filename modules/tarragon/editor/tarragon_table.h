/**************************************************************************/
/*  tarragon_table.h                                                      */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "tarragon_scan.h"

#include "core/object/property_info.h"
#include "core/object/script_language.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/pair.h"

// Property values of scenes and resources, read from and written into the text
// of their files.
//
// Nothing a file refers to is loaded. A reference stands in a value as an empty
// Resource whose path is the file it names, or "file::id" for a resource inside
// the same file. Types, hints and defaults come from the class.
//
// One object serves one command. What it has read stays the same until it ends.
class TarragonTable {
public:
	struct Reference {
		String type;
		String path;
		int section = -1;
	};

	struct File {
		String path;
		String text;
		String md5;
		bool bom = false;
		bool scene = false;
		bool whole = false; // False when only the part up to the root node was read.
		String error; // Why it cannot be used.
		TarragonScan::TextFile scan;
		HashMap<String, Reference> references; // [ext_resource] by id.
		HashMap<String, int> parts; // [sub_resource] by id.
		HashMap<String, int> nodes; // [node] by its path from the root, "." for the root.
		int main = -1; // [resource], or the root node.
	};

	struct Class {
		String name; // As people call it: the class_name, the script's path, or the native class.
		StringName native;
		Ref<Script> script;
		Vector<PropertyInfo> properties; // In the order the saver writes them.
		HashMap<String, int> rank;
		HashMap<String, Variant> defaults;
	};

	// What a caller means by a class.
	struct Target {
		String name;
		StringName native;
		String script_path; // Empty for a native class.
		bool is_node = false;
	};

	// A resource or node: the part of a file that holds its properties.
	struct Place {
		File *file = nullptr;
		int section = -1;
		const Class *type = nullptr;
		bool is_valid() const { return file && section >= 0 && type; }
	};

	struct Cell {
		enum State {
			MISSING, // The class has no such property, or a reference on the way is empty.
			DEFAULT,
			INHERITED, // From the scene this one inherits or instances.
			SET,
		};
		State state = MISSING;
		Place place; // Where the value belongs, also when it is not set.
		PropertyInfo info;
		Variant value;
		Variant fallback; // What it is when the file says nothing.
		String raw; // As written.
		String error;
		String locked; // Why it can be read here and not written.
	};

	struct Change {
		Place place;
		PropertyInfo info;
		Variant value;
		Variant fallback;
	};

	struct Range {
		bool valid = false;
		double min = 0;
		double max = 0;
		double step = 0;
		bool or_less = false;
		bool or_greater = false;
		bool degrees = false; // Stored in radians, with bounds in degrees.
		String unit;
	};

private:
	HashMap<String, File> files;
	HashMap<String, Class> classes;

	int depth = 0; // Scenes that inherit from each other in a circle end here.

	void _scan(File &r_file);
	const Class *_class_for(const StringName &p_native, const String &p_script_path);
	String _node_of(const File &p_file, int p_section) const;
	Place _base_place(const Place &p_place);
	Cell _own_cell(const Place &p_place, const String &p_property);
	Place _follow(const Place &p_place, const Variant &p_value, String &r_error);
	String _type_for_saving(const String &p_path);
	bool _types_a_container(File &r_file, const String &p_script);
	String _text_of(const Change &p_change, const String &p_raw, File *p_file, HashMap<String, String> &r_added);

public:
	/* Files */

	// p_whole: false reads a scene up to the end of its root node.
	File *open(const String &p_path, bool p_whole = true);
	bool has(const String &p_path) const { return files.has(p_path); }
	void close(const String &p_path) { files.erase(p_path); } // Only when no Place is in it.
	static const TarragonScan::TextEntry *entry(const File &p_file, int p_section, const String &p_property);
	// A node's own type, script and instanced scene, as far as its section says.
	static void node_type(const File &p_file, int p_section, StringName &r_type, String &r_script, String &r_instance);
	// The type a model's root node gets, from its import settings.
	static bool imported_type(const String &p_path, StringName &r_type, String &r_script);
	static String attribute(const File &p_file, int p_section, const String &p_key);

	Place main_place(const String &p_path, bool p_whole = false);
	Place part_place(File *p_file, const String &p_id);
	Place node_place(File *p_file, const String &p_node);
	Place place_of_section(File *p_file, int p_section);

	/* Classes */

	static bool find_target(const String &p_name, Target &r_target, String &r_error);
	static bool is_a(const Class &p_class, const Target &p_target);
	static bool name_is_a(const String &p_name, const String &p_parent); // Native and global classes.
	const Class *native_class(const StringName &p_native) { return _class_for(p_native, String()); }

	/* Values */

	bool parse(File *p_file, const String &p_raw, Variant &r_value, String &r_error);
	// p_column is a property, or a chain of them that follows references: combat.max_range.
	Cell cell(const Place &p_place, const String &p_column);

	static Range range_of(const PropertyInfo &p_info);
	// The names of an enum or of flags with their values.
	static Vector<Pair<String, Variant>> names_of(const PropertyInfo &p_info);
	static PropertyInfo element_of(const PropertyInfo &p_info); // For a typed array.

	// Turns what a caller sent into a value of the property's type and checks it
	// against the property's hint. A string stands for a value in the engine's
	// notation unless the property is text.
	static bool convert(const PropertyInfo &p_info, const Variant &p_given, bool p_any_range, Variant &r_value, String &r_error);
	static bool same(const Variant &p_a, const Variant &p_b);

	/* Writing */

	// The text of the file after the changes. Every change has to be in that file.
	bool plan(File *p_file, const Vector<Change> &p_changes, String &r_text, String &r_error);
};
