/**************************************************************************/
/*  tarragon_play.cpp                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_play.h"

#include "tarragon_run_driver.h"

#include "core/config/engine.h"
#include "core/object/class_db.h"
#include "core/os/keyboard.h"
#include "scene/3d/camera_3d.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

#define TARRAGON_PLAY_DRIVER(m_return)                                                                                      \
	TarragonRunDriver *driver = TarragonRunDriver::get_singleton();                                                              \
	ERR_FAIL_NULL_V_MSG(driver, m_return, "TarragonPlay works in a process that \"tarragon run\" or \"tarragon test\" started.");

#define TARRAGON_PLAY_DRIVER_VOID()                                                                                         \
	TarragonRunDriver *driver = TarragonRunDriver::get_singleton();                                                              \
	ERR_FAIL_NULL_MSG(driver, "TarragonPlay works in a process that \"tarragon run\" or \"tarragon test\" started.");

/* TarragonPlayWait */

void TarragonPlayWait::_bind_methods() {
	ADD_SIGNAL(MethodInfo("done", PropertyInfo(Variant::NIL, "result", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NIL_IS_VARIANT)));
}

/* TarragonPlayCamera */

void TarragonPlayCamera::_bind_methods() {
	ClassDB::bind_method(D_METHOD("side", "target", "distance", "height", "fov"), &TarragonPlayCamera::side, DEFVAL(6.0), DEFVAL(1.5), DEFVAL(50.0));
	ClassDB::bind_method(D_METHOD("look", "from", "at", "fov"), &TarragonPlayCamera::look, DEFVAL(50.0));
	ClassDB::bind_method(D_METHOD("follow", "target", "offset", "fov"), &TarragonPlayCamera::follow, DEFVAL(Vector3(0, 3, 6)), DEFVAL(50.0));
	ClassDB::bind_method(D_METHOD("game"), &TarragonPlayCamera::game);
	ClassDB::bind_method(D_METHOD("get_node"), &TarragonPlayCamera::get_node);
}

Camera3D *TarragonPlayCamera::_take() {
	TARRAGON_PLAY_DRIVER(nullptr);
	SceneTree *tree = driver->get_scene_tree();
	ERR_FAIL_NULL_V(tree, nullptr);
	Window *root = tree->get_root();
	Camera3D *camera = ObjectDB::get_instance<Camera3D>(camera_id);
	if (!camera) {
		camera = memnew(Camera3D);
		camera->set_name("TarragonPlayCamera");
		root->add_child(camera);
		camera_id = camera->get_instance_id();
	}
	Camera3D *current = root->get_camera_3d();
	if (current && current != camera) {
		game_camera_id = current->get_instance_id();
	}
	camera->make_current();
	return camera;
}

void TarragonPlayCamera::look(const Vector3 &p_from, const Vector3 &p_at, double p_fov) {
	Camera3D *camera = _take();
	if (!camera) {
		return;
	}
	follow_id = ObjectID();
	camera->set_fov(p_fov);
	const Vector3 up = Math::abs((p_at - p_from).normalized().y) > 0.99 ? Vector3(0, 0, -1) : Vector3(0, 1, 0);
	camera->look_at_from_position(p_from, p_at, up);
	camera->reset_physics_interpolation();
}

void TarragonPlayCamera::side(Object *p_target, double p_distance, double p_height, double p_fov) {
	Node3D *target = Object::cast_to<Node3D>(p_target);
	ERR_FAIL_NULL_MSG(target, "The camera's side() needs a Node3D.");
	Vector3 right = target->get_global_transform().basis.get_column(0);
	right.y = 0.0;
	right = right.is_zero_approx() ? Vector3(1, 0, 0) : right.normalized();
	const Vector3 at = target->get_global_position() + Vector3(0, 1, 0);
	look(at + right * p_distance + Vector3(0, p_height - 1.0, 0), at, p_fov);
}

void TarragonPlayCamera::follow(Object *p_target, const Vector3 &p_offset, double p_fov) {
	Node3D *target = Object::cast_to<Node3D>(p_target);
	ERR_FAIL_NULL_MSG(target, "The camera's follow() needs a Node3D.");
	ERR_FAIL_COND_MSG(p_offset.is_zero_approx(), "The camera's follow() needs an offset from the node.");
	Camera3D *camera = _take();
	if (!camera) {
		return;
	}
	camera->set_fov(p_fov);
	follow_id = target->get_instance_id();
	follow_offset = p_offset;
	_step();
}

