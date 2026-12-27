#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 4b.

Films, the play API, the verbs of a game, recordings and picture comparison.
Each check gets its own small project with its own owner.

    python modules/tarragon/tests/stage4b_test.py
    python modules/tarragon/tests/stage4b_test.py --only 1,3

Exit code 0 when every check that ran passed.
"""

import argparse
import json
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import default_binary, is_client, is_engine  # noqa: E402
from mcp_test import Client, structured  # noqa: E402
from stage4_test import PROJECT_GODOT, Suite, brief, errors_of, message_of, read_png, remove_tree, start, wait_live  # noqa: E402

ACTIONS = "".join('%s={\n"deadzone": 0.2,\n"events": []\n}\n' % name for name in ("move_left", "move_right", "move_up", "move_down"))
PROJECT = PROJECT_GODOT % "tarragon-stage4b" + ACTIONS + '\n[tarragon]\n\nplay/driver="res://verbs.gd"\n'

# A white bar whose place says which tick a picture is of, and buttons.
STAGE_GD = """extends Control

@export var speed := 1.0
var ticks := 0
var x := 0.0
var luck := 0
var jumps: Array = []
var fire: Array = []
var sticks: Array = []
var pressed: Array = []


func _ready() -> void:
	luck = randi() % 100000
	for button: Button in [$Go, $Covered, $Off, $Away]:
		button.pressed.connect(func() -> void: pressed.append([button.name, ticks]))


func _physics_process(_delta: float) -> void:
	ticks += 1
	x += speed + (2.0 if Input.is_action_pressed("fire") else 0.0)
	$Bar.position.x = (ticks % 160) / 160.0 * size.x
	$Bar.size = Vector2(size.x / 160.0, size.y)
	if Input.is_action_just_pressed("jump"):
		jumps.append(ticks)
	if Input.is_action_pressed("fire"):
		fire.append(ticks)
	var stick := Vector2(Input.get_action_strength("move_right") - Input.get_action_strength("move_left"), Input.get_action_strength("move_down") - Input.get_action_strength("move_up"))
	if stick != Vector2.ZERO:
		sticks.append([ticks, stick.x, stick.y])
"""

STAGE_TSCN = """[gd_scene format=3]

[ext_resource type="Script" path="res://stage.gd" id="1"]

[node name="Stage" type="Control"]
layout_mode = 3
anchors_preset = 15
anchor_right = 1.0
anchor_bottom = 1.0
script = ExtResource("1")

[node name="Back" type="ColorRect" parent="."]
anchor_right = 1.0
anchor_bottom = 1.0
mouse_filter = 2
color = Color(0.2, 0.4, 0.2, 1)

[node name="Bar" type="ColorRect" parent="."]
mouse_filter = 2

[node name="Go" type="Button" parent="."]
offset_left = 10.0
offset_top = 60.0
offset_right = 90.0
offset_bottom = 90.0
text = "Go"

[node name="Covered" type="Button" parent="."]
offset_left = 110.0
offset_top = 60.0
offset_right = 190.0
offset_bottom = 90.0
text = "Covered"

[node name="Cover" type="ColorRect" parent="."]
offset_left = 100.0
offset_top = 50.0
offset_right = 200.0
offset_bottom = 100.0
color = Color(0.5, 0, 0, 1)

[node name="Off" type="Button" parent="."]
offset_left = 210.0
offset_top = 60.0
offset_right = 290.0
offset_bottom = 90.0
disabled = true
text = "Off"

[node name="Away" type="Button" parent="."]
visible = false
offset_left = 10.0
offset_top = 110.0
offset_right = 90.0
offset_bottom = 140.0
text = "Away"
"""

VERBS_GD = """extends TarragonPlayDriver

var total := 0


## Adds points to the score.
## Returns the new total.
func add(points: int, twice := false) -> int:
	total += points * (2 if twice else 1)
	return total


## Lets the game run on, then says how far it got.
func run_on(ticks: int) -> int:
	await play.ticks(ticks)
	return play.scene.ticks


func _hidden_helper() -> void:
	pass
"""

DRIVE_GD = """extends RefCounted


