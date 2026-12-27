/**************************************************************************/
/*  tarragon_run_driver.h                                                 */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "tarragon_leaks.h"
#include "tarragon_play.h"

#include "core/input/input_event.h"
#include "core/io/stream_peer_tcp.h"
#include "core/math/expression.h"
#include "core/object/object.h"
#include "core/object/script_backtrace.h"
#include "core/os/mutex.h"
#include "core/variant/dictionary.h"

class Control;
class TarragonPreview;
class Node;
class SceneTree;
class Script;

// The part of a run that lives inside the game process. The owner starts the
// game with --tarragon-run <spec.json>, and this object then seeds the random number
// generator, sets properties on the scene's root, feeds the input timeline,
// takes captures, collects errors, decides when the run is over and writes
// result.json. It asks the owner for commands every few milliseconds over the
// owner's own socket.
//
// A test host is a run of kind "host": it has no scene of the project's and
// waits for "test" commands (tarragon_test_runner.cpp).
class TarragonRunDriver : public Object {
	GDCLASS(TarragonRunDriver, Object);

	friend class TarragonRunLogger;

	struct TimelineEvent {
		int64_t at = 1;
		Ref<InputEvent> event;
	};

	struct Capture {
		String name;
		int64_t tick = 0;
		String path;
		uint64_t command = 0; // The command that asked for it, if one did.
		Ref<TarragonPlayWait> wait; // The script that waits for it, if one does.
	};

	/* The description of the run */

	Dictionary spec;
	String id;
	String key;
	String dir;
	String kind = "run";
	String target;
	bool script_mode = false;
	bool hidden = false;
	int64_t seed = -1;
	String start_when;
	String stop_when;
	int64_t stop_frames = 0;
	double timeout_sec = 120.0;
	Vector<int64_t> capture_at;
	int64_t capture_every = 0;
	bool capture_end = true;
	Dictionary report_expressions;
	Dictionary expect_expressions;
	Dictionary set_text; // Property name to value as text, from the command line.
	Dictionary overrides; // Property name to value, from the gym.

	/* State */

	SceneTree *tree = nullptr;
	ObjectID scene_id;
	uint64_t started_msec = 0;
	bool gate_open = false;
	uint64_t base_tick = 0; // Engine physics frames when tick counting began.
	Vector<TimelineEvent> timeline;
	int next_event = 0;
	int restarts = 0;
	int64_t last_capture_tick = -1;
	int fps = 60;
	HashMap<String, Ref<Expression>> expressions;
	bool parse_failed = false; // What the last _evaluate ran into was the text itself.

	bool finishing = false; // The end is decided and waits for the last capture.
	bool finished = false;
	bool result_written = false;
	String reason;
	int exit_code = 0;
	uint64_t finish_frame = 0;
	Dictionary final_report;
	Dictionary final_expect;
	Array failed_expectations;

	Vector<Capture> pending_captures;
	Array captures;
	Array reloads;

	// Errors arrive on any thread.
	Mutex error_mutex;
	Vector<Dictionary> errors; // Distinct ones, each with a count.
	Vector<Dictionary> case_errors; // Since the running test case began.
	bool collecting_case_errors = false;
	int error_count = 0;
	int warning_count = 0;
	bool muted = false; // Main thread only: an expression is being tried.

	Vector<int32_t> audio_buffer;

	/* Films, play, recording (tarragon_run_play.cpp) */

	Vector<Ref<TarragonFilm>> films;
	TarragonFilmCamera *film_camera = nullptr;
	Array film_entries; // Of the films that are saved.
	bool draw_filmed = false; // Only the frames that something looks at are drawn.

	struct PlayEvent {
		uint64_t frame = 0; // The engine physics frame that must see it.
		Ref<InputEvent> event;
		String held; // What it lets go of.
	};
	Vector<Ref<TarragonPlayWait>> waits;
	uint64_t play_generation = 0;
	Vector<PlayEvent> play_events;
	HashMap<String, Ref<InputEvent>> play_held; // What is pressed, and the event that lets go of it.
	Ref<TarragonPlayCamera> play_camera_object;
	Array checks;
	Array failed_checks;
	Dictionary notes;
	ObjectID game_id; // The project's TarragonPlayDriver.
	String play_script;
	bool play_script_started = false;
	Ref<RefCounted> play_instance;
	ObjectID play_node_id; // The play script's node, when it is one.

