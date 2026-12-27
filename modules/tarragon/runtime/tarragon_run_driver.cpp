/**************************************************************************/
/*  tarragon_run_driver.cpp                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_run_driver.h"

#include "tarragon_input_trace.h"
#include "tarragon_preview.h"

#include "core/config/engine.h"
#include "core/input/input.h"
#include "core/input/input_map.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/json.h"
#include "core/io/logger.h"
#include "core/io/resource_loader.h"
#include "core/io/tarragon_hooks.h"
#include "core/math/math_funcs.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/keyboard.h"
#include "core/os/os.h"
#include "core/os/thread.h"
#include "core/string/char_utils.h"
#include "core/variant/variant_parser.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"
#include "scene/resources/packed_scene.h"
#include "servers/audio/audio_driver_dummy.h"
#include "servers/display/display_server.h"
#include "servers/rendering/rendering_server.h"

static const uint64_t LINK_POLL_MSEC = 50;
static const uint64_t LINK_CONNECT_MSEC = 5000;
// How long the start of a game may wait for the connection, which is local.
static const uint64_t LINK_FIRST_MSEC = 500;
static const int MAX_DISTINCT_ERRORS = 50;
static const int MAX_BACKTRACE_FRAMES = 16;

TarragonRunDriver *TarragonRunDriver::singleton = nullptr;

// Engine errors reach the driver through a logger, which is the one place that
// receives script backtraces.
class TarragonRunLogger : public Logger {
public:
	virtual void logv(const char *p_format, va_list p_list, bool p_err) override {}

	virtual void log_error(const char *p_function, const char *p_file, int p_line, const char *p_code, const char *p_rationale, bool p_editor_notify = false, ErrorType p_type = ERR_ERROR, const Vector<Ref<ScriptBacktrace>> &p_script_backtraces = {}) override {
		if (TarragonRunDriver::singleton) {
			TarragonRunDriver::singleton->_on_logged(p_function, p_file, p_line, p_code, p_rationale, int(p_type), p_script_backtraces);
		}
	}
};

static int64_t _int_of(const Dictionary &p_dict, const String &p_key, int64_t p_default) {
	const Variant value = p_dict.get(p_key, p_default);
	return (value.get_type() == Variant::INT || value.get_type() == Variant::FLOAT) ? int64_t(value) : p_default;
}

static Vector2 _vector_of(const Variant &p_value, const Vector2 &p_default) {
	if (p_value.get_type() == Variant::ARRAY) {
		const Array array = p_value;
		if (array.size() == 2) {
			return Vector2(double(array[0]), double(array[1]));
		}
	}
	return p_default;
}

Variant TarragonRunDriver::to_json(const Variant &p_value, int p_depth) {
	if (p_depth > 8) {
		return p_value.stringify();
	}
	switch (p_value.get_type()) {
		case Variant::NIL:
		case Variant::BOOL:
		case Variant::INT:
		case Variant::FLOAT:
		case Variant::STRING:
			return p_value;
		case Variant::STRING_NAME:
		case Variant::NODE_PATH:
			return String(p_value);
		case Variant::VECTOR2: {
			const Vector2 v = p_value;
			return Array{ v.x, v.y };
		}
		case Variant::VECTOR2I: {
			const Vector2i v = p_value;
			return Array{ v.x, v.y };
		}
		case Variant::VECTOR3: {
			const Vector3 v = p_value;
			return Array{ v.x, v.y, v.z };
		}
		case Variant::VECTOR3I: {
			const Vector3i v = p_value;
			return Array{ v.x, v.y, v.z };
		}
		case Variant::COLOR: {
			const Color c = p_value;
			return Array{ c.r, c.g, c.b, c.a };
		}
		case Variant::DICTIONARY: {
			const Dictionary source = p_value;
			Dictionary out;
			for (const KeyValue<Variant, Variant> &E : source) {
				out[E.key.get_type() == Variant::STRING ? E.key : Variant(E.key.stringify())] = to_json(E.value, p_depth + 1);
			}
			return out;
		}
		case Variant::OBJECT: {
			Object *object = p_value.get_validated_object();
			if (!object) {
				return Variant();
			}
			Dictionary out;
			out["class"] = object->get_class();
			Resource *resource = Object::cast_to<Resource>(object);
			if (resource && !resource->get_path().is_empty()) {
				out["path"] = resource->get_path();
			}
			Node *node = Object::cast_to<Node>(object);
			if (node) {
				out["name"] = node->get_name();
				if (node->is_inside_tree()) {
					out["node_path"] = String(node->get_path());
				}
			}
			return out;
		}
		default: {
			if (p_value.is_array()) {
				const Array source = p_value;
				Array out;
				for (const Variant &item : source) {
					out.push_back(to_json(item, p_depth + 1));
				}
				return out;
			}
			return p_value.stringify();
		}
	}
}

/* Startup */

void TarragonRunDriver::create() {
	TarragonRunDriver *driver = memnew(TarragonRunDriver);
	if (!driver->_load_spec(TarragonHooks::run_spec)) {
		memdelete(driver);
		ERR_PRINT(vformat("tarragon: the run description \"%s\" cannot be read. The process runs as an ordinary game.", TarragonHooks::run_spec));
		return;
	}
	singleton = driver;
	OS::get_singleton()->add_logger(memnew(TarragonRunLogger));
	TarragonHooks::game_stage = &TarragonRunDriver::game_stage;
}

void TarragonRunDriver::destroy() {
	if (!singleton) {
		return;
	}
	if (!singleton->result_written) {
		// The game ended by itself.
		if (singleton->reason.is_empty()) {
			singleton->reason = "quit";
		}
		singleton->exit_code = OS::get_singleton()->get_exit_code();
		singleton->_write_result();
	}
	TarragonHooks::game_stage = nullptr;
	TarragonRunDriver *driver = singleton;
	singleton = nullptr;
	memdelete(driver);
}

