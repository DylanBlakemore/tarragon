/**************************************************************************/
/*  tarragon_test_gdunit.cpp                                              */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// gdUnit4 suites in the test host.
//
// The addon of the project runs its own suites: its discovery, its session
// hooks, its executor with the parameters, fuzzers, retries and timeouts. The
// script below is the part of its session runner that is needed for that, and it
// sends what the addon reports to the driver, which puts it in the form of the
// other tests. It is compiled when a request meets the first suite, so a project
// without the addon never sees it.
//
// Written against gdUnit4 6.2. The names it uses exist since 5.1.

#include "tarragon_run_driver.h"

#include "core/config/engine.h"
#include "core/io/file_access.h"
#include "core/io/tarragon_hooks.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "scene/main/node.h"
#include "scene/main/scene_tree.h"
#include "scene/main/window.h"

static const char *GDUNIT_RUNNER = R"(
extends Node

var link: Callable
var tests: Array[GdUnitTestCase] = []
var by_id: Dictionary = {}


func run(scripts: Array, filter: String, report_dir: String) -> void:
	await _run(scripts, filter, report_dir)
	link.call({"what": "done"})


func _run(scripts: Array, filter: String, report_dir: String) -> void:
	var signals: GdUnitSignals = GdUnitSignals.instance()
	for item: Variant in scripts:
		var script: Script = item
		var before: int = tests.size()
		var seen: Array[int] = [0]
		link.call({"what": "discover", "file": script.resource_path})
		GdUnitTestDiscoverer.discover_tests(script, func(test: GdUnitTestCase) -> void:
			seen[0] += 1
			if filter.is_empty() or test.display_name.contains(filter):
				tests.append(test)
				by_id[str(test.guid)] = test
				signals.gdunit_test_discover_added.emit(test))
		link.call({"what": "discovered", "file": script.resource_path, "cases": tests.size() - before, "seen": seen[0]})
	if tests.is_empty():
		return

	signals.gdunit_event.connect(_on_event)
	signals.gdunit_message.connect(func(message: String) -> void: print(message))
	var executor: GdUnitTestSuiteExecutor = GdUnitTestSuiteExecutor.new()
	executor.fail_fast(false)
	var hooks: GdUnitTestSessionHookService = GdUnitTestSessionHookService.instance()
	_leave_out_reporters(hooks)
	var session: GdUnitTestSession = GdUnitTestSession.new(tests, report_dir)

	signals.gdunit_event.emit(GdUnitSessionStart.new())
	var result: GdUnitResult = await hooks.execute_startup(session)
	if result.is_error():
		link.call({"what": "hook_error", "message": result.error_message()})
	await executor.run_and_wait(tests)
	result = await hooks.execute_shutdown(session)
	if result.is_error():
		link.call({"what": "hook_error", "message": result.error_message()})
	signals.gdunit_event.emit(GdUnitSessionClose.new())

	# The next request finds the addon as a new process would.
	var tools: Script = load("res://addons/gdUnit4/src/core/GdUnitTools.gd")
	tools.call("dispose_all")
	await get_tree().process_frame


# The addon's HTML and XML reports would say what the answer says. The list is
# spelled "enigne_hooks" up to 6.2.
func _leave_out_reporters(hooks: Object) -> void:
	for property: String in ["enigne_hooks", "engine_hooks"]:
		var list: Variant = hooks.get(property)
		if list is Array:
			for hook: Object in list:
				var script: Script = hook.get_script()
				if script.resource_path.get_file() in ["GdUnitHtmlReporterTestSessionHook.gd", "GdUnitXMLReporterTestSessionHook.gd"]:
					hook.set_meta("enabled", false)


func _on_event(event: GdUnitEvent) -> void:
	match event.type():
		GdUnitEvent.TESTSUITE_BEFORE:
			link.call({"what": "suite", "file": event.resource_path()})
		GdUnitEvent.TESTCASE_BEFORE:
			link.call({"what": "case", "name": _name_of(event)})
		GdUnitEvent.TESTCASE_AFTER:
			link.call(_outcome("case_end", event))
		GdUnitEvent.TESTSUITE_AFTER:
			link.call(_outcome("suite_end", event))


