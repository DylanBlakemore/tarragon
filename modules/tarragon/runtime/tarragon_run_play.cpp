/**************************************************************************/
/*  tarragon_run_play.cpp                                                 */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// The run driver's side of films, the play API, the verbs of a game and the
// recording of input.

#include "tarragon_run_driver.h"

#include "tarragon_preview.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/input/input.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/resource_loader.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/keyboard.h"
#include "core/os/os.h"
#include "scene/3d/camera_3d.h"
#include "scene/gui/base_button.h"
#include "scene/gui/control.h"
#include "scene/main/canvas_item.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/theme/theme_db.h"
#include "scene/resources/font.h"
#include "servers/display/display_server.h"
#include "servers/rendering/rendering_server.h"

static uint64_t _physics_frames() {
	return Engine::get_singleton()->get_physics_frames();
}

static bool _can_draw() {
	return DisplayServer::get_singleton()->get_name() != "headless";
}

/* Films */

Ref<TarragonFilm> TarragonRunDriver::_add_film(const Dictionary &p_options) {
	String error;
	Ref<TarragonFilm> film = TarragonFilm::from_dictionary(p_options, error);
	if (film.is_valid() && !_can_draw()) {
		error = "This process has no renderer, so it cannot film. For tests, \"tarragon test --render\" gives it one.";
		film.unref();
	}
	if (film.is_null()) {
		_add_error("tarragon", error);
		return film;
	}
	// Two films of one name are two files.
	const String wanted = film->name;
	for (int n = 2;; n++) {
		bool taken = FileAccess::exists(dir.path_join(film->name + ".png")) || FileAccess::exists(dir.path_join(film->name + ".webp"));
		for (const Ref<TarragonFilm> &other : films) {
			taken = taken || other->name == film->name;
		}
		if (!taken) {
			break;
		}
		film->name = vformat("%s_%d", wanted, n);
	}
	films.push_back(film);
	return film;
}

// Marks the films that take the frame about to be drawn.
void TarragonRunDriver::_films_mark() {
	const int64_t tick = _ticks_done();
	for (Ref<TarragonFilm> &film : films) {
		film->due = false;
		if (film->stopped || tick < film->next_tick) {
			continue;
		}
		if (film->last_tick > 0 && tick > film->last_tick) {
			film->stopped = true;
			continue;
		}
		if (!film->while_expression.is_empty()) {
			Variant value;
			String error;
			if (!_evaluate(film->while_expression, value, error)) {
				if (parse_failed) {
					_add_error("tarragon", vformat("The film's \"while\" does not parse: %s", error));
					film->stopped = true;
				}
				continue;
			}
			if (!value.booleanize()) {
				if (!film->frames.is_empty()) {
					film->stopped = true; // It was true and is over.
				}
				continue;
			}
		}
		if (film->frames.size() >= TarragonFilm::MAX_FRAMES) {
			film->full = true;
			film->stopped = true;
			continue;
		}
		film->due = true;
		film->next_tick += film->every;
		if (film->next_tick <= tick) {
			film->next_tick = tick + film->every; // Real time: a frame held several ticks.
		}
	}
}

// The part of the window around a node, in pixels.
bool TarragonRunDriver::_film_region(const Ref<TarragonFilm> &p_film, Rect2 &r_region) {
	Node *node = nullptr;
	if (p_film->crop_id.is_valid()) {
		node = ObjectDB::get_instance<Node>(p_film->crop_id);
	} else if (!p_film->crop_path.is_empty()) {
		Node *scene = _scene();
		node = scene ? scene->get_node_or_null(NodePath(p_film->crop_path)) : nullptr;
	} else {
		return true;
	}
	if (!node || !node->is_inside_tree()) {
		return false;
	}
	Viewport *root = tree->get_root();
	Vector2 at;
	Control *control = Object::cast_to<Control>(node);
	CanvasItem *item = Object::cast_to<CanvasItem>(node);
	Node3D *spatial = Object::cast_to<Node3D>(node);
	if (control) {
		at = control->get_global_transform_with_canvas().xform(control->get_size() * 0.5);
	} else if (item) {
		at = item->get_global_transform_with_canvas().get_origin();
	} else if (spatial) {
		Camera3D *camera = root->get_camera_3d();
		if (!camera || camera->is_position_behind(spatial->get_global_position())) {
			return false;
		}
		at = camera->unproject_position(spatial->get_global_position());
	} else {
		return false;
	}
	// To pixels of the picture. The window's own transform adds the black bars around it.
	at = root->Viewport::get_final_transform().xform(at);
	r_region = Rect2((at - Vector2(p_film->cell) * 0.5).round(), p_film->cell);
	return true;
}