void TarragonRunDriver::game_stage(int p_stage) {
	if (!singleton) {
		return;
	}
	if (p_stage == TARRAGON_STAGE_BEGIN) {
		// A process that ends without this file has done nothing yet, and its owner
		// may start it again. Until then it keeps its place in the start queue.
		FileAccess::open(singleton->dir.path_join("began"), FileAccess::WRITE);
		if (singleton->spec.get("trace", false)) {
			TarragonInputTrace::start();
		}
	} else if (p_stage == TARRAGON_STAGE_MAIN_LOOP) {
		TarragonInputTrace::pause(true);
		singleton->_stage_main_loop();
	} else if (p_stage == TARRAGON_STAGE_STARTED) {
		TarragonInputTrace::pause(false);
		singleton->_stage_started();
	}
}

bool TarragonRunDriver::_load_spec(const String &p_path) {
	Error err = OK;
	const String text = FileAccess::get_file_as_string(p_path, &err);
	if (err != OK) {
		return false;
	}
	const Variant parsed = JSON::parse_string(text);
	if (parsed.get_type() != Variant::DICTIONARY) {
		return false;
	}
	spec = parsed;
	id = spec.get("id", "");
	key = spec.get("key", "");
	dir = spec.get("dir", p_path.get_base_dir());
	kind = spec.get("kind", "run");
	target = spec.get("target", "");
	script_mode = spec.get("script_mode", false);
	hidden = TarragonHooks::hidden_window;
	seed = _int_of(spec, "seed", -1);
	fps = int(_int_of(spec, "fps", 60));
	start_when = spec.get("start_when", "");
	stop_when = spec.get("stop_when", "");
	stop_frames = _int_of(spec, "stop_frames", 0);
	timeout_sec = double(spec.get("timeout", 120.0));
	capture_every = _int_of(spec, "capture_every", 0);
	capture_end = spec.get("capture_end", true);
	for (const Variant &tick : Array(spec.get("capture_at", Array()))) {
		capture_at.push_back(int64_t(tick));
	}
	report_expressions = spec.get("report", Dictionary());
	expect_expressions = spec.get("expect", Dictionary());
	set_text = spec.get("set", Dictionary());
	_load_play_spec();
	_load_leaks_spec();
	return true;
}

void TarragonRunDriver::_stage_main_loop() {
	started_msec = OS::get_singleton()->get_ticks_msec();
	tree = Object::cast_to<SceneTree>(OS::get_singleton()->get_main_loop());

	// The tree seeded the generator from the clock when it was created. Seeding
	// here comes before any autoload exists.
	if (seed < 0) {
		seed = int64_t(Math::rand() & 0x7fffffff);
	}
	Math::seed(uint64_t(seed));

	if (!tree) {
		_add_error("tarragon", "The main loop of this run is not a SceneTree, so the run has no timeline, captures or stop condition.");
		return;
	}
	tree->connect("process_frame", callable_mp(this, &TarragonRunDriver::_process_frame));
	RenderingServer::get_singleton()->connect("frame_post_draw", callable_mp(this, &TarragonRunDriver::_frame_post_draw));

	const int port = int(_int_of(spec, "port", 0));
	if (port > 0) {
		peer.instantiate();
		if (peer->connect_to_host(IPAddress("127.0.0.1"), port) == OK) {
			link_state = LINK_CONNECTING;
			link_started_msec = started_msec;
			// No script of the project has run yet. If one never returns, the
			// owner has to know that the game had started, or it would go on
			// allowing for a slow start.
			while (link_state == LINK_CONNECTING && OS::get_singleton()->get_ticks_msec() - link_started_msec < LINK_FIRST_MSEC) {
				_link_poll();
				if (link_state == LINK_CONNECTING) {
					OS::get_singleton()->delay_usec(1000);
				}
			}
		}
	}
}

void TarragonRunDriver::_stage_started() {
	if (!tree) {
		return;
	}
	tree->get_root()->connect("tree_exiting", callable_mp(this, &TarragonRunDriver::_tree_exiting));

	// An input action exists only once the project's settings are loaded, which is now.
	_build_timeline(spec.get("timeline", Array()), 0, false);

	const String gym_path = spec.get("gym", "");
	if (!gym_path.is_empty()) {
		Ref<Resource> gym = ResourceLoader::load(gym_path);
		if (gym.is_valid()) {
			overrides = gym->get("overrides");
		} else {
			_add_error("tarragon", vformat("The gym \"%s\" did not load.", gym_path));
		}
	}

	Node *scene = tree->get_current_scene();
	if (scene) {
		scene_id = scene->get_instance_id();
		_apply_overrides(scene);
	} else if (!script_mode && kind == "run") {
		_add_error("tarragon", vformat("\"%s\" did not load as a scene.", target));
	}

	_play_started();

	if (start_when.is_empty()) {
		_open_gate();
		_inject_due_events();
	}
	state_text = kind == "host" ? "ready" : "running";
}

// "speed" is a property of the scene's root, and "Player/Gun:damage" one of a
// node below it.
static Object *_override_target(Node *p_scene, const String &p_name, StringName &r_property) {
	const int colon = p_name.rfind_char(':');
	if (colon <= 0) {
		r_property = p_name;
		return p_scene;
	}
	r_property = p_name.substr(colon + 1);
	return p_scene->get_node_or_null(NodePath(p_name.left(colon)));
}

