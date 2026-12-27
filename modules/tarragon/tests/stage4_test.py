#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 4.

Each check gets its own small project, written from this file, with its own owner.

    python modules/tarragon/tests/stage4_test.py
    python modules/tarragon/tests/stage4_test.py --skip-gui
    python modules/tarragon/tests/stage4_test.py --only 2,7
    python modules/tarragon/tests/stage4_test.py --port C:/path/to/a/project --port-only

Exit code 0 when every check that ran passed.
"""

import argparse
import ctypes
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import uuid
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import Harness, default_binary, is_client, is_engine  # noqa: E402
from mcp_test import Client, structured  # noqa: E402
from stage2_test import snapshot, snapshot_diff, start_window  # noqa: E402

IS_WINDOWS = sys.platform == "win32"

PROJECT_GODOT = """; Fixture project for the tarragon stage 4 checks.

config_version=5

[application]

config/name="%s"
run/main_scene="res://arena.tscn"
config/features=PackedStringArray("4.8")

[autoload]

Game="*res://game.gd"

[display]

window/size/viewport_width=320
window/size/viewport_height=180
window/size/mode=3

[input]

jump={
"deadzone": 0.2,
"events": []
}
fire={
"deadzone": 0.2,
"events": []
}
"""

GAME_GD = """extends Node

var score := 0
"""

TUNING_GD = """class_name Tuning
extends Resource

@export var power := 1
"""

STRONG_TRES = """[gd_resource type="Resource" script_class="Tuning" format=3]

[ext_resource type="Script" path="res://tuning.gd" id="1"]

[resource]
script = ExtResource("1")
power = 9
"""

ARENA_GD = """extends Node2D

@export var speed := 2.0
@export var label := "plain"
@export var tuning: Tuning

var x := 0.0
var wander := 0.0
var ticks := 0
var rolls: Array = []
var jump_physics_ticks: Array = []
var jump_process_ticks: Array = []
var fire_held := 0
var unfocused_frames := 0
var keys: Array = []
var clicks: Array = []
var motions: Array = []
var mouse_seen := Vector2.ZERO
var ready_label := ""
var ready_power := -1
var args: Array = []


func _ready() -> void:
	ready_label = label
	ready_power = tuning.power if tuning else -1
	args = Array(OS.get_cmdline_user_args())
	for i in 4:
		rolls.append(randi() % 100000)


func _physics_process(_delta: float) -> void:
	ticks += 1
	x += speed
	wander = clampf(wander + randf_range(-1.0, 1.0), -40.0, 40.0)
	$Dot.position = Vector2(fmod(x, 300.0), 80.0 + wander)
	if Input.is_action_just_pressed("jump"):
		jump_physics_ticks.append(ticks)
	if Input.is_action_pressed("fire"):
		fire_held += 1


func _process(_delta: float) -> void:
	if Input.is_action_just_pressed("jump"):
		jump_process_ticks.append(ticks)
	if ticks <= 11:
		mouse_seen = get_viewport().get_mouse_position()
	if not get_window().has_focus():
		unfocused_frames += 1


func _input(event: InputEvent) -> void:
	if event is InputEventKey and event.pressed and not event.echo:
		keys.append(OS.get_keycode_string(event.keycode))
	elif event is InputEventMouseButton and event.pressed:
		clicks.append([event.button_index, event.position])
	elif event is InputEventMouseMotion:
		motions.append(event.position)
"""

ARENA_TSCN = """[gd_scene format=3]

[ext_resource type="Script" path="res://arena.gd" id="1"]

[node name="Arena" type="Node2D"]
script = ExtResource("1")

[node name="Left" type="ColorRect" parent="."]
offset_right = 160.0
offset_bottom = 180.0
color = Color(1, 0, 0, 1)

[node name="Right" type="ColorRect" parent="."]
offset_left = 160.0
offset_right = 320.0
offset_bottom = 180.0
color = Color(0, 0, 1, 1)

[node name="Dot" type="ColorRect" parent="."]
offset_right = 8.0
offset_bottom = 8.0
color = Color(1, 1, 1, 1)
"""

SCENE_FOR = """[gd_scene format=3]

[ext_resource type="Script" path="res://%s.gd" id="1"]

[node name="Root" type="Node"]
script = ExtResource("1")
"""

BROKEN_GD = """extends Node

var ticks := 0


func _physics_process(_delta: float) -> void:
	ticks += 1
	if ticks == 3:
		explode()
	if ticks == 5:
		push_error("five is bad")


func explode() -> void:
	var nothing = get_node_or_null("Missing")
	nothing.call_me()
"""

QUITTER_GD = """extends Node

var ticks := 0


func _physics_process(_delta: float) -> void:
	ticks += 1
	if ticks == 7:
		get_tree().quit(0)
"""

QUIT_SCRIPT_GD = """extends SceneTree


func _initialize() -> void:
	print("hello from the script")
	quit(7)
"""

STUCK_AT_ONCE_GD = """extends Node


func _init() -> void:
	print("about to spin")
	while true:
		pass
"""

STUCK_GD = """extends Node

var ticks := 0


func _physics_process(_delta: float) -> void:
	ticks += 1
	if ticks == 5:
		print("about to spin")
		while true:
			pass
"""

CRASHER_GD = """extends Node

var ticks := 0


func _physics_process(_delta: float) -> void:
	ticks += 1
	if ticks == 5:
		print("about to crash")
		OS.crash("deliberate")
"""

SAVER_GD = """extends Node

var user_dir := ""


func _ready() -> void:
	user_dir = OS.get_user_data_dir()
	var file := FileAccess.open("user://save.txt", FileAccess.WRITE)
	file.store_string("saved by the run")
"""

LIVE_GD = """extends Node

@export var tuning: Tuning = preload("res://strong.tres")

var counter := 0


func _physics_process(_delta: float) -> void:
	counter += step()


func step() -> int:
	return 1


func marker() -> String:
	return "old"
"""

DUEL_TRES = """[gd_resource type="TarragonGym" format=3]

[ext_resource type="Resource" path="res://strong.tres" id="1"]

[resource]
description = "The arena with a strong tuning"
scene = "res://arena.tscn"
overrides = {
"label": "from gym",
"speed": 5.0,
"tuning": ExtResource("1")
}
args = PackedStringArray("mode=duel")
seed = 11
timeline = [{
"at": 4,
"tap": "jump"
}]
stop_after_frames = 50
capture_at = PackedInt32Array(10)
report = {
"args": "args",
"jumps": "jump_physics_ticks",
"label": "ready_label",
"power": "ready_power",
"x": "x"
}
expect = {
"moved": "x > 100"
}
"""

TEST_MATH_GD = """extends RefCounted

var prepared := 0


func before_each() -> void:
	prepared += 1


func test_add() -> void:
	assert(1 + 1 == 2)


func test_hooks() -> bool:
	return prepared >= 1


func test_fail() -> void:
	assert(1 + 1 == 3, "math is broken")


func test_false() -> bool:
	return false


func test_await() -> bool:
	await Engine.get_main_loop().process_frame
	return true
"""

ARENA_CASES_GD = """extends RefCounted


func run() -> bool:
	return Game.score == 0
"""

TEST_NODE_GD = """extends Node


func test_in_tree() -> bool:
	return is_inside_tree()
"""

TEST_WAIT_GD = """extends RefCounted


func test_never() -> void:
	await Engine.get_main_loop().create_timer(3600.0).timeout
"""

TEST_SPIN_GD = """extends RefCounted


func test_spin() -> void:
	while true:
		pass
