#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 2.

Copies the fixture project to a temporary folder, adds the files these checks
need, and drives it through the "tarragon" client and file writes.

    python modules/tarragon/tests/stage2_test.py
    python modules/tarragon/tests/stage2_test.py --skip-gui
    python modules/tarragon/tests/stage2_test.py --port C:/path/to/a/project

Exit code 0 when every check that ran passed.
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import Harness, default_binary, errors_for, is_client, is_engine  # noqa: E402

PROJECT_GODOT = """; Fixture project for the tarragon stage 2 checks.

config_version=5

[application]

; the name shown in the window title
config/name="tarragon fixture"
config/features=PackedStringArray("4.8")
config/description="first"

[display]

window/size/viewport_width=640 ; narrow on purpose
window/size/viewport_height=360

[custom]

zeta=1
alpha="a"
"""

EXPORT_PRESETS = """[preset.0]

name="Fixture"
platform="Windows Desktop"
export_filter="all_resources"
include_filter=""
exclude_filter=""
export_path="build/first.exe"

[preset.0.options]

"""

HAND_SCENE = """[gd_scene format=3]

[node name="Hand" type="Node2D"]
visible = true
position = Vector2(0, 0)

[node name="Child" type="Sprite2D" parent="."]
position = Vector2(10, 20)
"""

HAND_RESOURCE = """[gd_resource type="Resource" script_class="EnemyData" format=3]

[ext_resource type="Script" path="res://data/enemy_data.gd" id="1"]

[resource]
script = ExtResource("1")
hp = 7
display_name = "Hand"
"""

BASE_SCENE = """[gd_scene format=3]

[node name="Base" type="Node2D"]

[node name="Arm" type="Node2D" parent="."]

[node name="Leg" type="Node2D" parent="."]
"""

LOSSY_SCENE = """[gd_scene format=3]

[ext_resource type="PackedScene" path="res://scenes/base.tscn" id="1"]
[ext_resource type="Texture2D" path="res://art/missing.png" id="2"]

[node name="Lossy" type="Node2D"]
wobble = 3

[node name="Body" parent="." instance=ExtResource("1")]

[node name="Gone" parent="Body" index="5"]
position = Vector2(1, 1)

[node name="Orphan" type="Sprite2D" parent="Nowhere"]
texture = ExtResource("2")
"""

FIXED_SCENE = """[gd_scene format=3]

[ext_resource type="PackedScene" path="res://scenes/base.tscn" id="1"]

[node name="Lossy" type="Node2D"]

[node name="Body" parent="." instance=ExtResource("1")]
"""

DROPPED_SCENE = """[gd_scene format=3]

[ext_resource type="PackedScene" path="res://scenes/base.tscn" id="1"]

[node name="Dropped" type="Node2D"]

[node name="Body" parent="." instance=ExtResource("1")]

[node name="Arm" parent="Body" index="0"]
position = Vector2(4, 4)
"""

LOSSY_RESOURCE = """[gd_resource type="Resource" script_class="EnemyData" format=3]

[ext_resource type="Script" path="res://data/enemy_data.gd" id="1"]

[resource]
script = ExtResource("1")
display_name = "Lossy"
armor = 4
"""

# Values that come before the script they belong to are set on a plain Resource.
ORDER_RESOURCE = """[gd_resource type="Resource" script_class="EnemyData" format=3]

[ext_resource type="Script" path="res://data/enemy_data.gd" id="1"]

[resource]
hp = 7
script = ExtResource("1")
"""

# The shader's uniform is left unset, so the saver has to ask the renderer for its default.
MATERIAL_RESOURCE = """[gd_resource type="ShaderMaterial" format=3]

[ext_resource type="Shader" path="res://shaders/tint.gdshader" id="1"]

[resource]
shader = ExtResource("1")
"""

LEVEL_SCENE = """[gd_scene format=3]

[node name="Level" type="Node2D"]

[node name="Child" type="Node2D" parent="."]
position = Vector2(10, 20)
"""


def read_bytes(h, relative):
    with open(os.path.join(h.project, relative), "rb") as f:
        return f.read()


def call(h, method, params=None):
    return h.tarragon("call", method, json.dumps(params or {}))


