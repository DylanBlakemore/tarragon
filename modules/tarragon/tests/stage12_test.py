#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 12.

    python modules/tarragon/tests/stage12_test.py
    python modules/tarragon/tests/stage12_test.py --only 1,3
    python modules/tarragon/tests/stage12_test.py --template C:/path/to/template_debug.exe

Checks 4 and 5 build a game, which takes an export template of this engine version:
--template or TARRAGON_TEMPLATE names it, or it lies in bin/ beside the editor. Without
one they are left out and named. No check opens a window.
Exit code 0 when every check that ran passed.
"""

import argparse
import json
import os
import re
import shutil
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import default_binary, is_client, is_engine, png_bytes  # noqa: E402
from stage4_test import brief, message_of, remove_tree  # noqa: E402
from stage10_test import Suite, git  # noqa: E402

PROJECT = """config_version=5

[application]

config/name="tarragon-stage12"
config/features=PackedStringArray("4.8")
%s
[rendering]

renderer/rendering_method="gl_compatibility"
textures/vram_compression/import_s3tc_bptc=true
"""

# ---- bakes

TOTAL_GD = """extends SceneTree


func _init() -> void:
	var total := 0
	for name in DirAccess.get_files_at("res://numbers"):
		if name.ends_with(".txt"):
			total += int(FileAccess.get_file_as_string("res://numbers/" + name))
	total *= int(FileAccess.get_file_as_string("res://factor.cfg"))
	var out := FileAccess.open("res://made/total.txt", FileAccess.WRITE)
	out.store_string(str(total))
	out.close()
	quit()
"""

REPORT_GD = """extends SceneTree


func _init() -> void:
	var out := FileAccess.open("res://made/report.txt", FileAccess.WRITE)
	out.store_string("total is " + FileAccess.get_file_as_string("res://made/total.txt"))
	out.close()
	quit()
"""

BROKEN_GD = """extends SceneTree


func _init() -> void:
	if FileAccess.get_file_as_string("res://broken/input.txt") == "bad":
		push_error("the input is bad")
	var out := FileAccess.open("res://broken/output.txt", FileAccess.WRITE)
	out.store_string("made")
	out.close()
	quit()
"""

PROGRAM_PY = """import sys

with open("program/in.txt") as f:
    text = f.read().strip()
if text == "stop":
    sys.exit("cannot make anything of that")
print("making it")
with open("program/out.txt", "w") as f:
    f.write(text.upper() + sys.argv[1])