func _name_of(event: GdUnitEvent) -> String:
	var test: GdUnitTestCase = by_id.get(str(event.guid()))
	return test.display_name if test != null else event.test_name()


func _outcome(what: String, event: GdUnitEvent) -> Dictionary:
	var reports: Array = []
	for report: GdUnitReport in event.reports():
		var kind: String = "warning"
		if report.is_failure() or report.is_error():
			kind = "failure"
		elif report.is_skipped():
			kind = "skipped"
		elif report.has_method("is_orphan") and report.call("is_orphan"):
			kind = "orphan"
		var frames: Array = []
		var trace: Variant = report.call("stack_trace") if report.has_method("stack_trace") else null
		if trace != null:
			for frame: Object in trace.call("get_frames"):
				frames.append({"file": frame.get("_source"), "line": frame.get("_line"), "function": frame.get("_function")})
		reports.append({"kind": kind, "message": report.message(), "line": report.line_number(), "frames": frames})
	return {
		"what": what,
		"failed": not event.is_success(),
		"skipped": event.is_skipped(),
		"flaky": event.is_flaky(),
		"tries": event.statistic(GdUnitEvent.RETRY_COUNT),
		"orphans": event.orphan_nodes(),
		"seconds": event.elapsed_time() / 1000.0,
		"reports": reports,
	}
)";

// The addon writes its messages for a RichTextLabel.
static String _plain_text(const String &p_text) {
	static const char *tags[] = { "color", "bgcolor", "b", "i", "u", "right", "left", "center", "table", "cell", "font_size", "font", "code", "url", "hint", "wave" };
	String out;
	int at = 0;
	while (at < p_text.length()) {
		const int open = p_text.find_char('[', at);
		if (open < 0) {
			out += p_text.substr(at);
			break;
		}
		out += p_text.substr(at, open - at);
		const int close = p_text.find_char(']', open);
		bool is_tag = false;
		if (close > 0) {
			const String name = p_text.substr(open + 1, close - open - 1).trim_prefix("/").get_slicec(' ', 0).get_slicec('=', 0);
			for (const char *tag : tags) {
				is_tag = is_tag || name == tag;
			}
		}
		if (is_tag) {
			at = close + 1;
		} else {
			out += "[";
			at = open + 1;
		}
	}
	return out.replace("\r", "").strip_edges();
}

// True when the suites are running, and _gdunit_event hears how they go.
bool TarragonRunDriver::_gdunit_start() {
	auto fail = [&](const String &p_message) {
		for (const Ref<Script> &script : test.gdunit_suites) {
			Dictionary entry;
			entry["file"] = script->get_path();
			entry["reason"] = p_message;
			test.skipped.push_back(entry);
		}
		test.gdunit_suites.clear();
		return false;
	};

	Ref<Script> runner = gdunit_runner;
	if (runner.is_null()) {
		runner = Ref<Script>(Object::cast_to<Script>(ClassDB::instantiate("GDScript")));
		runner->set_source_code(String::utf8(GDUNIT_RUNNER));
		if (runner->reload() != OK || !runner->is_script_valid()) {
			return fail("It is a gdUnit4 suite, and this version of the addon has other classes than the ones Tarragon knows. Versions from 5.1 work. The log names what is missing.");
		}
		gdunit_runner = runner;
	}

	Node *node = memnew(Node);
	node->set_name("TarragonGdUnit");
	node->set_script(runner);
	node->set_process_mode(Node::PROCESS_MODE_ALWAYS);
	node->set("link", callable_mp(this, &TarragonRunDriver::_gdunit_event));
	test_holder->add_child(node);
	test.gdunit_node = node->get_instance_id();
	test.gdunit_root_children.clear();
	Node *root = tree->get_root();
	for (int i = 0; i < root->get_child_count(); i++) {
		test.gdunit_root_children.insert(root->get_child(i)->get_instance_id());
	}

	// The addon's own process runs a script and has no current scene. Games ask for
	// both: whether to wait for a player, and where to put what they spawn.
	Vector<String> shown;
	const List<String> command_line = OS::get_singleton()->get_cmdline_args();
	for (const List<String>::Element *E = command_line.front(); E; E = E->next()) {
		if (E->get() == "--scene" && E->next()) {
			E = E->next();
			continue;
		}
		shown.push_back(E->get());
	}
	shown.push_back("-s");
	shown.push_back("res://addons/gdUnit4/bin/GdUnitCmdTool.gd");
	TarragonHooks::arguments_shown = shown;
	Node *host_scene = tree->get_current_scene();
	test.gdunit_host_scene = host_scene ? host_scene->get_instance_id() : ObjectID();
	tree->set_current_scene(nullptr);

	Array scripts;
	for (const Ref<Script> &script : test.gdunit_suites) {
		scripts.push_back(script);
	}
	test.gdunit_suites.clear();
	test.file = String();
	test.case_name = String();
	const Variant list = scripts;
	const Variant filter = test.filter;
	const Variant report_dir = dir.path_join("gdunit");
	const Variant *arguments[3] = { &list, &filter, &report_dir };
	Callable::CallError call_error;
	test.gdunit_running = true;
	test.gdunit_state = node->callp("run", arguments, 3, call_error); // Keeps a run that awaits alive.
	return true;
}

