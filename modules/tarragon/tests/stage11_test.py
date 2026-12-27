#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 11.

    python modules/tarragon/tests/stage11_test.py --gdunit C:/path/to/addons/gdUnit4
    python modules/tarragon/tests/stage11_test.py --only 3,4

Checks 1 and 2 need a copy of the gdUnit4 addon, which is not part of this
repository: --gdunit or TARRAGON_GDUNIT4 names its folder, and without it they are
left out and named. No check opens a window.
Exit code 0 when every check that ran passed.
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import xml.etree.ElementTree as ElementTree

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import default_binary, is_client, is_engine  # noqa: E402
from stage4_test import brief, message_of, remove_tree  # noqa: E402
from stage10_test import Suite  # noqa: E402

PROJECT = """config_version=5

[application]

config/name="tarragon-stage11"
config/features=PackedStringArray("4.8")
%s
[rendering]

renderer/rendering_method="gl_compatibility"
"""

GDUNIT_SETTINGS = """
[gdunit4]

report/godot/push_error=true
hooks/session_hooks={
"res://tests/session_hook.gd": true
}
"""

SESSION_HOOK_GD = """extends GdUnitTestSessionHook


func _init() -> void:
	super("Counter", "Notes the start and the end of a session.")


func startup(session: GdUnitTestSession) -> GdUnitResult:
	Engine.set_meta("session_cases", session.test_count())
	return GdUnitResult.success()


func shutdown(_session: GdUnitTestSession) -> GdUnitResult:
	print("session over after ", Engine.get_meta("session_cases"), " cases")
	Engine.remove_meta("session_cases")
	return GdUnitResult.success()
"""

SUPPORT_GD = """extends GdUnitTestSuite

var calls: Array[String] = []


func before() -> void:
	calls.append("before")


func check_small(value: int) -> void:
	assert_int(value).is_less(3)
"""

HOOKS_GD = """extends "res://tests/support.gd"


func before_test() -> void:
	calls.append("before_test")


func after_test() -> void:
	calls.append("after_test")


func test_first() -> void:
	assert_array(calls).is_equal(["before", "before_test"])


func test_second() -> void:
	assert_array(calls).is_equal(["before", "before_test", "after_test", "before_test"])


func test_no_current_scene() -> void:
	assert_object(get_tree().current_scene).is_null()
	assert_bool(OS.get_cmdline_args().has("-s")).is_true()
	assert_bool(OS.get_cmdline_args().has("--scene")).is_false()
	assert_object(DirAccess.open("user://")).is_not_null()


func test_session_hook_ran() -> void:
	assert_bool(Engine.has_meta("session_cases")).is_true()


func test_fails_in_a_helper() -> void:
	check_small(2)
	check_small(7)
"""

SHAPES_GD = """extends GdUnitTestSuite


func test_table(value: int, doubled: int, _test_parameters := [[1, 2], [2, 4], [3, 7]]) -> void:
	assert_int(value * 2).is_equal(doubled)


@warning_ignore("unused_parameter")
func test_fuzz_holds(fuzzer := Fuzzers.rangei(1, 50), fuzzer_iterations := 20, fuzzer_seed := 5) -> void:
	assert_int(fuzzer.next_value()).is_between(1, 50)


@warning_ignore("unused_parameter")
func test_fuzz_breaks(fuzzer := Fuzzers.rangei(1, 50), fuzzer_iterations := 40, fuzzer_seed := 5) -> void:
	assert_int(fuzzer.next_value()).is_less(25)


@warning_ignore("unused_parameter")
func test_too_slow(timeout := 200) -> void:
	await get_tree().create_timer(5.0).timeout


@warning_ignore("unused_parameter")
func test_later(do_skip := true, skip_reason := "not yet") -> void:
	assert_bool(false).is_true()


func test_waits() -> void:
	await get_tree().create_timer(0.1).timeout
	assert_bool(true).is_true()


func test_logs_an_error() -> void:
	push_error("the lamp is out")


func test_script_error() -> void:
	var nothing: Variant = null
	nothing.call_me()
"""

ORPHAN_GD = """extends GdUnitTestSuite


func test_leaves_a_node() -> void:
	add_child(auto_free(Node.new()))
	var lost := Node.new()
	lost.name = "Lost"
	assert_object(lost).is_not_null()
"""

PLAIN_GD = """extends RefCounted


func test_sum() -> void:
	assert(1 + 1 == 2)
"""