void TarragonRunDriver::_apply_overrides(Node *p_scene) {
	for (const KeyValue<Variant, Variant> &E : overrides) {
		if (set_text.has(E.key)) {
			continue; // The command line replaces the gym's value.
		}
		StringName property;
		Object *object = _override_target(p_scene, String(E.key), property);
		bool valid = false;
		if (object) {
			object->set(property, E.value, &valid);
		}
		if (!valid) {
			_add_error("tarragon", vformat("\"%s\" has no property \"%s\" to override.", target, String(E.key)));
		}
	}

	for (const KeyValue<Variant, Variant> &E : set_text) {
		const String name = E.key;
		const String text = E.value;
		StringName property;
		Object *object = _override_target(p_scene, name, property);
		if (!object) {
			_add_error("tarragon", vformat("\"%s\" has no node for \"%s\".", target, name));
			continue;
		}

		// A value is written as in a .tres file. Text that is no such value is a string.
		Variant value;
		VariantParser::StreamString stream;
		stream.s = text;
		String parse_error;
		int parse_line = 0;
		if (VariantParser::parse(&stream, value, parse_error, parse_line) != OK) {
			value = text;
		}

		Variant::Type wanted = Variant::NIL;
		List<PropertyInfo> properties;
		object->get_property_list(&properties);
		for (const PropertyInfo &info : properties) {
			if (info.name == property) {
				wanted = info.type;
			}
		}
		if (wanted == Variant::STRING || wanted == Variant::STRING_NAME) {
			value = text; // "12" for a String property stays text.
		}
		if (wanted == Variant::OBJECT && value.get_type() == Variant::STRING) {
			Ref<Resource> resource = ResourceLoader::load(String(value));
			if (resource.is_null()) {
				_add_error("tarragon", vformat("\"%s\", given for the property \"%s\", did not load.", String(value), name));
				continue;
			}
			value = resource;
		}

		bool valid = false;
		object->set(property, value, &valid);
		if (!valid) {
			_add_error("tarragon", vformat("\"%s\" has no property \"%s\" to set.", target, name));
		}
	}
}

void TarragonRunDriver::_open_gate() {
	gate_open = true;
	base_tick = Engine::get_singleton()->get_physics_frames();
	next_event = 0;
	last_capture_tick = -1;
	last_checkpoint_tick = 0;
}

/* Input timeline */

bool TarragonRunDriver::_event_from(const Dictionary &p_entry, Ref<InputEvent> &r_event, String &r_error) const {
	const bool pressed = p_entry.get("pressed", true);

	if (p_entry.has("action")) {
		const StringName action = String(p_entry["action"]);
		if (!InputMap::get_singleton()->has_action(action)) {
			r_error = vformat("the project has no input action \"%s\"", String(action));
			return false;
		}
		Ref<InputEventAction> event;
		event.instantiate();
		event->set_action(action);
		event->set_pressed(pressed);
		event->set_strength(pressed ? float(double(p_entry.get("strength", 1.0))) : 0.0f);
		r_event = event;
		return true;
	}

	if (p_entry.has("key")) {
		const Variant given = p_entry["key"];
		const Key keycode = given.get_type() == Variant::STRING ? find_keycode(String(given)) : Key(int64_t(given));
		const Key physical = p_entry.has("physical_key") ? Key(int64_t(p_entry["physical_key"])) : keycode;
		if (keycode == Key::NONE && physical == Key::NONE) {
			r_error = vformat("\"%s\" is not the name of a key", String(given));
			return false;
		}
		Ref<InputEventKey> event;
		event.instantiate();
		event->set_keycode(keycode);
		event->set_physical_keycode(physical);
		event->set_unicode(pressed ? char32_t(int64_t(p_entry.get("unicode", 0))) : 0);
		event->set_pressed(pressed);
		event->set_shift_pressed(p_entry.get("shift", false));
		event->set_ctrl_pressed(p_entry.get("ctrl", false));
		event->set_alt_pressed(p_entry.get("alt", false));
		r_event = event;
		return true;
	}

	if (p_entry.has("mouse_button")) {
		const Vector2 position = _vector_of(p_entry.get("position", Variant()), Input::get_singleton()->get_mouse_position());
		const MouseButton button = MouseButton(int64_t(p_entry["mouse_button"]));
		Ref<InputEventMouseButton> event;
		event.instantiate();
		event->set_button_index(button);
		event->set_pressed(pressed);
		event->set_position(position);
		event->set_global_position(position);
		if (pressed) {
			event->set_button_mask(mouse_button_to_mask(button));
		}
		event->set_double_click(p_entry.get("double_click", false));
		r_event = event;
		return true;
	}

	if (p_entry.has("mouse_motion")) {
		const Vector2 position = _vector_of(p_entry["mouse_motion"], Vector2());
		Ref<InputEventMouseMotion> event;
		event.instantiate();
		event->set_position(position);
		event->set_global_position(position);
		event->set_relative(_vector_of(p_entry.get("relative", Variant()), Vector2()));
		r_event = event;
		return true;
	}

	if (p_entry.has("joy_button")) {
		Ref<InputEventJoypadButton> event;
		event.instantiate();
		event->set_button_index(JoyButton(int64_t(p_entry["joy_button"])));
		event->set_pressed(pressed);
		event->set_pressure(pressed ? 1.0f : 0.0f);
		event->set_device(int(p_entry.get("device", 0)));
		r_event = event;
		return true;
	}

	if (p_entry.has("joy_axis")) {
		Ref<InputEventJoypadMotion> event;
		event.instantiate();
		event->set_axis(JoyAxis(int64_t(p_entry["joy_axis"])));
		event->set_axis_value(pressed ? float(double(p_entry.get("value", 1.0))) : 0.0f);
		event->set_device(int(p_entry.get("device", 0)));
		r_event = event;
		return true;
	}

	r_error = "it has none of \"action\", \"tap\", \"hold\", \"key\", \"mouse_button\", \"mouse_motion\", \"joy_button\", \"joy_axis\"";
	return false;
}