void TarragonRunDriver::_films_draw() {
	for (Ref<TarragonFilm> &film : films) {
		if (!film->due) {
			continue;
		}
		film->due = false;
		if (film->cell.y == 0) {
			const Size2 picture = Size2(tree->get_root()->get_texture()->get_size()).maxf(1);
			film->cell.y = film->crop_id.is_valid() || !film->crop_path.is_empty() ? film->cell.x : MAX(16, int(Math::round(film->cell.x * picture.y / picture.x)));
		}

		TarragonFilm::Frame frame;
		frame.tick = _ticks_done();
		frame.label = itos(frame.tick);
		if (film->label_callable.is_valid()) {
			frame.label += " " + String(film->label_callable.call());
		} else if (!film->label_expression.is_empty()) {
			Variant value;
			String error;
			if (_evaluate(film->label_expression, value, error)) {
				frame.label += " " + value.stringify();
			} else if (parse_failed) {
				_add_error("tarragon", vformat("The film's label does not parse: %s", error));
				film->label_expression = "";
			}
		}

		Rect2 region;
		if (!_film_region(film, region)) {
			continue; // The node is not there on this tick.
		}
		{
			MutexLock lock(film->frames_mutex);
			film->frames.push_back(frame);
		}
		if (!film_camera) {
			film_camera = memnew(TarragonFilmCamera);
		}
		film_camera->grab(film, film->frames.size() - 1, region, film->cell);
	}
}

void TarragonRunDriver::_film_start_save(const Ref<TarragonFilm> &p_film) {
	p_film->saving = true;
	if (p_film->frames.is_empty()) {
		return;
	}
	p_film->save_dir = dir;
	p_film->ticks_per_second = Engine::get_singleton()->get_physics_ticks_per_second();
	Ref<Font> font = ThemeDB::get_singleton()->get_fallback_font();
	if (font.is_valid()) {
		p_film->fonts = font->get_rids();
	}
	p_film->save_task = WorkerThreadPool::get_singleton()->add_native_task(&TarragonFilm::_save, p_film.ptr(), false, "TarragonFilm");
}

// A film that is over is saved while the run goes on.
void TarragonRunDriver::_films_save_ready() {
	for (const Ref<TarragonFilm> &film : films) {
		if (film->stopped && !film->saving && !film->due && film->pending.get() == 0) {
			_film_start_save(film);
		}
	}
}

// Ends every film and waits for its files.
void TarragonRunDriver::_films_finish() {
	bool waiting = false;
	for (const Ref<TarragonFilm> &film : films) {
		film->stopped = true;
		film->due = false;
		waiting = waiting || film->pending.get() > 0;
	}
	if (waiting && film_camera) {
		film_camera->flush();
	}
	for (const Ref<TarragonFilm> &film : films) {
		if (!film->saving) {
			_film_start_save(film);
		}
	}
	for (const Ref<TarragonFilm> &film : films) {
		if (film->save_task != WorkerThreadPool::INVALID_TASK_ID) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(film->save_task);
			film->save_task = WorkerThreadPool::INVALID_TASK_ID;
		}
		if (!film->save_error.is_empty()) {
			_add_error("tarragon", vformat("Film \"%s\": %s", film->name, film->save_error));
		}
		film_entries.push_back(film->describe());
	}
	films.clear();
}

/* Play: waits */

void TarragonRunDriver::play_add_wait(const Ref<TarragonPlayWait> &p_wait) {
	waits.push_back(p_wait);
}