void TarragonPlayCamera::_step() {
	Node3D *target = ObjectDB::get_instance<Node3D>(follow_id);
	Camera3D *camera = ObjectDB::get_instance<Camera3D>(camera_id);
	if (!target || !camera || !target->is_inside_tree() || !camera->is_inside_tree()) {
		return;
	}
	const Vector3 at = target->get_global_position() + Vector3(0, follow_height, 0);
	const Vector3 from = target->get_global_position() + follow_offset;
	if (from.is_equal_approx(at)) {
		return;
	}
	const Vector3 up = Math::abs((at - from).normalized().y) > 0.99 ? Vector3(0, 0, -1) : Vector3(0, 1, 0);
	camera->look_at_from_position(from, at, up);
	camera->reset_physics_interpolation();
}

void TarragonPlayCamera::game() {
	follow_id = ObjectID();
	Camera3D *previous = ObjectDB::get_instance<Camera3D>(game_camera_id);
	Camera3D *camera = ObjectDB::get_instance<Camera3D>(camera_id);
	if (previous && previous->is_inside_tree()) {
		previous->make_current();
	} else if (camera) {
		camera->clear_current();
	}
}

Object *TarragonPlayCamera::get_node() const {
	return ObjectDB::get_instance(camera_id);
}

/* TarragonPlay */

void TarragonPlay::_bind_methods() {
	ClassDB::bind_method(D_METHOD("ticks", "count"), &TarragonPlay::ticks);
	ClassDB::bind_method(D_METHOD("seconds", "seconds"), &TarragonPlay::seconds);
	ClassDB::bind_method(D_METHOD("until", "condition", "ticks"), &TarragonPlay::until, DEFVAL(600));
	ClassDB::bind_method(D_METHOD("expect", "condition", "ticks", "name"), &TarragonPlay::expect, DEFVAL(300), DEFVAL(String()));

	ClassDB::bind_method(D_METHOD("tap", "action", "ticks"), &TarragonPlay::tap, DEFVAL(1));
	ClassDB::bind_method(D_METHOD("hold", "action", "ticks", "strength"), &TarragonPlay::hold, DEFVAL(0), DEFVAL(1.0));
	ClassDB::bind_method(D_METHOD("release", "action"), &TarragonPlay::release);
	ClassDB::bind_method(D_METHOD("stick", "actions", "direction", "ticks"), &TarragonPlay::stick, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("key", "key", "ticks"), &TarragonPlay::key, DEFVAL(1));
	ClassDB::bind_method(D_METHOD("type_text", "text"), &TarragonPlay::type_text);
	ClassDB::bind_method(D_METHOD("mouse_move", "position"), &TarragonPlay::mouse_move);
	ClassDB::bind_method(D_METHOD("mouse_button", "button", "position", "ticks"), &TarragonPlay::mouse_button, DEFVAL(1));
	ClassDB::bind_method(D_METHOD("send", "event"), &TarragonPlay::send);
	ClassDB::bind_method(D_METHOD("click", "target", "ticks"), &TarragonPlay::click, DEFVAL(300));

	ClassDB::bind_method(D_METHOD("film", "name", "options"), &TarragonPlay::film, DEFVAL(Dictionary()));
	ClassDB::bind_method(D_METHOD("shot", "name"), &TarragonPlay::shot);
	ClassDB::bind_method(D_METHOD("check", "name", "passed", "detail"), &TarragonPlay::check, DEFVAL(String()));
	ClassDB::bind_method(D_METHOD("note", "name", "value"), &TarragonPlay::note);

	ClassDB::bind_method(D_METHOD("get_camera"), &TarragonPlay::get_camera);
	ClassDB::bind_method(D_METHOD("get_game"), &TarragonPlay::get_game);
	ClassDB::bind_method(D_METHOD("get_scene"), &TarragonPlay::get_scene);
	ClassDB::bind_method(D_METHOD("get_tree"), &TarragonPlay::get_tree);
	ClassDB::bind_method(D_METHOD("get_tick"), &TarragonPlay::get_tick);

	const uint32_t usage = PROPERTY_USAGE_NONE;
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "camera", PROPERTY_HINT_RESOURCE_TYPE, "TarragonPlayCamera", usage), "", "get_camera");
	// Untyped for scripts, since the methods on it are the project's own.
	ADD_PROPERTY(PropertyInfo(Variant::NIL, "game", PROPERTY_HINT_NONE, "", usage | PROPERTY_USAGE_NIL_IS_VARIANT), "", "get_game");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "scene", PROPERTY_HINT_NODE_TYPE, "Node", usage), "", "get_scene");
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "tree", PROPERTY_HINT_NONE, "SceneTree", usage), "", "get_tree");
	ADD_PROPERTY(PropertyInfo(Variant::INT, "tick", PROPERTY_HINT_NONE, "", usage), "", "get_tick");
}