// p_relative: "at" counts from p_offset, and an entry with no "at" lands on p_offset.
void TarragonRunDriver::_build_timeline(const Array &p_events, int64_t p_offset, bool p_relative) {
	const double ticks_per_second = Engine::get_singleton()->get_physics_ticks_per_second();
	Vector<TimelineEvent> added;

	for (int i = 0; i < p_events.size(); i++) {
		if (p_events[i].get_type() != Variant::DICTIONARY) {
			_add_error("tarragon", vformat("Timeline entry %d is not a dictionary.", i + 1));
			continue;
		}
		Dictionary entry = Dictionary(p_events[i]).duplicate();
		if (entry.has("tap")) {
			entry["action"] = entry["tap"];
			if (!entry.has("for")) {
				entry["for"] = 1;
			}
		} else if (entry.has("hold")) {
			entry["action"] = entry["hold"];
		}

		int64_t at = p_relative ? 0 : 1;
		if (entry.has("t")) {
			at = int64_t(Math::round(double(entry["t"]) * ticks_per_second));
		} else if (entry.has("at")) {
			at = int64_t(entry["at"]);
		}
		at = p_relative ? p_offset + MAX(at, int64_t(0)) : MAX(at, int64_t(1));

		TimelineEvent press;
		press.at = at;
		String error;
		if (!_event_from(entry, press.event, error)) {
			_add_error("tarragon", vformat("Timeline entry %d: %s.", i + 1, error));
			continue;
		}
		added.push_back(press);

		if (entry.has("for") && bool(entry.get("pressed", true)) && !entry.has("mouse_motion")) {
			entry["pressed"] = false;
			TimelineEvent release;
			release.at = at + MAX(int64_t(entry["for"]), int64_t(1));
			if (_event_from(entry, release.event, error)) {
				added.push_back(release);
			}
		}
	}

	// Kept in order of tick, and in the order given within one tick.
	for (const TimelineEvent &event : added) {
		int index = timeline.size();
		while (index > next_event && timeline[index - 1].at > event.at) {
			index--;
		}
		timeline.insert(index, event);
	}
}

int64_t TarragonRunDriver::_ticks_done() const {
	return gate_open ? int64_t(Engine::get_singleton()->get_physics_frames() - base_tick) : 0;
}

// An event for tick T goes into the input buffer during the frame before the
// one that holds T. The display server flushes the buffer at the start of the
// next frame, which is where input from a real device arrives, so the event is
// "just pressed" in T and in that frame's _process.
void TarragonRunDriver::_inject_due_events() {
	const int64_t next_tick = _ticks_done() + 1;
	while (next_event < timeline.size() && timeline[next_event].at <= next_tick) {
		Ref<InputEvent> event = timeline[next_event].event->duplicate();
		Input::get_singleton()->parse_input_event(event);
		next_event++;
	}
}

/* Each frame */

Node *TarragonRunDriver::_scene() const {
	return Object::cast_to<Node>(ObjectDB::get_instance(scene_id));
}

// The Expression class has no "$Player/Gun". It is rewritten to get_node("Player/Gun").
static String _expand_node_shorthand(const String &p_text) {
	String out;
	char32_t quote = 0;
	const int length = p_text.length();
	for (int i = 0; i < length; i++) {
		const char32_t c = p_text[i];
		if (quote) {
			out += c;
			if (c == '\\' && i + 1 < length) {
				out += p_text[++i];
			} else if (c == quote) {
				quote = 0;
			}
			continue;
		}
		if (c == '"' || c == '\'') {
			quote = c;
		} else if (c == '$' && i + 1 < length) {
			String path;
			int end = i + 1;
			if (p_text[end] == '"' || p_text[end] == '\'') {
				const int close = p_text.find_char(p_text[end], end + 1);
				if (close > 0) {
					path = p_text.substr(end + 1, close - end - 1);
					end = close + 1;
				}
			} else {
				while (end < length && (is_ascii_alphanumeric_char(p_text[end]) || p_text[end] == '_' || p_text[end] == '/' || p_text[end] == '%' || p_text[end] > 127)) {
					end++;
				}
				path = p_text.substr(i + 1, end - i - 1);
			}
			if (!path.is_empty()) {
				out += "get_node(\"" + path.c_escape() + "\")";
				i = end - 1;
				continue;
			}
		}
		out += c;
	}
	return out;
}

bool TarragonRunDriver::_evaluate(const String &p_expression, Variant &r_value, String &r_error) {
	parse_failed = false;
	Ref<Expression> expression;
	if (Ref<Expression> *cached = expressions.getptr(p_expression)) {
		expression = *cached;
	} else {
		expression.instantiate();
		if (expression->parse(_expand_node_shorthand(p_expression), Vector<String>{ "frame", "time", "tree", "root" }) != OK) {
			parse_failed = true;
			r_error = expression->get_error_text();
			return false;
		}
		expressions[p_expression] = expression;
	}

	const int64_t ticks = _ticks_done();
	Array inputs;
	inputs.push_back(ticks);
	inputs.push_back(double(ticks) / Engine::get_singleton()->get_physics_ticks_per_second());
	inputs.push_back(tree);
	Window *root = nullptr;
	if (tree) {
		root = tree->get_root();
	}
	inputs.push_back(root);

	Object *base = _scene();
	if (!base) {
		base = root;
	}
	// An expression that reaches for a node that is not there yet is an answer
	// of "no", and the engine errors it causes on the way are not the run's.
	muted = true;
	r_value = expression->execute(inputs, base, false, false);
	muted = false;
	if (expression->has_execute_failed()) {
		r_error = expression->get_error_text();
		return false;
	}
	return true;
}