// Returns true when the wait is over.
bool TarragonRunDriver::_play_step_wait(const Ref<TarragonPlayWait> &p_wait) {
	const bool late = _physics_frames() >= p_wait->last_tick;
	switch (p_wait->kind) {
		case TarragonPlayWait::TICKS:
			return late;

		case TarragonPlayWait::UNTIL:
		case TarragonPlayWait::EXPECT: {
			const bool held = p_wait->condition.is_valid() && p_wait->condition.call().booleanize();
			if (!held && !late && p_wait->condition.is_valid()) {
				return false;
			}
			p_wait->result = held;
			if (p_wait->kind == TarragonPlayWait::EXPECT) {
				play_check(p_wait->name, held, held ? String() : (p_wait->condition.is_valid() ? String("It did not come true in time.") : String("The object it asks is gone.")));
			}
			return true;
		}

		case TarragonPlayWait::SHOT:
			if (!p_wait->ready && !late) {
				return false;
			}
			if (!p_wait->ready) {
				_add_error("tarragon", vformat("The shot \"%s\" could not be taken.", p_wait->name));
			}
			return true;

		case TarragonPlayWait::CLICK:
			return _play_step_click(p_wait, late);
	}
	return true;
}

static Node *_find_control(Node *p_node, const String &p_text, bool p_by_name) {
	if (p_by_name) {
		if (p_node->get_name() == p_text) {
			return p_node;
		}
	} else {
		BaseButton *button = Object::cast_to<BaseButton>(p_node);
		if (button && button->is_visible_in_tree()) {
			bool valid = false;
			const Variant text = button->get(SNAME("text"), &valid);
			if (valid && (String(text) == p_text || button->atr(String(text)) == p_text)) {
				return button;
			}
		}
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		if (Node *found = _find_control(p_node->get_child(i), p_text, p_by_name)) {
			return found;
		}
	}
	return nullptr;
}

// Where to click p_control, in pixels of the main window. Says what is in the way.
bool TarragonRunDriver::_click_position(Control *p_control, Vector2 &r_position, String &r_trouble) const {
	if (!p_control->is_visible_in_tree()) {
		r_trouble = "it is not visible";
		return false;
	}
	BaseButton *button = Object::cast_to<BaseButton>(p_control);
	if (button && button->is_disabled()) {
		r_trouble = "it is disabled";
		return false;
	}
	if (p_control->get_mouse_filter_with_override() == Control::MOUSE_FILTER_IGNORE) {
		r_trouble = "it ignores the mouse";
		return false;
	}
	Window *root = tree->get_root();
	Window *window = Object::cast_to<Window>(p_control->get_viewport());
	if (!window || (window != root && !window->is_embedded())) {
		r_trouble = "it is inside a SubViewport or a window of its own, which click() does not reach";
		return false;
	}
	const Vector2 local = p_control->get_global_transform_with_canvas().xform(p_control->get_size() * 0.5);
	if (!window->get_visible_rect().has_point(local)) {
		r_trouble = "it is outside the window";
		return false;
	}
	Control *hit = window->gui_find_control(local);
	const bool reached = hit && (hit == p_control || (p_control->is_ancestor_of(hit) && hit->get_mouse_filter_with_override() == Control::MOUSE_FILTER_PASS));
	if (!reached) {
		r_trouble = hit ? vformat("%s covers it", String(hit->get_path())) : String("the mouse does not reach it");
		return false;
	}
	r_position = window->get_final_transform().xform(local);
	if (window != root) {
		r_position = root->get_final_transform().xform(r_position + Vector2(window->get_position()));
	}
	return true;
}

bool TarragonRunDriver::_play_step_click(const Ref<TarragonPlayWait> &p_wait, bool p_late) {
	auto send = [&](bool p_pressed) {
		Dictionary event;
		event["mouse_button"] = int(MouseButton::LEFT);
		event["position"] = Array{ p_wait->last_position.x, p_wait->last_position.y };
		event["pressed"] = p_pressed;
		play_input(event);
	};
	if (p_wait->phase == 1) {
		send(false);
		p_wait->phase = 2;
		return false;
	}
	if (p_wait->phase == 2) {
		p_wait->result = true;
		return true; // The game has seen the release.
	}

	Object *object = p_wait->target.get_validated_object();
	if (p_wait->target.get_type() != Variant::OBJECT) {
		const String text = p_wait->target;
		Node *scene = _scene();
		if (text.begins_with("%") && !text.contains_char('/')) {
			object = _find_control(tree->get_root(), text.substr(1), true);
		} else {
			object = _find_control(tree->get_root(), text, false);
			if (!object && scene && !text.contains_char(' ')) {
				object = scene->get_node_or_null(NodePath(text));
			}
		}
	}
	Control *control = Object::cast_to<Control>(object);
	Vector2 position;
	if (!control) {
		p_wait->trouble = object ? "it is not a Control" : "there is no such button";
		p_wait->has_position = false;
	} else if (!_click_position(control, position, p_wait->trouble)) {
		p_wait->has_position = false;
	} else if (!p_wait->has_position || !p_wait->last_position.is_equal_approx(position)) {
		p_wait->trouble = "it is still moving";
		p_wait->has_position = true;
		p_wait->last_position = position;
	} else {
		Dictionary motion;
		motion["mouse_motion"] = Array{ position.x, position.y };
		play_input(motion);
		send(true);
		p_wait->phase = 1;
		return false;
	}
	if (p_late) {
		play_check(p_wait->name, false, vformat("It could not be clicked: %s.", p_wait->trouble));
		p_wait->result = false;
		return true;
	}
	return false;
}