"""

BASE = {
    "game.gd": GAME_GD,
    "tuning.gd": TUNING_GD,
    "strong.tres": STRONG_TRES,
    "arena.gd": ARENA_GD,
    "arena.tscn": ARENA_TSCN,
}


def line_of(text, needle):
    for number, line in enumerate(text.split("\n"), 1):
        if needle in line:
            return number
    return -1


def read_png(path):
    """(width, height, channels, rows) of an 8-bit PNG."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    position, idat, width, height, color = 8, b"", 0, 0, 2
    while position < len(data):
        length, kind = struct.unpack(">I4s", data[position : position + 8])
        body = data[position + 8 : position + 8 + length]
        position += 12 + length
        if kind == b"IHDR":
            width, height, depth, color, _, _, interlace = struct.unpack(">IIBBBBB", body)
            if depth != 8 or interlace:
                raise ValueError("only 8-bit PNGs without interlacing are read")
        elif kind == b"IDAT":
            idat += body
    channels = {0: 1, 2: 3, 4: 2, 6: 4}[color]
    raw = zlib.decompress(idat)
    stride = width * channels
    rows, previous, at = [], bytearray(stride), 0
    for _ in range(height):
        kind = raw[at]
        line = bytearray(raw[at + 1 : at + 1 + stride])
        at += 1 + stride
        for i in range(stride):
            left = line[i - channels] if i >= channels else 0
            up = previous[i]
            corner = previous[i - channels] if i >= channels else 0
            if kind == 1:
                line[i] = (line[i] + left) & 255
            elif kind == 2:
                line[i] = (line[i] + up) & 255
            elif kind == 3:
                line[i] = (line[i] + ((left + up) >> 1)) & 255
            elif kind == 4:
                estimate = left + up - corner
                a, b, c = abs(estimate - left), abs(estimate - up), abs(estimate - corner)
                line[i] = (line[i] + (left if a <= b and a <= c else up if b <= c else corner)) & 255
        rows.append(line)
        previous = line
    return width, height, channels, rows


def pixel(png, fx, fy):
    """The colour at a point given as fractions of the width and height."""
    width, height, channels, rows = png
    x, y = int(width * fx), int(height * fy)
    return tuple(rows[y][x * channels : x * channels + 3])


def near(colour, wanted, tolerance=6):
    return all(abs(a - b) <= tolerance for a, b in zip(colour, wanted))


def colours(png, step=7):
    width, height, channels, rows = png
    found = set()
    for y in range(0, height, step):
        for x in range(0, width, step):
            found.add(bytes(rows[y][x * channels : x * channels + 3]))
    return len(found)


def process_windows(pid):
    """(handle, visible) of every top-level window of a process."""
    user32 = ctypes.windll.user32
    user32.GetWindowThreadProcessId.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ulong)]
    user32.IsWindowVisible.argtypes = [ctypes.c_void_p]
    found = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, ctypes.c_void_p, ctypes.c_void_p)
    def each(handle, _):
        owner = ctypes.c_ulong()
        user32.GetWindowThreadProcessId(handle, ctypes.byref(owner))
        if owner.value == pid:
            found.append((handle, bool(user32.IsWindowVisible(handle))))
        return True

    user32.EnumWindows(each, 0)
    return found


def foreground_pid():
    user32 = ctypes.windll.user32
    user32.GetForegroundWindow.restype = ctypes.c_void_p
    user32.GetWindowThreadProcessId.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_ulong)]
    owner = ctypes.c_ulong()
    user32.GetWindowThreadProcessId(user32.GetForegroundWindow(), ctypes.byref(owner))
    return owner.value


class Suite:
    def __init__(self, engine, client, work, keep):
        self.engine = engine
        self.client = client
        self.work = work
        self.keep = keep
        self.results = []
        self.current = None

    def fresh(self, name, extra=None, sync=True):
        """A new project with its own owner."""
        self.close()
        project = os.path.join(self.work, name)
        os.makedirs(project)
        h = Harness(self.engine, self.client, project)
        h.env.pop("TARRAGON_CLIENT", None)
        h.results = self.results
        h.name = "tarragon-stage4-%s" % uuid.uuid4().hex[:10]
        h.write("project.godot", PROJECT_GODOT % h.name)
        for relative, text in dict(BASE, **(extra or {})).items():
            h.write(relative, text)
        self.current = h
        if sync:
            code, data, _ = h.tarragon("sync")
            if code != 0:
                print("    (the first sync of %s reported errors)" % name)
                for error in (data or {}).get("errors", [])[:20]:
                    print("      %s %s:%s %s" % (error.get("kind"), error.get("path"), error.get("line"), error.get("message")))
        return h

    def close(self):
        if self.current is not None:
            self.current.tarragon("stop", "--force")
            self.current = None


def scene(name):
    return SCENE_FOR % name


def remove_tree(path):
    """Shader cache files sit at paths longer than Windows takes without this prefix."""
    shutil.rmtree(("\\\\?\\" + os.path.abspath(path)) if IS_WINDOWS else path, ignore_errors=True)


def message_of(data):
    data = data or {}
    error = data.get("error")
    if isinstance(error, dict):
        return error.get("message")
    return data.get("message") or error


def brief(data, limit=300):
    text = json.dumps(data, sort_keys=True)
    return text if len(text) <= limit else text[:limit] + " ..."


def errors_of(data):
    return [(e.get("type"), e.get("file"), e.get("line"), e.get("message")) for e in (data or {}).get("errors", [])]


def start(h, *args):
    code, data, _ = h.tarragon("run", *args, "--detach")
    return (data or {}).get("id"), code, data


def status(h, run_id):
    return h.tarragon("run", "status", run_id)[1] or {}


def wait_live(h, run_id, timeout=90):
    """Waits until the run's process has reported in, or the run is over."""
    deadline = time.monotonic() + timeout
    state = {}
    while time.monotonic() < deadline:
        state = status(h, run_id)
        if state.get("state") == "done" or (state.get("state") == "running" and state.get("connected") and state.get("tick", 0) > 0):
            break
        time.sleep(0.1)
    return state


def evaluate(h, run_id, expression):
    code, data, _ = h.tarragon("run", "eval", run_id, expression)
    return (data or {}).get("value") if code == 0 else ("error", message_of(data))


def capture_of(data, name):
    for capture in (data or {}).get("captures", []):
        if capture.get("name") == name:
            return capture.get("path")
    return None


def check_hidden(s):
    h = s.fresh("hidden")
    run_id, _, started = start(h, "arena.tscn")
    live = wait_live(h, run_id)
    pid = live.get("pid") or 0

    samples, visible, held_foreground, had_window = 0, 0, 0, False
    if IS_WINDOWS and pid:
        for _ in range(15):
            windows = process_windows(pid)
            had_window = had_window or bool(windows)
            visible += sum(1 for _, shown in windows if shown)
            held_foreground += 1 if foreground_pid() == pid else 0
            samples += 1
            time.sleep(0.1)

    shot_code, shot, _ = h.tarragon("run", "capture", run_id, "shot")
    stop_code, stopped, _ = h.tarragon("run", "stop", run_id)
    png = None
    try:
        png = read_png((shot or {}).get("path") or "")
    except (OSError, ValueError, zlib.error) as error:
        print("    (the capture could not be read: %s)" % error)
    left = pixel(png, 0.25, 0.1) if png else None
    right = pixel(png, 0.75, 0.1) if png else None

    code, plain, seconds = h.tarragon("run", "arena.tscn", "--frames", "30", "--report", "unfocused=unfocused_frames")
    end = None
    try:
        end = read_png(capture_of(plain, "end") or "")
    except (OSError, ValueError, zlib.error) as error:
        print("    (the end capture could not be read: %s)" % error)

    h.check(
        1,
        "a hidden run draws what the scene draws and never shows a window",
        [
            ("the run started and its process reported in: %s" % brief(live, 160), live.get("state") == "running" and pid > 0),
            ("the process has a window and it is never visible (%d samples, %d visible)" % (samples, visible), not IS_WINDOWS or (had_window and samples > 0 and visible == 0)),
            ("the process never held the foreground (%d of %d samples)" % (held_foreground, samples), not IS_WINDOWS or held_foreground == 0),
            ("capture of the live run (exit %s): %s" % (shot_code, brief(shot, 160)), shot_code == 0 and png is not None),
            ("the capture is 320x180, the project's size, though the project asks for fullscreen: %s" % (png[:2] if png else None,), png is not None and png[:2] == (320, 180)),
            ("its left half is red and its right half is blue: %s %s" % (left, right), png is not None and near(left, (255, 0, 0)) and near(right, (0, 0, 255))),
            ("stop ends the run (exit %s, reason %s)" % (stop_code, (stopped or {}).get("reason")), stop_code == 0 and (stopped or {}).get("reason") == "stopped"),
            ("a run of 30 ticks exits 0 with reason frames in %.1f s: %s" % (seconds, brief({k: (plain or {}).get(k) for k in ("ok", "reason", "ticks", "error_count")})), code == 0 and (plain or {}).get("reason") == "frames" and (plain or {}).get("ticks") == 30),
            ("its end capture shows the same picture", end is not None and near(pixel(end, 0.25, 0.1), (255, 0, 0)) and near(pixel(end, 0.75, 0.1), (0, 0, 255))),
            ("the game sees its window as focused on every frame", ((plain or {}).get("report") or {}).get("unfocused") == 0),
        ],
    )