Signal TarragonPlay::_wait(const Ref<TarragonPlayWait> &p_wait) {
	TARRAGON_PLAY_DRIVER(Signal());
	driver->play_add_wait(p_wait);
	return Signal(p_wait.ptr(), "done");
}

Signal TarragonPlay::ticks(int p_count) {
	Ref<TarragonPlayWait> wait;
	wait.instantiate();
	wait->last_tick = Engine::get_singleton()->get_physics_frames() + MAX(0, p_count);
	return _wait(wait);
}

Signal TarragonPlay::seconds(double p_seconds) {
	return ticks(int(Math::round(p_seconds * Engine::get_singleton()->get_physics_ticks_per_second())));
}

Signal TarragonPlay::until(const Callable &p_condition, int p_ticks) {
	Ref<TarragonPlayWait> wait;
	wait.instantiate();
	wait->kind = TarragonPlayWait::UNTIL;
	wait->condition = p_condition;
	wait->last_tick = Engine::get_singleton()->get_physics_frames() + MAX(0, p_ticks);
	return _wait(wait);
}

Signal TarragonPlay::expect(const Callable &p_condition, int p_ticks, const String &p_name) {
	Ref<TarragonPlayWait> wait;
	wait.instantiate();
	wait->kind = TarragonPlayWait::EXPECT;
	wait->condition = p_condition;
	wait->name = p_name.is_empty() ? String("expect") : p_name;
	wait->last_tick = Engine::get_singleton()->get_physics_frames() + MAX(0, p_ticks);
	return _wait(wait);
}

void TarragonPlay::send(const Dictionary &p_event) {
	TARRAGON_PLAY_DRIVER_VOID();
	driver->play_input(p_event);
}

void TarragonPlay::tap(const StringName &p_action, int p_ticks) {
	Dictionary event;
	event["action"] = String(p_action);
	event["for"] = MAX(1, p_ticks);
	send(event);
}

void TarragonPlay::hold(const StringName &p_action, int p_ticks, double p_strength) {
	Dictionary event;
	event["action"] = String(p_action);
	event["strength"] = p_strength;
	if (p_ticks > 0) {
		event["for"] = p_ticks;
	}
	send(event);
}

void TarragonPlay::release(const StringName &p_action) {
	Dictionary event;
	event["action"] = String(p_action);
	event["pressed"] = false;
	send(event);
}

void TarragonPlay::stick(const Variant &p_actions, const Vector2 &p_direction, int p_ticks) {
	TARRAGON_PLAY_DRIVER_VOID();
	PackedStringArray names; // Left, right, up, down: the order of Input.get_vector.
	if (p_actions.is_array()) {
		for (const Variant &name : Array(p_actions)) {
			names.push_back(name);
		}
		ERR_FAIL_COND_MSG(names.size() != 4, "stick() takes four actions: left, right, up, down.");
	} else {
		const String prefix = p_actions;
		for (const char *end : { "left", "right", "up", "down" }) {
			names.push_back(prefix + "_" + end);
		}
	}
	const double values[4] = { -p_direction.x, p_direction.x, -p_direction.y, p_direction.y };
	for (int i = 0; i < 4; i++) {
		if (values[i] > 0.0) {
			hold(names[i], p_ticks, MIN(values[i], 1.0));
		} else if (driver->play_is_held(names[i])) {
			release(names[i]);
		}
	}
}