void TarragonRunDriver::_play_step() {
	// A wait that ends resumes a script, which may open new waits at once. Those
	// are looked at in the next frame.
	const Vector<Ref<TarragonPlayWait>> current = waits;
	waits.clear();
	Vector<Ref<TarragonPlayWait>> open;
	const uint64_t generation = play_generation;
	for (const Ref<TarragonPlayWait> &wait : current) {
		if (_play_step_wait(wait)) {
			wait->emit_signal(SNAME("done"), wait->result);
		} else {
			open.push_back(wait);
		}
		if (generation != play_generation) {
			return; // What was playing is over, and its waits with it.
		}
	}
	open.append_array(waits);
	waits = open;

	const uint64_t next = _physics_frames() + 1;
	for (int i = 0; i < play_events.size(); i++) {
		if (play_events[i].frame <= next) {
			Ref<InputEvent> event = play_events[i].event;
			play_events.remove_at(i--);
			Input::get_singleton()->parse_input_event(event);
		}
	}
	if (play_camera_object.is_valid()) {
		play_camera_object->_step();
	}
}

/* Play: input */

static String _held_key(const Dictionary &p_entry) {
	for (const char *kind : { "action", "key", "mouse_button", "joy_button", "joy_axis" }) {
		if (p_entry.has(kind)) {
			return String(kind) + ":" + String(p_entry[kind]);
		}
	}
	return String();
}

bool TarragonRunDriver::play_is_held(const String &p_action) const {
	return play_held.has("action:" + p_action);
}

void TarragonRunDriver::play_input(const Dictionary &p_entry) {
	Dictionary entry = p_entry.duplicate();
	if (entry.has("tap")) {
		entry["action"] = entry["tap"];
		if (!entry.has("for")) {
			entry["for"] = 1;
		}
	} else if (entry.has("hold")) {
		entry["action"] = entry["hold"];
	}
	Ref<InputEvent> event;
	String error;
	if (!_event_from(entry, event, error)) {
		_add_error("tarragon", vformat("play: %s.", error));
		return;
	}
	const String held = _held_key(entry);
	const bool pressed = entry.get("pressed", true);

	// A release still to come from an earlier press of the same thing would cut this one short.
	for (int i = 0; i < play_events.size(); i++) {
		if (!held.is_empty() && play_events[i].held == held) {
			play_events.remove_at(i--);
		}
	}
	Input::get_singleton()->parse_input_event(event);
	if (held.is_empty()) {
		return;
	}
	if (!pressed) {
		play_held.erase(held);
		return;
	}
	entry["pressed"] = false;
	entry.erase("value");
	Ref<InputEvent> release;
	if (!_event_from(entry, release, error)) {
		return;
	}
	play_held[held] = release;
	if (entry.has("for")) {
		PlayEvent later;
		later.frame = _physics_frames() + 1 + uint64_t(MAX(int64_t(1), int64_t(entry["for"])));
		later.event = release;
		later.held = held;
		play_events.push_back(later);
	}
}

// Lets go of everything a script still holds, and forgets what it waits for.
void TarragonRunDriver::_play_reset() {
	play_generation++;
	waits.clear();
	play_events.clear();
	for (const KeyValue<String, Ref<InputEvent>> &E : play_held) {
		Input::get_singleton()->parse_input_event(Ref<InputEvent>(E.value));
	}
	play_held.clear();
	if (play_camera_object.is_valid()) {
		play_camera_object->game();
	}
}