def check_deterministic(s):
    h = s.fresh("deterministic")
    reports = ["--report", "rolls=rolls", "--report", "x=x", "--report", "wander=wander"]
    runs = []
    for seed in ("7", "7", "8"):
        code, data, seconds = h.tarragon("run", "arena.tscn", "--seed", seed, "--frames", "600", "--capture", "300", *reports)
        runs.append((code, data or {}, seconds))
    (code_a, a, seconds_a), (code_b, b, _), (_, c, _) = runs

    def picture(data):
        try:
            return read_png(capture_of(data, "tick_000300") or "")[3]
        except (OSError, ValueError, zlib.error):
            return None

    h.check(
        2,
        "two runs with one seed are the same run, and 600 ticks take seconds",
        [
            ("both exit 0 after 600 ticks: %s %s" % (a.get("ticks"), b.get("ticks")), code_a == 0 and code_b == 0 and a.get("ticks") == 600 and b.get("ticks") == 600),
            ("the same report: %s" % brief(a.get("report"), 160), a.get("report") is not None and a.get("report") == b.get("report")),
            ("the capture at tick 300 is the same picture", picture(a) is not None and picture(a) == picture(b)),
            ("another seed gives other values: %s" % brief(c.get("report"), 120), c.get("report") != a.get("report")),
            ("the seed is in the result: %s" % a.get("seed"), a.get("seed") == 7),
            ("600 ticks took %.1f s of wall time, %.2f s inside the game process (the other two runs: %.1f s and %.1f s)" % (seconds_a, a.get("seconds") or -1, runs[1][2], runs[2][2]), seconds_a < 10.0),
            ("one frame was drawn for each tick: %s frames" % a.get("frames_drawn"), abs((a.get("frames_drawn") or 0) - 600) <= 3),
        ],
    )


def check_input(s):
    h = s.fresh("input")
    timeline = [
        {"at": 5, "tap": "jump"},
        {"at": 6, "hold": "fire", "for": 4},
        {"at": 8, "key": "Space", "for": 2},
        {"at": 10, "mouse_motion": [100, 50]},
        {"at": 12, "mouse_button": 1, "position": [40, 60], "for": 1},
    ]
    h.write("timeline.json", json.dumps(timeline))
    reports = []
    for name, expression in (
        ("physics", "jump_physics_ticks"),
        ("process", "jump_process_ticks"),
        ("fire", "fire_held"),
        ("keys", "keys"),
        ("clicks", "clicks"),
        ("motions", "motions"),
        ("mouse", "mouse_seen"),
    ):
        reports += ["--report", "%s=%s" % (name, expression)]
    code, data, _ = h.tarragon("run", "arena.tscn", "--frames", "20", "--input", "@timeline.json", *reports)
    if code != 0:
        print("    (the run failed, exit %s) %s" % (code, brief(data, 3000)))
    report = (data or {}).get("report") or {}

    bad_code, bad, _ = h.tarragon("run", "arena.tscn", "--frames", "5", "--input", json.dumps([{"at": 2, "tap": "no_such_action"}]))

    h.check(
        3,
        "input on a timeline arrives on the tick it names",
        [
            ("the run exits 0: %s" % errors_of(data), code == 0),
            ("jump pressed at tick 5 is just_pressed in _physics_process at tick 5: %s" % report.get("physics"), report.get("physics") == [5]),
            ("and in _process of that frame: %s" % report.get("process"), report.get("process") == [5]),
            ("fire held for 4 ticks is pressed on 4 ticks: %s" % report.get("fire"), report.get("fire") == 4),
            ("a key reaches _input once: %s" % report.get("keys"), report.get("keys") == ["Space"]),
            ("a mouse click reaches _input with its position: %s" % report.get("clicks"), report.get("clicks") == [[1, [40, 60]]]),
            ("mouse motion reaches _input: %s" % report.get("motions"), [100, 50] in (report.get("motions") or [])),
            ("the viewport's mouse position is the injected one: %s" % report.get("mouse"), report.get("mouse") == [100, 50]),
            ("an unknown action is an error of the run (exit %s): %s" % (bad_code, errors_of(bad)), bad_code == 1 and any("no_such_action" in (e[3] or "") for e in errors_of(bad))),
        ],
    )


def check_endings(s):
    h = s.fresh(
        "endings",
        {
            "quitter.gd": QUITTER_GD,
            "quitter.tscn": scene("quitter"),
            "quit_script.gd": QUIT_SCRIPT_GD,
            "stuck.gd": STUCK_GD,
            "stuck.tscn": scene("stuck"),
            "stuck_at_once.gd": STUCK_AT_ONCE_GD,
            "stuck_at_once.tscn": scene("stuck_at_once"),
            "crasher.gd": CRASHER_GD,
            "crasher.tscn": scene("crasher"),
        },
    )
    frames_code, frames, _ = h.tarragon("run", "arena.tscn", "--frames", "30")
    until_code, until, _ = h.tarragon("run", "arena.tscn", "--until", "ticks >= 40", "--report", "ticks=ticks")
    seconds_code, by_seconds, _ = h.tarragon("run", "arena.tscn", "--seconds", "0.5")
    default_code, default, _ = h.tarragon("run", "arena.tscn")
    quit_code, quit_scene, _ = h.tarragon("run", "quitter.tscn", "--report", "ticks=ticks")
    script_code, script, _ = h.tarragon("run", "quit_script.gd")
    stuck_code, stuck, stuck_seconds = h.tarragon("run", "stuck.tscn", "--frames", "100000", "--timeout", "2")
    at_once_code, at_once, at_once_seconds = h.tarragon("run", "stuck_at_once.tscn", "--timeout", "2")
    slow_code, slow, _ = h.tarragon("run", "arena.tscn", "--realtime", "--frames", "100000", "--timeout", "2")
    crash_code, crash, crash_seconds = h.tarragon("run", "crasher.tscn", "--frames", "100000", "--timeout", "20")

    run_id, _, _ = start(h, "arena.tscn")
    live = wait_live(h, run_id)
    killed = None
    if live.get("pid"):
        if IS_WINDOWS:
            subprocess.run(["taskkill", "/F", "/PID", str(live["pid"])], capture_output=True)
        else:
            os.kill(live["pid"], 9)
        _, killed, _ = h.tarragon("run", "wait", run_id)
    missing_code, missing, _ = h.tarragon("run", "nowhere.tscn")

    def tail(data):
        return "\n".join((data or {}).get("log_tail") or [])

    h.check(
        4,
        "a run ends by ticks, expression, quit, timeout or crash, and says which",
        [
            ("--frames 30: reason frames at tick 30, exit %s" % frames_code, frames_code == 0 and (frames or {}).get("reason") == "frames" and (frames or {}).get("ticks") == 30),
            ("--until: reason until at tick 40: %s" % brief((until or {}).get("report")), until_code == 0 and (until or {}).get("reason") == "until" and ((until or {}).get("report") or {}).get("ticks") == 40),
            ("--seconds 0.5 is 30 ticks: %s" % (by_seconds or {}).get("ticks"), seconds_code == 0 and (by_seconds or {}).get("ticks") == 30),
            ("with no limit a scene runs one second and the result says so: %s" % (default or {}).get("note"), default_code == 0 and (default or {}).get("ticks") == 60 and bool((default or {}).get("note"))),
            ("the game's own quit(0): reason quit, ok, report read at tick 7: %s" % brief({k: (quit_scene or {}).get(k) for k in ("reason", "ok", "exit_code", "report")}), quit_code == 0 and (quit_scene or {}).get("reason") == "quit" and ((quit_scene or {}).get("report") or {}).get("ticks") == 7),
            ("a script that quits with 7: reason quit, exit_code 7, tarragon exits %s" % script_code, script_code == 1 and (script or {}).get("reason") == "quit" and (script or {}).get("exit_code") == 7),
            ("its print is in the log tail", "hello from the script" in tail(script)),
            ("a script stuck in a loop is ended after the timeout (%.1f s): reason %s" % (stuck_seconds, (stuck or {}).get("reason")), stuck_code == 1 and (stuck or {}).get("reason") == "timeout" and stuck_seconds < 15),
            ("its log tail shows where it was", "about to spin" in tail(stuck)),
            ("so is one that is stuck before the first frame (%.1f s): reason %s" % (at_once_seconds, (at_once or {}).get("reason")), at_once_code == 1 and (at_once or {}).get("reason") == "timeout" and at_once_seconds < 15),
            ("a run that outlives its timeout ends itself with its result: reason %s, ticks %s" % ((slow or {}).get("reason"), (slow or {}).get("ticks")), slow_code == 1 and (slow or {}).get("reason") == "timeout" and ((slow or {}).get("ticks") or 0) > 30),
            ("a crash inside the game: reason %s in %.1f s" % ((crash or {}).get("reason"), crash_seconds), crash_code == 1 and (crash or {}).get("reason") == "crashed"),
            ("its log tail shows where it was", "about to crash" in tail(crash)),
            ("a process killed from outside: reason %s" % (killed or {}).get("reason"), (killed or {}).get("reason") == "crashed" and (killed or {}).get("ok") is False),
            ("a target that does not exist is refused (exit %s): %s" % (missing_code, message_of(missing)), missing_code == 1 and "does not exist" in (message_of(missing) or "")),
        ],
    )


