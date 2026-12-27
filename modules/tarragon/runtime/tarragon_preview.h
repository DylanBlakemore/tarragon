/**************************************************************************/
/*  tarragon_preview.h                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "tarragon_film.h"

#include "core/math/aabb.h"
#include "core/math/transform_3d.h"
#include "core/object/object.h"
#include "core/templates/hash_map.h"
#include "core/variant/dictionary.h"

class AnimationMixer;
class AnimationPlayer;
class Camera3D;
class DirectionalLight3D;
class MeshInstance3D;
class Node;
class SceneTree;
class SubViewport;

// Draws scenes and animations as contact sheets, inside a host process
// (tarragon_run_driver.cpp). A job is a list of items, each a scene or one animation of
// it. An item is played through twice: once to find how much room it takes, and
// once to draw it at each of its moments with a camera that holds all of them.
class TarragonPreview : public Object {
	GDCLASS(TarragonPreview, Object);

	struct View {
		String name;
		double yaw = 0.0; // Degrees. 0 looks at the side that faces +Z.
		double pitch = 0.0;
	};
	struct Shot {
		int film = 0;
		int frame = 0; // For the first view. The others follow, each view_stride on.
		int view_stride = 0;
	};
	struct Moment {
		double time = 0.0;
		int sprite_frame = -1;
		Vector<Shot> shots;
	};
	struct Item {
		String target;
		String animation; // Empty for a still.
		Vector<Moment> moments;
	};
	// An animation of the open scene.
	struct Clip {
		String name;
		double length = 0.0;
		bool loops = false;
		Ref<Resource> animation; // Null for one of a SpriteFrames.
		ObjectID mixer; // Where it was found, or the sprite.
		ObjectID root; // What its paths start from.
		StringName sprite_animation;
	};
	enum Phase {
		PHASE_IDLE,
		PHASE_MEASURE,
		PHASE_DRAW,
		PHASE_SAVE,
	};
	enum Kind {
		KIND_3D,
		KIND_2D,
		KIND_UI, // Drawn at the size of the project's window.
	};

	SceneTree *tree = nullptr;
	Phase phase = PHASE_IDLE;

	/* The job */

	Dictionary params;
	bool animations = false; // "render anim", as opposed to stills.
	bool scripts = false;
	Vector<View> views;
	Vector<Item> items;
	int item_index = 0;
	String dir;
	Size2i cell; // Size of one picture. Zero until the first item was measured.
	int frame_columns = 0;
	Vector<Ref<TarragonFilm>> films;
	TarragonFilmCamera *film_camera = nullptr;
	Array described; // One entry for each item.
	Array known; // The animations the scene has.
	Array problems;
	Array notes;
	bool missing_noted = false; // One note about tracks that move nothing is enough.
	uint64_t started_msec = 0;
	Dictionary result;

	/* The open item */

	Node *holder = nullptr;
	Vector<SubViewport *> viewports; // One for each view. The first holds the scene.
	Vector<Camera3D *> cameras;
	Node *content = nullptr;
	Node *shown = nullptr; // What is looked at: the content, or a node of it.
	AnimationPlayer *player = nullptr;
	Node *sprite = nullptr;
	StringName sprite_animation;
	Kind kind = KIND_3D;
	bool timed = false; // What is seen depends on the time before.
	bool started = false; // Its particles wait for a script, and were started here.
	double show_at = 0.0; // The moment of a still, when none is given.
	bool own_camera = false; // The scene's camera is used.
	double clock = 0.0;
	int warm_frames = 0;
	int moment_index = 0;
	bool moment_ready = false; // The pose of the current moment is about to be drawn.
	Vector<Vector3> points;
	Rect2 rect;
	bool rect_set = false;
	double grid_step = 0.0;

	// The bounds that particles report are far wider than what shows. For these scenes
	// each view's picture is searched for what differs from the background, and the
	// drawing camera is the measuring camera, zoomed in on that.
	bool looking = false;
	Vector<Rect2> seen; // For each view, in the measuring picture, from 0 to 1.
	Vector<Transform3D> seen_from;
	Vector2 seen_depth; // Near and far of the measuring cameras.
	double seen_radius = 0.0;
	HashMap<RID, Vector<AABB>> bone_bounds;

	bool _parse_views(const Variant &p_value, String &r_error);
	bool _plan(String &r_error);
	void _plan_films();
	Node *_instantiate(const String &p_path, String &r_error);
	bool _open(const Item &p_item, String &r_error);
	void _close();
	void _show_only(Node *p_node);
	void _mute(AnimationMixer *p_mixer) const;
	void _find_clips(Node *p_node, Vector<Clip> &r_clips) const;
	bool _add_clips(const String &p_path, Vector<Clip> &r_clips, String &r_error);
	bool _start_clip(const Clip &p_clip);
	Array _missing_tracks(const Clip &p_clip, int &r_count) const;

	void _begin_pass(Phase p_phase);
	void _measure();
	void _measure_3d(Node *p_node);
	void _look();
	bool _is_seen() const;
	bool _is_lit() const;
	double _zoom_camera(Camera3D *p_camera, int p_view);
	void _measure_2d(Node *p_node);
	void _add_box(const Transform3D &p_transform, const AABB &p_box);
	void _add_skinned(MeshInstance3D *p_instance);
	const Vector<AABB> &_bone_bounds(const RID &p_mesh);
	void _frame_content();
	void _place_camera(Camera3D *p_camera, const View &p_view, const Size2 &p_size);
	void _light_stage();
	void _draw();
	void _next_item();
	void _describe_item();
	void _save();
	void _fail(const String &p_message);

protected:
	static void _bind_methods() {}

public:
	bool is_busy() const { return phase != PHASE_IDLE; }
	bool begin(SceneTree *p_tree, const Dictionary &p_params);
	// Before the nodes of the tree are processed, and after the frame was drawn.
	void step();
	void drawn();
	// True once, with the answer.
	bool take_result(Dictionary &r_result);

	~TarragonPreview();
};
