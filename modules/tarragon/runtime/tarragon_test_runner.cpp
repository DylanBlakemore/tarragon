/**************************************************************************/
/*  tarragon_test_runner.cpp                                              */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Test cases, run inside a host process that stays alive between calls.
//
// A test file is a script with test_* methods, or one with run() -> bool. One
// instance is made for each file. A script that extends Node is put in the tree.
// before_all, before_each, after_each and after_all are called when the script
// has them, and any of these calls may await. A call that takes one argument is
// given a TarragonPlay.
//
// A gdUnit4 suite is run by that addon (tarragon_test_gdunit.cpp).
//
// A case fails when an error is logged while it runs (a failed assert logs
// one), when it returns false, or when it does not finish in time.

#include "tarragon_run_driver.h"

#include "core/io/file_access.h"
#include "core/io/resource_loader.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "scene/main/node.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

// Cases that end without awaiting run back to back for this long before the
// frame is allowed to end.
static const uint64_t TEST_SLICE_USEC = 8000;

void TarragonRunDriver::_test_begin(const Dictionary &p_command) {
	const uint64_t command = uint64_t(int64_t(p_command.get("id", 0)));
	if (test_phase != TEST_IDLE) {
		Dictionary busy;
		busy["ok"] = false;
		busy["error"] = "The host is running other tests.";
		_report(command, busy);
		return;
	}
	test = TestJob();
	test.command = command;
	for (const Variant &file : Array(p_command.get("files", Array()))) {
		test.files.push_back(file);
	}
	test.filter = p_command.get("case", "");
	test.case_timeout_sec = MAX(0.1, double(p_command.get("case_timeout", 10.0)));
	test.started_usec = OS::get_singleton()->get_ticks_usec();

	if (!test_holder) {
		test_holder = memnew(Node);
		test_holder->set_name("TarragonTests");
		tree->get_root()->add_child(test_holder);
	}
	test_phase = TEST_NEXT_FILE;
	state_text = "testing";
}

void TarragonRunDriver::_test_fail(const String &p_message) {
	if (collecting_case_errors && test.case_index >= 0 && test.case_index < test.cases.size()) {
		test.case_failed = true;
		if (test.case_message.is_empty()) {
			test.case_message = p_message;
		}
		return;
	}
	Dictionary failure;
	failure["file"] = test.file;
	failure["case"] = "";
	failure["message"] = p_message;
	failure["errors"] = Array();
	test.failures.push_back(failure);
	test.file_failed++;
	test.total_failed++;
}

void TarragonRunDriver::_test_call(const StringName &p_method, bool p_optional) {
	test.call_result = Variant();
	if (!test.instance) {
		return;
	}
	if (p_optional && !test.instance->has_method(p_method)) {
		return;
	}
	const MethodInfo method = test.script->get_method_info(p_method);
	Variant play;
	const Variant *arguments[1] = { &play };
	const int argument_count = method.arguments.size() - method.default_arguments.size() == 1 ? 1 : 0;
	if (argument_count == 1) {
		play = Ref<TarragonPlay>(memnew(TarragonPlay));
	}
	Callable::CallError call_error;
	const Variant result = test.instance->callp(p_method, arguments, argument_count, call_error);
	if (call_error.error != Callable::CallError::CALL_OK) {
		_test_fail(vformat("%s() could not be called. A test method takes no arguments, or one: a TarragonPlay.", String(p_method)));
		return;
	}

	// A function that awaits returns its state, and "completed" carries the result later.
	Object *state = result.get_type() == Variant::OBJECT ? result.get_validated_object() : nullptr;
	if (state && state->is_class("GDScriptFunctionState")) {
		test.waiting = true;
		test.generation++;
		test.call_deadline_msec = OS::get_singleton()->get_ticks_msec() + uint64_t(test.case_timeout_sec * 1000.0);
		test.call_result = result; // Keeps the state alive.
		state->connect("completed", callable_mp(this, &TarragonRunDriver::_test_call_completed).bind(test.generation), CONNECT_ONE_SHOT);
		return;
	}
	test.call_result = result;
}