def check_script_error(s):
    h = s.fresh("errors", {"broken.gd": BROKEN_GD, "broken.tscn": scene("broken")})
    code, data, _ = h.tarragon("run", "broken.tscn", "--frames", "20", "--report", "ticks=ticks")
    errors = (data or {}).get("errors") or []
    script_error = next((e for e in errors if e.get("type") == "script"), {})
    pushed = next((e for e in errors if "five is bad" in (e.get("message") or "")), {})
    call_line = line_of(BROKEN_GD, "nothing.call_me()")
    push_line = line_of(BROKEN_GD, "push_error")
    functions = [frame.get("function") for frame in script_error.get("backtrace") or []]

    h.check(
        5,
        "a script error is in the result with file, line and backtrace, and the run goes on",
        [
            ("tarragon run exits 1 and ok is false", code == 1 and (data or {}).get("ok") is False),
            ("the run went on to tick 20: reason %s, ticks %s" % ((data or {}).get("reason"), ((data or {}).get("report") or {}).get("ticks")), (data or {}).get("reason") == "frames" and ((data or {}).get("report") or {}).get("ticks") == 20),
            ("the script error names res://broken.gd:%d: %s" % (call_line, brief({k: script_error.get(k) for k in ("file", "line", "message", "tick")})), script_error.get("file") == "res://broken.gd" and script_error.get("line") == call_line),
            ("it says what went wrong", "call_me" in (script_error.get("message") or "")),
            ("its backtrace has explode and _physics_process: %s" % functions, "explode" in functions and "_physics_process" in functions),
            ("it happened at tick 3", script_error.get("tick") == 3),
            ("push_error is there with the script's line %d: %s" % (push_line, brief({k: pushed.get(k) for k in ("file", "line", "tick")})), pushed.get("file") == "res://broken.gd" and pushed.get("line") == push_line and pushed.get("tick") == 5),
            ("two errors are counted: %s" % (data or {}).get("error_count"), (data or {}).get("error_count") == 2),
        ],
    )


def check_gym(s):
    h = s.fresh("gym", {"gyms/duel.tres": DUEL_TRES})
    list_code, listed, _ = h.tarragon("gym", "list")
    gyms = (listed or {}).get("gyms") or []
    code, data, _ = h.tarragon("run", "duel")
    report = (data or {}).get("report") or {}
    over_code, over, _ = h.tarragon("gym", "run", "duel", "--set", "speed=1", "--frames", "20", "--seed", "3", "--", "mode=solo", "x")
    path_code, by_path, _ = h.tarragon("run", "gyms/duel.tres", "--set", "label=typed", "--set", "tuning=res://strong.tres", "--set", "Dot:color=Color(0, 1, 0, 1)", "--report", "dot=$Dot.color", "--expect", "green=get_node(\"Dot\").color.g == 1")
    unknown_code, unknown, _ = h.tarragon("run", "duell")

    move_code, moved, _ = h.tarragon("mv", "arena.tscn", "scenes/arena.tscn")
    after_code, after, _ = h.tarragon("run", "duel")

    h.check(
        6,
        "a gym names a scene, its overrides, input, stop, captures, report and checks",
        [
            ("gym list has duel with its scene: %s" % brief(gyms, 200), list_code == 0 and len(gyms) == 1 and gyms[0].get("id") == "duel" and gyms[0].get("scene") == "res://arena.tscn"),
            ("tarragon run duel exits 0 after the gym's 50 ticks: %s" % errors_of(data), code == 0 and (data or {}).get("ticks") == 50 and (data or {}).get("reason") == "frames"),
            ("overrides were in place before _ready: label %r, power %r" % (report.get("label"), report.get("power")), report.get("label") == "from gym" and report.get("power") == 9),
            ("speed 5 for 50 ticks: x = %s" % report.get("x"), report.get("x") == 250),
            ("the gym's arguments reached the game: %s" % report.get("args"), report.get("args") == ["mode=duel"]),
            ("its timeline was played: jumps %s" % report.get("jumps"), report.get("jumps") == [4]),
            ("its seed was used: %s" % (data or {}).get("seed"), (data or {}).get("seed") == 11),
            ("captures at tick 10 and at the end: %s" % [c.get("name") for c in (data or {}).get("captures", [])], capture_of(data, "tick_000010") is not None and capture_of(data, "end") is not None),
            ("its expectation held: %s" % (data or {}).get("expect"), (data or {}).get("expect") == {"moved": True}),
            ("options replace the gym's values: ticks %s, seed %s, x %s, args %s" % ((over or {}).get("ticks"), (over or {}).get("seed"), ((over or {}).get("report") or {}).get("x"), ((over or {}).get("report") or {}).get("args")), (over or {}).get("ticks") == 20 and (over or {}).get("seed") == 3 and ((over or {}).get("report") or {}).get("x") == 20 and ((over or {}).get("report") or {}).get("args") == ["mode=solo", "x"]),
            ("the expectation now fails and tarragon exits %s: failed %s" % (over_code, (over or {}).get("failed")), over_code == 1 and (over or {}).get("failed") == ["moved"]),
            ("a gym by path, with --set of a string, a resource and a child's property: %s" % brief((by_path or {}).get("report"), 200), path_code == 0 and ((by_path or {}).get("report") or {}).get("label") == "typed" and ((by_path or {}).get("report") or {}).get("power") == 9 and ((by_path or {}).get("report") or {}).get("dot") == [0, 1, 0, 1]),
            ("--report and --expect are added to the gym's: %s" % (by_path or {}).get("expect"), (by_path or {}).get("expect") == {"moved": True, "green": True}),
            ("an unknown gym id is refused and the gyms are named (exit %s): %s" % (unknown_code, message_of(unknown)), unknown_code == 1 and "duel" in (message_of(unknown) or "")),
            ("tarragon mv of the scene rewrites the gym (exit %s)" % move_code, move_code == 0 and 'scene = "res://scenes/arena.tscn"' in h.read("gyms/duel.tres")),
            ("and the gym still runs: %s" % errors_of(after), after_code == 0 and ((after or {}).get("report") or {}).get("x") == 250),
        ],
    )