"""


def bake_file(**properties):
    lines = ['[gd_resource type="TarragonBake" format=3]', "", "[resource]"]
    for key, value in properties.items():
        if isinstance(value, list):
            lines.append("%s = PackedStringArray(%s)" % (key, ", ".join(json.dumps(v) for v in value)))
        else:
            lines.append("%s = %s" % (key, json.dumps(value)))
    return "\n".join(lines) + "\n"


def stale_of(h):
    _, data, _ = h.tarragon("sync")
    return {b["id"]: b.get("why", []) for b in (data or {}).get("stale_bakes", [])}


def ids(entries):
    return [e["id"] for e in entries or []]


def check_bakes(s):
    h = s.project(
        "bakes",
        {
            "total.gd": TOTAL_GD,
            "report.gd": REPORT_GD,
            "numbers/a.txt": "2",
            "numbers/b.txt": "3",
            "factor.cfg": "10",
            "made/.keep": "",
            # The names put the one that has to wait first.
            "bakes/a_report.tres": bake_file(inputs=["res://made/total.txt"], outputs=["res://made/report.txt"], script_path="res://report.gd"),
            "bakes/total.tres": bake_file(inputs=["res://numbers/*.txt"], outputs=["res://made/total.txt"], script_path="res://total.gd"),
        },
        PROJECT % "",
        sync=False,
    )
    first = stale_of(h)
    ran_by_sync = os.path.exists(os.path.join(h.project, "made/total.txt"))
    code, baked, seconds = h.tarragon("bake", "total")
    baked = baked or {}
    rows = [
        ("sync names both bakes, and runs none: %s" % brief(first), set(first) == {"total", "a_report"} and not ran_by_sync),
        ("bake total: exit %d, %.1f s, %s" % (code, seconds, brief(baked)), code == 0 and ids(baked.get("baked")) == ["total"]),
        ("it wrote %s" % h.read("made/total.txt"), h.read("made/total.txt") == "50"),
        ("the input it read and did not name is noticed: %s" % (baked.get("baked") or [{}])[0].get("unnamed_inputs"), (baked.get("baked") or [{}])[0].get("unnamed_inputs") == ["res://factor.cfg"]),
    ]
    h.write("numbers/a.txt", "4")
    code, both, _ = h.tarragon("bake")
    both = both or {}
    rows.append(("bake runs the one that others need first: %s" % ids(both.get("baked")), code == 0 and ids(both.get("baked")) == ["total", "a_report"]))
    rows.append(("so the second has the new value: %s" % h.read("made/report.txt"), h.read("made/report.txt") == "total is 70"))
    h.check(1, "a bake runs when it is asked for, and in the right order", rows)

    before = os.stat(os.path.join(h.project, "made/total.txt")).st_mtime_ns
    clean = stale_of(h)
    code, again, _ = h.tarragon("bake")
    after = os.stat(os.path.join(h.project, "made/total.txt")).st_mtime_ns
    rows = [
        ("nothing is stale after it: %s" % brief(clean), clean == {}),
        ("bake runs nothing then: %s" % brief(again), code == 0 and (again or {}).get("baked") == [] and before == after),
    ]

    def stale_then_fresh(what, change, expected, value):
        change()
        stale = stale_of(h)
        why = " ".join(stale.get("total", []))
        done, result, _ = h.tarragon("bake", "total")
        rows.append(("%s: %s" % (what, brief(stale.get("total"))), expected in why))
        rows.append(("  and bake brings it up to date: %s" % h.read("made/total.txt"), done == 0 and ids((result or {}).get("baked")) == ["total"] and h.read("made/total.txt") == value and "total" not in stale_of(h)))

    stale_then_fresh("a changed input", lambda: h.write("numbers/b.txt", "6"), "changed: res://numbers/b.txt", "100")
    stale_then_fresh("a changed input nobody named", lambda: h.write("factor.cfg", "2"), "changed: res://factor.cfg", "20")
    stale_then_fresh("a new file the pattern covers", lambda: h.write("numbers/c.txt", "1"), "new: res://numbers/c.txt", "22")
    stale_then_fresh("a deleted one", lambda: os.remove(os.path.join(h.project, "numbers/c.txt")), "gone: res://numbers/c.txt", "20")
    stale_then_fresh("a changed script", lambda: h.write("total.gd", TOTAL_GD.replace("var total := 0", "var total := 5")), "changed: res://total.gd", "30")
    stale_then_fresh("a lost output", lambda: os.remove(os.path.join(h.project, "made/total.txt")), "not there: res://made/total.txt", "30")
    h.tarragon("bake")

    h.write("total.gd", h.read("total.gd").replace("\n", "\r\n").encode())
    rows.append(("line ends that git changed make nothing stale: %s" % brief(stale_of(h)), stale_of(h) == {}))
    lock = json.loads(h.read("bakes/total.tres.lock"))
    rows.append(("the lock names files of the project and no folder of this computer: %s" % sorted(lock["inputs"]), all(p.startswith("res://") for p in lock["inputs"]) and h.project.replace("\\", "/") not in h.read("bakes/total.tres.lock")))
    h.tarragon("stop")
    rows.append(("a new owner agrees: %s" % brief(stale_of(h)), stale_of(h) == {}))
    h.check(1, "a changed input makes a bake stale, and an unchanged one is not run", rows)


def check_bake_trouble(s):
    h = s.project(
        "trouble",
        {
            "broken.gd": BROKEN_GD,
            "broken/input.txt": "bad",
            "program.py": PROGRAM_PY,
            "program/in.txt": "abc",
            "broken.tres": bake_file(inputs=["res://broken/input.txt"], outputs=["res://broken/output.txt"], script_path="res://broken.gd"),
            "program.tres": bake_file(inputs=["res://program/in.txt", "res://program.py"], outputs=["res://program/out.txt"], command=[sys.executable, "program.py", "!"]),
            "nothing.tres": bake_file(inputs=["res://missing.txt"], outputs=["res://x.txt"], script_path="res://broken.gd"),
        },
        PROJECT % "",
        sync=False,
    )
    code, data, _ = h.tarragon("bake")
    data = data or {}
    failed = {f["id"]: f.get("message", "") for f in data.get("failed", [])}
    rows = [
        ("exit 1, and the good one was still baked: %s" % ids(data.get("baked")), code == 1 and ids(data.get("baked")) == ["program"]),
        ("the error of the script is the cause given: %s" % failed.get("broken"), "the input is bad" in failed.get("broken", "")),
        ("a missing input: %s" % failed.get("nothing"), "res://missing.txt" in failed.get("nothing", "")),
        ("a program bakes too: %s" % h.read("program/out.txt"), h.read("program/out.txt") == "ABC!"),
        ("a bake that failed has no lock and stays stale", not os.path.exists(os.path.join(h.project, "broken.tres.lock")) and "broken" in stale_of(h)),
    ]
    h.write("program/in.txt", "stop")
    code, data, _ = h.tarragon("bake", "program")
    entry = ((data or {}).get("failed") or [{}])[0]
    rows.append(("a program that fails, with what it printed: %s" % entry.get("log_tail"), code == 1 and any("cannot make anything" in line for line in entry.get("log_tail", []))))
    h.write("program/in.txt", "abc")

    h.write("program/out.txt", "written by hand")
    listed = {b["id"]: b for b in (h.tarragon("bake", "--list")[1] or {}).get("bakes", [])}
    code, data, _ = h.tarragon("bake", "program")
    kept = h.read("program/out.txt")
    rows.append(("an output edited by hand is told: %s" % listed.get("program", {}).get("edited_outputs"), listed.get("program", {}).get("edited_outputs") == ["res://program/out.txt"]))
    rows.append(("and not written over: exit %d, %s" % (code, kept), code == 1 and kept == "written by hand"))
    code, _, _ = h.tarragon("bake", "program", "--accept")
    rows.append(("--accept keeps it", code == 0 and h.read("program/out.txt") == "written by hand" and "program" not in stale_of(h)))
    code, _, _ = h.tarragon("bake", "program", "--force")
    rows.append(("--force bakes anyway: %s" % h.read("program/out.txt"), code == 0 and h.read("program/out.txt") == "ABC!"))
    code, data, _ = h.tarragon("bake", "nobody")
    rows.append(("an unknown name: %s" % message_of(data), code == 1 and "program" in (message_of(data) or "")))
    h.check(2, "a bake that fails says why, and outputs edited by hand are kept", rows)


# ---- exports

ITEM_GD = """class_name Item
extends Resource