void TarragonPlay::key(const String &p_key, int p_ticks) {
	Dictionary event;
	event["key"] = p_key;
	event["for"] = MAX(1, p_ticks);
	send(event);
}

void TarragonPlay::type_text(const String &p_text) {
	for (int i = 0; i < p_text.length(); i++) {
		Dictionary event;
		const char32_t letter = p_text[i];
		event["key"] = letter == ' ' ? int64_t(Key::SPACE) : int64_t(String::chr(letter).to_upper()[0]);
		event["unicode"] = int64_t(letter);
		event["pressed"] = true;
		send(event);
		event["pressed"] = false;
		send(event);
	}
}

void TarragonPlay::mouse_move(const Vector2 &p_position) {
	Dictionary event;
	event["mouse_motion"] = Array{ p_position.x, p_position.y };
	send(event);
}

void TarragonPlay::mouse_button(int p_button, const Vector2 &p_position, int p_ticks) {
	Dictionary event;
	event["mouse_button"] = p_button;
	event["position"] = Array{ p_position.x, p_position.y };
	event["for"] = MAX(1, p_ticks);
	send(event);
}

Signal TarragonPlay::click(const Variant &p_target, int p_ticks) {
	Ref<TarragonPlayWait> wait;
	wait.instantiate();
	wait->kind = TarragonPlayWait::CLICK;
	wait->target = p_target;
	wait->name = vformat("click %s", p_target.get_type() == Variant::OBJECT ? p_target.stringify() : "\"" + String(p_target) + "\"");
	wait->last_tick = Engine::get_singleton()->get_physics_frames() + MAX(0, p_ticks);
	return _wait(wait);
}

Ref<TarragonFilm> TarragonPlay::film(const String &p_name, const Dictionary &p_options) {
	TARRAGON_PLAY_DRIVER(Ref<TarragonFilm>());
	return driver->play_film(p_name, p_options);
}

Signal TarragonPlay::shot(const String &p_name) {
	TARRAGON_PLAY_DRIVER(Signal());
	Ref<TarragonPlayWait> wait;
	wait.instantiate();
	wait->kind = TarragonPlayWait::SHOT;
	wait->name = p_name;
	// A picture arrives with the frame that is being made. This is for when none does.
	wait->last_tick = Engine::get_singleton()->get_physics_frames() + 120;
	driver->play_shot(wait);
	return _wait(wait);
}

bool TarragonPlay::check(const String &p_name, bool p_passed, const String &p_detail) {
	TARRAGON_PLAY_DRIVER(p_passed);
	driver->play_check(p_name, p_passed, p_detail);
	return p_passed;
}

void TarragonPlay::note(const String &p_name, const Variant &p_value) {
	TARRAGON_PLAY_DRIVER_VOID();
	driver->play_note(p_name, p_value);
}

Ref<TarragonPlayCamera> TarragonPlay::get_camera() const {
	TARRAGON_PLAY_DRIVER(Ref<TarragonPlayCamera>());
	return driver->play_camera();
}

Node *TarragonPlay::get_game() const {
	TARRAGON_PLAY_DRIVER(nullptr);
	String error;
	Node *game = driver->play_game(error);
	ERR_FAIL_NULL_V_MSG(game, nullptr, error);
	return game;
}

Node *TarragonPlay::get_scene() const {
	TARRAGON_PLAY_DRIVER(nullptr);
	SceneTree *tree = driver->get_scene_tree();
	return tree ? tree->get_current_scene() : nullptr;
}

Object *TarragonPlay::get_tree() const {
	TARRAGON_PLAY_DRIVER(nullptr);
	return driver->get_scene_tree();
}

int64_t TarragonPlay::get_tick() const {
	TARRAGON_PLAY_DRIVER(0);
	return driver->get_tick();
}

/* TarragonPlayDriver */

void TarragonPlayDriver::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_play"), &TarragonPlayDriver::get_play);
	ADD_PROPERTY(PropertyInfo(Variant::OBJECT, "play", PROPERTY_HINT_RESOURCE_TYPE, "TarragonPlay", PROPERTY_USAGE_NONE), "", "get_play");
}

Ref<TarragonPlay> TarragonPlayDriver::get_play() {
	if (play.is_null()) {
		play.instantiate();
	}
	return play;
}