def check_queue(s):
    h = s.fresh("queue")
    ids = []
    for speed in (1, 2, 3, 4):
        run_id, _, _ = start(h, "arena.tscn", "--seconds", "3", "--set", "speed=%d" % speed, "--report", "x=x", "--as", "runner%d" % speed)
        ids.append(run_id)

    most_running, saw_queued = 0, False
    deadline = time.monotonic() + 120
    while time.monotonic() < deadline:
        _, listed, _ = h.tarragon("run", "list", "--all")
        states = {r.get("id"): r.get("state") for r in (listed or {}).get("runs", [])}
        mine = [states.get(i) for i in ids]
        most_running = max(most_running, mine.count("running"))
        saw_queued = saw_queued or "queued" in mine
        if all(state == "done" for state in mine):
            break
        time.sleep(0.1)
    results = [h.tarragon("run", "wait", run_id)[1] or {} for run_id in ids]
    xs = [(r.get("report") or {}).get("x") for r in results]

    run_id, _, _ = start(h, "arena.tscn", "--as", "alice")
    wait_live(h, run_id)
    stop_code, refused, _ = h.tarragon("run", "stop", run_id, "--as", "bob")
    input_code, input_refused, _ = h.tarragon("run", "input", run_id, json.dumps([{"tap": "jump"}]), "--as", "bob")
    still = status(h, run_id)
    read_value = h.tarragon("run", "eval", run_id, "label", "--as", "bob")[1] or {}
    force_code, forced, _ = h.tarragon("run", "stop", run_id, "--as", "bob", "--force")
    _, listed, _ = h.tarragon("run", "list")

    h.check(
        7,
        "runs queue past three at once, and a run answers to its owner",
        [
            ("four runs were started: %s" % ids, all(ids) and len(set(ids)) == 4),
            ("at most three ran at once (most seen: %d) and one waited" % most_running, most_running == 3 and saw_queued),
            ("each ended well with its own result, 180 ticks or a few more in real time: x = %s" % xs, all(isinstance(x, (int, float)) and 180 <= x / speed <= 195 for x, speed in zip(xs, (1, 2, 3, 4))) and all(r.get("ok") for r in results)),
            ("each result names its owner: %s" % [r.get("owner") for r in results], [r.get("owner") for r in results] == ["runner1", "runner2", "runner3", "runner4"]),
            ("bob cannot stop alice's run (exit %s): %s" % (stop_code, message_of(refused)), stop_code == 1 and "alice" in (message_of(refused) or "")),
            ("nor send it input (exit %s)" % input_code, input_code == 1 and "alice" in (message_of(input_refused) or "")),
            ("the run is still running, and bob may read from it: %s" % read_value.get("value"), still.get("state") == "running" and read_value.get("value") == "plain"),
            ("--force stops it (exit %s, reason %s)" % (force_code, (forced or {}).get("reason")), force_code == 0 and (forced or {}).get("reason") == "stopped"),
            ("no run is left: %s" % brief((listed or {}).get("runs")), (listed or {}).get("runs") == []),
        ],
    )


def check_live_reload(s):
    h = s.fresh("live", {"live.gd": LIVE_GD, "live.tscn": scene("live")})
    run_id, _, _ = start(h, "live.tscn")
    wait_live(h, run_id)
    marker_old = evaluate(h, run_id, "marker()")
    counter_before = evaluate(h, run_id, "counter")

    h.write("live.gd", LIVE_GD.replace('return "old"', 'return "new"').replace("return 1", "return 1000"))
    sync_code, _, _ = h.tarragon("sync")
    marker_new = evaluate(h, run_id, "marker()")
    time.sleep(0.5)
    counter_after = evaluate(h, run_id, "counter")

    power_before = evaluate(h, run_id, "tuning.power")
    h.write("strong.tres", STRONG_TRES.replace("power = 9", "power = 42"))
    h.tarragon("sync")
    power_after = evaluate(h, run_id, "tuning.power")

    h.write("live.gd", LIVE_GD.replace('return "old"', 'return "broken"').replace("func step() -> int:", "func step( -> int:"))
    broken_code, broken, _ = h.tarragon("sync")
    marker_broken = evaluate(h, run_id, "marker()")
    alive = status(h, run_id)

    h.write("live.gd", LIVE_GD.replace('return "old"', 'return "fixed"'))
    fixed_code, _, _ = h.tarragon("sync")
    marker_fixed = evaluate(h, run_id, "marker()")

    counter_late = evaluate(h, run_id, "counter")
    restart_code, restarted, _ = h.tarragon("run", "restart", run_id)
    counter_fresh = evaluate(h, run_id, "counter")
    _, stopped, _ = h.tarragon("run", "stop", run_id)
    reloads = (stopped or {}).get("reloads") or []

    def number(value):
        return value if isinstance(value, (int, float)) else -1

    h.check(
        8,
        "edits reach a live run after a sync, with its state kept",
        [
            ("the run answers: marker() is %r" % (marker_old,), marker_old == "old"),
            ("after an edit and a sync (exit %s) marker() is %r" % (sync_code, marker_new), sync_code == 0 and marker_new == "new"),
            ("the instance kept its state: counter %s before, %s after, now in steps of 1000" % (counter_before, counter_after), number(counter_before) > 0 and number(counter_after) > number(counter_before) + 1000),
            ("a changed .tres reaches the run: power %s, then %s" % (power_before, power_after), power_before == 9 and power_after == 42),
            ("a script with a parse error is reported (exit %s) and is not sent: marker() is still %r" % (broken_code, marker_broken), broken_code == 1 and marker_broken == "new"),
            ("the run is still running", alive.get("state") == "running"),
            ("the fixed script arrives (exit %s): %r" % (fixed_code, marker_fixed), fixed_code == 0 and marker_fixed == "fixed"),
            ("restart gives a fresh scene (exit %s): counter %s, then %s" % (restart_code, counter_late, counter_fresh), restart_code == 0 and (restarted or {}).get("ok") is True and 0 <= number(counter_fresh) < number(counter_late)),
            ("the result lists the reloads and the restart: %s, restarts %s" % (brief(reloads, 200), (stopped or {}).get("restarts")), len(reloads) >= 3 and (stopped or {}).get("restarts") == 1),
            ("the run logged no error: %s" % errors_of(stopped), (stopped or {}).get("error_count") == 0),
        ],
    )


def check_live_commands(s):
    h = s.fresh("commands")
    run_id, start_code, started = start(h, "arena.tscn")
    live = wait_live(h, run_id)
    _, listed, _ = h.tarragon("run", "list")
    shot_code, shot, _ = h.tarragon("run", "capture", run_id, "first look")
    auto_code, auto, _ = h.tarragon("run", "capture", run_id)
    x_first = evaluate(h, run_id, "x")
    time.sleep(0.3)
    x_later = evaluate(h, run_id, "x")
    vector = h.tarragon("run", "eval", run_id, "$Dot.position")[1] or {}
    bad_code, bad, _ = h.tarragon("run", "eval", run_id, "this is not ( an expression")
    input_code, sent, _ = h.tarragon("run", "input", run_id, json.dumps([{"tap": "jump"}, {"at": 3, "key": "A"}]))
    time.sleep(0.5)
    jumps = evaluate(h, run_id, "jump_physics_ticks.size()")
    keys = evaluate(h, run_id, "keys")
    stop_code, stopped, _ = h.tarragon("run", "stop", run_id)
    after_code, after, _ = h.tarragon("run", "eval", run_id, "x")
    done = status(h, run_id)
    none_code, none, _ = h.tarragon("run", "status", "r999-none")

    def is_png(path):
        try:
            return read_png(path or "")[0] > 0
        except (OSError, ValueError, zlib.error):
            return False

    h.check(
        9,
        "capture, eval and input act on a live run",
        [
            ("--detach returns at once with an id (exit %s): %s" % (start_code, brief(started, 160)), start_code == 0 and bool(run_id)),
            ("run list shows it running with its tick: %s" % brief((listed or {}).get("runs"), 200), [r.get("id") for r in (listed or {}).get("runs", [])] == [run_id] and live.get("tick", 0) > 0),
            ("capture with a name (exit %s): %s" % (shot_code, (shot or {}).get("path")), shot_code == 0 and is_png((shot or {}).get("path")) and "first look" in os.path.basename((shot or {}).get("path") or "")),
            ("capture without one (exit %s): %s" % (auto_code, (auto or {}).get("name")), auto_code == 0 and is_png((auto or {}).get("path"))),
            ("eval reads a value that moves with the game: x %s, then %s" % (x_first, x_later), isinstance(x_first, (int, float)) and isinstance(x_later, (int, float)) and x_later > x_first),
            ("eval gives a Vector2 as a list with its type: %s" % brief(vector), vector.get("type") == "Vector2" and isinstance(vector.get("value"), list) and len(vector.get("value")) == 2),
            ("an expression that does not parse is an error (exit %s): %s" % (bad_code, message_of(bad)), bad_code == 1 and bool(message_of(bad))),
            ("input is taken (exit %s): %s" % (input_code, brief(sent)), input_code == 0 and (sent or {}).get("events") == 3),
            ("the game saw the jump and the key: %s %s" % (jumps, keys), jumps == 1 and keys == ["A"]),
            ("stop returns the result (exit %s): reason %s, captures %s" % (stop_code, (stopped or {}).get("reason"), [c.get("name") for c in (stopped or {}).get("captures", [])]), stop_code == 0 and (stopped or {}).get("reason") == "stopped" and (stopped or {}).get("ok") is True and len((stopped or {}).get("captures", [])) >= 2),
            ("a command for a run that is over is refused (exit %s): %s" % (after_code, message_of(after)), after_code == 1 and "over" in (message_of(after) or "")),
            ("status of a finished run is its result", done.get("state") == "done" and done.get("reason") == "stopped"),
            ("an unknown id is a usage error (exit %s): %s" % (none_code, message_of(none)), none_code == 2),
        ],
    )


