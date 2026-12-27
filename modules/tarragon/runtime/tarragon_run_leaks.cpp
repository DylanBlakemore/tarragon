/**************************************************************************/
/*  tarragon_run_leaks.cpp                                                */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// The parts of a run that look for leaks.
//
// "tarragon run --leaks" plays the scene several times in one process. After each time
// the scene is freed, and what is alive then is counted. The first time fills
// caches that are meant to stay, so growth is counted from there, and only kinds of
// objects that became more after every further time are reported.
//
// Marks compare two ticks of one play, or two requests to a live run.

#include "tarragon_run_driver.h"

#include "core/config/engine.h"
#include "core/object/class_db.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

static const int STEADY_FRAMES = 10; // The number of objects is the same for this long.
static const int STEADY_LIMIT_FRAMES = 120; // Something makes and frees objects all the time.
static const double TIMER_LIMIT_SEC = 60.0;

void TarragonRunDriver::_load_leaks_spec() {
	leak_passes = int(int64_t(spec.get("leaks", 0)));
	for (const Variant &tick : Array(spec.get("leak_marks", Array()))) {
		leak_marks.push_back(int64_t(tick));
	}
}

// How long the timer that runs out last still has. The calls that wait for it keep
// their objects until then, and that is no leak.
static double _longest_timer() {
	LocalVector<ObjectID> timers;
	ObjectDB::debug_objects(
			[](Object *p_object, void *p_timers) {
				if (Object::cast_to<SceneTreeTimer>(p_object)) {
					((LocalVector<ObjectID> *)p_timers)->push_back(p_object->get_instance_id());
				}
			},
			&timers);
	double longest = 0.0;
	for (const ObjectID &timer_id : timers) {
		const SceneTreeTimer *timer = Object::cast_to<SceneTreeTimer>(ObjectDB::get_instance(timer_id));
		if (timer && timer->get_time_left() <= TIMER_LIMIT_SEC) {
			longest = MAX(longest, timer->get_time_left());
		}
	}
	return longest;
}

// The scene has played to its end. True when the run goes on to look at what stays.
bool TarragonRunDriver::_leaks_pass_ended() {
	if (leak_passes <= 0 || leaks_done || !(reason == "frames" || reason == "until" || reason == "played")) {
		return false;
	}
	leak_reason = reason;
	leak_ticks = _ticks_done();
	reason = String();
	finishing = false;
	gate_open = false;
	pending_captures.clear();
	leak_settling = true;
	leak_scene_freed = false;
	return true;
}

void TarragonRunDriver::_leaks_settle() {
	const Engine *engine = Engine::get_singleton();
	const uint64_t frame = engine->get_process_frames();
	if (!leak_scene_freed) {
		leak_scene_freed = true;
		_play_reset();
		play_instance.unref();
		Node *play_node = Object::cast_to<Node>(ObjectDB::get_instance(play_node_id));
		if (play_node) {
			memdelete(play_node);
		}
		tree->unload_current_scene();
		// The scene may have stopped the clock for the ones after it.
		tree->set_pause(false);
		Engine::get_singleton()->set_time_scale(1.0);
		leak_timers_seen = false;
		leak_hold_tick = 0;
		leak_steady = 0;
		leak_steady_until = frame + STEADY_LIMIT_FRAMES;
		return;
	}

	const int count = ObjectDB::get_object_count();
	leak_steady = count == leak_last_count ? leak_steady + 1 : 0;
	leak_last_count = count;
	if (engine->get_physics_frames() < leak_hold_tick) {
		leak_steady_until = frame + STEADY_LIMIT_FRAMES;
		return;
	}
	if (leak_steady < STEADY_FRAMES && frame < leak_steady_until) {
		return;
	}
	if (!leak_timers_seen) {
		leak_timers_seen = true;
		const double longest = _longest_timer();
		if (longest > 0.0) {
			leak_hold_tick = engine->get_physics_frames() + uint64_t(longest * engine->get_physics_ticks_per_second()) + 5;
			leak_steady = 0;
			return;
		}
	}

	leak_pass++;
	leaks.take(vformat("after pass %d", leak_pass));
	leak_settling = false;
	if (leak_pass >= leak_passes) {
		leaks_report = leaks.compare(true);
		leaks_report["passes"] = leak_pass;
		leaks_grew = !Array(leaks_report["grew"]).is_empty();
		leaks.clear();
		leaks_done = true;
		finishing = true;
		reason = leak_reason;
		_complete();
		return;
	}

	// What failed is kept, and what passed is checked again.
	for (int i = checks.size() - 1; i >= 0; i--) {
		if (bool(Dictionary(checks[i]).get("ok", false))) {
			checks.remove_at(i);
		}
	}
	play_script_started = false;
	const Dictionary restarted = _command_restart();
	if (!bool(restarted.get("ok", false))) {
		_add_error("tarragon", vformat("The scene could not be played again: %s", String(restarted.get("error", ""))));
		_finish("leaks_failed");
		return;
	}
	restarts--; // Nobody asked for this one.
}

void TarragonRunDriver::_leaks_marks_step(int64_t p_ticks) {
	bool taken = false;
	while (leak_next_mark < leak_marks.size() && p_ticks >= leak_marks[leak_next_mark]) {
		leak_next_mark++;
		if (!taken) {
			leaks.take(vformat("tick %d", p_ticks));
			taken = true;
		}
	}
	if (taken && leak_next_mark == leak_marks.size()) {
		leaks_report = leaks.compare(true);
		leaks.clear();
		leaks_done = true;
	}
}

Dictionary TarragonRunDriver::_leaks_result() const {
	if (leaks_done) {
		return leaks_report;
	}
	Dictionary unfinished;
	if (leak_passes > 0) {
		unfinished["error"] = vformat("The run ended in pass %d of %d, before there was anything to compare.", leak_pass + 1, leak_passes);
	} else {
		unfinished["error"] = vformat("The run ended before tick %d, the last one to compare.", leak_marks[leak_marks.size() - 1]);
	}
	return unfinished;
}

// "tarragon run leaks <id>": the first request takes a mark, and each later one
// compares with it.
Dictionary TarragonRunDriver::_command_leaks(const Dictionary &p_command) {
	Dictionary result;
	if (bool(p_command.get("reset", false))) {
		live_leaks.clear();
	}
	live_leaks.take(vformat("tick %d", _ticks_done()));
	result["ok"] = true;
	result["tick"] = _ticks_done();
	if (live_leaks.get_moment_count() < 2) {
		result["objects"] = live_leaks.get_object_count();
		result["note"] = "This is the mark. The same request later compares with it.";
		return result;
	}
	result["leaks"] = live_leaks.compare(false);
	return result;
}