def lines_changed(before, after):
    """The lines that differ between two texts with the same number of lines, else None."""
    a, b = before.split("\n"), after.split("\n")
    if len(a) != len(b):
        return None
    return [(x, y) for x, y in zip(a, b) if x != y]


def without_ids(text):
    text = re.sub(r' uid="uid://[a-z0-9]+"', "", text)
    return re.sub(r" unique_id=\d+", "", text)


def snapshot(root, keep_text=None):
    """Hash of every file outside .godot and .git. keep_text collects the text of .import files."""
    found = {}
    for folder, dirs, names in os.walk(root):
        dirs[:] = [d for d in dirs if d not in (".godot", ".git")]
        for name in names:
            path = os.path.join(folder, name)
            relative = os.path.relpath(path, root).replace("\\", "/")
            with open(path, "rb") as f:
                data = f.read()
            found[relative] = hashlib.md5(data).hexdigest()
            if keep_text is not None and name.endswith(".import"):
                keep_text[relative] = data.decode("utf-8", "replace")
    return found


def snapshot_diff(before, after):
    added = sorted(set(after) - set(before))
    removed = sorted(set(before) - set(after))
    changed = sorted(p for p in before if p in after and before[p] != after[p])
    return added, removed, changed


def loss_kinds(data, path):
    return sorted({e.get("loss") for e in errors_for(data, path) if e.get("kind") == "loss"})


def check_porting_fixture(h):
    # The fixture as a repository would hold it: sidecars committed, no .godot.
    h.tarragon("sync")
    h.tarragon("stop")
    shutil.rmtree(os.path.join(h.project, ".godot"), ignore_errors=True)
    before = snapshot(h.project)
    sync_code, _, _ = h.tarragon("sync")
    check_code, check_data, _ = h.tarragon("check")
    after = snapshot(h.project)
    added, removed, changed = snapshot_diff(before, after)
    h.check(
        8,
        "opening, syncing and checking a project changes no file outside .godot",
        [
            ("sync exit 0 (got %s), check exit 0 (got %s)" % (sync_code, check_code), sync_code == 0 and check_code == 0),
            ("every scene and resource was loaded: %s" % (check_data or {}).get("resources_checked"), (check_data or {}).get("resources_checked") == "all"),
            ("project.godot is byte for byte what was put there", h.read("project.godot") == PROJECT_GODOT),
            ("no file added: %s" % added, not added),
            ("no file removed: %s" % removed, not removed),
            ("no file changed: %s" % changed, not changed),
        ],
    )


def check_project_settings(h):
    code, before_get, _ = call(h, "project.get", {"key": "display/window/size/viewport_width"})
    text_0 = h.read("project.godot")
    set_code, set_data, _ = call(h, "project.set", {"key": "application/config/description", "value": "second"})
    text_1 = h.read("project.godot")
    diff_1 = lines_changed(text_0, text_1)

    # Another program edits a different key and nobody syncs before the next save.
    h.write("project.godot", text_1.replace("zeta=1", "zeta=7"))
    call(h, "project.set", {"key": "custom/alpha", "value": "b"})
    text_2 = h.read("project.godot")
    diff_2 = lines_changed(text_1, text_2)

    sync_code, sync_data, _ = h.tarragon("sync")
    _, zeta, _ = call(h, "project.get", {"key": "custom/zeta"})
    reloaded = [k for item in (sync_data or {}).get("settings_reloaded", []) for k in item.get("keys", [])]

    # A key added from outside, then one removed from inside.
    h.write("project.godot", text_2.replace('alpha="b"', 'alpha="b"\nbeta=2'))
    h.tarragon("sync")
    _, beta, _ = call(h, "project.get", {"key": "custom/beta"})
    text_3 = h.read("project.godot")
    call(h, "project.set", {"key": "custom/alpha", "value": None})
    text_4 = h.read("project.godot")
    _, status, _ = h.tarragon("status")

    h.check(
        3,
        "project.godot is edited key by key",
        [
            ("a value with a comment after it is read: %s" % (before_get or {}).get("value"), (before_get or {}).get("value") == 640),
            ("set exits 0 (got %s) and reports saved" % set_code, set_code == 0 and (set_data or {}).get("saved") is True),
            ("one line changed: %s" % diff_1, diff_1 == [('config/description="first"', 'config/description="second"')]),
            ("the comments are still there", "; the name shown in the window title" in text_2 and "; narrow on purpose" in text_2 and text_2.startswith("; Fixture project")),
            ("an outside edit made before the save survives it: %s" % diff_2, diff_2 == [("zeta=1", "zeta=7"), ('alpha="a"', 'alpha="b"')]),
            ("after sync the engine has the outside edit: zeta is %s" % (zeta or {}).get("value"), (zeta or {}).get("value") == 7),
            ("sync says which settings it read back in: %s" % reloaded, "custom/zeta" in reloaded and sync_code == 0),
            ("a key added from outside is read: beta is %s" % (beta or {}).get("value"), (beta or {}).get("value") == 2),
            ("removing a key removes its line and nothing else", text_4 == text_3.replace('alpha="b"\n', "")),
            ("no dialog was shown or recorded", (status or {}).get("dialogs") == [] and not (sync_data or {}).get("dialogs")),
        ],
    )


