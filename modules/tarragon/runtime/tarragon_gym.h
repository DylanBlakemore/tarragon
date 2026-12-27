/**************************************************************************/
/*  tarragon_gym.h                                                        */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/io/resource.h"
#include "core/variant/typed_array.h"

#define TARRAGON_GYM_PROPERTY(m_type, m_name)                \
private:                                                \
	m_type m_name;                                      \
                                                        \
public:                                                 \
	void set_##m_name(const m_type &p_value) {          \
		m_name = p_value;                               \
		emit_changed();                                 \
	}                                                   \
	m_type get_##m_name() const { return m_name; }

// One way to run one scene: what to set on its root, which input to feed it,
// when to stop, what to capture and what to read at the end. "tarragon gym run"
// and "tarragon run" take the file's base name as the gym's id.
class TarragonGym : public Resource {
	GDCLASS(TarragonGym, Resource);

	TARRAGON_GYM_PROPERTY(String, description)
	// A scene, or a script that extends SceneTree.
	TARRAGON_GYM_PROPERTY(String, scene)
	// Properties of the scene's root, set before _ready.
	TARRAGON_GYM_PROPERTY(Dictionary, overrides)
	// What OS.get_cmdline_user_args() returns in the run.
	TARRAGON_GYM_PROPERTY(PackedStringArray, args)
	// The seed of the global random number generator. -1 picks one.
	TARRAGON_GYM_PROPERTY(int, seed)
	// An expression. Tick 1 is the first physics tick after it is true.
	TARRAGON_GYM_PROPERTY(String, start_when)
	// Input events, each a dictionary with "at" (a tick) or "t" (seconds).
	TARRAGON_GYM_PROPERTY(Array, timeline)
	TARRAGON_GYM_PROPERTY(int, stop_after_frames)
	TARRAGON_GYM_PROPERTY(String, stop_when)
	// Seconds of wall-clock time. 0 leaves the default.
	TARRAGON_GYM_PROPERTY(double, timeout)
	TARRAGON_GYM_PROPERTY(PackedInt32Array, capture_at)
	TARRAGON_GYM_PROPERTY(int, capture_every)
	TARRAGON_GYM_PROPERTY(bool, capture_at_end)
	// Stretches to film, each a dictionary with the options of TarragonPlay.film and "name".
	TARRAGON_GYM_PROPERTY(Array, films)
	// A script with play(play: TarragonPlay), which drives the scene. The run ends with it.
	TARRAGON_GYM_PROPERTY(String, play)
	// Name to expression: values read when the run ends.
	TARRAGON_GYM_PROPERTY(Dictionary, report)
	// Name to expression: each must be true when the run ends.
	TARRAGON_GYM_PROPERTY(Dictionary, expect)
	// 0, 0 leaves the project's own size.
	TARRAGON_GYM_PROPERTY(Vector2i, resolution)

protected:
	static void _bind_methods();

public:
	TarragonGym();
};