/* Play: films, shots, checks */

Ref<TarragonFilm> TarragonRunDriver::play_film(const String &p_name, const Dictionary &p_options) {
	Dictionary options = p_options.duplicate();
	options["name"] = p_name;
	// The ticks a script gives count from the call.
	const int64_t now = _ticks_done();
	options["from"] = MAX(int64_t(1), now + MAX(int64_t(0), int64_t(options.get("from", 0))));
	if (int64_t(options.get("to", 0)) > 0) {
		options["to"] = now + int64_t(options["to"]);
	}
	Ref<TarragonFilm> film = _add_film(options);
	if (film.is_null()) {
		film.instantiate(); // A script can go on calling stop() on it.
		film->stopped = true;
	}
	return film;
}

void TarragonRunDriver::play_shot(const Ref<TarragonPlayWait> &p_wait) {
	if (!_can_draw()) {
		_add_error("tarragon", "This process has no renderer, so it cannot take a shot. For tests, \"tarragon test --render\" gives it one.");
		p_wait->ready = true;
		return;
	}
	Capture capture;
	capture.name = p_wait->name.validate_filename();
	capture.tick = _ticks_done();
	capture.wait = p_wait;
	pending_captures.push_back(capture);
}

void TarragonRunDriver::_play_shot_done(const Ref<TarragonPlayWait> &p_wait, const Dictionary &p_entry) {
	p_wait->ready = true;
	p_wait->result = p_entry.get("path", "");
}

void TarragonRunDriver::play_check(const String &p_name, bool p_passed, const String &p_detail) {
	Dictionary entry;
	entry["name"] = p_name;
	entry["ok"] = p_passed;
	entry["tick"] = _ticks_done();
	if (!p_detail.is_empty()) {
		entry["detail"] = p_detail;
	}
	checks.push_back(entry);
	if (p_passed) {
		return;
	}
	if (kind == "host") {
		_test_fail(p_detail.is_empty() ? vformat("Check \"%s\" failed.", p_name) : vformat("Check \"%s\" failed: %s", p_name, p_detail));
	} else if (!failed_checks.has(p_name)) {
		failed_checks.push_back(p_name);
	}
}

void TarragonRunDriver::play_note(const String &p_name, const Variant &p_value) {
	notes[p_name] = to_json(p_value);
}

Ref<TarragonPlayCamera> TarragonRunDriver::play_camera() {
	if (play_camera_object.is_null()) {
		play_camera_object.instantiate();
	}
	return play_camera_object;
}

/* The verbs of the game */

Node *TarragonRunDriver::play_game(String &r_error) {
	Node *game = ObjectDB::get_instance<Node>(game_id);
	if (game) {
		return game;
	}
	const String path = ProjectSettings::get_singleton()->has_setting("tarragon/play/driver") ? String(GLOBAL_GET("tarragon/play/driver")) : String();
	if (path.is_empty()) {
		r_error = "This project names no script with verbs. Write one that extends TarragonPlayDriver and set tarragon/play/driver to its path in project.godot.";
		return nullptr;
	}
	Ref<Script> script = ResourceLoader::load(path, "Script");
	if (script.is_null() || !script->can_instantiate() || !ClassDB::is_parent_class(script->get_instance_base_type(), "TarragonPlayDriver")) {
		r_error = vformat("%s, the setting tarragon/play/driver, is not a script that extends TarragonPlayDriver and loads.", path);
		return nullptr;
	}
	TarragonPlayDriver *driver = memnew(TarragonPlayDriver);
	driver->set_name("TarragonPlayDriver");
	driver->set_script(script);
	tree->get_root()->add_child(driver);
	game_id = driver->get_instance_id();
	return driver;
}