@export var power := 1
"""

STATE_GD = """extends Node

var ready_said := "autoload"
"""

PROBE_GD = """extends Node

const Helper = preload("res://helper.gd")


func say(what: String, value: Variant) -> void:
	print("PROBE ", what, " = ", JSON.stringify(value))


func _ready() -> void:
	for feature in ["editor", "editor_hint", "template", "template_debug", "template_release", "debug", "release", "windows", "special", "standalone"]:
		say("feature " + feature, OS.has_feature(feature))
	say("editor hint", Engine.is_editor_hint())
	for folder in ["res://", "res://items", "res://art", "res://secret", "res://empty", "res://items/deep"]:
		say("exists " + folder, DirAccess.dir_exists_absolute(folder))
		say("files " + folder, Array(DirAccess.get_files_at(folder)))
		say("folders " + folder, Array(DirAccess.get_directories_at(folder)))
		say("resources " + folder, Array(ResourceLoader.list_directory(folder)))
	for path in ["res://items/sword.tres", "res://art/dot.png", "res://probe.gd", "res://probe.gdc", "res://notes.txt", "res://data.json", "res://secret/plan.tres", "res://probe.tscn", "res://project.godot"]:
		say("file " + path, FileAccess.file_exists(path))
		say("resource " + path, ResourceLoader.exists(path))
	say("json", FileAccess.get_file_as_string("res://data.json"))
	say("source", FileAccess.get_file_as_string("res://probe.gd").length())
	say("length", FileAccess.open("res://data.json", FileAccess.READ).get_length())
	say("power", (load("res://items/sword.tres") as Item).power)
	say("by uid", (load("uid://b6x8k2n4p1q3r") as Item).power)
	say("texture", (load("res://art/dot.png") as Texture2D).get_size().x)
	say("helper", Helper.answer())
	say("autoload", State.ready_said)
	say("setting", ProjectSettings.get_setting("application/config/name"))
	say("override", ProjectSettings.get_setting_with_override("game/speed"))
	say("script", (get_script() as Script).resource_path)
	say("global path", ProjectSettings.globalize_path("res://items/sword.tres"))
	say("save resource", ResourceSaver.save(Item.new(), "res://items/new.tres"))
	say("write below", FileAccess.open("res://items/out.txt", FileAccess.WRITE) == null)
	say("make folder", DirAccess.make_dir_absolute("res://items/made") == OK)
	say("delete", DirAccess.remove_absolute("res://data.json") == OK)
	say("user", FileAccess.open("user://save.txt", FileAccess.WRITE) != null)
	print("ROOT ", FileAccess.open("res://root.txt", FileAccess.WRITE) != null)
	print("PROBE end")