	String record_path;
	Array record_resolution;
	Array recorded_events;
	Vector<String> checkpoints; // Expressions.
	int64_t checkpoint_every = 30;
	int64_t last_checkpoint_tick = 0;
	Dictionary recorded_values; // Tick to values.
	Dictionary replay_values; // The same, from the recording that is replayed.
	int64_t checkpoints_compared = 0;
	Dictionary drift;

	/* Leaks (tarragon_run_leaks.cpp) */

	int leak_passes = 0;
	int leak_pass = 0; // How many are over.
	Vector<int64_t> leak_marks;
	int leak_next_mark = 0;
	TarragonLeaks leaks;
	TarragonLeaks live_leaks; // Of the requests to a live run.
	bool leak_settling = false; // Between two passes: the scene is gone, and what goes after it is awaited.
	bool leak_scene_freed = false;
	bool leak_timers_seen = false;
	uint64_t leak_hold_tick = 0;
	uint64_t leak_steady_until = 0;
	int leak_steady = 0;
	int leak_last_count = -1;
	int64_t leak_ticks = 0;
	String leak_reason;
	bool leaks_done = false;
	bool leaks_grew = false;
	Dictionary leaks_report;

	/* The connection to the owner */

	enum LinkState {
		LINK_OFF,
		LINK_CONNECTING,
		LINK_HELLO,
		LINK_READY,
		LINK_LOST,
	};
	Ref<StreamPeerTCP> peer;
	LinkState link_state = LINK_OFF;
	Vector<uint8_t> link_in;
	bool link_waiting = false; // A poll is out and its answer is not back.
	uint64_t link_last_poll_msec = 0;
	uint64_t link_started_msec = 0;
	uint64_t link_request_id = 1;
	Array link_reports; // Results of commands, sent with the next poll.
	Array link_reports_sent;
	String state_text = "starting";

	/* Tests (tarragon_test_runner.cpp) */

	enum TestPhase {
		TEST_IDLE,
		TEST_NEXT_FILE,
		TEST_BEFORE_ALL,
		TEST_NEXT_CASE,
		TEST_BEFORE_EACH,
		TEST_CASE,
		TEST_AFTER_EACH,
		TEST_AFTER_ALL,
		TEST_END_FILE,
		TEST_GDUNIT,
	};
	struct TestJob {
		uint64_t command = 0;
		PackedStringArray files;
		String filter;
		double case_timeout_sec = 10.0;
		int file_index = -1;
		uint64_t started_usec = 0;

		// The file being run.
		String file;
		Ref<Script> script;
		Object *instance = nullptr;
		Ref<RefCounted> instance_ref;
		bool run_form = false; // The file has run() -> bool and no test_* methods.
		Vector<StringName> cases;
		int case_index = -1;
		int file_cases = 0;
		int file_failed = 0;
		uint64_t file_started_usec = 0;

		// The case being run.
		bool case_failed = false;
		String case_message;
		uint64_t case_started_usec = 0;

		// The call that is out.
		bool waiting = false;
		uint64_t generation = 0;
		uint64_t call_deadline_msec = 0;
		Variant call_result;

		int total_cases = 0;
		int total_failed = 0;
		Array failures;
		Array suites;
		Array skipped;
		Array plays; // What cases checked, noted, filmed and shot.

		// gdUnit4 suites, which run together at the end (tarragon_test_gdunit.cpp).
		Vector<Ref<Script>> gdunit_suites;
		bool gdunit_running = false;
		ObjectID gdunit_node;
		Variant gdunit_state;
		HashSet<ObjectID> gdunit_root_children;
		ObjectID gdunit_host_scene;
		HashSet<ObjectID> suite_orphans; // There before the suite, or told since.
		HashSet<ObjectID> case_orphans; // There before the case.
		String case_name;
		int skipped_cases = 0;
		Array flaky;
		Array orphans;
		Array hook_errors;
	};
	TestPhase test_phase = TEST_IDLE;
	TestJob test;
	Node *test_holder = nullptr;
	Ref<Script> gdunit_runner;

	TarragonPreview *preview = nullptr;
	uint64_t preview_command = 0;
	int preview_errors_before = 0;

	static TarragonRunDriver *singleton;

	bool _load_spec(const String &p_path);
	void _build_timeline(const Array &p_events, int64_t p_offset, bool p_relative);
	bool _event_from(const Dictionary &p_entry, Ref<InputEvent> &r_event, String &r_error) const;

	void _stage_main_loop();
	void _stage_started();
	void _apply_overrides(Node *p_scene);
	void _open_gate();