def check_export_presets(h):
    # The first save lets the engine write every option it knows.
    call(h, "export.set", {"preset": "Fixture", "key": "export_path", "value": "build/second.exe"})
    full = h.read("export_presets.cfg")
    # Then someone adds a comment and moves a key.
    edited = "; presets of the fixture\n\n" + full.replace('include_filter=""\n', "").replace('name="Fixture"\n', 'name="Fixture"\ninclude_filter=""\n')
    h.write("export_presets.cfg", edited)
    h.tarragon("sync")
    set_code, set_data, _ = call(h, "export.set", {"preset": "Fixture", "key": "export_path", "value": "build/third.exe"})
    text_1 = h.read("export_presets.cfg")
    diff_1 = lines_changed(edited, text_1)

    h.write("export_presets.cfg", text_1.replace('include_filter=""', 'include_filter="*.txt"'))
    call(h, "export.set", {"preset": "Fixture", "key": "export_path", "value": "build/fourth.exe"})
    text_2 = h.read("export_presets.cfg")
    diff_2 = lines_changed(text_1, text_2)

    h.write("export_presets.cfg", text_2.replace("build/fourth.exe", "build/outside.exe"))
    sync_code, sync_data, _ = h.tarragon("sync")
    _, got, _ = call(h, "export.get", {"preset": "Fixture", "key": "export_path"})

    h.check(
        4,
        "export_presets.cfg is edited key by key",
        [
            ("the engine wrote the full preset on the first save", 'export_path="build/second.exe"' in full and "[preset.0.options]" in full),
            ("set exits 0 (got %s)" % set_code, set_code == 0 and (set_data or {}).get("saved") is True),
            ("one line changed, comment and key order kept: %s" % diff_1, diff_1 == [('export_path="build/second.exe"', 'export_path="build/third.exe"')]),
            ("an outside edit made before the save survives it: %s" % diff_2, diff_2 == [('include_filter=""', 'include_filter="*.txt"'), ('export_path="build/third.exe"', 'export_path="build/fourth.exe"')]),
            ("after sync the engine has the outside edit: %s" % (got or {}).get("value"), (got or {}).get("value") == "build/outside.exe" and sync_code == 0),
        ],
    )