def own_runner(h, *paths, timeout=280):
    """The suites run as the addon's command line runs them: {(suite, case): state}."""
    reports = os.path.join(h.project, "own_reports")
    shutil.rmtree(reports, ignore_errors=True)
    command = [h.engine, "--headless", "--path", h.project, "--fixed-fps", "60", "-s", "-d", "--remote-debug", "tcp://127.0.0.1:0", "res://addons/gdUnit4/bin/GdUnitCmdTool.gd"]
    for path in paths:
        command += ["-a", path]
    command += ["-c", "--ignoreHeadlessMode", "-rd", "res://own_reports", "--tarragon-user-dir", os.path.join(h.project, ".godot", "own_user")]
    os.makedirs(os.path.join(h.project, ".godot", "own_user"), exist_ok=True)
    started = time.monotonic()
    done = subprocess.run(command, env=h.env, capture_output=True, timeout=timeout)
    seconds = time.monotonic() - started
    found = {}
    for folder, _, files in os.walk(reports):
        for name in files:
            if name == "results.xml":
                for suite in ElementTree.parse(os.path.join(folder, name)).getroot().iter("testsuite"):
                    for case in suite.iter("testcase"):
                        state = "passed"
                        for child in case:
                            if child.tag in ("failure", "error"):
                                state = "failed"
                            elif child.tag == "skipped":
                                state = "skipped"
                        found[(case.get("classname") or suite.get("name"), case.get("name"))] = state
    return done.returncode, found, seconds, (done.stdout + done.stderr).decode("utf-8", "replace")


def failed_cases(data):
    return {(f["file"][6:], f["case"]) for f in (data or {}).get("failures", [])}


def gdunit_project(s, name):
    h = s.project(
        name,
        {
            "tests/session_hook.gd": SESSION_HOOK_GD,
            "tests/support.gd": SUPPORT_GD,
            "tests/test_hooks.gd": HOOKS_GD,
            "tests/test_shapes.gd": SHAPES_GD,
            "tests/LostNodeTest.gd": ORPHAN_GD,
            "tests/test_plain.gd": PLAIN_GD,
        },
        PROJECT % GDUNIT_SETTINGS,
        sync=False,
    )
    shutil.copytree(s.gdunit, os.path.join(h.project, "addons", "gdUnit4"))
    code, data, _ = h.tarragon("sync")
    if code:
        print("  sync: %s" % brief((data or {}).get("errors", data)))
    return h


FAILING = {
    ("tests/test_hooks.gd", "test_fails_in_a_helper"),
    ("tests/test_shapes.gd", "test_table:2 (3, 7)"),
    ("tests/test_shapes.gd", "test_fuzz_breaks"),
    ("tests/test_shapes.gd", "test_too_slow"),
    ("tests/test_shapes.gd", "test_logs_an_error"),
    ("tests/test_shapes.gd", "test_script_error"),
}