func play(play: TarragonPlay) -> void:
	var stage = play.scene
	await play.ticks(5)
	var at := play.tick
	play.tap("jump")
	await play.ticks(4)
	play.check("tap", stage.jumps == [at + 1], str(stage.jumps, " after ", at))

	at = play.tick
	play.hold("fire", 3)
	await play.ticks(6)
	play.check("hold", stage.fire == [at + 1, at + 2, at + 3], str(stage.fire, " after ", at))

	at = play.tick
	play.stick("move", Vector2(0.5, -1.0), 2)
	await play.ticks(5)
	play.check("stick", stage.sticks == [[at + 1, 0.5, -1.0], [at + 2, 0.5, -1.0]], str(stage.sticks, " after ", at))

	at = play.tick
	play.hold("fire")
	await play.ticks(2)
	play.release("fire")
	await play.ticks(3)
	play.check("release", stage.fire.slice(3) == [at + 1, at + 2], str(stage.fire, " after ", at))

	play.note("went", await play.click("Go"))
	play.note("node", await play.click(stage.get_node("Go")))
	play.note("pressed", stage.pressed)
	play.note("covered", await play.click("Covered", 10))
	play.note("off", await play.click("Off", 10))
	play.note("hidden", await play.click(stage.get_node("Away"), 10))
	play.note("missing", await play.click("Nowhere", 10))
	play.note("pressed after", stage.pressed.size())
	play.note("until", await play.until(func() -> bool: return stage.ticks >= 120))
	play.note("until late", await play.until(func() -> bool: return false, 5))
	play.note("shot", await play.shot("look"))
"""

VERB_DRIVE_GD = """extends RefCounted


func play(play: TarragonPlay) -> void:
	play.note("add", play.game.add(4, true))
	var before: int = play.tick
	play.note("ran", await play.game.run_on(7) - before)
"""

TEST_PLAY_GD = """extends RefCounted

var stage: Node


func before_each(play: TarragonPlay) -> void:
	stage = load("res://stage.tscn").instantiate()
	play.tree.root.add_child(stage)


func after_each() -> void:
	stage.queue_free()


func test_good(play: TarragonPlay) -> void:
	var film := play.film("walk", {"every": 2, "label": func() -> String: return "x=%d" % stage.x})
	await play.expect(func() -> bool: return stage.ticks >= 10, 60, "it runs")
	film.stop()
	play.note("ticks", stage.ticks)
	play.check("still small", stage.ticks < 60)


func test_bad(play: TarragonPlay) -> void:
	await play.expect(func() -> bool: return stage.ticks < 0, 5, "time runs backwards")


func test_plain() -> bool:
	return stage != null
"""

TEST_LATE_GD = """extends RefCounted


func test_late() -> bool:
	return Helper.seven() == 7
"""

TEST_QUIET_GD = """extends RefCounted


func test_input(play: TarragonPlay) -> void:
	var stage: Node = load("res://stage.tscn").instantiate()
	play.tree.root.add_child(stage)
	await play.ticks(2)
	play.hold("fire")
	await play.ticks(5)
	play.check("fire arrives without a renderer", stage.fire.size() == 5, str(stage.fire))
	stage.queue_free()


func test_released() -> bool:
	await Engine.get_main_loop().process_frame
	await Engine.get_main_loop().process_frame
	return not Input.is_action_pressed("fire")
"""

RECORD_GD = """extends RefCounted


func play(play: TarragonPlay) -> void:
	for i in 4:
		play.hold("fire", 5 + i)
		await play.ticks(20)
	play.tap("jump")
	play.key("K")
	play.mouse_move(Vector2(50, 75))
	await play.ticks(30)
"""

FILES = {
    "project.godot": PROJECT,
    "stage.gd": STAGE_GD,
    "stage.tscn": STAGE_TSCN,
    "verbs.gd": VERBS_GD,
    "drive.gd": DRIVE_GD,
    "verb_drive.gd": VERB_DRIVE_GD,
    "record.gd": RECORD_GD,
    "tests/test_play.gd": TEST_PLAY_GD,
    "tests/quiet/test_quiet.gd": TEST_QUIET_GD,
    "helper.gd": "extends RefCounted\n",
}


def read_webp(path):
    """(width, height, [milliseconds of each frame]) of an animated WebP."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:4] != b"RIFF" or data[8:12] != b"WEBP":
        raise ValueError("not a WebP")
    position, size, durations = 12, (0, 0), []
    while position + 8 <= len(data):
        kind, length = struct.unpack("<4sI", data[position : position + 8])
        body = data[position + 8 : position + 8 + length]
        if kind == b"VP8X":
            size = tuple(int.from_bytes(body[i : i + 3], "little") + 1 for i in (4, 7))
        elif kind == b"ANMF":
            durations.append(int.from_bytes(body[12:15], "little"))
        position += 8 + length + (length & 1)
    return size[0], size[1], durations