void TarragonRunDriver::_test_call_completed(const Variant &p_result, uint64_t p_generation) {
	if (test_phase == TEST_IDLE || !test.waiting || p_generation != test.generation) {
		return; // A call that was given up on.
	}
	test.waiting = false;
	test.call_result = p_result;
}

void TarragonRunDriver::_test_open_file() {
	test.file = test.files[test.file_index];
	test.script.unref();
	test.instance = nullptr;
	test.instance_ref.unref();
	test.run_form = false;
	test.cases.clear();
	test.case_index = -1;
	test.file_cases = 0;
	test.file_failed = 0;
	test.file_started_usec = OS::get_singleton()->get_ticks_usec();
	test_phase = TEST_NEXT_FILE;

	{
		MutexLock lock(error_mutex);
		case_errors.clear();
		collecting_case_errors = true;
	}
	Ref<Script> script = ResourceLoader::load(test.file, "Script");
	const bool loaded = script.is_valid() && script->is_script_valid();

	auto skip = [&](const String &p_reason) {
		MutexLock lock(error_mutex);
		collecting_case_errors = false;
		Dictionary entry;
		entry["file"] = test.file;
		entry["reason"] = p_reason;
		test.skipped.push_back(entry);
	};
	auto take_errors = [&]() {
		MutexLock lock(error_mutex);
		collecting_case_errors = false;
		Array list;
		for (const Dictionary &error : case_errors) {
			list.push_back(error);
		}
		return list;
	};
	auto fail_file = [&](const String &p_message) {
		const Array load_errors = take_errors();
		Dictionary failure;
		failure["file"] = test.file;
		failure["case"] = "";
		failure["message"] = p_message;
		failure["errors"] = load_errors;
		test.failures.push_back(failure);
		test.total_failed++;
		Dictionary suite;
		suite["file"] = test.file;
		suite["cases"] = 0;
		suite["failed"] = 1;
		suite["seconds"] = 0.0;
		test.suites.push_back(suite);
	};

	if (!loaded) {
		fail_file("The script did not load.");
		return;
	}

	for (Ref<Script> base = script; base.is_valid(); base = base->get_base_script()) {
		const String global_name = base->get_global_name();
		if (global_name == "GdUnitTestSuite") {
			_gdunit_collect(false);
			test.gdunit_suites.push_back(script);
			return;
		}
		if (global_name == "GutTest") {
			skip("It is a GUT suite. Run it with that framework's own runner.");
			return;
		}
	}

	const StringName base_type = script->get_instance_base_type();
	if (!script->can_instantiate() || ClassDB::is_parent_class(base_type, "MainLoop")) {
		skip(vformat("It extends %s, which cannot be made as a test.", String(base_type)));
		return;
	}

	List<MethodInfo> methods;
	script->get_script_method_list(&methods);
	bool has_run = false;
	for (const MethodInfo &method : methods) {
		const String name = method.name;
		if (name.begins_with("test_") && !test.cases.has(method.name)) {
			if (test.filter.is_empty() || name.contains(test.filter)) {
				test.cases.push_back(method.name);
			}
		} else if (name == "run") {
			has_run = true;
		}
	}
	bool any_test_method = false;
	for (const MethodInfo &method : methods) {
		any_test_method = any_test_method || String(method.name).begins_with("test_");
	}
	if (!any_test_method) {
		if (!has_run) {
			skip("It has no test_* method and no run().");
			return;
		}
		test.run_form = true;
		test.cases.push_back("run");
	} else if (test.cases.is_empty()) {
		skip(vformat("No case in it has \"%s\" in its name.", test.filter));
		return;
	}

	Object *object = ClassDB::instantiate(base_type);
	if (!object) {
		fail_file(vformat("%s could not be made.", String(base_type)));
		return;
	}
	RefCounted *ref_counted = Object::cast_to<RefCounted>(object);
	if (ref_counted) {
		test.instance_ref = Ref<RefCounted>(ref_counted);
	}
	object->set_script(script);
	Node *node = Object::cast_to<Node>(object);
	if (node) {
		test_holder->add_child(node);
	}

	const Array load_errors = take_errors();
	test.script = script;
	test.instance = object;
	if (!load_errors.is_empty()) {
		Dictionary failure;
		failure["file"] = test.file;
		failure["case"] = "";
		failure["message"] = Dictionary(load_errors[0])["message"];
		failure["errors"] = load_errors;
		test.failures.push_back(failure);
		test.file_failed++;
		test.total_failed++;
	}
	test_phase = TEST_BEFORE_ALL;
}