def check_gdunit(s):
    h = gdunit_project(s, "gdunit")
    code, data, first = h.tarragon("test")
    data = data or {}
    by_case = {f["case"]: f for f in data.get("failures", [])}
    rows = [
        ("hooks, tables, fuzzers, timeouts and logged errors fail and pass as they should: exit %s, %s" % (code, sorted(failed_cases(data) ^ FAILING) or "all as expected"), code == 1 and failed_cases(data) == FAILING),
        ("17 cases, 1 skipped, 10 passed: %s" % brief({k: data.get(k) for k in ("cases", "passed", "failed", "files")}), (data.get("cases"), data.get("passed"), data.get("failed"), data.get("files")) == (17, 10, 6, 4)),
        ("the skipped one is named with its reason: %s" % brief(data.get("skipped")), [(e.get("case"), "not yet" in e["reason"]) for e in data.get("skipped", [])] == [("test_later", True)]),
        ("the node nobody freed is named: %s" % brief(data.get("orphans")), [(e["file"][6:], e["case"], e["count"], e.get("nodes")) for e in data.get("orphans", [])] == [("tests/LostNodeTest.gd", "test_leaves_a_node", 1, ['"Lost" (Node)'])]),
    ]
    helper = by_case.get("test_fails_in_a_helper", {})
    line = SUPPORT_GD[: SUPPORT_GD.index("assert_int")].count("\n") + 1
    rows.append(("a failure in a helper points at the helper, with the way there: %s %s" % (helper.get("at"), [f["file"] for f in helper.get("backtrace", [])]), helper.get("at") == "res://tests/support.gd:%d" % line and any("test_hooks.gd" in f["file"] for f in helper.get("backtrace", []))))
    rows.append(("the message is plain text: %s" % brief(helper.get("message")), "[" not in helper.get("message", "[") and "less" in helper.get("message", "")))
    logged = by_case.get("test_logs_an_error", {})
    rows.append(("a logged error is given: %s" % brief(logged.get("errors")), [e["message"] for e in logged.get("errors", [])] == ["the lamp is out"]))

    code, again, second = h.tarragon("test")
    rows.append(("the same process gives the same again, in %.1f s after %.1f: %s" % (second, first, sorted(failed_cases(again) ^ FAILING) or "the same"), failed_cases(again) == FAILING and (again or {}).get("host", {}).get("started") is False and again["host"]["pid"] == data["host"]["pid"]))

    own_code, own, own_seconds, out = own_runner(h, "res://tests")
    own_failed = {case for (_, case), state in own.items() if state == "failed"}
    mine = {case for _, case in failed_cases(again)}
    # The XML names a table's cases in its own way, so they are compared by name and number.
    short = lambda cases: {re.sub(r"\s*\(.*", "", c) for c in cases}  # noqa: E731
    rows.append(("the addon's own runner fails the same cases (exit %s, %.1f s, %d cases): %s" % (own_code, own_seconds, len(own), sorted(short(own_failed) ^ short(mine)) or "the same"), len(own) == 16 and short(own_failed) == short(mine)))
    if not own:
        print(out[-2000:])
    h.check(1, "gdUnit4 suites run in the test host and give what the addon gives", rows)


def check_gdunit_edits(s):
    h = gdunit_project(s, "gdunit_edits")
    code, data, _ = h.tarragon("test", "tests/test_hooks.gd", "--case", "test_first")
    rows = [("one case by name: exit %s %s" % (code, brief({k: (data or {}).get(k) for k in ("cases", "passed")})), code == 0 and data["cases"] == 1)]
    pid = (data or {}).get("host", {}).get("pid")

    h.write("tests/test_hooks.gd", HOOKS_GD.replace("check_small(7)", "check_small(1)"))
    code, data, _ = h.tarragon("test", "tests/test_hooks.gd")
    rows.append(("an edited suite passes in the same process: exit %s, %s failed" % (code, (data or {}).get("failed")), code == 0 and data["cases"] == 5 and data["host"]["pid"] == pid))

    h.write("tests/support.gd", SUPPORT_GD.replace("is_less(3)", "is_less(1)"))
    code, data, _ = h.tarragon("test", "tests/test_hooks.gd")
    rows.append(("so does an edit of the script it extends: %s" % brief(sorted(failed_cases(data))), failed_cases(data) == {("tests/test_hooks.gd", "test_fails_in_a_helper")} and data["host"]["pid"] == pid))

    h.write("tests/test_hooks.gd", HOOKS_GD + "\nfunc broken(\n")
    code, data, _ = h.tarragon("test", "tests/test_hooks.gd", "tests/test_shapes.gd", "--case", "test_waits")
    rows.append(("a suite that does not parse fails by name, and the next one runs: %s" % brief([(f["file"], f["message"]) for f in (data or {}).get("failures", [])]), failed_cases(data) == {("tests/test_hooks.gd", "")} and data["cases"] == 1))
    code, data, _ = h.tarragon("test", "tests/test_shapes.gd", "--case", "nothing_like_it")
    rows.append(("a name nothing has: %s" % brief((data or {}).get("skipped")), [e["reason"] for e in (data or {}).get("skipped", [])] == ['No case in it has "nothing_like_it" in its name.']))
    h.check(2, "an edited suite is what runs next, in the same process", rows)


AUTOLOAD = """
[autoload]

Cache="*res://cache.gd"
"""

CACHE_GD = """extends Node

signal never

var rooms: Dictionary = {}
var latest: Room
"""

ROOM_GD = """class_name Room
extends Resource

var size := Vector2i(4, 4)
"""

REGISTRY_GD = """class_name Registry

static var seen: Array[RefCounted] = []


static func wait_for(cache: Node) -> void:
	await cache.never
"""

PAIR_GD = """class_name Pair
extends RefCounted

var other: Pair
"""

ENEMY_GD = """extends Node2D
"""