void TarragonRunDriver::_process_frame() {
	if (finished || !tree) {
		return;
	}
	_link_poll();

	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	if (!finishing && kind == "run" && timeout_sec > 0 && double(now - started_msec) > timeout_sec * 1000.0) {
		_finish("timeout");
	}
	if (finishing) {
		// A frame was drawn since the end was decided only where a renderer draws.
		if (Engine::get_singleton()->get_process_frames() > finish_frame) {
			_complete();
		}
		return;
	}
	if (leak_settling) {
		_leaks_settle();
		return;
	}

	Node *scene = tree->get_current_scene();
	if (scene) {
		scene_id = scene->get_instance_id();
	}

	if (!gate_open) {
		Variant value;
		String error;
		if (_evaluate(start_when, value, error)) {
			if (value.booleanize()) {
				_open_gate();
			}
		} else if (parse_failed) {
			_add_error("tarragon", vformat("start_when does not parse: %s", error));
			_finish("bad_expression");
			return;
		}
	}

	_films_save_ready();
	_play_step();

	if (gate_open) {
		_inject_due_events();
		_checkpoints_step();
		if (!play_script.is_empty() && !play_script_started) {
			play_script_started = true;
			_play_script_start();
		}

		const int64_t ticks = _ticks_done();
		const bool shows = leak_passes == 0 || leak_pass + 1 == leak_passes; // Pictures are of the last pass.
		if (shows && ticks > 0 && ticks != last_capture_tick && (capture_at.has(ticks) || (capture_every > 0 && ticks % capture_every == 0))) {
			last_capture_tick = ticks;
			Capture capture;
			capture.name = vformat("tick_%06d", ticks);
			capture.tick = ticks;
			pending_captures.push_back(capture);
		}

		if (leak_next_mark < leak_marks.size()) {
			_leaks_marks_step(ticks);
		}

		if (kind == "run") {
			if (stop_frames > 0 && ticks >= stop_frames) {
				_finish("frames");
			} else if (!stop_when.is_empty()) {
				Variant value;
				String error;
				if (_evaluate(stop_when, value, error)) {
					if (value.booleanize()) {
						_finish("until");
					}
				} else if (parse_failed) {
					_add_error("tarragon", vformat("stop_when does not parse: %s", error));
					_finish("bad_expression");
				}
			}
		}
	}

	if (hidden) {
		// The dummy audio driver runs without a thread here and is stepped with the game.
		AudioDriverDummy *dummy = AudioDriverDummy::get_dummy_singleton();
		if (dummy && AudioDriver::get_singleton() == dummy && fps > 0) {
			const int frames = dummy->get_mix_rate() / fps;
			audio_buffer.resize(frames * int(dummy->get_channels()));
			dummy->mix_audio(frames, audio_buffer.ptrw());
		}
	}

	if (kind == "host") {
		_test_step();
		_preview_step();
		if (test_phase == TEST_IDLE && !(preview && preview->is_busy())) {
			// A host waiting for work must not spin a core.
			OS::get_singleton()->delay_usec(4000);
		}
	}

	if (gate_open) {
		_films_mark();
	}
	if (draw_filmed) {
		bool wanted = !pending_captures.is_empty();
		for (const Ref<TarragonFilm> &film : films) {
			wanted = wanted || film->due;
		}
		RenderingServer::get_singleton()->set_render_loop_enabled(wanted);
	}
}

String TarragonRunDriver::_take_capture(const String &p_name) {
	RenderingServer *rs = RenderingServer::get_singleton();
	const RID viewport = rs->viewport_find_from_screen_attachment(DisplayServerEnums::MAIN_WINDOW_ID);
	if (!viewport.is_valid()) {
		return String();
	}
	Ref<Image> image = rs->texture_2d_get(rs->viewport_get_texture(viewport));
	if (image.is_null() || image->is_empty()) {
		return String();
	}
	if (rs->viewport_is_using_hdr_2d(viewport)) {
		if (rs->get_current_rendering_method() != "gl_compatibility") {
			image->linear_to_srgb();
		}
		image->convert(Image::FORMAT_RGBA8);
	}

	String path = dir.path_join(p_name + ".png");
	for (int n = 2; FileAccess::exists(path); n++) {
		path = dir.path_join(vformat("%s_%d.png", p_name, n));
	}
	return image->save_png(path) == OK ? path : String();
}

void TarragonRunDriver::_frame_post_draw() {
	if (finished) {
		return;
	}
	_films_draw();
	if (preview) {
		preview->drawn();
	}
	const Vector<Capture> due = pending_captures;
	pending_captures.clear();
	for (const Capture &capture : due) {
		const String path = _take_capture(capture.name);
		Dictionary entry;
		entry["name"] = capture.name;
		entry["tick"] = capture.tick;
		entry["path"] = path;
		if (!path.is_empty()) {
			captures.push_back(entry);
		}
		if (capture.command) {
			entry["ok"] = !path.is_empty();
			if (path.is_empty()) {
				entry["error"] = "The viewport gave no image.";
			}
			_report(capture.command, entry);
		}
		if (capture.wait.is_valid()) {
			_play_shot_done(capture.wait, entry);
		}
	}
	if (finishing) {
		_complete();
	}
}