void TarragonRunDriver::_test_end_case() {
	_play_reset();
	_films_finish();
	if (!checks.is_empty() || !notes.is_empty() || !film_entries.is_empty() || !captures.is_empty()) {
		Dictionary play;
		play["file"] = test.file;
		play["case"] = String(test.cases[test.case_index]);
		play["checks"] = checks;
		play["notes"] = notes;
		play["films"] = film_entries;
		play["shots"] = captures;
		test.plays.push_back(play);
		checks = Array();
		notes = Dictionary();
		film_entries = Array();
		captures = Array();
	}

	Array list;
	{
		MutexLock lock(error_mutex);
		collecting_case_errors = false;
		for (const Dictionary &error : case_errors) {
			list.push_back(error);
		}
		case_errors.clear();
	}
	test.file_cases++;
	test.total_cases++;
	if (!test.case_failed && list.is_empty()) {
		return;
	}
	Dictionary failure;
	failure["file"] = test.file;
	failure["case"] = String(test.cases[test.case_index]);
	failure["message"] = !test.case_message.is_empty() ? Variant(test.case_message) : Dictionary(list[0])["message"];
	if (!list.is_empty()) {
		const Dictionary first = list[0];
		failure["at"] = vformat("%s:%d", String(first["file"]), int(first["line"]));
	}
	failure["errors"] = list;
	failure["seconds"] = double(OS::get_singleton()->get_ticks_usec() - test.case_started_usec) / 1000000.0;
	test.failures.push_back(failure);
	test.file_failed++;
	test.total_failed++;
}

void TarragonRunDriver::_test_close_file() {
	Dictionary suite;
	suite["file"] = test.file;
	suite["cases"] = test.file_cases;
	suite["failed"] = test.file_failed;
	suite["seconds"] = double(OS::get_singleton()->get_ticks_usec() - test.file_started_usec) / 1000000.0;
	test.suites.push_back(suite);

	if (test.instance) {
		Node *node = Object::cast_to<Node>(test.instance);
		if (node) {
			node->queue_free();
		} else if (test.instance_ref.is_null()) {
			memdelete(test.instance);
		}
	}
	test.instance = nullptr;
	test.instance_ref.unref();
	test.script.unref();
}

// If the process dies or hangs in a case, the owner reads its name here.
void TarragonRunDriver::_test_note_current(const String &p_text) {
	Ref<FileAccess> file = FileAccess::open(dir.path_join("current.txt"), FileAccess::WRITE);
	if (file.is_valid()) {
		file->store_string(p_text);
	}
}