	void _process_frame();
	void _frame_post_draw();
	void _tree_exiting();
	int64_t _ticks_done() const;
	void _inject_due_events();
	void _finish(const String &p_reason);
	void _complete();
	void _collect_final();
	Dictionary _build_result() const;
	void _write_result();
	String _take_capture(const String &p_name);

	Node *_scene() const;
	bool _evaluate(const String &p_expression, Variant &r_value, String &r_error);
	void _add_error(const String &p_type, const String &p_message, const String &p_file = String(), int p_line = -1);
	void _on_logged(const char *p_function, const char *p_file, int p_line, const char *p_code, const char *p_rationale, int p_type, const Vector<Ref<ScriptBacktrace>> &p_backtraces);

	void _link_poll();
	void _link_send_poll();
	void _link_line(const String &p_line);
	void _command(const Dictionary &p_command);
	void _report(uint64_t p_command, Dictionary p_result);
	Dictionary _command_reload(const Dictionary &p_command);
	Dictionary _command_restart();

	void _load_play_spec();
	void _play_started();
	void _play_ended();

	Ref<TarragonFilm> _add_film(const Dictionary &p_options);
	void _films_mark();
	void _films_draw();
	bool _film_region(const Ref<TarragonFilm> &p_film, Rect2 &r_region);
	void _film_start_save(const Ref<TarragonFilm> &p_film);
	void _films_save_ready();
	void _films_finish();

	void _play_step();
	bool _play_step_wait(const Ref<TarragonPlayWait> &p_wait);
	bool _play_step_click(const Ref<TarragonPlayWait> &p_wait, bool p_late);
	bool _click_position(Control *p_control, Vector2 &r_position, String &r_trouble) const;
	void _play_reset();
	void _play_shot_done(const Ref<TarragonPlayWait> &p_wait, const Dictionary &p_entry);
	void _play_script_start();
	void _play_script_done(const Variant &p_result);

	void _command_verb(uint64_t p_command, const Dictionary &p_params);
	void _verb_done(const Variant &p_result, int64_t p_command, int p_errors_before);
	bool _call_async(Object *p_object, const StringName &p_method, const Vector<Variant> &p_arguments, const Callable &p_done, String &r_error);
	void _async_done(const Variant &p_result, const Callable &p_done, const Variant &p_state);

	void _record_event(const Ref<InputEvent> &p_event);
	void _checkpoints_step();
	void _write_recording();
	Array _failed() const;

	void _load_leaks_spec();
	bool _leaks_pass_ended();
	void _leaks_settle();
	void _leaks_marks_step(int64_t p_ticks);
	Dictionary _leaks_result() const;
	Dictionary _command_leaks(const Dictionary &p_command);

	void _preview_begin(const Dictionary &p_command);
	void _preview_step();

	void _test_begin(const Dictionary &p_command);
	void _test_step();
	void _test_call(const StringName &p_method, bool p_optional);
	void _test_call_completed(const Variant &p_result, uint64_t p_generation);
	void _test_open_file();
	void _test_close_file();
	void _test_end_case();
	void _test_fail(const String &p_message);
	void _test_finish();
	void _test_note_current(const String &p_text);
	Array _gdunit_name_orphans(const HashSet<ObjectID> &p_known);
	bool _gdunit_start();
	void _gdunit_event(const Dictionary &p_event);
	void _gdunit_collect(bool p_on);
	Array _gdunit_errors(bool p_scripts_only);
	void _gdunit_end();

protected:
	static void _bind_methods() {}

public:
	static Variant to_json(const Variant &p_value, int p_depth = 0);

	// Called from the module's initialization when the process was started with --tarragon-run.
	static void create();
	static void destroy();
	static void game_stage(int p_stage);

	// For TarragonPlay.
	static TarragonRunDriver *get_singleton() { return singleton; }
	SceneTree *get_scene_tree() const { return tree; }
	int64_t get_tick() const { return _ticks_done(); }
	void play_add_wait(const Ref<TarragonPlayWait> &p_wait);
	void play_input(const Dictionary &p_entry);
	bool play_is_held(const String &p_action) const;
	Ref<TarragonFilm> play_film(const String &p_name, const Dictionary &p_options);
	void play_shot(const Ref<TarragonPlayWait> &p_wait);
	void play_check(const String &p_name, bool p_passed, const String &p_detail);
	void play_note(const String &p_name, const Variant &p_value);
	Ref<TarragonPlayCamera> play_camera();
	Node *play_game(String &r_error);

	TarragonRunDriver() {}
};
