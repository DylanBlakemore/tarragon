/**************************************************************************/
/*  tarragon_shader_check.h                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"

// Compiles a .gdshader file with everything it includes, the way the shader
// editor does while someone types. No renderer is needed.
//
// An include is not compiled alone. It can count on names that the shader
// defines before it, so whether it is right depends on who includes it.
class TarragonShaderCheck {
public:
	struct Result {
		bool valid = true;
		String message;
		int line = -1; // In the shader itself. For an error in an include, the #include line.
		String source; // The file the error is in.
		int source_line = -1;

		// With the include named, when the error is in one.
		String text(const String &p_shader) const;
	};

	static bool handles(const String &p_path);
	static bool is_include(const String &p_path);
	static Result check(const String &p_path);
	// Gives an include that the engine holds the text of its file.
	static void refresh_include(const String &p_path);
};