void TarragonRunDriver::_collect_final() {
	final_report.clear();
	final_expect.clear();
	failed_expectations.clear();
	for (const KeyValue<Variant, Variant> &E : report_expressions) {
		Variant value;
		String error;
		if (_evaluate(String(E.value), value, error)) {
			final_report[E.key] = to_json(value);
		} else {
			final_report[E.key] = Variant();
			_add_error("tarragon", vformat("report \"%s\" could not be read: %s", String(E.key), error));
		}
	}
	for (const KeyValue<Variant, Variant> &E : expect_expressions) {
		Variant value;
		String error;
		const bool held = _evaluate(String(E.value), value, error) && value.booleanize();
		final_expect[E.key] = held;
		if (!held) {
			failed_expectations.push_back(E.key);
			if (!error.is_empty()) {
				_add_error("tarragon", vformat("expect \"%s\" could not be read: %s", String(E.key), error));
			}
		}
	}
}

void TarragonRunDriver::_finish(const String &p_reason) {
	if (finishing || finished) {
		return;
	}
	finishing = true;
	reason = p_reason;
	finish_frame = Engine::get_singleton()->get_process_frames();
	if (leak_settling) {
		return; // The scene is gone, and its values were read when it ended.
	}
	_collect_final();
	if (capture_end && (leak_passes == 0 || leak_pass + 1 == leak_passes) && kind == "run" && DisplayServer::get_singleton()->get_name() != "headless") {
		Capture capture;
		capture.name = "end";
		capture.tick = _ticks_done();
		pending_captures.push_back(capture);
	}
}

void TarragonRunDriver::_complete() {
	if (finished || _leaks_pass_ended()) {
		return;
	}
	finished = true;
	_films_finish();
	_write_recording();
	const bool ended_well = reason == "frames" || reason == "until" || reason == "stopped" || reason == "played";
	exit_code = (ended_well && error_count == 0 && _failed().is_empty()) ? 0 : 1;
	_write_result();
	tree->quit(exit_code);
}

// The game is closing by its own decision: read the report while the scene is there.
void TarragonRunDriver::_tree_exiting() {
	if (!finishing && !finished) {
		reason = "quit";
		_collect_final();
	}
	if (!finished) {
		_films_finish();
		_write_recording();
	}
	_play_ended();
	gdunit_runner.unref(); // Scripts cannot outlive their language.
}

Dictionary TarragonRunDriver::_build_result() const {
	Dictionary result;
	result["id"] = id;
	result["reason"] = reason;
	result["exit_code"] = exit_code;
	result["ticks"] = leak_pass > 0 && leaks_done ? leak_ticks : _ticks_done();
	result["frames_drawn"] = int64_t(Engine::get_singleton()->get_frames_drawn());
	result["seconds"] = double(OS::get_singleton()->get_ticks_msec() - started_msec) / 1000.0;
	result["seed"] = seed;
	result["restarts"] = restarts;
	result["captures"] = captures;
	result["report"] = final_report;
	result["expect"] = final_expect;
	result["failed"] = _failed();
	if (spec.get("trace", false)) {
		result["trace"] = TarragonInputTrace::take(target);
	}
	if (!film_entries.is_empty()) {
		result["films"] = film_entries;
	}
	if (!checks.is_empty()) {
		result["checks"] = checks;
	}
	if (!notes.is_empty()) {
		result["notes"] = notes;
	}
	if (leak_passes > 0 || !leak_marks.is_empty()) {
		result["leaks"] = _leaks_result();
	}
	if (!record_path.is_empty()) {
		result["recording"] = record_path;
	}
	if (!replay_values.is_empty()) {
		Dictionary replay;
		replay["checkpoints"] = checkpoints_compared;
		replay["same"] = drift.is_empty();
		if (!drift.is_empty()) {
			replay["drift"] = drift;
		}
		result["replay"] = replay;
	}
	result["reloads"] = reloads;
	{
		MutexLock lock(error_mutex);
		Array list;
		for (const Dictionary &error : errors) {
			list.push_back(error);
		}
		result["errors"] = list;
		result["error_count"] = error_count;
		result["warning_count"] = warning_count;
	}
	return result;
}

void TarragonRunDriver::_write_result() {
	result_written = true;
	const String path = dir.path_join("result.json");
	const String temp = path + ".tmp";
	{
		Ref<FileAccess> file = FileAccess::open(temp, FileAccess::WRITE);
		if (file.is_null()) {
			return;
		}
		file->store_string(JSON::stringify(_build_result(), "\t"));
	}
	DirAccess::rename_absolute(temp, path);
}

/* Errors */

void TarragonRunDriver::_add_error(const String &p_type, const String &p_message, const String &p_file, int p_line) {
	MutexLock lock(error_mutex);
	error_count++;
	Dictionary error;
	error["type"] = p_type;
	error["message"] = p_message;
	error["file"] = p_file;
	error["line"] = p_line;
	error["tick"] = _ticks_done();
	error["count"] = 1;
	if (errors.size() < MAX_DISTINCT_ERRORS) {
		errors.push_back(error);
	}
}