def check_user_dir(s):
    h = s.fresh("userdir", {"saver.gd": SAVER_GD, "saver.tscn": scene("saver")})
    real = os.path.join(os.environ.get("APPDATA", ""), "Godot", "app_userdata", h.name) if IS_WINDOWS else os.path.expanduser("~/.local/share/godot/app_userdata/" + h.name)
    code, data, _ = h.tarragon("run", "saver.tscn", "--frames", "5", "--report", "dir=user_dir")
    run_dir = (data or {}).get("dir") or ""
    reported = ((data or {}).get("report") or {}).get("dir") or ""
    saved = os.path.join(run_dir, "user", "save.txt")
    text = open(saved, encoding="utf-8").read() if os.path.isfile(saved) else None

    h.check(
        10,
        "a run writes user:// into its own folder",
        [
            ("the run exits 0: %s" % errors_of(data), code == 0),
            ("user:// was %s" % reported, os.path.normcase(os.path.normpath(reported)) == os.path.normcase(os.path.normpath(os.path.join(run_dir, "user")))),
            ("the file the game saved is in the run's folder: %r" % text, text == "saved by the run"),
            ("the project's real user folder has no such file: %s" % real, not os.path.exists(os.path.join(real, "save.txt"))),
            ("the run's folder is under .godot/tarragon/runs", os.path.normcase(os.path.normpath(run_dir)).startswith(os.path.normcase(os.path.join(h.project, ".godot", "tarragon", "runs")))),
        ],
    )


def check_tests(s):
    h = s.fresh(
        "tests",
        {
            "tests/test_math.gd": TEST_MATH_GD,
            "tests/arena_cases.gd": ARENA_CASES_GD,
            "tests/test_node.gd": TEST_NODE_GD,
            "tests/helper.gd": "extends RefCounted\n",
            "slow/test_wait.gd": TEST_WAIT_GD,
            "slow/test_spin.gd": TEST_SPIN_GD,
        },
    )
    first_code, first, first_seconds = h.tarragon("test")
    first = first or {}
    failures = {f.get("case"): f for f in first.get("failures", [])}
    assert_line = line_of(TEST_MATH_GD, "math is broken")
    host = first.get("host") or {}

    second_code, second, second_seconds = h.tarragon("test", "tests/test_node.gd")
    second = second or {}

    case_code, by_case, _ = h.tarragon("test", "tests/test_math.gd", "--case", "add")

    fixed = TEST_MATH_GD.replace("assert(1 + 1 == 3", "assert(1 + 1 == 2").replace("return false", "return true")
    h.write("tests/test_math.gd", fixed)
    third_code, third, _ = h.tarragon("test", "tests/test_math.gd")
    third = third or {}

    h.write("tests/test_math.gd", fixed.replace("func test_add() -> void:", "func test_add( -> void:"))
    parse_code, parse, _ = h.tarragon("test")
    parse = parse or {}
    h.write("tests/test_math.gd", fixed)

    h.write("game.gd", GAME_GD + "var lives := 3\n")
    fourth_code, fourth, fourth_seconds = h.tarragon("test")
    fourth = fourth or {}

    wait_code, waited, _ = h.tarragon("test", "slow/test_wait.gd", "--case-timeout", "1")
    waited = waited or {}
    spin_code, spun, spin_seconds = h.tarragon("test", "slow/test_spin.gd", "--timeout", "4", timeout=120)
    spun = spun or {}
    last_code, last, _ = h.tarragon("test", "tests/test_node.gd")
    last = last or {}
    fresh_code, fresh, _ = h.tarragon("test", "tests/test_node.gd", "--fresh")
    fresh = fresh or {}

    def pid(data):
        return (data.get("host") or {}).get("pid")

    h.check(
        11,
        "tarragon test runs cases in a host process that stays up",
        [
            ("tarragon test exits 1 with 7 cases in 3 files, 5 passed: %s" % brief({k: first.get(k) for k in ("ok", "files", "cases", "passed", "failed")}), first_code == 1 and first.get("cases") == 7 and first.get("files") == 3 and first.get("passed") == 5 and first.get("failed") == 2),
            ("the failed assert has its message and file:line %d: %s" % (assert_line, brief({k: failures.get("test_fail", {}).get(k) for k in ("message", "at")})), "math is broken" in (failures.get("test_fail", {}).get("message") or "") and failures.get("test_fail", {}).get("at") == "res://tests/test_math.gd:%d" % assert_line),
            ("a case that returns false fails: %s" % (failures.get("test_false", {}).get("message"),), "test_false" in failures),
            ("a file that is not named like a test is left alone: %s" % [x.get("file") for x in first.get("suites", [])], "res://tests/helper.gd" not in [x.get("file") for x in first.get("suites", [])]),
            ("the first call started the host (%.1f s): %s" % (first_seconds, brief(host)), host.get("started") is True and bool(host.get("pid"))),
            ("the second call used the same process (%.1f s)" % second_seconds, second_code == 0 and second.get("ok") is True and pid(second) == pid(first) and (second.get("host") or {}).get("started") is False),
            ("--case runs the cases with that text: %s" % brief({k: (by_case or {}).get(k) for k in ("cases", "passed")}), case_code == 0 and (by_case or {}).get("cases") == 1),
            ("an edited test is picked up by the same process: %s" % brief({k: third.get(k) for k in ("ok", "cases", "passed")}), third_code == 0 and third.get("passed") == 5 and pid(third) == pid(first)),
            ("a test file with a parse error fails with its line and the others still run: %s" % brief([(f.get("file"), f.get("at")) for f in parse.get("failures", [])]), parse_code == 1 and parse.get("failed") == 1 and parse.get("passed") == 2 and (parse.get("failures") or [{}])[0].get("file") == "res://tests/test_math.gd"),
            ("a change to an autoload script starts a new host (%.1f s): %s" % (fourth_seconds, brief(fourth.get("host"))), fourth_code == 0 and fourth.get("passed") == 7 and pid(fourth) not in (None, pid(first)) and (fourth.get("host") or {}).get("started") is True),
            ("a case that waits too long is failed and the host stays: %s" % brief([(f.get("case"), f.get("message")) for f in waited.get("failures", [])]), wait_code == 1 and "did not finish" in ((waited.get("failures") or [{}])[0].get("message") or "") and pid(waited) == pid(fourth)),
            ("a case that never returns control: exit %s after %.1f s, and the case is named: %s" % (spin_code, spin_seconds, spun.get("current")), spin_code == 4 and "test_spin" in (spun.get("current") or "") and spin_seconds < 30),
            ("the next call gets a new host and passes", last_code == 0 and last.get("ok") is True and pid(last) not in (None, pid(fourth))),
            ("--fresh replaces the host", fresh_code == 0 and pid(fresh) not in (None, pid(last))),
        ],
    )