void TarragonRunDriver::_command_verb(uint64_t p_command, const Dictionary &p_params) {
	Dictionary result;
	result["ok"] = false;
	String error;
	Node *game = tree ? play_game(error) : nullptr;
	if (!game) {
		result["error"] = error;
		_report(p_command, result);
		return;
	}
	const StringName verb = String(p_params.get("verb", ""));
	const Ref<Script> script = game->get_script();
	if (String(verb).begins_with("_") || !script->has_method(verb)) {
		result["error"] = vformat("The game has no verb \"%s\". \"tarragon play verbs\" lists them.", String(verb));
		_report(p_command, result);
		return;
	}
	const MethodInfo method = script->get_method_info(verb);

	// Arguments come by name or in order.
	Vector<Variant> arguments;
	const Variant given = p_params.get("args", Variant());
	if (given.get_type() == Variant::DICTIONARY) {
		const Dictionary by_name = given;
		int used = 0;
		const int first_default = method.arguments.size() - method.default_arguments.size();
		for (int i = 0; i < method.arguments.size(); i++) {
			const String name = method.arguments[i].name;
			if (by_name.has(name)) {
				arguments.push_back(by_name[name]);
				used++;
			} else if (i >= first_default) {
				arguments.push_back(method.default_arguments[i - first_default]);
			} else {
				result["error"] = vformat("The verb \"%s\" needs the argument \"%s\".", String(verb), name);
				_report(p_command, result);
				return;
			}
		}
		if (used < by_name.size()) {
			PackedStringArray names;
			for (const PropertyInfo &argument : method.arguments) {
				names.push_back(argument.name);
			}
			result["error"] = vformat("The verb \"%s\" takes these arguments: %s.", String(verb), names.is_empty() ? String("none") : String(", ").join(names));
			_report(p_command, result);
			return;
		}
	} else if (given.is_array()) {
		for (const Variant &argument : Array(given)) {
			arguments.push_back(argument);
		}
	}
	// JSON has one kind of number.
	for (int i = 0; i < arguments.size() && i < method.arguments.size(); i++) {
		if (method.arguments[i].type == Variant::INT && arguments[i].get_type() == Variant::FLOAT) {
			arguments.write[i] = int64_t(double(arguments[i]));
		}
	}

	const int errors_before = error_count;
	if (!_call_async(game, verb, arguments, callable_mp(this, &TarragonRunDriver::_verb_done).bind(int64_t(p_command), errors_before), error)) {
		result["error"] = error;
		_report(p_command, result);
	}
}

void TarragonRunDriver::_verb_done(const Variant &p_result, int64_t p_command, int p_errors_before) {
	Dictionary result;
	result["value"] = to_json(p_result);
	result["tick"] = _ticks_done();
	result["ok"] = error_count == p_errors_before;
	if (error_count != p_errors_before) {
		MutexLock lock(error_mutex);
		result["error"] = errors.is_empty() ? Variant("The game logged an error.") : errors[errors.size() - 1]["message"];
	}
	_report(uint64_t(p_command), result);
}

// Calls a method that may await. p_done gets its result, now or later.
bool TarragonRunDriver::_call_async(Object *p_object, const StringName &p_method, const Vector<Variant> &p_arguments, const Callable &p_done, String &r_error) {
	Vector<const Variant *> pointers;
	for (const Variant &argument : p_arguments) {
		pointers.push_back(&argument);
	}
	Callable::CallError call_error;
	const Variant result = p_object->callp(p_method, pointers.ptrw(), pointers.size(), call_error);
	if (call_error.error != Callable::CallError::CALL_OK) {
		r_error = Variant::get_call_error_text(p_object, p_method, pointers.ptrw(), pointers.size(), call_error);
		return false;
	}
	Object *state = result.get_type() == Variant::OBJECT ? result.get_validated_object() : nullptr;
	if (state && state->is_class("GDScriptFunctionState")) {
		// The bound state keeps itself alive until it is done.
		state->connect("completed", callable_mp(this, &TarragonRunDriver::_async_done).bind(p_done, result), CONNECT_ONE_SHOT);
		return true;
	}
	p_done.call(result);
	return true;
}

void TarragonRunDriver::_async_done(const Variant &p_result, const Callable &p_done, const Variant &p_state) {
	p_done.call(p_result);
}

/* A script that plays the scene: tarragon run --play */