void TarragonRunDriver::_on_logged(const char *p_function, const char *p_file, int p_line, const char *p_code, const char *p_rationale, int p_type, const Vector<Ref<ScriptBacktrace>> &p_backtraces) {
	const bool main_thread = Thread::is_main_thread();
	if (muted && main_thread) {
		return;
	}
	if (p_type == Logger::ERR_WARNING) {
		MutexLock lock(error_mutex);
		warning_count++;
		return;
	}

	const String message = (p_rationale && p_rationale[0]) ? String::utf8(p_rationale) : String::utf8(p_code);
	String file = String::utf8(p_file);
	int line = p_line;
	String function = String::utf8(p_function);

	Array backtrace;
	for (const Ref<ScriptBacktrace> &trace : p_backtraces) {
		if (trace.is_null()) {
			continue;
		}
		for (int i = 0; i < trace->get_frame_count() && backtrace.size() < MAX_BACKTRACE_FRAMES; i++) {
			Dictionary frame;
			frame["function"] = trace->get_frame_function(i);
			frame["file"] = trace->get_frame_file(i);
			frame["line"] = trace->get_frame_line(i);
			backtrace.push_back(frame);
		}
	}

	Dictionary error;
	error["type"] = p_type == Logger::ERR_SCRIPT ? "script" : (p_type == Logger::ERR_SHADER ? "shader" : "error");
	error["message"] = message;
	if (!backtrace.is_empty() && p_type != Logger::ERR_SCRIPT) {
		// An engine error raised under a script: the script is where to look.
		error["source"] = vformat("%s (%s:%d)", function, file, line);
		const Dictionary top = backtrace[0];
		file = top["file"];
		line = top["line"];
		function = top["function"];
	}
	error["file"] = file;
	error["line"] = line;
	error["function"] = function;
	error["backtrace"] = backtrace;
	error["tick"] = main_thread ? _ticks_done() : int64_t(-1);
	error["count"] = 1;

	MutexLock lock(error_mutex);
	error_count++;
	if (collecting_case_errors && case_errors.size() < 20) {
		case_errors.push_back(error);
	}
	for (Dictionary &known : errors) {
		if (known["message"] == error["message"] && known["file"] == error["file"] && known["line"] == error["line"]) {
			known["count"] = int64_t(known["count"]) + 1;
			return;
		}
	}
	if (errors.size() < MAX_DISTINCT_ERRORS) {
		errors.push_back(error);
	}
}

/* The connection to the owner */

void TarragonRunDriver::_link_poll() {
	if (link_state == LINK_OFF || link_state == LINK_LOST || peer.is_null()) {
		return;
	}
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	peer->poll();
	const StreamPeerTCP::Status status = peer->get_status();

	if (link_state == LINK_CONNECTING) {
		if (status == StreamPeerTCP::STATUS_CONNECTED) {
			peer->set_no_delay(true);
			Dictionary hello;
			hello["tarragon"] = 1;
			hello["token"] = spec.get("token", "");
			const CharString line = (JSON::stringify(hello) + "\n").utf8();
			peer->put_data((const uint8_t *)line.get_data(), line.length());
			link_state = LINK_HELLO;
			_link_send_poll(); // The owner reads it right after the hello.
		} else if (status == StreamPeerTCP::STATUS_ERROR || status == StreamPeerTCP::STATUS_NONE || now - link_started_msec > LINK_CONNECT_MSEC) {
			link_state = LINK_LOST;
			_finish("owner_gone");
		}
		return;
	}

	if (status != StreamPeerTCP::STATUS_CONNECTED) {
		// Runs end with the process that started them.
		link_state = LINK_LOST;
		_finish("owner_gone");
		return;
	}

	const int available = peer->get_available_bytes();
	if (available > 0) {
		const int old_size = link_in.size();
		link_in.resize(old_size + available);
		int received = 0;
		peer->get_partial_data(link_in.ptrw() + old_size, available, received);
		link_in.resize(old_size + received);

		int start = 0;
		for (int i = 0; i < link_in.size(); i++) {
			if (link_in[i] == '\n') {
				_link_line(String::utf8((const char *)link_in.ptr() + start, i - start));
				start = i + 1;
			}
		}
		if (start > 0) {
			link_in = link_in.slice(start);
		}
	}

	if (link_state == LINK_READY && !link_waiting && now - link_last_poll_msec >= LINK_POLL_MSEC) {
		_link_send_poll();
	}
}

void TarragonRunDriver::_link_send_poll() {
	Dictionary params;
	params["run"] = id;
	params["key"] = key;
	params["tick"] = _ticks_done();
	params["state"] = state_text;
	params["errors"] = error_count;
	params["reports"] = link_reports;
	link_reports_sent = link_reports;
	link_reports = Array();

	Dictionary request;
	request["jsonrpc"] = "2.0";
	request["id"] = int64_t(link_request_id++);
	request["method"] = "run.poll";
	request["params"] = params;
	const CharString line = (JSON::stringify(request) + "\n").utf8();
	peer->put_data((const uint8_t *)line.get_data(), line.length());
	link_waiting = true;
	link_last_poll_msec = OS::get_singleton()->get_ticks_msec();
}

void TarragonRunDriver::_link_line(const String &p_line) {
	const Variant parsed = JSON::parse_string(p_line);
	if (parsed.get_type() != Variant::DICTIONARY) {
		return;
	}
	const Dictionary message = parsed;
	if (message.has("tarragon")) {
		link_state = bool(message.get("ok", false)) ? LINK_READY : LINK_LOST;
		if (link_state == LINK_LOST) {
			_finish("owner_gone");
		}
		return;
	}

	link_waiting = false;
	link_reports_sent = Array();
	if (message.has("error")) {
		// The owner does not know this run: it is another owner than the one that started it.
		link_state = LINK_LOST;
		_finish("owner_gone");
		return;
	}
	const Dictionary result = message.get("result", Dictionary());
	for (const Variant &command : Array(result.get("commands", Array()))) {
		if (command.get_type() == Variant::DICTIONARY) {
			_command(command);
		}
	}
}

void TarragonRunDriver::_report(uint64_t p_command, Dictionary p_result) {
	p_result["id"] = int64_t(p_command);
	link_reports.push_back(p_result);
}