"""

HELPER_GD = """static func answer() -> int:
	return 42
"""

SAVES_GD = """extends SceneTree


func _init() -> void:
	var file := FileAccess.open("res://saved.txt", FileAccess.WRITE)
	print("saved: ", file != null)
	quit(0 if file else 1)
"""

LOOKS_GD = """extends SceneTree


func _init() -> void:
	var found := 0
	for name in DirAccess.get_files_at("res://items"):
		if name.ends_with(".tres"):
			found += 1
	print("found: ", found)
	quit(0 if found == 1 else 1)
"""

SCENE = '[gd_scene format=3]\n\n[ext_resource type="Script" path="res://%s" id="1"]\n\n[node name="Main" type="Node"]\nscript = ExtResource("1")\n'

PRESETS = """[preset.0]

name="Other"
platform="Linux"
runnable=true
dedicated_server=false
custom_features=""
export_filter="all_resources"
include_filter=""
exclude_filter=""
export_path=""
script_export_mode=2

[preset.0.options]

[preset.1]

name="Game"
platform="Windows Desktop"
runnable=true
dedicated_server=false
custom_features="special"
export_filter="all_resources"
include_filter="*.json"
exclude_filter="secret/*"
export_path=""
script_export_mode=2

[preset.1.options]

binary_format/architecture="x86_64"
"""


def export_project(s, name, main="probe"):
    settings = PROJECT % (
        'run/main_scene="res://%s.tscn"\n\n[autoload]\n\nState="*res://state.gd"\n\n[game]\n\nspeed=1\nspeed.special=2\n' % main
    )
    return s.project(
        name,
        {
            "item.gd": ITEM_GD,
            "state.gd": STATE_GD,
            "helper.gd": HELPER_GD,
            "probe.gd": PROBE_GD,
            "probe.tscn": SCENE % "probe.gd",
            "fails.gd": 'extends Node\n\n\nfunc _ready() -> void:\n\tpush_error("it opened and complained")\n',
            "fails.tscn": SCENE % "fails.gd",
            "saves.gd": SAVES_GD,
            "looks.gd": LOOKS_GD,
            "secret/tool.gd": "extends SceneTree\n\n\nfunc _init() -> void:\n\tquit()\n",
            "secret/plan.tres": '[gd_resource type="Resource" format=3]\n\n[resource]\n',
            "items/sword.tres": '[gd_resource type="Resource" script_class="Item" format=3 uid="uid://b6x8k2n4p1q3r"]\n\n[ext_resource type="Script" path="res://item.gd" id="1"]\n\n[resource]\nscript = ExtResource("1")\npower = 7\n',
            "items/deep/more.tres": '[gd_resource type="Resource" format=3]\n\n[resource]\n',
            "art/dot.png": png_bytes(8, 8, (10, 200, 30)),
            "empty/.keep": "",
            "notes.txt": "not exported",
            "data.json": '{"a": 1}',
            "export_presets.cfg": PRESETS,
        },
        settings,
    )


def probes(path):
    with open(path, encoding="utf-8", errors="replace") as f:
        found = re.findall(r"^PROBE (.+?) = (.*)$", f.read(), re.M)
    return dict(found)


def check_as_exported(s):
    h = export_project(s, "asexported")
    rows = []
    for script, line in (("saves.gd", "saved: false"), ("looks.gd", "found: 0")):
        code, plain, _ = h.tarragon("run", script)
        rows.append(("%s ends well in an ordinary run: exit %d" % (script, code), code == 0))
        for leftover in ("saved.txt",):
            path = os.path.join(h.project, leftover)
            if os.path.exists(path):
                os.remove(path)
        code, data, _ = h.tarragon("run", script, "--as-exported")
        log = "\n".join((data or {}).get("log_tail", []))
        rows.append(("and fails as exported: exit %d, %s" % (code, line), code == 1 and line in log and (data or {}).get("reason") == "quit"))
        if script == "saves.gd":
            told = [e for e in (data or {}).get("errors", []) if "user://" in e.get("message", "")]
            rows.append(("with an error that names the file and what to do: %s" % brief(told[:1]), len(told) == 1 and "res://saved.txt" in told[0]["message"]))
            rows.append(("and nothing was written", not os.path.exists(os.path.join(h.project, "saved.txt"))))
    code, data, _ = h.tarragon("run", "probe.tscn", "--as-exported", "--frames", "2")
    got = probes(data["log"])
    rows.append(("the preset of this system is taken: %s" % brief(data.get("as_exported")), data.get("as_exported", {}).get("preset") == "Game"))
    rows.append(("its features count, for settings too: %s, %s" % (got.get("feature special"), got.get("override")), got.get("feature special") == "true" and got.get("override") == "2"))
    rows.append(("folders have the names of an export: %s" % got.get("files res://items"), got.get("files res://items") == '["sword.tres.remap"]'))
    code, data, _ = h.tarragon("run", "secret/tool.gd", "--as-exported")
    rows.append(("a target the preset leaves out runs, and that is said: %s" % brief(data.get("as_exported")), code == 0 and data["as_exported"].get("not_exported") == ["res://secret/tool.gd"]))
    code, data, _ = h.tarragon("run", "looks.gd", "--as-exported", "--preset", "Nope")
    rows.append(("an unknown preset: %s" % message_of(data), code == 1 and "Game" in (message_of(data) or "")))
    os.remove(os.path.join(h.project, "export_presets.cfg"))
    h.tarragon("stop")
    code, data, _ = h.tarragon("run", "looks.gd", "--as-exported")
    rows.append(("without presets it is what a new one exports: exit %d, %s" % (code, brief((data or {}).get("as_exported"))), code == 1 and "found: 0" in "\n".join((data or {}).get("log_tail", []))))
    h.check(3, "scripts that only work in the project fail as exported", rows)


def check_like_export(s):
    h = export_project(s, "likeexport")
    code, data, seconds = h.tarragon("export", "Game", "--template", s.template, "--seconds", "2")
    data = data or {}
    rows = [("the game was built and started: exit %d, %.0f s, %s" % (code, seconds, brief({k: data.get(k) for k in ("opened", "seconds", "path", "message", "messages")}, 600)), bool(data.get("opened")))]
    if not data.get("log"):
        h.check(4, "a run as exported finds what an export finds", rows)
        return
    real = probes(data["log"])
    code, run, _ = h.tarragon("run", "probe.tscn", "--as-exported", "--frames", "2")
    like = probes(run["log"])
    code, plain, _ = h.tarragon("run", "probe.tscn", "--frames", "2")
    in_project = probes(plain["log"])
    rows.append(("the export said %d things, the run %d" % (len(real), len(like)), len(real) > 60 and set(real) == set(like)))
    differ = {k: (real.get(k), like.get(k)) for k in real if real.get(k) != like.get(k)}
    rows.append(("they are the same: %s" % brief(differ, 1500), not differ))
    rows.append(("an ordinary run differs in %d of them" % sum(1 for k in real if in_project.get(k) != real[k]), sum(1 for k in real if in_project.get(k) != real[k]) > 10))
    with open(data["log"], encoding="utf-8", errors="replace") as f:
        wrote = re.search(r"^ROOT (\w+)", f.read(), re.M).group(1)
    lands = [os.path.relpath(os.path.join(folder, "root.txt"), h.project) for folder, _, names in os.walk(h.project) if "root.txt" in names]
    # Told and not judged: an export can write there, into the folder it was started in.
    rows.append(("a write to the top of res:// in the export: %s, and the file is %s" % (wrote, lands), True))
    h.check(4, "a run as exported finds what an export finds", rows)


def check_export(s):
    h = export_project(s, "exports", "fails")
    code, data, _ = h.tarragon("export", "Game", os.path.join(h.project, "..", "exports-out", "game.exe"), "--template", s.template, "--seconds", "1")
    data = data or {}
    rows = [
        ("an error the game logs makes it exit 1: %s" % brief(data.get("errors")), code == 1 and data.get("opened") and any("it opened and complained" in e["message"] for e in data.get("errors", []))),
        ("the game is where it was asked for: %s" % data.get("path"), os.path.exists(data.get("path", "?")) and "exports-out" in data.get("path", "")),
    ]
    code, data, _ = h.tarragon("export", "Nope")
    rows.append(("an unknown preset: %s" % message_of(data), code == 1 and "Game" in (message_of(data) or "")))
    code, data, _ = h.tarragon("export", "Game", "--template", s.template, "--no-check")
    rows.append(("--no-check only builds: %s" % brief(data), code == 0 and data.get("started") is False))
    _, status, _ = h.tarragon("sync")
    rows.append(("the build is not taken for a part of the project: %s" % brief((status or {}).get("imported")), not (status or {}).get("imported")))
    h.check(5, "tarragon export builds the game and sees whether it opens", rows)


# ---- throwaway files


def check_ignored(s):
    pictures = {"shots/run%d/%03d.png" % (i % 4, i): png_bytes(8, 8, (i % 256, i // 256, 7)) for i in range(1000)}
    base = {".gitignore": ".godot/\nshots/\n", "icon.png": png_bytes(16, 16, (1, 2, 3)), "main.gd": "extends Node\n"}
    h = s.project("ignored", base, PROJECT % "")
    git(h, "init", "--quiet")
    git(h, "config", "tarragon.skipIgnored", "true")
    h.tarragon("stop")
    h.tarragon("sync")
    for name, content in pictures.items():
        h.write(name, content)
    start = time.monotonic()
    code, data, _ = h.tarragon("sync")
    seconds = time.monotonic() - start
    sidecars = sum(1 for _, _, files in os.walk(os.path.join(h.project, "shots")) for f in files if f.endswith(".import"))
    rows = [("with the option on, 1,000 ignored pictures are left alone: %d imported, %d .import files, %.1f s" % (len(data.get("imported", [])), sidecars, seconds), code == 0 and not data.get("imported") and sidecars == 0 and "unused_imports" not in data)]
    h.write("art/new.png", png_bytes(8, 8, (9, 9, 9)))
    _, data, _ = h.tarragon("sync")
    rows.append(("other new pictures are imported: %s" % data.get("imported"), data.get("imported") == ["res://art/new.png"]))
    h.write(".gitignore", ".godot/\nshots/\nlater/\n")
    h.write("later/x.png", png_bytes(8, 8, (9, 9, 9)))
    _, data, _ = h.tarragon("sync")
    rows.append(("a folder ignored from now on is left out at once: %s" % data.get("imported"), not data.get("imported")))

    h.tarragon("stop")
    git(h, "config", "--unset", "tarragon.skipIgnored")
    start = time.monotonic()
    code, data, _ = h.tarragon("sync")
    seconds = time.monotonic() - start
    unused = data.get("unused_imports", [])
    rows.append(("with it off they are imported, %d in %.1f s, and the folder is named: %s" % (len(data.get("imported", [])), seconds, brief(unused)), len(data.get("imported", [])) >= 1000 and [(u["folder"], u["files"], u["ignored_by_git"]) for u in unused] == [("res://shots", 1000, True)]))
    _, data, _ = h.tarragon("sync")
    rows.append(("once", "unused_imports" not in data))

    for i in range(120):
        h.write("used/%03d.png" % i, png_bytes(8, 8, (i, 3, 3)))
    h.write("main.gd", 'extends Node\n\n\nfunc picture(i: int) -> Texture2D:\n\treturn load("res://used/%03d.png" % i)\n')
    h.write("folder.gd", 'extends Node\n\nconst FOLDER = "res://named"\n')
    for i in range(120):
        h.write("named/%03d.png" % i, png_bytes(8, 8, (i, 4, 4)))
    _, data, _ = h.tarragon("sync")
    folders = [u["folder"] for u in data.get("unused_imports", [])]
    rows.append(("a folder that a script names is no news: %s" % folders, len(data.get("imported", [])) == 240 and "res://named" not in folders and "res://used" not in folders))

    h.tarragon("stop")
    git(h, "config", "tarragon.skipIgnored", "true")
    _, data, _ = h.tarragon("sync")
    left = sum(1 for _, _, files in os.walk(os.path.join(h.project, "shots")) for f in files)
    rows.append(("turning it on again deletes nothing: %d files" % left, left == 2000))
    h.check(6, "ignored pictures are left out with the option, and named without it", rows)


def check_fresh(s):
    """A project that was never opened has nothing but new files."""
    files = {"art/%03d.png" % i: png_bytes(8, 8, (i, 1, 1)) for i in range(150)}
    h = s.project("fresh", files, PROJECT % "", sync=False)
    _, data, _ = h.tarragon("sync")
    h.check(7, "the first sync of a project names no folder", [("%d imported, %s" % (len(data.get("imported", [])), brief(data.get("unused_imports"))), "unused_imports" not in data)])


CHECKS = [(1, check_bakes), (2, check_bake_trouble), (3, check_as_exported), (4, check_like_export), (5, check_export), (6, check_ignored), (7, check_fresh)]
NEEDS_TEMPLATE = {4, 5}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    parser.add_argument("--template", default=os.environ.get("TARRAGON_TEMPLATE", ""), help="a debug export template of this engine version")
    parser.add_argument("--only", help="comma-separated numbers of the checks to run")
    parser.add_argument("--keep", action="store_true", help="keep the temporary projects")
    args = parser.parse_args()
    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    if not args.template:
        args.template = os.path.join(os.path.dirname(args.engine), "godot.windows.template_debug.x86_64.exe")
    only = {int(n) for n in args.only.split(",")} if args.only else None
    work = tempfile.mkdtemp(prefix="tarragon-stage12-")
    print("engine: %s\nclient: %s\nprojects: %s\n" % (args.engine, args.tarragon, work))
    suite = Suite(args.engine, args.tarragon, work)
    suite.template = args.template
    left_out = []
    try:
        for number, function in CHECKS:
            if only and number not in only:
                continue
            if number in NEEDS_TEMPLATE and not os.path.exists(args.template):
                left_out.append(number)
                continue
            if function is check_ignored and not shutil.which("git"):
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
        print("\nleft out, no export template or no git: %s" % ", ".join(str(n) for n in left_out))
    print("\n%d of %d checks passed" % (sum(1 for r in suite.results if r[2]), len(suite.results)))
    return 0 if all(passed for _, _, passed in suite.results) else 1


if __name__ == "__main__":
    sys.exit(main())