void TarragonRunDriver::_play_script_start() {
	Ref<Script> script = ResourceLoader::load(play_script, "Script");
	if (script.is_null() || !script->can_instantiate() || !script->has_method("play")) {
		_add_error("tarragon", vformat("%s is not a script that loads and has a play(play: TarragonPlay) method.", play_script));
		_finish("bad_play_script");
		return;
	}
	Object *object = ClassDB::instantiate(script->get_instance_base_type());
	if (!object || Object::cast_to<SceneTree>(object)) {
		if (object) {
			memdelete(object);
		}
		_add_error("tarragon", vformat("%s must extend RefCounted or Node.", play_script));
		_finish("bad_play_script");
		return;
	}
	RefCounted *ref_counted = Object::cast_to<RefCounted>(object);
	if (ref_counted) {
		play_instance = Ref<RefCounted>(ref_counted);
	}
	object->set_script(script);
	Node *node = Object::cast_to<Node>(object);
	if (node) {
		tree->get_root()->add_child(node);
		play_node_id = node->get_instance_id();
	}
	Ref<TarragonPlay> play;
	play.instantiate();
	String error;
	if (!_call_async(object, "play", { play }, callable_mp(this, &TarragonRunDriver::_play_script_done), error)) {
		_add_error("tarragon", vformat("%s: %s", play_script, error));
		_finish("bad_play_script");
	}
}

void TarragonRunDriver::_play_script_done(const Variant &p_result) {
	if (p_result.get_type() == Variant::BOOL && !bool(p_result)) {
		play_check("play", false, "The play script returned false.");
	}
	_finish("played");
}

/* Recording and replaying */

void TarragonRunDriver::_record_event(const Ref<InputEvent> &p_event) {
	if (!gate_open || finished || p_event.is_null() || p_event->is_echo()) {
		return;
	}
	Dictionary entry;
	// The event arrived before the next tick runs.
	entry["at"] = _ticks_done() + 1;

	const Ref<InputEventAction> action = p_event;
	const Ref<InputEventKey> key_event = p_event;
	const Ref<InputEventMouseButton> button = p_event;
	const Ref<InputEventMouseMotion> motion = p_event;
	const Ref<InputEventJoypadButton> joy_button = p_event;
	const Ref<InputEventJoypadMotion> joy_axis = p_event;
	if (action.is_valid()) {
		entry["action"] = String(action->get_action());
		entry["strength"] = action->get_strength();
	} else if (key_event.is_valid()) {
		entry["key"] = int64_t(key_event->get_keycode());
		entry["physical_key"] = int64_t(key_event->get_physical_keycode());
		if (key_event->get_unicode()) {
			entry["unicode"] = int64_t(key_event->get_unicode());
		}
	} else if (button.is_valid()) {
		entry["mouse_button"] = int(button->get_button_index());
		entry["position"] = Array{ button->get_position().x, button->get_position().y };
		if (button->is_double_click()) {
			entry["double_click"] = true;
		}
	} else if (motion.is_valid()) {
		entry["mouse_motion"] = Array{ motion->get_position().x, motion->get_position().y };
		entry["relative"] = Array{ motion->get_relative().x, motion->get_relative().y };
	} else if (joy_button.is_valid()) {
		entry["joy_button"] = int(joy_button->get_button_index());
		entry["device"] = joy_button->get_device();
	} else if (joy_axis.is_valid()) {
		entry["joy_axis"] = int(joy_axis->get_axis());
		entry["value"] = joy_axis->get_axis_value();
		entry["device"] = joy_axis->get_device();
	} else {
		return;
	}
	if (motion.is_null() && joy_axis.is_null()) {
		entry["pressed"] = p_event->is_pressed();
	}
	const Ref<InputEventWithModifiers> modifiers = p_event;
	if (modifiers.is_valid()) {
		if (modifiers->is_shift_pressed()) {
			entry["shift"] = true;
		}
		if (modifiers->is_ctrl_pressed()) {
			entry["ctrl"] = true;
		}
		if (modifiers->is_alt_pressed()) {
			entry["alt"] = true;
		}
	}
	recorded_events.push_back(entry);
}

static bool _same(const Variant &p_a, const Variant &p_b) {
	const bool numbers = (p_a.get_type() == Variant::INT || p_a.get_type() == Variant::FLOAT) && (p_b.get_type() == Variant::INT || p_b.get_type() == Variant::FLOAT);
	if (numbers) {
		const double a = p_a;
		const double b = p_b;
		return Math::abs(a - b) <= MAX(1e-4, 1e-5 * MAX(Math::abs(a), Math::abs(b)));
	}
	if (p_a.get_type() != p_b.get_type()) {
		return false;
	}
	if (p_a.get_type() == Variant::ARRAY) {
		const Array a = p_a;
		const Array b = p_b;
		if (a.size() != b.size()) {
			return false;
		}
		for (int i = 0; i < a.size(); i++) {
			if (!_same(a[i], b[i])) {
				return false;
			}
		}
		return true;
	}
	if (p_a.get_type() == Variant::DICTIONARY) {
		return JSON::stringify(p_a) == JSON::stringify(p_b);
	}
	return p_a == p_b;
}