ENEMY_TSCN = """[gd_scene format=3]

[ext_resource type="Script" path="res://enemy.gd" id="1"]

[node name="Enemy" type="Node2D"]
script = ExtResource("1")

[node name="Gun" type="Node2D" parent="."]
"""

LEVEL_TSCN = """[gd_scene format=3]

[ext_resource type="Script" path="res://%s.gd" id="1"]

[node name="Level" type="Node2D"]
script = ExtResource("1")
"""

LEVELS = {
    "node": """extends Node2D

var last: Node


func _ready() -> void:
	last = preload("res://enemy.tscn").instantiate()
	add_child(last)
	await get_tree().physics_frame
	remove_child(last)
""",
    "cycle": """extends Node2D


func _ready() -> void:
	var a := Pair.new()
	var b := Pair.new()
	a.other = b
	b.other = a
""",
    "grows": """extends Node2D


func _ready() -> void:
	Cache.rooms["room %d" % Cache.rooms.size()] = Room.new()
	Registry.seen.append(RefCounted.new())
	Registry.wait_for(Cache)
	Cache.latest = Room.new()
	var gradient := Gradient.new()
	Cache.never.connect(func() -> void: gradient.offsets = [])
""",
    "clean": """extends Node2D

static var once: Room

var texture := GradientTexture2D.new()


func _ready() -> void:
	if once == null:
		once = Room.new()
	Cache.rooms["the same"] = Room.new()
	texture.gradient = Gradient.new()
	var enemy: Node = load("res://enemy.tscn").instantiate()
	add_child(enemy)
	var local := Room.new()
	Cache.never.connect(func() -> void: name = str(local.size))
	create_tween().tween_property(enemy, "position", Vector2(50, 0), 5.0)
	await get_tree().create_timer(2.0).timeout
	enemy.queue_free()
""",
    "ring": """extends Node2D


func _ready() -> void:
	var a := RefCounted.new()
	var b := RefCounted.new()
	a.set_meta("other", b)
	b.set_meta("other", a)
""",
    "spawner": """extends Node2D


func _physics_process(_delta: float) -> void:
	add_child(preload("res://enemy.tscn").instantiate())
""",
}


def leaks_project(s, name):
    files = {"cache.gd": CACHE_GD, "room.gd": ROOM_GD, "registry.gd": REGISTRY_GD, "pair.gd": PAIR_GD, "enemy.gd": ENEMY_GD, "enemy.tscn": ENEMY_TSCN}
    for level, code in LEVELS.items():
        files["%s.gd" % level] = code
        files["%s.tscn" % level] = LEVEL_TSCN % level
    return s.project(name, files, PROJECT % AUTOLOAD)


def grew(data):
    return ((data or {}).get("leaks") or {}).get("grew", [])


def left(data):
    return ((data or {}).get("leaks") or {}).get("left_at_exit", {})


def check_leaks(s):
    h = leaks_project(s, "leaks")
    rows = []
    code, data, seconds = h.tarragon("run", "node.tscn", "--frames", "10", "--leaks")
    entry = (grew(data) or [{}])[0]
    rows.append(("a node that is never freed fails the run (exit %s, %.1f s): %s" % (code, seconds, brief(data.get("failed"))), code == 1 and data["failed"] == ["leaks"] and data["leaks"]["passes"] == 3))
    found = tuple(entry.get(k) for k in ("what", "script", "scene", "count", "objects"))
    rows.append(("it is named with its script and scene, twice, with its child: %s" % brief(grew(data)), len(grew(data)) == 1 and found == ("node that was never freed", "res://enemy.gd", "res://enemy.tscn", 2, 4)))
    kinds = left(data).get("kinds", [])
    rows.append(("and again among what is left at the exit: %s" % brief(kinds), any("res://enemy.gd" in k["what"] and k["count"] == 3 and k["objects"] == 6 for k in kinds)))

    code, data, _ = h.tarragon("run", "cycle.tscn", "--frames", "10", "--leaks")
    entry = (grew(data) or [{}])[0]
    circle = entry.get("circle", [])
    found = tuple(entry.get(k) for k in ("what", "script", "count", "objects"))
    rows.append(("two objects that keep each other: exit %s, %s" % (code, brief(grew(data))), code == 1 and len(grew(data)) == 1 and found == ("circle of references", "res://pair.gd", 2, 4)))
    rows.append(("with the variable that does it: %s" % brief(circle), len(circle) == 2 and all("res://pair.gd" in c and c.endswith(": other") for c in circle)))

    code, data, _ = h.tarragon("run", "grows.tscn", "--frames", "10", "--leaks", "--leak-passes", "4")
    named = {(e.get("script") or e["class"]): e for e in grew(data)}
    room = named.get("res://room.gd", {})
    rows.append(("a cache that grows with each reload, with where: exit %s, %s" % (code, brief(room)), code == 1 and room.get("count") == 3 and any("res://cache.gd" in k and "rooms[" in k for k in room.get("kept_by", []))))
    rows.append(("what is replaced each time is not listed", not any("latest" in k for e in grew(data) for k in e.get("kept_by", []))))
    seen = named.get("RefCounted", {})
    rows.append(("one in a static variable: %s" % brief(seen), seen.get("count") == 3 and any(k.startswith("res://registry.gd: static var seen[") for k in seen.get("kept_by", []))))
    heard = named.get("Gradient", {})
    rows.append(("what a lambda captured, still connected to an autoload: %s" % brief(heard), heard.get("count") == 3 and any("/root/Cache" in k and k.endswith("connection of never, captured") for k in heard.get("kept_by", []))))
    waits = [e for e in grew(data) if e.get("waits_at")]
    rows.append(("a call that waits for a signal that never comes: %s" % brief(waits), len(waits) == 1 and waits[0]["count"] == 3 and waits[0]["waits_at"] == "res://registry.gd:7 in wait_for()"))
    h.check(3, "what stays after a scene is freed is named, with what keeps it", rows)


