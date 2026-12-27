/**************************************************************************/
/*  tarragon_input_trace.h                                                */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/variant/dictionary.h"

// Notes what a run reads and writes inside the project, for "tarragon bake".
class TarragonInputTrace {
public:
	static void start();
	// Autoloads read what they need whichever script runs. That is left out.
	static void pause(bool p_paused);
	// "reads", "loads" (as resources), "folders" (whose names were listed) and
	// "writes", as res:// paths in order. With what p_target loads by name.
	static Dictionary take(const String &p_target);
};