// Reads the checkpoint values of this tick: kept when recording, compared when replaying.
void TarragonRunDriver::_checkpoints_step() {
	const int64_t tick = _ticks_done();
	if (checkpoints.is_empty() || tick <= 0 || tick == last_checkpoint_tick || tick % checkpoint_every != 0) {
		return;
	}
	last_checkpoint_tick = tick;
	const Dictionary expected = replay_values.get(itos(tick), Dictionary());
	Dictionary values;
	for (const String &expression : checkpoints) {
		Variant value;
		String error;
		if (!_evaluate(expression, value, error)) {
			if (parse_failed) {
				_add_error("tarragon", vformat("The checkpoint \"%s\" does not parse: %s", expression, error));
				checkpoints.clear();
				return;
			}
			value = Variant();
		}
		// Through JSON, so that both sides have been through the same.
		value = to_json(value);
		values[expression] = value;
		if (!expected.has(expression)) {
			continue;
		}
		checkpoints_compared++;
		if (drift.is_empty() && !_same(expected[expression], value)) {
			drift["tick"] = tick;
			drift["expression"] = expression;
			drift["recorded"] = expected[expression];
			drift["now"] = value;
		}
	}
	recorded_values[itos(tick)] = values;
}

void TarragonRunDriver::_write_recording() {
	if (record_path.is_empty()) {
		return;
	}
	Dictionary recording;
	recording["tarragon_recording"] = 1;
	recording["target"] = target;
	recording["seed"] = seed;
	recording["ticks_per_second"] = Engine::get_singleton()->get_physics_ticks_per_second();
	recording["ticks"] = _ticks_done();
	recording["resolution"] = record_resolution;
	recording["events"] = recorded_events;
	if (!checkpoints.is_empty()) {
		recording["checkpoint_every"] = checkpoint_every;
		recording["checkpoints"] = recorded_values;
	}
	Ref<FileAccess> file = FileAccess::open(record_path, FileAccess::WRITE);
	if (file.is_null()) {
		_add_error("tarragon", vformat("The recording %s could not be written.", record_path));
		return;
	}
	file->store_string(JSON::stringify(recording, "\t", false, true));
}

/* Setting up from the description of the run */

void TarragonRunDriver::_load_play_spec() {
	draw_filmed = hidden && String(spec.get("draw", "all")) == "filmed";
	play_script = spec.get("play", "");
	record_path = spec.get("record", "");
	checkpoint_every = MAX(int64_t(1), int64_t(spec.get("checkpoint_every", 30)));
	for (const Variant &expression : Array(spec.get("checkpoints", Array()))) {
		checkpoints.push_back(expression);
	}
	replay_values = spec.get("replay_values", Dictionary());
}

void TarragonRunDriver::_play_started() {
	for (const Variant &film : Array(spec.get("films", Array()))) {
		if (film.get_type() == Variant::DICTIONARY) {
			_add_film(film);
		}
	}
	if (!record_path.is_empty()) {
		const Size2i size = DisplayServer::get_singleton()->window_get_size();
		record_resolution = Array{ size.x, size.y };
		tree->get_root()->connect("window_input", callable_mp(this, &TarragonRunDriver::_record_event));
	}
}

Array TarragonRunDriver::_failed() const {
	Array failed = failed_expectations.duplicate();
	failed.append_array(failed_checks);
	if (!drift.is_empty()) {
		failed.push_back("replay");
	}
	if (leaks_grew) {
		failed.push_back("leaks");
	}
	return failed;
}

// The tree is closing. What needs the renderer or a script goes now.
void TarragonRunDriver::_play_ended() {
	waits.clear();
	play_instance.unref();
	play_camera_object.unref();
	if (preview) {
		memdelete(preview);
		preview = nullptr;
	}
	if (film_camera) {
		memdelete(film_camera);
		film_camera = nullptr;
	}
}
