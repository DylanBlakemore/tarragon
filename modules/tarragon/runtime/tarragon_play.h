/**************************************************************************/
/*  tarragon_play.h                                                       */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "tarragon_film.h"

#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "scene/main/node.h"

class Camera3D;
class Control;
class Node3D;
class TarragonPlay;
class SceneTree;

// Something a play script awaits. The run driver steps every open wait once per
// frame, after the frame's physics ticks, and emits "done" when it is over.
class TarragonPlayWait : public RefCounted {
	GDCLASS(TarragonPlayWait, RefCounted);

	friend class TarragonRunDriver;
	friend class TarragonPlay;

	enum Kind {
		TICKS,
		UNTIL,
		EXPECT,
		CLICK,
		SHOT,
	};

	Kind kind = TICKS;
	uint64_t last_tick = 0; // In engine physics frames.
	Callable condition;
	String name;
	Variant target; // Of a click: a node, or how to find one.
	Vector2 last_position;
	bool has_position = false;
	int phase = 0;
	String trouble; // Why the click cannot happen yet.
	Variant result;
	bool ready = false; // A shot was taken.

protected:
	static void _bind_methods();
};

// A camera for films, beside the game's own.
class TarragonPlayCamera : public RefCounted {
	GDCLASS(TarragonPlayCamera, RefCounted);

	friend class TarragonRunDriver;

	ObjectID camera_id;
	ObjectID game_camera_id; // The one that was in use before.
	ObjectID follow_id;
	Vector3 follow_offset;
	double follow_height = 1.0;

	Camera3D *_take();
	void _step();

protected:
	static void _bind_methods();

public:
	// Puts the camera beside p_target, looking at it from its right.
	void side(Object *p_target, double p_distance = 6.0, double p_height = 1.5, double p_fov = 50.0);
	void look(const Vector3 &p_from, const Vector3 &p_at, double p_fov = 50.0);
	void follow(Object *p_target, const Vector3 &p_offset = Vector3(0, 3, 6), double p_fov = 50.0);
	// Gives the view back to the game's camera.
	void game();
	Object *get_node() const;
};

// Drives a game from a script: waits counted in physics ticks, input, clicks,
// films and checks. Every TarragonPlay in a process speaks to the same run.
class TarragonPlay : public RefCounted {
	GDCLASS(TarragonPlay, RefCounted);

	static Signal _wait(const Ref<TarragonPlayWait> &p_wait);

protected:
	static void _bind_methods();

public:
	Signal ticks(int p_count);
	Signal seconds(double p_seconds);
	Signal until(const Callable &p_condition, int p_ticks = 600);
	Signal expect(const Callable &p_condition, int p_ticks = 300, const String &p_name = String());

	void tap(const StringName &p_action, int p_ticks = 1);
	void hold(const StringName &p_action, int p_ticks = 0, double p_strength = 1.0);
	void release(const StringName &p_action);
	void stick(const Variant &p_actions, const Vector2 &p_direction, int p_ticks = 0);
	void key(const String &p_key, int p_ticks = 1);
	void type_text(const String &p_text);
	void mouse_move(const Vector2 &p_position);
	void mouse_button(int p_button, const Vector2 &p_position, int p_ticks = 1);
	void send(const Dictionary &p_event);

	Signal click(const Variant &p_target, int p_ticks = 300);

	Ref<TarragonFilm> film(const String &p_name, const Dictionary &p_options = Dictionary());
	Signal shot(const String &p_name);

	bool check(const String &p_name, bool p_passed, const String &p_detail = String());
	void note(const String &p_name, const Variant &p_value);

	Ref<TarragonPlayCamera> get_camera() const;
	Node *get_game() const;
	Node *get_scene() const;
	Object *get_tree() const;
	int64_t get_tick() const;
};

// The verbs of a game. A project extends this in one script and names it in the
// setting tarragon/play/driver. Each public method is a verb.
class TarragonPlayDriver : public Node {
	GDCLASS(TarragonPlayDriver, Node);

	Ref<TarragonPlay> play;

protected:
	static void _bind_methods();

public:
	Ref<TarragonPlay> get_play();
};