def check_format(h):
    h.write("scenes/hand.tscn", HAND_SCENE)
    h.write("data/hand.tres", HAND_RESOURCE)
    h.write("data/tint_material.tres", MATERIAL_RESOURCE)
    paths = ["res://data/hand.tres", "res://scenes/hand.tscn"]
    sync_code, sync_data, _ = h.tarragon("sync")
    scene_0, resource_0 = read_bytes(h, "scenes/hand.tscn"), read_bytes(h, "data/hand.tres")

    h.tarragon("fmt", "data/tint_material.tres")
    material_text = h.read("data/tint_material.tres")
    check_code, check_data, _ = h.tarragon("fmt", "--check", "scenes", "data/hand.tres")
    untouched = read_bytes(h, "scenes/hand.tscn") == scene_0 and read_bytes(h, "data/hand.tres") == resource_0

    fmt_code, fmt_data, _ = h.tarragon("fmt", "scenes/hand.tscn", "res://data/hand.tres")
    scene_1, resource_1 = read_bytes(h, "scenes/hand.tscn"), read_bytes(h, "data/hand.tres")

    again_code, again_data, _ = h.tarragon("fmt", "scenes/hand.tscn", "data/hand.tres")
    scene_2, resource_2 = read_bytes(h, "scenes/hand.tscn"), read_bytes(h, "data/hand.tres")
    recheck_code, _, _ = h.tarragon("fmt", "--check", "scenes/hand.tscn", "data/hand.tres")

    _, after_sync, _ = h.tarragon("sync")
    _, value, _ = h.tarragon("read", "res://data/hand.tres", "hp", "display_name")
    scene_text = scene_1.decode("utf-8")
    resource_text = resource_1.decode("utf-8")
    print("      formatted scene:\n        " + scene_text.strip().replace("\n", "\n        "))

    h.check(
        5,
        "tarragon fmt rewrites hand-written files in the engine's form",
        [
            ("sync leaves both files alone and lists them as unformatted: %s" % (sync_data or {}).get("unformatted"), set(paths) <= set((sync_data or {}).get("unformatted", [])) and sync_code == 0),
            ("fmt --check exits 1 (got %s) and names both: %s" % (check_code, (check_data or {}).get("unformatted")), check_code == 1 and sorted((check_data or {}).get("unformatted", [])) == paths),
            ("fmt --check wrote nothing", untouched),
            ("fmt exits 0 (got %s) and names both: %s" % (fmt_code, (fmt_data or {}).get("formatted")), fmt_code == 0 and sorted((fmt_data or {}).get("formatted", [])) == paths),
            ("the scene lost its default values and kept the rest", "visible = true" not in scene_text and "position = Vector2(0, 0)" not in scene_text and "position = Vector2(10, 20)" in scene_text),
            ("the scene got a uid", ' uid="uid://' in scene_text.split("\n")[0]),
            ("the resource has the engine's property order", resource_text.index("script = ") < resource_text.index("display_name = ") < resource_text.index("hp = 7")),
            ("a second fmt changes nothing: %s" % (again_data or {}).get("formatted"), again_code == 0 and (again_data or {}).get("formatted") == [] and scene_2 == scene_1 and resource_2 == resource_1),
            ("fmt --check then exits 0 (got %s)" % recheck_code, recheck_code == 0),
            ("the owner does not report its own rewrite as a change: %s" % (after_sync or {}).get("changed"), (after_sync or {}).get("changed") == []),
            ("the values survived: %s" % ((value or {}).get("properties")), ((value or {}).get("properties") or {}).get("hp") == 7),
            ("with no renderer, an unset shader uniform is written with its default", "shader_parameter/tint = Color(1, 1, 1, 1)" in material_text and "null" not in material_text),
        ],
    )
    return scene_text


