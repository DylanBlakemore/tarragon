/**************************************************************************/
/*  tarragon_scan.h                                                       */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/templates/vector.h"

// Reads the project's text files far enough to say where each name and each
// string sits, by character offset. The engine's own parsers give values and
// lose positions; a refactor needs the positions so that it can change one
// name and leave the rest of the file byte for byte as it was.
//
// What a name means is decided elsewhere, with the engine (see TarragonIndex and
// the rename code). These functions only find text.
namespace TarragonScan {

/* GDScript */

struct Token {
	enum Type {
		IDENTIFIER,
		STRING,
		NUMBER,
		SYMBOL,
		GET_NODE, // $Body/Arm, %Arm. A quoted path ($"Body/Arm") is a STRING with a prefix.
	};
	Type type = SYMBOL;
	int start = 0; // The whole token.
	int end = 0;
	int content_start = 0; // Inside the quotes of a string. After the "$" of a node path.
	int content_end = 0;
	String text; // The identifier, the symbol, the node path, or the string's value.
	bool raw = false; // r"...": a backslash is itself.
	char32_t prefix = 0; // & ^ $ % in front of a string.
	int line = 1;
};

Vector<Token> gdscript(const String &p_source);

/* The engine's text format: .tscn, .tres, project.godot, .cfg, .import */

struct TextSection {
	String tag; // "node", "ext_resource", "application". Empty for what precedes the first header.
	int start = 0;
	int header_end = 0; // Past the "]".
	int end = 0; // Where the next section starts.
	int line = 1;
	int first_entry = 0;
	int entry_count = 0;
};

// One attribute of a header (name="Player") or one property of a body (hp = 3).
struct TextEntry {
	int section = -1;
	bool header = false;
	String key;
	int key_start = 0;
	int key_end = 0;
	int value_start = 0;
	int value_end = 0;
	int line = 1;
	int first_string = 0;
	int string_count = 0;
};

struct TextString {
	int entry = -1;
	int start = 0; // The quotes included.
	int end = 0;
	int content_start = 0;
	int content_end = 0;
	String value;
	char32_t prefix = 0; // & or ^.
	String wrapper; // NodePath, ExtResource, SubResource: the call this string is the argument of.
	int line = 1;
};

struct TextFile {
	Vector<TextSection> sections;
	Vector<TextEntry> entries;
	Vector<TextString> strings;

	// The text of a header attribute or body property, or an empty string.
	String raw(const String &p_source, int p_section, const String &p_key) const;
	// The same when the value is one quoted string, without the quotes.
	String string(int p_section, const String &p_key) const;
	const TextEntry *find(int p_section, const String &p_key) const;
};

TextFile text(const String &p_source);

// The entry in p_file that sets p_property on what p_where names: a node path
// from the scene's root ("." is the root), "resource" or "sub_resource <id>".
const TextEntry *find_property(const TextFile &p_file, const String &p_where, const String &p_property);

/* Shaders */

struct Include {
	int content_start = 0;
	int content_end = 0;
	String value;
	int line = 1;
};

Vector<Include> shader_includes(const String &p_source);

/* Rewriting */

struct Edit {
	int start = 0;
	int end = 0;
	String text;
};

// Applies edits given in positions of p_source. Returns false when two overlap.
bool apply(const String &p_source, Vector<Edit> p_edits, String &r_out);

// The text to put between double quotes for p_value.
String escape(const String &p_value);

int line_of(const String &p_source, int p_offset);

} // namespace TarragonScan