void TarragonRunDriver::_gdunit_collect(bool p_on) {
	MutexLock lock(error_mutex);
	case_errors.clear();
	collecting_case_errors = p_on;
}

Array TarragonRunDriver::_gdunit_errors(bool p_scripts_only) {
	MutexLock lock(error_mutex);
	Array list;
	for (const Dictionary &error : case_errors) {
		if (!p_scripts_only || error["type"] == Variant("script")) {
			list.push_back(error);
		}
	}
	case_errors.clear();
	collecting_case_errors = false;
	return list;
}

static HashSet<ObjectID> _orphans() {
	HashSet<ObjectID> ids;
	for (const Variant &id : Node::get_orphan_node_ids()) {
		ids.insert(ObjectID(uint64_t(int64_t(id))));
	}
	return ids;
}

// The addon counts nodes that are outside the tree. These are the new ones, without
// those that hang under another.
Array TarragonRunDriver::_gdunit_name_orphans(const HashSet<ObjectID> &p_known) {
	Array names;
	for (const ObjectID &orphan : _orphans()) {
		Node *node = p_known.has(orphan) ? nullptr : ObjectDB::get_instance<Node>(orphan);
		if (!node) {
			continue;
		}
		test.suite_orphans.insert(orphan);
		if (!node->get_parent() && names.size() < 10) {
			names.push_back(TarragonLeaks::describe(node));
		}
	}
	return names;
}