def check_losses(h):
    h.write("scenes/base.tscn", BASE_SCENE)
    h.write("scenes/lossy.tscn", LOSSY_SCENE)
    h.write("scenes/dropped.tscn", DROPPED_SCENE)
    h.write("data/lossy.tres", LOSSY_RESOURCE)
    h.write("data/order.tres", ORDER_RESOURCE)
    sync_code, sync_data, _ = h.tarragon("sync")
    check_code, check_data, _ = h.tarragon("check")
    scene_errors = errors_for(check_data, "res://scenes/lossy.tscn")
    for error in scene_errors + errors_for(check_data, "res://scenes/dropped.tscn") + errors_for(check_data, "res://data/lossy.tres") + errors_for(check_data, "res://data/order.tres"):
        print("      %s: %s" % (error.get("path"), error.get("message")))

    def has(path, loss, where=None, detail=None):
        return any(
            e.get("loss") == loss and (where is None or e.get("where") == where) and (detail is None or e.get("detail") == detail)
            for e in errors_for(check_data, path)
        )

    before = {p: read_bytes(h, p) for p in ("scenes/lossy.tscn", "scenes/dropped.tscn", "data/lossy.tres")}
    fmt_code, fmt_data, _ = h.tarragon("fmt", "scenes", "data/lossy.tres")
    skipped = sorted(item.get("path") for item in (fmt_data or {}).get("skipped", []))
    untouched = all(read_bytes(h, p) == data for p, data in before.items())

    h.write("scenes/lossy.tscn", FIXED_SCENE)
    h.write("scenes/dropped.tscn", FIXED_SCENE.replace("Lossy", "Dropped"))
    h.write("data/lossy.tres", LOSSY_RESOURCE.replace("armor = 4\n", ""))
    h.write("data/order.tres", ORDER_RESOURCE.replace('hp = 7\nscript = ExtResource("1")', 'script = ExtResource("1")\nhp = 7'))
    fixed_code, fixed_data, _ = h.tarragon("sync")

    h.check(
        6,
        "data the engine would drop is reported as an error",
        [
            ("sync exits 1 (got %s) and reports the scene" % sync_code, sync_code == 1 and bool(errors_for(sync_data, "res://scenes/lossy.tscn"))),
            ("check exits 1 (got %s)" % check_code, check_code == 1),
            ("unknown property on the root", has("res://scenes/lossy.tscn", "unknown_property", ".", "wobble")),
            ("change to a node the instanced scene no longer has", has("res://scenes/lossy.tscn", "vanished_node", "Body/Gone")),
            ("parent that does not exist", has("res://scenes/lossy.tscn", "vanished_parent", "Orphan", "Nowhere")),
            ("reference to a missing file", has("res://scenes/lossy.tscn", "missing_dependency", None, "res://art/missing.png")),
            ("change inside an instance that is not editable", has("res://scenes/dropped.tscn", "dropped_node", "Body/Arm")),
            ("unknown property in a .tres", has("res://data/lossy.tres", "unknown_property", "resource", "armor")),
            ("a value placed before the script that declares it", has("res://data/order.tres", "unknown_property", "resource", "hp")),
            ("every error has a message", all(e.get("message") for e in scene_errors)),
            ("fmt exits 1 (got %s) and skips the three files: %s" % (fmt_code, skipped), fmt_code == 1 and {"res://scenes/lossy.tscn", "res://scenes/dropped.tscn", "res://data/lossy.tres"} <= set(skipped)),
            ("fmt left them untouched", untouched),
            ("after the fix sync exits 0 (got %s) with no errors: %s" % (fixed_code, (fixed_data or {}).get("errors")), fixed_code == 0 and (fixed_data or {}).get("errors") == []),
        ],
    )


def check_headless_dialogs(h):
    _, before, _ = h.tarragon("status")
    call(h, "debug.dialog", {"title": "From a plugin", "text": "first question", "kind": "window"})
    call(h, "debug.dialog", {"title": "Warning!", "text": "second message"})
    call(h, "debug.dialog", {"title": "Warning!", "text": "third message"})
    start = time.monotonic()
    status_code, status, _ = h.tarragon("status")
    seconds = time.monotonic() - start
    code, data, _ = h.tarragon("sync", "--since", str((before or {}).get("cursor", 0)))
    texts = [d.get("text") for d in (data or {}).get("dialogs", [])]
    h.check(
        7,
        "a headless owner records dialogs and never waits on one",
        [
            ("status answers afterwards in %.2f s" % seconds, status_code == 0 and seconds < 5),
            ("no dialog is open: %s" % (status or {}).get("dialogs"), (status or {}).get("dialogs") == []),
            ("sync lists all three with their text: %s" % texts, texts == ["first question", "second message", "third message"] and code == 0),
        ],
    )


