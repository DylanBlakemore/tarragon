/**************************************************************************/
/*  neo_gym.h                                                             */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/io/resource.h"
#include "core/variant/typed_array.h"

#define NEO_GYM_PROPERTY(m_type, m_name)                \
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
// when to stop, what to capture and what to read at the end. "neo gym run"
// and "neo run" take the file's base name as the gym's id.
class NeoGym : public Resource {
	GDCLASS(NeoGym, Resource);

	NEO_GYM_PROPERTY(String, description)
	// A scene, or a script that extends SceneTree.
	NEO_GYM_PROPERTY(String, scene)
	// Properties of the scene's root, set before _ready.
	NEO_GYM_PROPERTY(Dictionary, overrides)
	// What OS.get_cmdline_user_args() returns in the run.
	NEO_GYM_PROPERTY(PackedStringArray, args)
	// The seed of the global random number generator. -1 picks one.
	NEO_GYM_PROPERTY(int, seed)
	// An expression. Tick 1 is the first physics tick after it is true.
	NEO_GYM_PROPERTY(String, start_when)
	// Input events, each a dictionary with "at" (a tick) or "t" (seconds).
	NEO_GYM_PROPERTY(Array, timeline)
	NEO_GYM_PROPERTY(int, stop_after_frames)
	NEO_GYM_PROPERTY(String, stop_when)
	// Seconds of wall-clock time. 0 leaves the default.
	NEO_GYM_PROPERTY(double, timeout)
	NEO_GYM_PROPERTY(PackedInt32Array, capture_at)
	NEO_GYM_PROPERTY(int, capture_every)
	NEO_GYM_PROPERTY(bool, capture_at_end)
	// Stretches to film, each a dictionary with the options of NeoPlay.film and "name".
	NEO_GYM_PROPERTY(Array, films)
	// A script with play(play: NeoPlay), which drives the scene. The run ends with it.
	NEO_GYM_PROPERTY(String, play)
	// Name to expression: values read when the run ends.
	NEO_GYM_PROPERTY(Dictionary, report)
	// Name to expression: each must be true when the run ends.
	NEO_GYM_PROPERTY(Dictionary, expect)
	// 0, 0 leaves the project's own size.
	NEO_GYM_PROPERTY(Vector2i, resolution)

protected:
	static void _bind_methods();

public:
	NeoGym();
};
