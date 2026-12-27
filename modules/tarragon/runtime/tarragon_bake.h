/**************************************************************************/
/*  tarragon_bake.h                                                       */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/io/resource.h"

#define TARRAGON_BAKE_PROPERTY(m_type, m_name)           \
private:                                                 \
	m_type m_name;                                       \
                                                         \
public:                                                  \
	void set_##m_name(const m_type &p_value) {           \
		m_name = p_value;                                \
		emit_changed();                                  \
	}                                                    \
	m_type get_##m_name() const { return m_name; }

// Files that are made from other files. "tarragon sync" names the bakes whose inputs
// changed, and "tarragon bake" runs them. The file's base name is the bake's id.
//
// What the inputs were at the last bake is kept beside the resource, in a file with
// ".lock" added to its name. It belongs in version control with the outputs.
class TarragonBake : public Resource {
	GDCLASS(TarragonBake, Resource);

	TARRAGON_BAKE_PROPERTY(String, description)
	// Files, folders, and patterns such as res://items/*.tres. What the script reads
	// besides them is found out while it runs.
	TARRAGON_BAKE_PROPERTY(PackedStringArray, inputs)
	TARRAGON_BAKE_PROPERTY(PackedStringArray, outputs)
	// A script that extends SceneTree and quits when it is done, or such a scene.
	TARRAGON_BAKE_PROPERTY(String, script_path)
	// A program and its arguments in place of a script, started in the project's folder.
	// What it reads is not found out.
	TARRAGON_BAKE_PROPERTY(PackedStringArray, command)
	// What OS.get_cmdline_user_args() returns in the script.
	TARRAGON_BAKE_PROPERTY(PackedStringArray, args)
	// Seconds of wall-clock time.
	TARRAGON_BAKE_PROPERTY(double, timeout)

protected:
	static void _bind_methods();

public:
	TarragonBake() { timeout = 600.0; }
};