def start_window(h):
    gui = subprocess.Popen([h.engine, "--editor", "--path", h.project], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    status = {}
    deadline = time.monotonic() + 180
    while time.monotonic() < deadline and gui.poll() is None:
        _, status, _ = h.tarragon("status", timeout=60)
        status = status or {}
        if status.get("mode") == "gui" and status.get("ready") and not status.get("scanning"):
            break
        time.sleep(0.5)
    time.sleep(2.0)
    return gui, status


def check_window(h, headless_scene_text):
    scene = "res://scenes/level.tscn"
    h.write("scenes/level.tscn", LEVEL_SCENE)
    h.write("scenes/hand_gui.tscn", HAND_SCENE)
    gui, status = start_window(h)
    try:
        h.tarragon("sync")
        open_code, opened, _ = call(h, "scene.open", {"path": scene})

        # 2. The file changes while the open scene has no unsaved edit.
        h.write("scenes/level.tscn", LEVEL_SCENE.replace("Vector2(10, 20)", "Vector2(30, 40)"))
        sync_code, sync_data, _ = h.tarragon("sync")
        _, state, _ = call(h, "scene.state", {"path": scene, "node": "Child", "property": "position"})
        _, status_2, _ = h.tarragon("status")
        h.check(
            2,
            "an open scene with no unsaved edit follows its file, with no dialog",
            [
                ("the window is the owner: %s" % status.get("mode"), status.get("mode") == "gui"),
                ("the scene opened", open_code == 0 and (opened or {}).get("open") is True),
                ("sync exit 0 (got %s) and says it reloaded the scene: %s" % (sync_code, (sync_data or {}).get("reloaded")), sync_code == 0 and scene in (sync_data or {}).get("reloaded", [])),
                ("the editor's node has the new value: %s" % (state or {}).get("text"), (state or {}).get("text") == "Vector2(30, 40)"),
                ("the scene is still open and not marked unsaved", (state or {}).get("open") is True and (state or {}).get("unsaved") is False),
                ("no dialog is open: %s" % (status_2 or {}).get("dialogs"), (status_2 or {}).get("dialogs") == []),
            ],
        )

        # 1. The file changes while the open scene has an unsaved edit.
        _, edited, _ = call(h, "scene.set", {"path": scene, "node": "Child", "property": "position", "text": "Vector2(1, 1)"})
        outside = LEVEL_SCENE.replace("Vector2(10, 20)", "Vector2(30, 40)") + '\n[node name="Extra" type="Node2D" parent="."]\n'
        h.write("scenes/level.tscn", outside)
        conflict_code, conflict_data, _ = h.tarragon("sync")
        _, state_conflict, _ = call(h, "scene.state", {"path": scene, "node": "Child", "property": "position"})
        save_code, saved, _ = call(h, "scene.save", {"path": scene})
        disk_after_refusal = h.read("scenes/level.tscn")
        _, status_refused, _ = h.tarragon("status")
        _, resolved, _ = call(h, "scene.resolve", {"choice": "reload"})
        _, state_reloaded, _ = call(h, "scene.state", {"path": scene, "node": "Extra", "property": "name"})
        _, status_resolved, _ = h.tarragon("status")
        call(h, "scene.set", {"path": scene, "node": "Child", "property": "position", "text": "Vector2(2, 2)"})
        resave_code, resaved, _ = call(h, "scene.save", {"path": scene})
        disk_after_save = h.read("scenes/level.tscn")

        # The other answer: keep the editor's version.
        call(h, "scene.set", {"path": scene, "node": "Child", "property": "position", "text": "Vector2(3, 3)"})
        h.write("scenes/level.tscn", disk_after_save.replace("Vector2(2, 2)", "Vector2(9, 9)"))
        h.tarragon("sync")
        refused_again_code, _, _ = call(h, "scene.save", {"path": scene})
        call(h, "scene.resolve", {"choice": "overwrite"})
        disk_after_overwrite = h.read("scenes/level.tscn")
        _, status_end, _ = h.tarragon("status")

        h.check(
            1,
            "a save over a file that changed on disk is refused",
            [
                ("the edit marks the scene unsaved", (edited or {}).get("unsaved") is True),
                ("sync reports the conflict: %s" % (conflict_data or {}).get("conflicts"), scene in (conflict_data or {}).get("conflicts", []) and conflict_code == 0),
                ("the editor kept its edit: %s" % (state_conflict or {}).get("text"), (state_conflict or {}).get("text") == "Vector2(1, 1)" and (state_conflict or {}).get("conflict") is True),
                ("save exits 1 (got %s) with the reason: %s" % (save_code, (saved or {}).get("refused")), save_code == 1 and (saved or {}).get("saved") is False and "changed on disk" in ((saved or {}).get("refused") or "")),
                ("the file on disk is what the other program wrote", disk_after_refusal == outside),
                ("the window asks which version to keep: %s" % [d.get("title") for d in (status_refused or {}).get("dialogs", [])], [d.get("title") for d in (status_refused or {}).get("dialogs", [])] == ["Not saved"]),
                ("reload from disk: the scene has the outside node and no unsaved edit", (state_reloaded or {}).get("text") == '&"Extra"' and (state_reloaded or {}).get("unsaved") is False and (resolved or {}).get("resolved") == [scene]),
                ("the dialog is gone: %s" % (status_resolved or {}).get("dialogs"), (status_resolved or {}).get("dialogs") == []),
                ("a save then works (exit %s) and keeps the outside node" % resave_code, resave_code == 0 and (resaved or {}).get("saved") is True and "Vector2(2, 2)" in disk_after_save and 'name="Extra"' in disk_after_save),
                ("a second conflict is refused as well (exit %s)" % refused_again_code, refused_again_code == 1),
                ("overwrite disk: the file has the editor's value", "Vector2(3, 3)" in disk_after_overwrite and "Vector2(9, 9)" not in disk_after_overwrite),
                ("no dialog is left open: %s" % (status_end or {}).get("dialogs"), (status_end or {}).get("dialogs") == []),
            ],
        )

        # 5, second half. What the editor saves is what a headless fmt writes.
        hand = "res://scenes/hand_gui.tscn"
        call(h, "scene.open", {"path": hand})
        call(h, "scene.set", {"path": hand, "node": "Child", "property": "position", "text": "Vector2(1, 1)"})
        call(h, "scene.set", {"path": hand, "node": "Child", "property": "position", "text": "Vector2(10, 20)"})
        hand_code, _, _ = call(h, "scene.save", {"path": hand})
        editor_text = h.read("scenes/hand_gui.tscn")
        recheck_code, recheck, _ = h.tarragon("fmt", "--check", "scenes/hand_gui.tscn")
        material_code, material, _ = h.tarragon("fmt", "--check", "data/tint_material.tres")
        same = without_ids(editor_text) == without_ids(headless_scene_text)
        if not same:
            print("      editor:\n        " + editor_text.strip().replace("\n", "\n        "))
        h.check(
            9,
            "an editor save and a headless fmt write the same file",
            [
                ("the editor saved the hand-written scene (exit %s)" % hand_code, hand_code == 0),
                ("the text equals the headless fmt of the same source, ids aside", same),
                ("fmt --check in the window calls the editor's file formatted (exit %s): %s" % (recheck_code, (recheck or {}).get("unformatted")), recheck_code == 0),
                ("the window, with a renderer, would write the headless material the same way (exit %s)" % material_code, material_code == 0 and (material or {}).get("files") == 1),
            ],
        )
    finally:
        h.tarragon("stop", "--force")
        try:
            gui.wait(timeout=60)
        except subprocess.TimeoutExpired:
            gui.kill()


def run_port(engine, client, source):
    work = tempfile.mkdtemp(prefix="tarragon-port-")
    project = os.path.join(work, "project")
    print("Copying %s (without .godot and .git) ..." % source)
    shutil.copytree(source, project, ignore=shutil.ignore_patterns(".godot", ".git"))
    h = Harness(engine, client, project)
    try:
        import_before, import_after = {}, {}
        settings_before = h.read("project.godot")
        before = snapshot(project, import_before)
        sync_code, sync_data, sync_seconds = h.tarragon("sync", "--timeout-ms", "3600000", timeout=3700)
        check_code, check_data, check_seconds = h.tarragon("check", "--timeout-ms", "3600000", timeout=3700)
        after = snapshot(project, import_after)
        added, removed, changed = snapshot_diff(before, after)

        # The copy has no .godot folder, so every asset is imported again, and the
        # importer writes each .import file with the options this engine version
        # has. A project made with an older version gains the new options. That is
        # the importer's doing, which the fork does not touch, and it is counted
        # apart from any other change.
        gained_options = []
        new_options = {}
        for path in list(changed):
            if not path.endswith(".import"):
                continue
            old_lines = import_before[path].replace("\r\n", "\n").split("\n")
            new_lines = import_after[path].replace("\r\n", "\n").split("\n")
            extra = [line for line in new_lines if line not in old_lines]
            if all(line in new_lines for line in old_lines) and len(new_lines) == len(old_lines) + len(extra):
                gained_options.append(path)
                for line in extra:
                    new_options[line] = new_options.get(line, 0) + 1
        changed = [path for path in changed if path not in set(gained_options)]

        # A plugin of the project may save the project settings when it loads.
        # The engine then records its own version in config/features.
        settings_diff = lines_changed(settings_before, h.read("project.godot"))
        version_marker_only = bool(settings_diff) and all(old.startswith("config/features=") for old, _ in settings_diff)
        if version_marker_only:
            changed = [path for path in changed if path != "project.godot"]
        errors = (check_data or {}).get("errors", [])
        by_kind = {}
        for error in errors:
            by_kind[error.get("kind")] = by_kind.get(error.get("kind"), 0) + 1
        print("[INFO] porting check on %s (%d files outside .godot)" % (os.path.basename(source), len(before)))
        print("      sync: exit %s, %.1f s, %d imported" % (sync_code, sync_seconds, len((sync_data or {}).get("imported", []))))
        print("      check: exit %s, %.1f s, errors by kind %s, %s files unformatted" % (check_code, check_seconds, by_kind, (check_data or {}).get("unformatted_count")))
        print("      files added: %d %s" % (len(added), added[:20]))
        print("      files removed: %d %s" % (len(removed), removed[:20]))
        print("      files changed: %d %s" % (len(changed), changed[:20]))
        print("      .import files that only gained options new in this engine version: %d" % len(gained_options))
        print("      project.godot lines changed: %s" % settings_diff)
        for line, count in sorted(new_options.items(), key=lambda item: -item[1])[:12]:
            print("        %4d x %s" % (count, line))
        for error in [e for e in errors if e.get("kind") in ("loss", "load")][:40]:
            print("      %s %s: %s" % (error.get("kind"), error.get("path"), error.get("message")))
        clean = not added and not removed and not changed
        print("[%s] nothing else in the working tree changed" % ("PASS" if clean else "FAIL"))
        return clean
    finally:
        h.tarragon("stop")
        shutil.rmtree(work, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    parser.add_argument("--skip-gui", action="store_true", help="skip the checks that open an editor window")
    parser.add_argument("--keep", action="store_true", help="keep the temporary project")
    parser.add_argument("--port", metavar="PROJECT", help="also run the porting check on a copy of this project")
    parser.add_argument("--port-only", action="store_true")
    args = parser.parse_args()

    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    print("engine: %s\nclient: %s" % (args.engine, args.tarragon))

    failed = False
    if not args.port_only:
        work = tempfile.mkdtemp(prefix="tarragon-stage2-")
        project = os.path.join(work, "fixture")
        shutil.copytree(os.path.join(HERE, "fixture"), project, ignore=shutil.ignore_patterns(".godot"))
        print("project: %s\n" % project)
        h = Harness(args.engine, args.tarragon, project)
        h.write("project.godot", PROJECT_GODOT)
        h.write("export_presets.cfg", EXPORT_PRESETS)
        try:
            check_porting_fixture(h)
            check_project_settings(h)
            check_export_presets(h)
            headless_scene_text = check_format(h)
            check_losses(h)
            check_headless_dialogs(h)
            if args.skip_gui:
                print("[SKIP] 1, 2, 9. editor window checks (--skip-gui)")
            else:
                check_window(h, headless_scene_text)
        finally:
            h.tarragon("stop", "--force")
            if args.keep:
                print("kept %s" % work)
            else:
                shutil.rmtree(work, ignore_errors=True)
        failed = any(not passed for _, _, passed in h.results)
        print("\n%d of %d checks passed" % (sum(1 for r in h.results if r[2]), len(h.results)))

    if args.port and not run_port(args.engine, args.tarragon, args.port):
        failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