PLAY_GD = """extends Node


func play(play: TarragonPlay) -> void:
	await play.ticks(5)
	play.check("five", play.get_tick() >= 5)
"""


def check_clean(s):
    h = leaks_project(s, "leaks_clean")
    code, data, seconds = h.tarragon("run", "clean.tscn", "--frames", "30", "--leaks", "--expect", "there=$Enemy != null")
    leaks = (data or {}).get("leaks", {})
    rows = [
        ("a scene that frees everything reports nothing (exit %s, %.1f s): %s" % (code, seconds, brief(leaks)), code == 0 and data["ok"] is True and leaks["grew"] == [] and leaks["objects"] == 0),
        ("its values are of the last pass: %s ticks, %s" % (data.get("ticks"), brief(data.get("expect"))), data.get("ticks") == 30 and data["expect"] == {"there": True}),
        ("nothing is left at the exit: %s" % brief(left(data)), left(data) == {"objects": 0, "kinds": []}),
    ]
    with open(data["log"], encoding="utf-8") as file:
        rows.append(("and the log has no leak", "leaked at exit" not in file.read()))
    h.write("play.gd", PLAY_GD)
    code, data, _ = h.tarragon("run", "clean.tscn", "--play", "play.gd", "--leaks")
    rows.append(("a play script runs in each pass and leaves nothing either: exit %s, %s %s" % (code, brief(data.get("checks")), brief(data.get("leaks") or data.get("errors"))), code == 0 and data["reason"] == "played" and len(data["checks"]) == 1 and grew(data) == []))
    h.check(4, "a scene that frees everything reports nothing", rows)


def check_marks(s):
    h = leaks_project(s, "leaks_marks")
    code, data, _ = h.tarragon("run", "spawner.tscn", "--leak-marks", "10,40")
    entry = (grew(data) or [{}])[0]
    moments = [m["at"] for m in (data.get("leaks") or {}).get("moments", [])]
    rows = [("two ticks of one play: exit %s, %s %s" % (code, moments, brief(grew(data))), code == 0 and (entry.get("what"), entry.get("scene"), entry.get("count")) == ("node in the tree", "res://enemy.tscn", 30) and moments == ["tick 10", "tick 40"])]

    code, data, _ = h.tarragon("run", "spawner.tscn", "--detach")
    run = data["id"]
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline and h.tarragon("run", "status", run)[1].get("tick", 0) < 5:
        time.sleep(0.2)
    code, mark, _ = h.tarragon("run", "leaks", run)
    rows.append(("the first request to a live run is the mark: exit %s, %s" % (code, brief(mark)), code == 0 and mark["objects"] > 0 and "leaks" not in mark))
    time.sleep(0.5)
    code, later, _ = h.tarragon("run", "leaks", run)
    entry = (grew(later) or [{}])[0]
    rows.append(("the next one says what became more: exit %s, %s" % (code, brief(entry)), code == 0 and entry.get("script") == "res://enemy.gd" and entry["count"] >= later["tick"] - mark["tick"] - 2 > 0))
    code, fresh, _ = h.tarragon("run", "leaks", run, "--reset")
    rows.append(("--reset takes a new mark: exit %s" % code, code == 0 and "leaks" not in fresh and fresh["objects"] > mark["objects"]))
    h.tarragon("run", "stop", run)

    refused = [
        (["enemy.tscn", "--leaks", "--leak-marks", "1,2"], "one of them"),
        (["enemy.tscn", "--leak-passes", "2"], "3 to 50"),
        (["enemy.tscn", "--leaks", "--film", "1-9/2"], "cannot film"),
        (["enemy.tscn", "--leak-marks", "5"], "two different"),
    ]
    for args, word in refused:
        code, data, _ = h.tarragon("run", *args)
        rows.append(("%s is refused: %s" % (" ".join(args[1:]), brief(message_of(data))), code != 0 and word in str(message_of(data))))
    h.check(5, "two moments of one play can be compared, in a live run too", rows)