def check_two_projects(s):
    """Two games at once: each project has an owner of its own, and neither sees the other."""
    a = s.fresh("game_a")
    s.current = None  # Both owners stay up; both are stopped below.
    b = s.fresh("game_b")
    try:
        _, status_a, _ = a.tarragon("status")
        _, status_b, _ = b.tarragon("status")
        id_a, _, _ = start(a, "arena.tscn", "--set", "label=game a")
        id_b, _, _ = start(b, "arena.tscn", "--set", "label=game b")
        live_a, live_b = wait_live(a, id_a), wait_live(b, id_b)
        waiting = [h.tarragon_async("run", "arena.tscn", "--frames", "300", "--set", "speed=%d" % speed, "--report", "x=x") for h, speed in ((a, 2), (b, 3))]
        b.write("arena.gd", ARENA_GD.replace('var label := "plain"', 'var label := "edited"'))
        sync_code, synced, _ = b.tarragon("sync")
        outputs = [json.loads(p.communicate(timeout=300)[0].decode("utf-8", "replace") or "{}") for p in waiting]
        label_a, label_b = evaluate(a, id_a, "label"), evaluate(b, id_b, "label")
        _, runs_a, _ = a.tarragon("run", "list")
        _, runs_b, _ = b.tarragon("run", "list")
        cross_code, cross, _ = a.tarragon("run", "status", id_b)
        a.tarragon("run", "stop", id_a)
        b.tarragon("run", "stop", id_b)

        a.check(
            15,
            "two projects are worked on at the same time",
            [
                ("each project has its own owner process: pids %s and %s" % ((status_a or {}).get("pid"), (status_b or {}).get("pid")), bool((status_a or {}).get("pid")) and (status_a or {}).get("pid") != (status_b or {}).get("pid")),
                ("a game of each runs at the same time: pids %s and %s" % (live_a.get("pid"), live_b.get("pid")), live_a.get("state") == "running" and live_b.get("state") == "running" and live_a.get("pid") != live_b.get("pid")),
                ("each answers for itself: %r and %r" % (label_a, label_b), label_a == "game a" and label_b == "game b"),
                ("runs started together in both finish with their own results: %s" % [(o.get("report") or {}).get("x") for o in outputs], [(o.get("report") or {}).get("x") for o in outputs] == [600, 900]),
                ("a sync in one project (exit %s) lists its change" % sync_code, sync_code == 0 and "res://arena.gd" in json.dumps(synced)),
                ("each owner lists only its own run", [r.get("id") for r in (runs_a or {}).get("runs", [])] == [id_a] and [r.get("id") for r in (runs_b or {}).get("runs", [])] == [id_b]),
                ("one project's run is unknown to the other's owner (exit %s)" % cross_code, cross_code == 2 or id_a == id_b),
            ],
        )
    finally:
        a.tarragon("stop", "--force")
        b.tarragon("stop", "--force")
        s.current = None


TOOLS = [
    "tarragon_run",
    "tarragon_run_list",
    "tarragon_run_status",
    "tarragon_run_wait",
    "tarragon_run_stop",
    "tarragon_run_restart",
    "tarragon_run_input",
    "tarragon_run_capture",
    "tarragon_run_eval",
    "tarragon_gym_list",
    "tarragon_test",
]


def check_mcp(s):
    h = s.fresh("mcp", {"gyms/duel.tres": DUEL_TRES, "tests/test_node.gd": TEST_NODE_GD})
    a = Client(h.client, h.engine, h.project, True)
    b = Client(h.client, h.engine, h.project, True)
    try:
        listed = a.request("tools/list")
        names = [t.get("name") for t in (listed.get("result") or {}).get("tools", [])]
        ran = structured(a.call("tarragon_run", {"target": "res://arena.tscn", "frames": 10, "set": {"speed": 3, "label": "mcp"}, "report": {"x": "x", "label": "ready_label"}, "input": [{"at": 2, "tap": "jump"}], "expect": {"jumped": "jump_physics_ticks == [2]"}}))
        gyms = structured(a.call("tarragon_gym_list"))
        gym_run = structured(b.call("tarragon_run", {"target": "duel"}))
        detached = structured(a.call("tarragon_run", {"target": "res://arena.tscn", "detach": True}))
        run_id = detached.get("id")
        wait_live(h, run_id)
        runs = structured(b.call("tarragon_run_list"))
        value = structured(b.call("tarragon_run_eval", {"id": run_id, "expression": "label"}))
        shot = structured(a.call("tarragon_run_capture", {"id": run_id, "name": "mcp"}))
        other = b.call("tarragon_run_stop", {"id": run_id})
        cli_code, cli_refused, _ = h.tarragon("run", "stop", run_id)
        sent = structured(a.call("tarragon_run_input", {"id": run_id, "events": [{"tap": "jump"}]}))
        restarted = structured(a.call("tarragon_run_restart", {"id": run_id}))
        state = structured(a.call("tarragon_run_status", {"id": run_id}))
        stopped = structured(a.call("tarragon_run_stop", {"id": run_id}))
        waited = structured(a.call("tarragon_run_wait", {"id": run_id}))
        tested = structured(a.call("tarragon_test", {"paths": ["res://tests"]}))
        owner = (runs.get("runs") or [{}])[0].get("owner") or ""
        other_text = json.dumps(other)

        h.check(
            12,
            "each command is an MCP tool",
            [
                ("tools/list has the stage 4 tools: missing %s" % [n for n in TOOLS if n not in names], all(n in names for n in TOOLS)),
                ("tarragon_run returns the result: %s" % brief({k: ran.get(k) for k in ("ok", "reason", "ticks", "report", "expect")}, 200), ran.get("ok") is True and ran.get("report") == {"x": 30, "label": "mcp"} and ran.get("expect") == {"jumped": True}),
                ("tarragon_gym_list lists the gym", [g.get("id") for g in gyms.get("gyms", [])] == ["duel"]),
                ("another client runs the gym: x %s" % (gym_run.get("report") or {}).get("x"), gym_run.get("ok") is True and (gym_run.get("report") or {}).get("x") == 250),
                ("a detached run belongs to its connection: owner %r" % owner, bool(run_id) and owner.startswith("mcp:")),
                ("another client may read it: %s" % value.get("value"), value.get("value") == "plain"),
                ("tarragon_run_capture gives a file: %s" % shot.get("path"), os.path.isfile(shot.get("path") or "")),
                ("another MCP client cannot stop it: %s" % other_text[:160], "belongs to" in other_text),
                ("nor can the command line (exit %s)" % cli_code, cli_code == 1 and "belongs to" in (message_of(cli_refused) or "")),
                ("its owner sends input and restarts it: %s %s" % (brief(sent), brief(restarted)), sent.get("ok") is True and restarted.get("ok") is True),
                ("tarragon_run_status shows it running", state.get("state") == "running"),
                ("its owner stops it: reason %s" % stopped.get("reason"), stopped.get("reason") == "stopped"),
                ("tarragon_run_wait on a finished run gives its result", waited.get("reason") == "stopped"),
                ("tarragon_test runs the tests: %s" % brief({k: tested.get(k) for k in ("ok", "cases", "passed")}), tested.get("ok") is True and tested.get("passed") == 1),
            ],
        )
    finally:
        codes = [a.close(), b.close()]
    if codes != [0, 0]:
        raise RuntimeError("the MCP bridges exited with %s" % codes)


def check_window(s):
    h = s.fresh("window", {"tests/test_node.gd": TEST_NODE_GD}, sync=False)
    gui, state = start_window(h)
    try:
        h.tarragon("sync")
        code, data, seconds = h.tarragon("run", "arena.tscn", "--frames", "30", "--report", "x=x", "--input", json.dumps([{"at": 3, "tap": "jump"}]), "--report", "jumps=jump_physics_ticks")
        png = None
        try:
            png = read_png(capture_of(data, "end") or "")
        except (OSError, ValueError, zlib.error):
            pass
        run_id, _, _ = start(h, "arena.tscn")
        live = wait_live(h, run_id)
        value = evaluate(h, run_id, "label")
        _, stopped, _ = h.tarragon("run", "stop", run_id)
        test_code, tested, _ = h.tarragon("test")
        _, state_end, _ = h.tarragon("status")

        h.check(
            13,
            "with an editor window as the owner, runs and tests behave the same",
            [
                ("the window is the owner: %s" % state.get("mode"), state.get("mode") == "gui"),
                ("a run exits 0 in %.1f s: %s" % (seconds, brief((data or {}).get("report"))), code == 0 and (data or {}).get("report") == {"x": 60, "jumps": [3]}),
                ("its capture has the scene's picture", png is not None and near(pixel(png, 0.25, 0.1), (255, 0, 0)) and near(pixel(png, 0.75, 0.1), (0, 0, 255))),
                ("a detached run answers and stops: %r, %s" % (value, (stopped or {}).get("reason")), live.get("state") == "running" and value == "plain" and (stopped or {}).get("reason") == "stopped"),
                ("tarragon test passes (exit %s): %s" % (test_code, brief({k: (tested or {}).get(k) for k in ("ok", "cases", "passed")})), test_code == 0 and (tested or {}).get("passed") == 1),
                ("no dialog is open: %s" % (state_end or {}).get("dialogs"), (state_end or {}).get("dialogs") == []),
            ],
        )
    finally:
        h.tarragon("stop", "--force")
        s.current = None
        try:
            gui.wait(timeout=60)
        except subprocess.TimeoutExpired:
            gui.kill()