void TarragonRunDriver::_command(const Dictionary &p_command) {
	const String name = p_command.get("name", "");
	const uint64_t command = uint64_t(_int_of(p_command, "id", 0));
	Dictionary result;
	result["ok"] = true;

	if (name == "stop") {
		_report(command, result);
		_finish("stopped");
	} else if (name == "reload") {
		_report(command, _command_reload(p_command));
	} else if (name == "capture") {
		if (DisplayServer::get_singleton()->get_name() == "headless") {
			result["ok"] = false;
			result["error"] = "This run has no renderer, so it has no picture to capture.";
			_report(command, result);
		} else {
			Capture capture;
			capture.name = String(p_command.get("label", "")).validate_filename();
			if (capture.name.is_empty()) {
				capture.name = vformat("capture_%06d", _ticks_done());
			}
			capture.tick = _ticks_done();
			capture.command = command;
			pending_captures.push_back(capture);
		}
	} else if (name == "eval") {
		Variant value;
		String error;
		if (_evaluate(String(p_command.get("expression", "")), value, error)) {
			result["value"] = to_json(value);
			result["type"] = Variant::get_type_name(value.get_type());
			result["tick"] = _ticks_done();
		} else {
			result["ok"] = false;
			result["error"] = error;
		}
		_report(command, result);
	} else if (name == "input") {
		const int before = error_count;
		const int size_before = timeline.size();
		_build_timeline(p_command.get("events", Array()), _ticks_done() + 1, true);
		result["ok"] = error_count == before;
		result["events"] = timeline.size() - size_before;
		result["tick"] = _ticks_done();
		if (error_count != before) {
			MutexLock lock(error_mutex);
			result["error"] = errors.is_empty() ? Variant("An event was not understood.") : errors[errors.size() - 1]["message"];
		}
		_report(command, result);
	} else if (name == "restart") {
		_report(command, _command_restart());
	} else if (name == "leaks") {
		_report(command, _command_leaks(p_command));
	} else if (name == "verb") {
		_command_verb(command, p_command);
	} else if (name == "test") {
		_test_begin(p_command);
	} else if (name == "preview") {
		_preview_begin(p_command);
	} else {
		result["ok"] = false;
		result["error"] = vformat("Unknown command \"%s\".", name);
		_report(command, result);
	}
}

void TarragonRunDriver::_preview_begin(const Dictionary &p_command) {
	const uint64_t command = uint64_t(_int_of(p_command, "id", 0));
	if (!preview) {
		preview = memnew(TarragonPreview);
	}
	if (preview->is_busy() || test_phase != TEST_IDLE) {
		Dictionary busy;
		busy["ok"] = false;
		busy["error"] = "The preview process is drawing something else.";
		_report(command, busy);
		return;
	}
	preview_command = command;
	{
		MutexLock lock(error_mutex);
		case_errors.clear();
		collecting_case_errors = true;
		preview_errors_before = error_count;
	}
	preview->begin(tree, p_command);
	state_text = "drawing";
}

void TarragonRunDriver::_preview_step() {
	if (!preview) {
		return;
	}
	preview->step();
	Dictionary result;
	if (!preview->take_result(result)) {
		return;
	}
	{
		MutexLock lock(error_mutex);
		collecting_case_errors = false;
		if (!case_errors.is_empty()) {
			Array list;
			for (const Dictionary &error : case_errors) {
				list.push_back(error);
			}
			result["errors"] = list;
			result["error_count"] = error_count - preview_errors_before;
			result["ok"] = false;
		}
		case_errors.clear();
	}
	state_text = "ready";
	_report(preview_command, result);
}

Dictionary TarragonRunDriver::_command_reload(const Dictionary &p_command) {
	Array scripts_done;
	Array resources_done;

	// As the debugger does it: live instances keep their state.
	Array scripts;
	for (const Variant &path : Array(p_command.get("scripts", Array()))) {
		Ref<Script> script = ResourceCache::get_ref(String(path));
		if (script.is_valid()) {
			scripts.push_back(script);
			scripts_done.push_back(path);
		}
	}
	if (!scripts.is_empty()) {
		for (int i = 0; i < ScriptServer::get_language_count(); i++) {
			ScriptServer::get_language(i)->reload_scripts(scripts);
		}
	}

	for (const Variant &path : Array(p_command.get("resources", Array()))) {
		Ref<Resource> resource = ResourceCache::get_ref(String(path));
		if (resource.is_valid() && Object::cast_to<Script>(resource.ptr()) == nullptr) {
			resource->reload_from_file();
			resources_done.push_back(path);
		}
	}

	Dictionary entry;
	entry["tick"] = _ticks_done();
	entry["scripts"] = scripts_done;
	entry["resources"] = resources_done;
	if (!scripts_done.is_empty() || !resources_done.is_empty()) {
		reloads.push_back(entry);
	}
	Dictionary result = entry.duplicate();
	result["ok"] = true;
	return result;
}

Dictionary TarragonRunDriver::_command_restart() {
	Dictionary result;
	result["ok"] = false;
	if (kind != "run" || script_mode) {
		result["error"] = "Only a run of a scene can be restarted.";
		return result;
	}
	Ref<PackedScene> packed = ResourceLoader::load(target);
	if (packed.is_null()) {
		result["error"] = vformat("\"%s\" did not load.", target);
		return result;
	}
	Node *scene = packed->instantiate();
	if (!scene) {
		result["error"] = vformat("\"%s\" did not instantiate.", target);
		return result;
	}
	_play_reset();
	_apply_overrides(scene);
	Math::seed(uint64_t(seed));
	if (tree->change_scene_to_node(scene) != OK) {
		memdelete(scene);
		result["error"] = "The tree refused the new scene.";
		return result;
	}
	scene_id = scene->get_instance_id();
	restarts++;
	gate_open = false;
	if (start_when.is_empty()) {
		_open_gate();
	}
	result["ok"] = true;
	result["restarts"] = restarts;
	return result;
}