void TarragonRunDriver::_gdunit_event(const Dictionary &p_event) {
	if (!test.gdunit_running) {
		return;
	}
	const String what = p_event["what"];

	auto add_failure = [&](const String &p_case, const String &p_message, const String &p_at, const Array &p_errors) {
		Dictionary failure;
		failure["file"] = test.file;
		failure["case"] = p_case;
		failure["message"] = p_message;
		if (!p_at.is_empty()) {
			failure["at"] = p_at;
		}
		failure["errors"] = p_errors;
		test.failures.push_back(failure);
		test.file_failed++;
		test.total_failed++;
		return failure;
	};

	if (what == "discover") {
		test.file = p_event["file"];
		_gdunit_collect(true);
		_test_note_current(test.file);
	} else if (what == "discovered") {
		const Array found_errors = _gdunit_errors(true);
		if (!found_errors.is_empty()) {
			const Dictionary first = found_errors[0];
			add_failure("", first["message"], vformat("%s:%d", String(first["file"]), int(first["line"])), found_errors);
		} else if (int(p_event["cases"]) == 0) {
			Dictionary entry;
			entry["file"] = test.file;
			entry["reason"] = int(p_event["seen"]) == 0 ? String("It has no test_* method.") : vformat("No case in it has \"%s\" in its name.", test.filter);
			test.skipped.push_back(entry);
		}
	} else if (what == "suite") {
		test.file = p_event["file"];
		test.file_cases = 0;
		test.file_failed = 0;
		test.file_started_usec = OS::get_singleton()->get_ticks_usec();
		test.suite_orphans = _orphans();
	} else if (what == "case") {
		test.case_orphans = _orphans();
		test.case_name = p_event["name"];
		_gdunit_collect(true);
		_test_note_current(test.file + "::" + test.case_name);
	} else if (what == "case_end" || what == "suite_end") {
		const bool is_case = what == "case_end";
		const String name = is_case ? test.case_name : String();
		const Array logged = _gdunit_errors(false);

		String message;
		String at;
		String skip_reason;
		String orphans;
		Array backtrace;
		int more = 0;
		for (const Variant &item : Array(p_event["reports"])) {
			const Dictionary report = item;
			const String kind = report["kind"];
			const String text = _plain_text(report["message"]);
			if (kind == "failure") {
				if (!message.is_empty()) {
					more++;
					continue;
				}
				message = text;
				backtrace = report["frames"];
				if (!backtrace.is_empty()) {
					const Dictionary top = backtrace[0];
					at = vformat("%s:%d", String(top["file"]), int(top["line"]));
				} else if (int(report["line"]) > 0) {
					at = vformat("%s:%d", test.file, int(report["line"]));
				}
			} else if (kind == "skipped") {
				skip_reason = text;
			} else if (kind == "orphan") {
				orphans += (orphans.is_empty() ? "" : "\n") + text;
			}
		}

		if (is_case) {
			test.file_cases++;
			test.total_cases++;
		}
		if (bool(p_event["failed"])) {
			Dictionary failure = add_failure(name, message, at, logged);
			if (!backtrace.is_empty()) {
				failure["backtrace"] = backtrace;
			}
			if (more > 0) {
				failure["more_failures"] = more;
			}
			failure["seconds"] = p_event["seconds"];
		} else if (is_case && bool(p_event["skipped"])) {
			test.skipped_cases++;
			Dictionary entry;
			entry["file"] = test.file;
			entry["case"] = name;
			entry["reason"] = skip_reason;
			test.skipped.push_back(entry);
		} else if (is_case && bool(p_event["flaky"])) {
			Dictionary entry;
			entry["file"] = test.file;
			entry["case"] = name;
			entry["tries"] = p_event["tries"];
			test.flaky.push_back(entry);
		}
		if (int(p_event["orphans"]) > 0) {
			Dictionary entry;
			entry["file"] = test.file;
			entry["case"] = name;
			entry["count"] = p_event["orphans"];
			const Array nodes = _gdunit_name_orphans(is_case ? test.case_orphans : test.suite_orphans);
			if (nodes.is_empty()) {
				entry["message"] = orphans;
			} else {
				entry["nodes"] = nodes;
			}
			test.orphans.push_back(entry);
		}

		if (!is_case) {
			Dictionary suite;
			suite["file"] = test.file;
			suite["cases"] = test.file_cases;
			suite["failed"] = test.file_failed;
			suite["seconds"] = double(OS::get_singleton()->get_ticks_usec() - test.file_started_usec) / 1000000.0;
			test.suites.push_back(suite);
		}
	} else if (what == "hook_error") {
		test.hook_errors.push_back(_plain_text(p_event["message"]));
	} else if (what == "done") {
		test.gdunit_running = false;
	}
}

void TarragonRunDriver::_gdunit_end() {
	_gdunit_collect(false);
	test.gdunit_state = Variant();
	Node *node = ObjectDB::get_instance<Node>(test.gdunit_node);
	if (node) {
		node->queue_free();
	}
	// The host goes on, and the next request starts from the same place.
	Node *root = tree->get_root();
	for (int i = root->get_child_count() - 1; i >= 0; i--) {
		Node *child = root->get_child(i);
		if (!test.gdunit_root_children.has(child->get_instance_id())) {
			child->queue_free();
		}
	}
	test.gdunit_root_children.clear();
	TarragonHooks::arguments_shown.clear();
	tree->set_current_scene(ObjectDB::get_instance<Node>(test.gdunit_host_scene));
	tree->set_pause(false);
	Engine::get_singleton()->set_time_scale(1.0);
}