void TarragonRunDriver::_test_finish() {
	Dictionary report;
	report["ok"] = test.total_failed == 0 && test.orphans.is_empty() && test.hook_errors.is_empty();
	report["files"] = test.suites.size();
	report["cases"] = test.total_cases;
	report["failed"] = test.total_failed;
	int failed_cases = 0;
	for (const Variant &failure : test.failures) {
		if (!String(Dictionary(failure)["case"]).is_empty()) {
			failed_cases++;
		}
	}
	report["passed"] = test.total_cases - failed_cases - test.skipped_cases;
	report["failures"] = test.failures;
	report["suites"] = test.suites;
	report["skipped"] = test.skipped;
	report["plays"] = test.plays;
	if (!test.flaky.is_empty()) {
		report["flaky"] = test.flaky;
	}
	if (!test.orphans.is_empty()) {
		report["orphans"] = test.orphans;
	}
	if (!test.hook_errors.is_empty()) {
		report["hook_errors"] = test.hook_errors;
	}
	report["seconds"] = double(OS::get_singleton()->get_ticks_usec() - test.started_usec) / 1000000.0;
	_report(test.command, report);

	const String current = dir.path_join("current.txt");
	if (FileAccess::exists(current)) {
		Ref<FileAccess> file = FileAccess::open(current, FileAccess::WRITE);
	}
	test = TestJob();
	test_phase = TEST_IDLE;
	state_text = "ready";
}

void TarragonRunDriver::_test_step() {
	if (test_phase == TEST_IDLE) {
		return;
	}
	if (test.waiting) {
		if (OS::get_singleton()->get_ticks_msec() < test.call_deadline_msec) {
			return;
		}
		// The call is given up on. What it does from here on is ignored.
		test.waiting = false;
		test.generation++;
		test.call_result = Variant();
		_test_fail(vformat("It did not finish within %s s.", String::num(test.case_timeout_sec, 1)));
	}

	const uint64_t slice_end = OS::get_singleton()->get_ticks_usec() + TEST_SLICE_USEC;
	while (test_phase != TEST_IDLE && !test.waiting) {
		switch (test_phase) {
			case TEST_NEXT_FILE: {
				test.file_index++;
				if (test.file_index >= test.files.size()) {
					if (!test.gdunit_suites.is_empty() && _gdunit_start()) {
						test_phase = TEST_GDUNIT;
						return;
					}
					_test_finish();
				} else {
					_test_open_file();
				}
			} break;

			case TEST_BEFORE_ALL: {
				test_phase = TEST_NEXT_CASE;
				if (!test.run_form) {
					_test_call("before_all", true);
				}
			} break;

			case TEST_NEXT_CASE: {
				if (collecting_case_errors) {
					_test_end_case();
				}
				test.case_index++;
				if (test.case_index >= test.cases.size()) {
					test_phase = TEST_AFTER_ALL;
					break;
				}
				if (OS::get_singleton()->get_ticks_usec() > slice_end) {
					test.case_index--;
					return; // The next case starts in the next frame.
				}
				test.case_failed = false;
				test.case_message = String();
				test.case_started_usec = OS::get_singleton()->get_ticks_usec();
				{
					MutexLock lock(error_mutex);
					case_errors.clear();
					collecting_case_errors = true;
				}
				_test_note_current(test.file + "::" + String(test.cases[test.case_index]));
				test_phase = TEST_BEFORE_EACH;
			} break;

			case TEST_BEFORE_EACH: {
				test_phase = TEST_CASE;
				if (!test.run_form) {
					_test_call("before_each", true);
				}
			} break;

			case TEST_CASE: {
				test_phase = TEST_AFTER_EACH;
				_test_call(test.cases[test.case_index], false);
			} break;

			case TEST_AFTER_EACH: {
				// The case's own call is over, and its result is in call_result.
				if (test.call_result.get_type() == Variant::BOOL && !bool(test.call_result)) {
					_test_fail("It returned false.");
				}
				test_phase = TEST_NEXT_CASE;
				if (!test.run_form) {
					_test_call("after_each", true);
				}
			} break;

			case TEST_AFTER_ALL: {
				test_phase = TEST_END_FILE;
				if (!test.run_form) {
					_test_call("after_all", true);
				}
			} break;

			case TEST_END_FILE: {
				_test_close_file();
				test_phase = TEST_NEXT_FILE;
			} break;

			case TEST_GDUNIT: {
				if (test.gdunit_running) {
					return; // The addon goes on by itself, and tells _gdunit_event.
				}
				_gdunit_end();
				_test_finish();
			} break;

			case TEST_IDLE:
				break;
		}
	}
}