def run_port(engine, client, source, test_path, stock_script):
    """On a copy: a hidden run of the main scene, and tarragon test against the stock command."""
    work = tempfile.mkdtemp(prefix="tarragon-port4-")
    project = os.path.join(work, "project")
    print("Copying %s (without .git) ..." % source)
    shutil.copytree(source, project, ignore=shutil.ignore_patterns(".git", "tarragon"))
    h = Harness(engine, client, project)
    passed = True
    try:
        sync_code, _, sync_seconds = h.tarragon("sync", "--timeout-ms", "3600000", timeout=3700)
        print("[INFO] %s: sync exit %s in %.1f s" % (os.path.basename(source), sync_code, sync_seconds))
        _, stat, _ = h.tarragon("call", "settings.get", json.dumps({"name": "application/run/main_scene"}))
        main_scene = (stat or {}).get("value")
        if not main_scene:
            for line in open(os.path.join(project, "project.godot"), encoding="utf-8", errors="replace"):
                if line.startswith("run/main_scene="):
                    main_scene = line.split("=", 1)[1].strip().strip('"')
        before = snapshot(project)

        code, data, seconds = h.tarragon("run", main_scene, "--seconds", "3", "--timeout", "300", "--capture", "60", timeout=900)
        data = data or {}
        png, shades = None, 0
        try:
            png = read_png(capture_of(data, "end") or "")
            shades = colours(png)
        except (OSError, ValueError, zlib.error) as error:
            print("      (the capture could not be read: %s)" % error)
        print("      tarragon run %s --seconds 3: exit %s in %.1f s wall, reason %s, ticks %s, %s errors, %s frames drawn" % (main_scene, code, seconds, data.get("reason"), data.get("ticks"), data.get("error_count"), data.get("frames_drawn")))
        for error in data.get("errors", [])[:10]:
            print("        %s %s:%s %s (x%s)" % (error.get("type"), error.get("file"), error.get("line"), (error.get("message") or "")[:160], error.get("count")))
        print("      capture %s: %s, %d colours in a sample" % (capture_of(data, "end"), png[:2] if png else None, shades))
        picture = data.get("reason") == "frames" and png is not None and shades > 8
        print("[%s] a hidden run of the main scene gives a capture with a picture in it" % ("PASS" if picture else "FAIL"))
        passed = passed and picture
        if png:
            kept = os.path.join(tempfile.gettempdir(), "tarragon-port4-capture.png")
            shutil.copyfile(capture_of(data, "end"), kept)
            print("      kept a copy of the capture at %s" % kept)

        if os.path.exists(os.path.join(project, test_path)):
            cold_code, cold, cold_seconds = h.tarragon("test", test_path, "--timeout", "900", timeout=1000)
            warm_code, warm, warm_seconds = h.tarragon("test", test_path, "--timeout", "900", timeout=1000)
            cold, warm = cold or {}, warm or {}
            for label, test_code, result, took in (("cold", cold_code, cold, cold_seconds), ("warm", warm_code, warm, warm_seconds)):
                print("      tarragon test %s (%s): exit %s in %.1f s wall, %.1f s in the cases; %s files, %s cases, %s passed, %s failed, %s skipped" % (test_path, label, test_code, took, result.get("seconds") or -1, result.get("files"), result.get("cases"), result.get("passed"), result.get("failed"), len(result.get("skipped", []))))
            for failure in warm.get("failures", [])[:15]:
                print("        failed %s %s: %s (%s)" % (failure.get("file"), failure.get("case"), (failure.get("message") or "")[:160], failure.get("at")))
            for skipped in warm.get("skipped", [])[:15]:
                print("        skipped %s: %s" % (skipped.get("file"), skipped.get("reason")))
            same_host = (cold.get("host") or {}).get("pid") == (warm.get("host") or {}).get("pid") and (warm.get("host") or {}).get("started") is False
            ran = (warm.get("cases") or 0) > 0 and same_host
            print("[%s] tarragon test ran the suites twice in one host process" % ("PASS" if ran else "FAIL"))
            passed = passed and ran

            if stock_script and os.path.exists(os.path.join(project, stock_script)):
                # The stock command, pointed at a scratch user:// so that it cannot
                # reach the game's real saves.
                scratch = os.path.join(work, "stock-user")
                os.makedirs(scratch)
                started = time.monotonic()
                stock = subprocess.run([engine, "--headless", "--path", project, "--tarragon-user-dir", scratch, "--script", "res://" + stock_script], capture_output=True, timeout=1800)
                stock_seconds = time.monotonic() - started
                tail = stock.stdout.decode("utf-8", "replace").strip().split("\n")[-3:]
                print("      stock command (--headless --script res://%s): exit %s in %.1f s; last lines: %s" % (stock_script, stock.returncode, stock_seconds, [line.strip()[:120] for line in tail]))

        added, removed, changed = snapshot_diff(before, snapshot(project))
        untouched = not added and not removed and not changed
        print("[%s] the run and the tests changed no file outside .godot: +%d -%d ~%d %s" % ("PASS" if untouched else "FAIL", len(added), len(removed), len(changed), (added + removed + changed)[:10]))
        passed = passed and untouched
        return passed
    finally:
        h.tarragon("stop", "--force")
        remove_tree(work)


CHECKS = [
    (1, check_hidden),
    (2, check_deterministic),
    (3, check_input),
    (4, check_endings),
    (5, check_script_error),
    (6, check_gym),
    (7, check_queue),
    (8, check_live_reload),
    (9, check_live_commands),
    (10, check_user_dir),
    (11, check_tests),
    (12, check_mcp),
    (13, check_window),
    (15, check_two_projects),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    parser.add_argument("--skip-gui", action="store_true", help="skip the check that opens an editor window")
    parser.add_argument("--only", help="comma-separated numbers of the checks to run")
    parser.add_argument("--keep", action="store_true", help="keep the temporary projects")
    parser.add_argument("--port", metavar="PROJECT", help="also run the porting check on a copy of this project")
    parser.add_argument("--port-only", action="store_true")
    parser.add_argument("--port-tests", default="tests/cases", help="folder of the project's tests for tarragon test (default: tests/cases)")
    parser.add_argument("--port-stock", default="tests/run_headless.gd", help="the project's own test runner script, timed for comparison")
    args = parser.parse_args()

    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    print("engine: %s\nclient: %s" % (args.engine, args.tarragon))
    only = {int(n) for n in args.only.split(",")} if args.only else None

    failed = False
    if not args.port_only:
        work = tempfile.mkdtemp(prefix="tarragon-stage4-")
        print("projects: %s\n" % work)
        suite = Suite(args.engine, args.tarragon, work, args.keep)
        try:
            for number, function in CHECKS:
                if only and number not in only:
                    continue
                if number == 13 and args.skip_gui:
                    print("[SKIP] 13. editor window check (--skip-gui)")
                    continue
                try:
                    function(suite)
                except Exception as error:  # A check that cannot finish is a failed check.
                    suite.results.append((number, function.__name__, False))
                    print("[FAIL] %d. %s raised %s: %s" % (number, function.__name__, type(error).__name__, error))
        finally:
            suite.close()
            if args.keep:
                print("kept %s" % work)
            else:
                remove_tree(work)
        failed = any(not passed for _, _, passed in suite.results)
        print("\n%d of %d checks passed" % (sum(1 for r in suite.results if r[2]), len(suite.results)))

    if args.port and not run_port(args.engine, args.tarragon, args.port, args.port_tests, args.port_stock):
        failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