def bar_at(png, left, top, width, height):
    """Where in a cell the white bar is, as a fraction of its width."""
    _, _, channels, rows = png
    row = rows[top + height - 8]
    # The bar is narrower than a pixel or two, so its brightness gives its centre.
    weight, total = 0.0, 0.0
    for x in range(width):
        light = max(0, row[(left + x) * channels] - 60)
        weight += light * (x + 0.5)
        total += light
    return weight / total / width if total else -1.0


def film_of(data):
    films = (data or {}).get("films") or [{}]
    return films[0]


def check_film(s):
    h = s.fresh("film", FILES)
    common = ["stage.tscn", "--frames", "125", "--resolution", "1280x720", "--no-capture-end"]
    plain, filmed = [], []
    data = None
    h.tarragon("run", *common)  # Compiles shaders.
    for _ in range(3):
        plain.append((h.tarragon("run", *common)[1] or {}).get("seconds", 0))
        code, data, _ = h.tarragon("run", *common, "--film", "1-120/4", "--label", "ticks * 10")
        filmed.append((data or {}).get("seconds", 0))
    film = film_of(data)
    ticks = list(range(1, 121, 4))
    sheets = film.get("sheets") or []
    png = read_png(sheets[0]) if sheets else (0, 0, 3, [])
    off = []
    if sheets:
        for i, tick in enumerate(ticks):
            found = bar_at(png, (i % 5) * 400, (i // 5) * 225, 400, 225)
            if abs(found - (tick + 0.5) / 160.0) > 0.004:
                off.append((tick, round(found * 160 - 0.5, 2)))
    # A label is white text on a strip that is darker than the picture.
    strip = [max(png[3][y][x * png[2] : x * png[2] + 3]) for y in range(2, 14) for x in range(4, 60)] if sheets else [0]

    # Only the filmed ticks are drawn, and the pictures stay the same.
    _, sparse, _ = h.tarragon("run", *common, "--film", "1-120/4", "--label", "ticks * 10", "--draw", "filmed")
    sparse_png = read_png((film_of(sparse).get("sheets") or [""])[0]) if film_of(sparse).get("sheets") else None
    _, crop, _ = h.tarragon("run", *common, "--film-while", "ticks > 20 and ticks < 31", "--film", "/5", "--crop", "Go", "--film-size", "100x60")
    print("    seconds inside the game for 125 ticks at 1280x720: unfilmed %s, filmed %s, best %.2f and %.2f" % (plain, filmed, min(plain), min(filmed)))
    print("    with --draw filmed: %s s, %s frames drawn" % ((sparse or {}).get("seconds"), (sparse or {}).get("frames_drawn")))
    h.check(
        1,
        "a film is one sheet with the right ticks and labels",
        [
            ("the run is ok: %s" % brief(errors_of(data)), code == 0 and data.get("ok")),
            ("it filmed ticks 1 to 117, every 4th: %s" % film.get("ticks"), film.get("ticks") == ticks),
            ("one sheet of 5 by 6 cells of 400x225: %s" % (png[:2],), len(sheets) == 1 and png[:2] == (2000, 1350)),
            ("each cell shows its tick (the wrong ones: %s)" % off[:5], bool(sheets) and not off),
            ("the label is there: brightest %d, darkest %d" % (max(strip), min(strip)), max(strip) > 200 and min(strip) < 60),
            ("--draw filmed draws the filmed ticks only: %s frames" % (sparse or {}).get("frames_drawn"), 0 < (sparse or {}).get("frames_drawn", 0) < 60),
            ("and gives the same sheet", sparse_png is not None and sparse_png == png),
            ("--film-while and --crop: %s %s" % (film_of(crop).get("ticks"), errors_of(crop)), film_of(crop).get("ticks") == [21, 26]),
            ("filming and saving 30 frames adds under half a second: %.2f to %.2f s" % (min(plain), min(filmed)), min(filmed) < min(plain) + 0.5),
        ],
    )


def check_video(s):
    h = s.fresh("video", FILES)
    code, data, _ = h.tarragon("run", "stage.tscn", "--frames", "70", "--film", "10-68/2", "--film-size", "320x180", "--video", "--no-capture-end")
    film = film_of(data)
    width, height, durations = read_webp(film["video"]) if film.get("video") else (0, 0, [])
    if film.get("video"):
        print("    %s, %d bytes" % (film["video"], os.path.getsize(film["video"])))
        s.video = film["video"]
    h.check(
        2,
        "the video has the film's frames and its timing",
        [
            ("the run is ok: %s" % brief(errors_of(data)), code == 0),
            ("320x180: %sx%s" % (width, height), (width, height) == (320, 180)),
            ("30 frames: %d" % len(durations), len(durations) == 30),
            ("each 2 ticks long, one second in all: %d ms, %s" % (sum(durations), sorted(set(durations))), abs(sum(durations) - 1000) <= 2 and set(durations) <= {33, 34}),
        ],
    )


def check_input(s):
    h = s.fresh("input", FILES)
    code, data, _ = h.tarragon("run", "stage.tscn", "--play", "drive.gd", "--no-capture-end")
    data = data or {}
    checks = {c["name"]: c for c in data.get("checks", [])}
    notes = data.get("notes", {})

    def why(name):
        return checks.get(name, {}).get("detail", "nothing")

    lines = [("%s arrived on its tick: %s" % (name, why(name)), checks.get(name, {}).get("ok") is True) for name in ("tap", "hold", "stick", "release")]
    names = [p[0] for p in notes.get("pressed", [])]
    hidden = next((c for name, c in checks.items() if "Away" in name), {})
    h.check(
        3,
        "input arrives on its tick, and a click that cannot land says why",
        lines
        + [
            ("the run ended with the script: %s %s" % (data.get("reason"), brief(errors_of(data))), data.get("reason") == "played" and data.get("error_count") == 0),
            ("click by text and by node pressed the button: %s" % names, notes.get("went") is True and notes.get("node") is True and names == ["Go", "Go"]),
            ("covered: %s" % why('click "Covered"'), notes.get("covered") is False and "Cover covers it" in why('click "Covered"')),
            ("disabled: %s" % why('click "Off"'), notes.get("off") is False and "disabled" in why('click "Off"')),
            ("hidden: %s" % hidden.get("detail"), notes.get("hidden") is False and "not visible" in hidden.get("detail", "")),
            ("missing: %s" % why('click "Nowhere"'), notes.get("missing") is False and "no such button" in why('click "Nowhere"')),
            ("none of those pressed anything: %s" % notes.get("pressed after"), notes.get("pressed after") == 2),
            ("the failed clicks are failures of the run: %s" % data.get("failed"), code == 1 and len(data.get("failed", [])) == 4),
            ("until: %s, and %s when it runs out" % (notes.get("until"), notes.get("until late")), notes.get("until") is True and notes.get("until late") is False),
            ("the shot is a file: %s" % notes.get("shot"), os.path.isfile(notes.get("shot") or "")),
        ],
    )


def check_tests(s):
    h = s.fresh("tests", FILES)
    code, data, _ = h.tarragon("test", "tests/test_play.gd", "--render")
    data = data or {}
    plays = {p["case"]: p for p in data.get("plays", [])}
    good = plays.get("test_good", {})
    film = (good.get("films") or [{}])[0]
    failure = next((f for f in data.get("failures", []) if f["case"] == "test_bad"), {})
    quiet_code, quiet, _ = h.tarragon("test", "tests/quiet")
    # The host is up now. A script it knows gains a class, which a test then uses.
    h.write("helper.gd", "class_name Helper\nextends RefCounted\n\nstatic func seven() -> int:\n\treturn 7\n")
    h.write("tests/quiet/test_late.gd", TEST_LATE_GD)
    late_code, late, _ = h.tarragon("test", "tests/quiet/test_late.gd")
    h.check(
        4,
        "a test case that takes a TarragonPlay can wait, film and check",
        [
            ("two of three pass: %s of %s, %s" % (data.get("passed"), data.get("cases"), brief(data.get("failures"))), code == 1 and data.get("passed") == 2 and data.get("cases") == 3),
            ("its checks are in the result: %s" % brief(good.get("checks")), [c["ok"] for c in good.get("checks", [])] == [True, True]),
            ("and its notes: %s" % good.get("notes"), 10 <= good.get("notes", {}).get("ticks", 0) < 60),
            ("and its film: %s" % brief(film), len(film.get("ticks", [])) >= 4 and all(os.path.isfile(p) for p in film.get("sheets") or [""])),
            ("the case whose condition never came fails by name: %s" % failure.get("message"), "time runs backwards" in failure.get("message", "")),
            ("input works in a headless host and is let go after the case: %s" % brief((quiet or {}).get("failures")), quiet_code == 0 and (quiet or {}).get("passed") == 2),
            ("a class that is new since the host started is known: %s %s" % (late_code, brief((late or {}).get("failures") or errors_of(late))), late_code == 0 and (late or {}).get("passed") == 1),
        ],
    )


def check_verbs(s):
    h = s.fresh("verbs", FILES)
    code, listed, _ = h.tarragon("play", "verbs")
    verbs = {v["name"]: v for v in (listed or {}).get("verbs", [])}
    _, scripted, _ = h.tarragon("run", "stage.tscn", "--play", "verb_drive.gd", "--no-capture-end")
    run_id, _, _ = start(h, "stage.tscn")
    wait_live(h, run_id)
    first = h.tarragon("play", "call", run_id, "add", '{"points": 3}')
    second = h.tarragon("play", "call", run_id, "add", '{"points": 3, "twice": true}')
    slow = h.tarragon("play", "call", run_id, "run_on", "[20]")
    wrong = h.tarragon("play", "call", run_id, "add", '{"point": 3}')
    unknown = h.tarragon("play", "call", run_id, "_hidden_helper")
    client = Client(h.client, h.engine, h.project, modern=True)
    tool_list = structured(client.call("tarragon_play_verbs"))
    called = structured(client.call("tarragon_play_call", {"id": run_id, "verb": "add", "args": {"points": 1}, "force": True}))
    client.close()
    h.tarragon("run", "stop", run_id)
    add = verbs.get("add", {})
    h.check(
        5,
        "the game's verbs are listed and called from a script, the client and MCP",
        [
            ("listed without the private one: %s" % sorted(verbs), code == 0 and sorted(verbs) == ["add", "run_on"]),
            ("with the comment as description: %r" % add.get("description"), "Adds points" in add.get("description", "") and "new total" in add.get("description", "")),
            ("and arguments: %s" % brief(add.get("arguments")), [a["name"] for a in add.get("arguments", [])] == ["points", "twice"] and add["arguments"][1].get("default") is False),
            ("from a script: %s %s" % ((scripted or {}).get("notes"), errors_of(scripted)), (scripted or {}).get("notes") == {"add": 8, "ran": 7}),
            ("from the client: %s then %s" % ((first[1] or {}).get("value"), (second[1] or {}).get("value")), (first[1] or {}).get("value") == 3 and (second[1] or {}).get("value") == 9),
            ("one that awaits answers when it is done: %s" % brief(slow[1]), slow[0] == 0 and (slow[1] or {}).get("value", 0) >= 20),
            ("a wrong argument is named: %s" % message_of(wrong[1]), wrong[0] == 1 and "points" in str(message_of(wrong[1]))),
            ("a private method is no verb: %s" % message_of(unknown[1]), unknown[0] == 1),
            ("MCP lists the same: %s" % len(tool_list.get("verbs", [])), tool_list.get("verbs") == listed.get("verbs")),
            ("and calls: %s" % brief(called), called.get("value") == 10),
        ],
    )


def check_replay(s):
    h = s.fresh("replay", FILES)
    path = os.path.join(h.project, "fight.json")
    reports = ["--report", "x=x", "--report", "luck=luck", "--report", "fire=fire", "--report", "jumps=jumps", "--no-capture-end"]
    points = ["--checkpoint", "x", "--checkpoint", "luck", "--checkpoint-every", "10"]
    code, first, _ = h.tarragon("run", "stage.tscn", "--play", "record.gd", "--record", path, *points, *reports)
    with open(path, encoding="utf-8") as f:
        recording = json.load(f)
    again_code, again, _ = h.tarragon("run", "stage.tscn", "--input", "@" + path, *reports)
    # The same input in a game that is 2 % faster from the start.
    drift_code, drifted, _ = h.tarragon("run", "stage.tscn", "--input", "@" + path, "--set", "speed=1.02", *reports)
    # A timeline may be spread over lines too.
    h.write("timeline.json", '[\n\t{"at": 5,\n\t"tap": "jump"}\n]\n')
    _, spread, _ = h.tarragon("run", "stage.tscn", "--frames", "10", "--input", "@" + os.path.join(h.project, "timeline.json"), "--report", "jumps=jumps", "--no-capture-end")
    first, again, drifted = first or {}, again or {}, drifted or {}
    drift = drifted.get("replay", {}).get("drift", {})
    h.check(
        6,
        "a recording replays to the same values, and drift is reported with its tick",
        [
            ("recorded: %d events, %d checkpoints, %s ticks %s" % (len(recording["events"]), len(recording["checkpoints"]), recording["ticks"], errors_of(first)), code == 0 and len(recording["events"]) >= 12 and len(recording["checkpoints"]) == recording["ticks"] // 10),
            ("the replay gives the same report: %s and %s" % (brief(first.get("report"), 120), brief(again.get("report"), 120)), again_code == 0 and bool(first.get("report")) and first.get("report") == again.get("report")),
            ("for the same number of ticks: %s and %s" % (first.get("ticks"), again.get("ticks")), first.get("ticks") == again.get("ticks")),
            ("and says so: %s" % again.get("replay"), again.get("replay", {}).get("same") is True and again.get("replay", {}).get("checkpoints", 0) >= 20),
            ("a changed game drifts at the first checkpoint: %s" % drift, drift_code == 1 and drift.get("tick") == 10 and drift.get("expression") == "x"),
            ("and the run is not ok: %s" % drifted.get("failed"), drifted.get("failed") == ["replay"]),
            ("a timeline file of several lines is read: %s" % (spread or {}).get("report"), (spread or {}).get("report") == {"jumps": [5]}),
        ],
    )


def check_diff(s):
    h = s.fresh("diff", FILES)
    base = ["stage.tscn", "--frames", "20", "--resolution", "640x360", "--film", "1-20/5"]

    def run(*extra):
        return (h.tarragon("run", *base, *extra)[1] or {}).get("id", "")

    one = run()
    same = run()
    level = run("--set", "Back:color=Color(0.2039215, 0.4, 0.2, 1)")
    moved = run("--set", "Go:position=Vector2(16, 60)")
    same_code, same_diff, _ = h.tarragon("diff", one, same)
    level_code, level_diff, _ = h.tarragon("diff", one, level)
    strict_code, strict_diff, _ = h.tarragon("diff", one, level, "--tolerance", "0")
    moved_code, moved_diff, _ = h.tarragon("diff", one, moved)
    end = next((p for p in (moved_diff or {}).get("pictures", []) if p["name"] == "end.png"), {})
    marked = None
    if end.get("difference"):
        width, height, channels, rows = read_png(end["difference"])
        marked = sum(1 for row in rows for x in range(width) if row[x * channels] == 255 and row[x * channels + 1] == 40)
    h.check(
        7,
        "tarragon diff lets a shade pass and shows what moved",
        [
            ("two equal runs are the same: %s" % brief(same_diff, 200), same_code == 0 and (same_diff or {}).get("compared") == 2),
            ("one level of one channel passes: %s" % brief(level_diff, 200), level_code == 0 and max(p["largest_difference"] for p in level_diff["pictures"]) == 1),
            ("and fails with no tolerance", strict_code == 1 and strict_diff["different"] == 2),
            ("a button moved by 6 pixels fails: %s" % brief(end), moved_code == 1 and end.get("same") is False),
            ("the area is around the button: %s" % end.get("area"), bool(end.get("area")) and end["area"][0] in range(8, 14) and end["area"][1] in range(58, 64) and end["area"][2] <= 92 and end["area"][3] <= 34),
            ("the difference picture marks those pixels: %s and %s" % (marked, end.get("changed_pixels")), marked is not None and marked == end.get("changed_pixels")),
        ],
    )


CHECKS = [(1, check_film), (2, check_video), (3, check_input), (4, check_tests), (5, check_verbs), (6, check_replay), (7, check_diff)]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    parser.add_argument("--only", help="comma-separated numbers of the checks to run")
    parser.add_argument("--keep", action="store_true", help="keep the temporary projects")
    args = parser.parse_args()
    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    only = {int(n) for n in args.only.split(",")} if args.only else None
    work = tempfile.mkdtemp(prefix="tarragon-stage4b-")
    print("engine: %s\nclient: %s\nprojects: %s\n" % (args.engine, args.tarragon, work))
    suite = Suite(args.engine, args.tarragon, work, args.keep)
    try:
        for number, function in CHECKS:
            if only and number not in only:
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
    print("\n%d of %d checks passed" % (sum(1 for r in suite.results if r[2]), len(suite.results)))
    return 0 if all(passed for _, _, passed in suite.results) else 1


if __name__ == "__main__":
    sys.exit(main())