def check_exit(s):
    h = leaks_project(s, "leaks_exit")
    user = os.path.join(h.project, ".godot", "exit_user")
    os.makedirs(user, exist_ok=True)

    def log_of(scene):
        command = [h.engine, "--headless", "--path", h.project, "--quit-after", "20", "--tarragon-user-dir", user, "res://" + scene]
        done = subprocess.run(command, env=h.env, capture_output=True, timeout=120)
        return (done.stdout + done.stderr).decode("utf-8", "replace")

    def lines(text, *words):
        return brief([line for line in text.splitlines() if any(w in line for w in words)])

    out = log_of("node.tscn")
    rows = [("an ordinary process names what it leaves: %s" % lines(out, "leaked", "enemy"), "2 ObjectDB instances were leaked at exit:" in out and '"Enemy" (Node2D, res://enemy.gd), a node that was never freed (2 objects with what it keeps)' in out)]
    out = log_of("ring.tscn")  # A circle of script variables is broken up when GDScript closes.
    rows.append(("and a circle: %s" % lines(out, "circle"), "circle of references: RefCounted: metadata other; RefCounted: metadata other (2 objects with what it keeps)" in out))
    out = log_of("clean.tscn")
    rows.append(("and nothing for a scene that frees everything: %s" % lines(out, "leaked", "ERROR"), "leaked" not in out and "ERROR" not in out))
    h.check(6, "objects left at the exit are named in place of a count", rows)


CHECKS = [(1, check_gdunit), (2, check_gdunit_edits), (3, check_leaks), (4, check_clean), (5, check_marks), (6, check_exit)]
NEEDS_GDUNIT = {1, 2}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    parser.add_argument("--gdunit", default=os.environ.get("TARRAGON_GDUNIT4", ""), help="the folder of the gdUnit4 addon")
    parser.add_argument("--only", help="comma-separated numbers of the checks to run")
    parser.add_argument("--keep", action="store_true", help="keep the temporary projects")
    args = parser.parse_args()
    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    only = {int(n) for n in args.only.split(",")} if args.only else None
    work = tempfile.mkdtemp(prefix="tarragon-stage11-")
    print("engine: %s\nclient: %s\nprojects: %s\n" % (args.engine, args.tarragon, work))
    suite = Suite(args.engine, args.tarragon, work)
    suite.gdunit = args.gdunit
    left_out = []
    try:
        for number, function in CHECKS:
            if only and number not in only:
                continue
            if number in NEEDS_GDUNIT and not os.path.exists(os.path.join(args.gdunit, "plugin.cfg")):
                left_out.append(number)
                continue
            try:
                function(suite)
            except Exception as error:  # A check that cannot finish is a failed check.
                suite.results.append((number, function.__name__, False))
                print("[FAIL] %d. %s raised %s: %s" % (number, function.__name__, type(error).__name__, error))
            suite.close()
    finally:
        suite.close()
        if args.keep:
            print("kept %s" % work)
        else:
            remove_tree(work)
    if left_out:
        print("\nleft out, no gdUnit4 given: %s" % ", ".join(str(n) for n in left_out))
    print("\n%d of %d checks passed" % (sum(1 for r in suite.results if r[2]), len(suite.results)))
    return 0 if all(passed for _, _, passed in suite.results) else 1


if __name__ == "__main__":
    sys.exit(main())
