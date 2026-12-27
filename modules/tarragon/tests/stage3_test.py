#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 3.

Each check gets its own copy of a small project, so that one failing check
does not change what the next one sees.

    python modules/tarragon/tests/stage3_test.py
    python modules/tarragon/tests/stage3_test.py --skip-gui
    python modules/tarragon/tests/stage3_test.py --only 2,7
    python modules/tarragon/tests/stage3_test.py --port C:/path/to/a/project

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

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import Harness, default_binary, is_client, is_engine  # noqa: E402
from stage2_test import call, snapshot, snapshot_diff, start_window  # noqa: E402

PROJECT_GODOT = """; Fixture project for the tarragon stage 3 checks.

config_version=5

[application]

config/name="tarragon stage 3"
run/main_scene="res://levels/arena.tscn"
config/features=PackedStringArray("4.8")
config/icon="res://icon.png"

[autoload]

Game="*res://autoload/game.gd"
Unused="*res://autoload/unused.gd"

[editor_plugins]

enabled=PackedStringArray("res://addons/tool/plugin.cfg")

[global_group]

foes="Things that can be hit"

[input]

fire={
"deadzone": 0.2,
"events": []
}

[internationalization]

locale/translations=PackedStringArray("res://i18n/text.en.po", "res://i18n/text.fr.po")
"""

EXPORT_PRESETS = """[preset.0]

name="Fixture"
platform="Windows Desktop"
runnable=true
export_filter="resources"
export_files=PackedStringArray("res://actors/enemy.tscn", "res://levels/arena.tscn")
include_filter=""
exclude_filter=""
export_path="build/game.exe"

[preset.0.options]

"""

GAME_GD = """extends Node

var score := 0


func add(points: int) -> void:
	score += points
"""

ENEMY_GD = """class_name Enemy
extends Node2D

signal died(points: int)

const Common := preload("common.gd")

@export var hp := 3
@export var target: NodePath

@onready var sprite: Sprite2D = $Body/Sprite
@onready var label := get_node("Body/Label")


func _ready() -> void:
	add_to_group("foes")
	%Sprite.visible = true


func take_damage(amount: int) -> void:
	hp -= amount
	if hp <= 0:
		died.emit(Common.POINTS)
		Game.add(Common.POINTS)


func _on_hit(_area: Area2D) -> void:
	take_damage(1)
"""

COMMON_GD = """extends RefCounted

const POINTS := 10
"""

BOSS_GD = """extends "enemy.gd"


func enrage() -> void:
	hp *= 2
	take_damage(0)
	$Body/Sprite.scale = Vector2(2, 2)
"""

ENEMY_TSCN = """[gd_scene format=3 uid="uid://b3nemy1scene"]

[ext_resource type="Script" path="res://actors/enemy.gd" id="1"]
[ext_resource type="Texture2D" path="res://icon.png" id="2"]

[sub_resource type="Animation" id="anim_pulse"]
resource_name = "pulse"
tracks/0/type = "value"
tracks/0/imported = false
tracks/0/enabled = true
tracks/0/path = NodePath("Body/Sprite:modulate")
tracks/0/interp = 1
tracks/0/loop_wrap = true
tracks/0/keys = {
"times": PackedFloat32Array(0, 1),
"transitions": PackedFloat32Array(1, 1),
"update": 0,
"values": [Color(1, 1, 1, 1), Color(1, 0, 0, 1)]
}

[sub_resource type="AnimationLibrary" id="lib_main"]
_data = {
&"pulse": SubResource("anim_pulse")
}

[node name="Enemy" type="Node2D"]
script = ExtResource("1")
hp = 7
target = NodePath("Body/Sprite")

[node name="Body" type="Node2D" parent="."]

[node name="Sprite" type="Sprite2D" parent="Body"]
unique_name_in_owner = true
texture = ExtResource("2")

[node name="Label" type="Label" parent="Body"]
text = "enemy"

[node name="Hitbox" type="Area2D" parent="Body"]

[node name="Anim" type="AnimationPlayer" parent="."]
libraries = {
&"": SubResource("lib_main")
}

[connection signal="area_entered" from="Body/Hitbox" to="." method="_on_hit"]
"""

BOSS_TSCN = """[gd_scene format=3 uid="uid://b3boss1scene"]

[ext_resource type="PackedScene" path="res://actors/enemy.tscn" id="1"]
[ext_resource type="Script" path="res://actors/boss.gd" id="2"]

[node name="Boss" instance=ExtResource("1")]
script = ExtResource("2")
hp = 50

[node name="Sprite" parent="Body" index="0"]
modulate = Color(1, 0, 0, 1)
"""

ARENA_GD = """extends Node2D

const EnemyScene := preload("res://actors/enemy.tscn")
const Shared := preload("../actors/common.gd")

@export var focus: NodePath

var spawn_path := "res://actors/enemy.tscn"
var folder := "res://actors/"
var built := "res://actors/ene" + "my.tscn"
var kills := 0


func _ready() -> void:
	var foe: Enemy = $Foe
	foe.hp = 5
	foe.take_damage(1)
	foe.died.connect(_on_foe_died)
	$Foe/Body/Sprite.flip_h = true
	var anything = get_child(0)
	anything.hp = 1
	if Input.is_action_pressed("fire"):
		Game.add(1)
	for node in get_tree().get_nodes_in_group("foes"):
		node.queue_free()
	var level = load("res://levels/level_%d.tscn" % 2)
	var game = get_node("/root/Game")
	print(level, game, "fire")


func _on_foe_died(points: int) -> void:
	kills += points
"""

ARENA_TSCN = """[gd_scene format=3]

[ext_resource type="Script" path="res://levels/arena.gd" id="1"]
[ext_resource type="PackedScene" path="res://actors/enemy.tscn" id="2"]
[ext_resource type="PackedScene" path="res://actors/boss.tscn" id="3"]

[node name="Arena" type="Node2D"]
script = ExtResource("1")
focus = NodePath("Foe/Body/Sprite")

[node name="Foe" parent="." groups=["foes"] instance=ExtResource("2")]
hp = 9

[node name="Sprite" parent="Foe/Body" index="0"]
flip_v = true

[node name="Big" parent="." instance=ExtResource("3")]

[connection signal="died" from="Foe" to="." method="_on_foe_died"]

[editable path="Foe"]
"""

SHORTCUT_TRES = """[gd_resource type="Shortcut" format=3]

[sub_resource type="InputEventAction" id="1"]
action = &"fire"

[resource]
events = [SubResource("1")]
"""

CRATE_GD = """extends Node2D

const Helper := preload("helper.gd")
const Full := preload("res://props/helper.gd")
"""

CRATE_TSCN = """[gd_scene format=3 uid="uid://b3crate1scene"]

[ext_resource type="Script" path="res://props/crate.gd" id="1"]
[ext_resource type="Texture2D" path="res://icon.png" id="2"]

[node name="Crate" type="Node2D"]
script = ExtResource("1")

[node name="Sprite" type="Sprite2D" parent="."]
texture = ExtResource("2")
"""

STACK_TSCN = """[gd_scene format=3 uid="uid://b3stack1scene"]

[ext_resource type="PackedScene" uid="uid://b3crate1scene" path="res://props/crate.tscn" id="1"]

[node name="Stack" type="Node2D"]

[node name="Bottom" parent="." instance=ExtResource("1")]

[node name="Top" parent="." instance=ExtResource("1")]
position = Vector2(0, -16)
"""

PO = """msgid ""
msgstr ""
"Language: %s\\n"
"Content-Type: text/plain; charset=UTF-8\\n"

msgid "Hello"
msgstr "%s"
"""

BASE = {
    "project.godot": PROJECT_GODOT,
    "export_presets.cfg": EXPORT_PRESETS,
    "autoload/game.gd": GAME_GD,
    "autoload/unused.gd": "extends Node\n",
    "addons/tool/plugin.cfg": '[plugin]\n\nname="Tool"\ndescription=""\nauthor=""\nversion="1"\nscript="plugin.gd"\n',
    "addons/tool/plugin.gd": "@tool\nextends EditorPlugin\n",
    "i18n/text.en.po": PO % ("en", "Hello"),
    "i18n/text.fr.po": PO % ("fr", "Bonjour"),
    "actors/enemy.gd": ENEMY_GD,
    "actors/common.gd": COMMON_GD,
    "actors/boss.gd": BOSS_GD,
    "actors/enemy.tscn": ENEMY_TSCN,
    "actors/boss.tscn": BOSS_TSCN,
    "levels/arena.gd": ARENA_GD,
    "levels/arena.tscn": ARENA_TSCN,
    "props/crate.gd": CRATE_GD,
    "props/helper.gd": "extends RefCounted\n",
    "props/crate.tscn": CRATE_TSCN,
    "props/stack.tscn": STACK_TSCN,
    "shaders/common.gdshaderinc": "vec4 apply_tint(vec4 c, vec4 t) {\n\treturn c * t;\n}\n",
    "shaders/tint.gdshader": 'shader_type canvas_item;\n\n#include "res://shaders/common.gdshaderinc"\n\nuniform vec4 tint : source_color = vec4(1.0);\n\nvoid fragment() {\n\tCOLOR = apply_tint(COLOR, tint);\n}\n',
    "shaders/glow.gdshader": 'shader_type canvas_item;\n\n#include "common.gdshaderinc"\n\nvoid fragment() {\n\tCOLOR = apply_tint(COLOR, vec4(2.0));\n}\n',
    "data/shortcut.tres": SHORTCUT_TRES,
    "docs/notes.md": "The enemy scene is res://actors/enemy.tscn and the arena loads it.\n",
}


class Suite:
    def __init__(self, engine, client, work, keep):
        self.engine = engine
        self.client = client
        self.work = work
        self.keep = keep
        self.results = []
        self.current = None

    def fresh(self, name, extra=None, sync=True):
        """A new copy of the project with its own owner."""
        self.close()
        project = os.path.join(self.work, name)
        shutil.copytree(os.path.join(HERE, "fixture"), project, ignore=shutil.ignore_patterns(".godot"))
        h = Harness(self.engine, self.client, project)
        h.results = self.results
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


def exists(h, relative):
    return os.path.exists(os.path.join(h.project, relative))


def uid_of(h, path):
    _, data, _ = h.tarragon("stat", path)
    return (data or {}).get("uid") or ""


def refs(h, path):
    code, data, _ = h.tarragon("refs", path)
    return code, (data or {})


def pairs(items):
    """(path, kind) of each entry of a list of references."""
    return sorted({(item.get("path"), item.get("kind")) for item in items})


def edited_files(data):
    return sorted(item.get("path") for item in (data or {}).get("rewritten", []))


def error_list(data):
    return ["%s %s:%s %s" % (e.get("kind"), e.get("path"), e.get("line"), e.get("message")) for e in (data or {}).get("errors", [])]


def show(data, limit=40):
    for line in error_list(data)[:limit]:
        print("        " + line)


def header_uid(text):
    found = re.search(r'^\[gd_(?:scene|resource)[^\]]* uid="(uid://[a-z0-9]+)"', text)
    return found.group(1) if found else ""


def check_refs(s):
    h = s.fresh("refs")
    enemy_script_uid = uid_of(h, "res://actors/enemy.gd")
    h.write("levels/by_uid.gd", 'extends Node\n\nconst ByUid := preload("%s")\n' % enemy_script_uid)

    code, scene = refs(h, "res://actors/enemy.tscn")
    scene_refs = scene.get("references", [])
    _, common = refs(h, "res://actors/common.gd")
    _, script = refs(h, "res://actors/enemy.gd")
    _, include = refs(h, "res://shaders/common.gdshaderinc")
    _, autoload = refs(h, "res://autoload/game.gd")
    _, folder = refs(h, "res://actors")
    _, levels = refs(h, "res://levels/level_%d.tscn")
    _, arena = refs(h, "res://levels/arena.tscn")

    preload_line = [item.get("line") for item in scene_refs if item.get("path") == "res://levels/arena.gd" and item.get("kind") == "preload"]
    by_uid = [item for item in script.get("references", []) if item.get("path") == "res://levels/by_uid.gd"]
    dynamic = [item for item in levels.get("references", []) if item.get("dynamic")]
    folder_string = [item for item in folder.get("references", []) if item.get("path") == "res://levels/arena.gd" and item.get("text") == "res://actors"]
    uses = arena.get("uses", [])

    h.check(
        1,
        "tarragon refs lists every kind of reference with file and line",
        [
            ("exit 0 (got %s)" % code, code == 0),
            (
                "a scene: ext_resource, preload, string, export preset, mention: %s" % pairs(scene_refs),
                pairs(scene_refs)
                == [
                    ("res://actors/boss.tscn", "ext_resource"),
                    ("res://docs/notes.md", "mention"),
                    ("res://export_presets.cfg", "setting"),
                    ("res://levels/arena.gd", "preload"),
                    ("res://levels/arena.gd", "string"),
                    ("res://levels/arena.tscn", "ext_resource"),
                ],
            ),
            ("the preload is on line 3 of arena.gd: %s" % preload_line, preload_line == [3]),
            (
                "relative preloads of a script: %s" % sorted((i.get("path"), i.get("text")) for i in common.get("references", [])),
                sorted((i.get("path"), i.get("text")) for i in common.get("references", [])) == [("res://actors/enemy.gd", "common.gd"), ("res://levels/arena.gd", "../actors/common.gd")],
            ),
            (
                "extends, ext_resource and a preload by uid: %s" % pairs(script.get("references", [])),
                pairs(script.get("references", [])) == [("res://actors/boss.gd", "extends"), ("res://actors/enemy.tscn", "ext_resource"), ("res://levels/by_uid.gd", "preload")],
            ),
            ("the preload by uid says so: %s" % [i.get("via") for i in by_uid], [i.get("via") for i in by_uid] == ["uid"]),
            ("the file's uid is given: %s" % script.get("uid"), script.get("uid") == enemy_script_uid and enemy_script_uid.startswith("uid://")),
            ("shader includes, absolute and relative: %s" % pairs(include.get("references", [])), pairs(include.get("references", [])) == [("res://shaders/glow.gdshader", "include"), ("res://shaders/tint.gdshader", "include")]),
            ("the autoload entry of project.godot: %s" % [(i.get("path"), i.get("where")) for i in autoload.get("references", [])], [(i.get("path"), i.get("where")) for i in autoload.get("references", [])] == [("res://project.godot", "autoload/Game")]),
            ("a folder: references to anything under it, and to the folder itself", len(folder.get("references", [])) >= 8 and len(folder_string) == 1),
            ("a path put together at run time is marked dynamic: %s" % [i.get("text") for i in dynamic], [i.get("text") for i in dynamic] == ["res://levels/level_%d.tscn"]),
            ("what a scene uses, each with whether it exists: %s" % [(u.get("target"), u.get("exists")) for u in uses], [(u.get("target"), u.get("exists")) for u in uses] == [("res://levels/arena.gd", True), ("res://actors/enemy.tscn", True), ("res://actors/boss.tscn", True)]),
        ],
    )


def check_move_file(s):
    h = s.fresh("mv_file")
    script_uid = uid_of(h, "res://actors/enemy.gd")
    icon_uid = uid_of(h, "res://icon.png")

    before = snapshot(h.project)
    dry_code, dry, _ = h.tarragon("mv", "--dry-run", "actors/enemy.gd", "foes/enemy.gd")
    dry_diff = snapshot_diff(before, snapshot(h.project))

    code_1, moved_1, _ = h.tarragon("mv", "actors/enemy.gd", "foes/enemy.gd")
    code_2, moved_2, _ = h.tarragon("mv", "icon.png", "art/icon.png")
    code_3, moved_3, _ = h.tarragon("mv", "autoload/game.gd", "core/game.gd")
    code_4, moved_4, _ = h.tarragon("mv", "levels/arena.tscn", "stages/arena.tscn")
    code_5, moved_5, _ = h.tarragon("mv", "shaders/common.gdshaderinc", "shaders/lib/common.gdshaderinc")
    os.makedirs(os.path.join(h.project, "scenes"), exist_ok=True)
    notes_before = h.read("docs/notes.md")
    code_6, moved_6, _ = h.tarragon("mv", "actors/enemy.tscn", "scenes")
    exists_code, exists_data, _ = h.tarragon("mv", "actors/boss.gd", "foes/enemy.gd")
    missing_code, _, _ = h.tarragon("mv", "actors/nothing.gd", "foes/nothing.gd")
    check_code, check_data, _ = h.tarragon("check")
    if check_code != 0:
        show(check_data)

    project = h.read("project.godot")
    presets = h.read("export_presets.cfg")
    arena_gd = h.read("levels/arena.gd")
    enemy_tscn = h.read("scenes/enemy.tscn") if exists(h, "scenes/enemy.tscn") else ""
    unverified = [(i.get("path"), i.get("text")) for i in (moved_6 or {}).get("unverified", [])]
    mentions = [i.get("path") for i in (moved_6 or {}).get("mentions", [])]

    h.check(
        2,
        "tarragon mv moves a file with its sidecars and rewrites every reference",
        [
            ("--dry-run exits 0 (got %s), lists the edits %s and writes nothing %s" % (dry_code, edited_files(dry), dry_diff), dry_code == 0 and edited_files(dry) == ["res://actors/boss.gd", "res://actors/enemy.gd", "res://actors/enemy.tscn"] and dry_diff == ([], [], [])),
            ("a script: exit 0 (got %s), the file and its .uid are at the new path only" % code_1, code_1 == 0 and exists(h, "foes/enemy.gd") and exists(h, "foes/enemy.gd.uid") and not exists(h, "actors/enemy.gd") and not exists(h, "actors/enemy.gd.uid")),
            ("its uid is unchanged: %s" % uid_of(h, "res://foes/enemy.gd"), uid_of(h, "res://foes/enemy.gd") == script_uid and script_uid != ""),
            ("a relative extends is respelled", 'extends "../foes/enemy.gd"' in h.read("actors/boss.gd")),
            ("the file's own relative preload is respelled", 'preload("../actors/common.gd")' in h.read("foes/enemy.gd")),
            ("the project has no errors after the move: %s" % error_list(moved_1), (moved_1 or {}).get("errors") == []),
            ("a texture: exit 0 (got %s), .import follows, uid unchanged: %s" % (code_2, uid_of(h, "res://art/icon.png")), code_2 == 0 and exists(h, "art/icon.png.import") and not exists(h, "icon.png.import") and uid_of(h, "res://art/icon.png") == icon_uid and icon_uid != ""),
            ("project.godot names the icon at its new path", 'config/icon="res://art/icon.png"' in project),
            ("an autoload: exit 0 (got %s), the entry keeps its star" % code_3, code_3 == 0 and 'Game="*res://core/game.gd"' in project),
            ("the main scene: exit 0 (got %s), project.godot and the export preset follow" % code_4, code_4 == 0 and 'run/main_scene="res://stages/arena.tscn"' in project and '"res://stages/arena.tscn")' in presets),
            ("a shader include: exit 0 (got %s), absolute and relative forms" % code_5, code_5 == 0 and '#include "res://shaders/lib/common.gdshaderinc"' in h.read("shaders/tint.gdshader") and '#include "lib/common.gdshaderinc"' in h.read("shaders/glow.gdshader")),
            ("into an existing folder: exit 0 (got %s)" % code_6, code_6 == 0 and exists(h, "scenes/enemy.tscn")),
            ("preload and string in a script", 'preload("res://scenes/enemy.tscn")' in arena_gd and 'spawn_path := "res://scenes/enemy.tscn"' in arena_gd),
            ("ext_resource lines of other scenes", 'path="res://scenes/enemy.tscn"' in h.read("actors/boss.tscn") and 'path="res://scenes/enemy.tscn"' in h.read("stages/arena.tscn")),
            ("the moved scene names the moved script and texture", 'path="res://foes/enemy.gd"' in enemy_tscn and 'path="res://art/icon.png"' in enemy_tscn),
            ("the export preset", 'export_files=PackedStringArray("res://scenes/enemy.tscn", "res://stages/arena.tscn")' in presets),
            ("a path put together at run time is reported, not rewritten: %s" % unverified, unverified == [("res://levels/arena.gd", "res://actors/ene")] and '"res://actors/ene" + "my.tscn"' in arena_gd),
            ("a documentation file is reported, not rewritten: %s" % mentions, mentions == ["res://docs/notes.md"] and h.read("docs/notes.md") == notes_before),
            ("a move onto an existing file is refused (exit %s): %s" % (exists_code, (exists_data or {}).get("message")), exists_code == 1 and exists(h, "actors/boss.gd")),
            ("a move of a missing file is refused (exit %s)" % missing_code, missing_code == 1),
            ("tarragon check is clean (exit %s)" % check_code, check_code == 0),
        ],
    )


def check_move_folder(s):
    h = s.fresh("mv_folder")
    script_uid = uid_of(h, "res://actors/enemy.gd")
    boss_before = h.read("actors/boss.gd")
    enemy_before = h.read("actors/enemy.gd")

    code, moved, _ = h.tarragon("mv", "actors", "characters")
    several_code, several, _ = h.tarragon("mv", "shaders/tint.gdshader", "shaders/glow.gdshader", "fx")
    check_code, check_data, _ = h.tarragon("check")
    if check_code != 0:
        show(check_data)
    arena_gd = h.read("levels/arena.gd")
    arena_tscn = h.read("levels/arena.tscn")

    h.check(
        3,
        "tarragon mv moves a folder",
        [
            ("exit 0 (got %s), the folder is at the new path only" % code, code == 0 and exists(h, "characters/enemy.gd") and not exists(h, "actors")),
            ("references between the moved files that are relative are untouched", h.read("characters/boss.gd") == boss_before and h.read("characters/enemy.gd") == enemy_before),
            ("a script uid is unchanged: %s" % uid_of(h, "res://characters/enemy.gd"), uid_of(h, "res://characters/enemy.gd") == script_uid and script_uid != ""),
            ("absolute references between the moved files follow", 'path="res://characters/enemy.gd"' in h.read("characters/enemy.tscn") and 'path="res://characters/enemy.tscn"' in h.read("characters/boss.tscn")),
            ("from outside: preload, relative preload, string", 'preload("res://characters/enemy.tscn")' in arena_gd and 'preload("../characters/common.gd")' in arena_gd and 'spawn_path := "res://characters/enemy.tscn"' in arena_gd),
            ("a string that names the folder keeps its trailing slash", 'folder := "res://characters/"' in arena_gd),
            ("the start of a path under the folder follows", '"res://characters/ene" + "my.tscn"' in arena_gd),
            ("scenes and the export preset", 'path="res://characters/enemy.tscn"' in arena_tscn and 'path="res://characters/boss.tscn"' in arena_tscn and '"res://characters/enemy.tscn"' in h.read("export_presets.cfg")),
            ("no errors after the move: %s" % error_list(moved), (moved or {}).get("errors") == []),
            ("several files into a new folder (exit %s): a relative include is respelled from there" % several_code, several_code == 0 and exists(h, "fx/tint.gdshader") and exists(h, "fx/glow.gdshader") and not exists(h, "shaders/glow.gdshader") and '#include "../shaders/common.gdshaderinc"' in h.read("fx/glow.gdshader") and '#include "res://shaders/common.gdshaderinc"' in h.read("fx/tint.gdshader")),
            ("tarragon check is clean (exit %s)" % check_code, check_code == 0),
        ],
    )


def check_shell_move(s):
    h = s.fresh("shell_mv")
    script_uid = uid_of(h, "res://actors/common.gd")
    icon_uid = uid_of(h, "res://icon.png")
    sidecar = h.read("actors/common.gd.uid")
    h.write("levels/extra.tscn", '[gd_scene format=3]\n\n[ext_resource type="Texture2D" uid="%s" path="res://icon.png" id="1"]\n\n[node name="Extra" type="Sprite2D"]\ntexture = ExtResource("1")\n' % icon_uid)
    h.tarragon("sync")

    # What a shell or git does: the files move, the sidecars stay behind.
    os.makedirs(os.path.join(h.project, "shared"))
    os.makedirs(os.path.join(h.project, "art"))
    shutil.move(os.path.join(h.project, "actors", "common.gd"), os.path.join(h.project, "shared", "common.gd"))
    shutil.move(os.path.join(h.project, "icon.png"), os.path.join(h.project, "art", "icon.png"))
    before = snapshot(h.project)

    sync_code, sync_data, _ = h.tarragon("sync")
    moved = sorted((m.get("from"), m.get("to")) for m in (sync_data or {}).get("moved", []))
    reference_errors = sorted({e.get("path") for e in (sync_data or {}).get("errors", []) if e.get("kind") == "reference"})
    added, removed, changed = snapshot_diff(before, snapshot(h.project))

    doctor_code, doctor, _ = h.tarragon("doctor")
    findings = (doctor or {}).get("findings", [])
    stale = [f for f in findings if f.get("kind") == "stale_path"]
    dangling = [f for f in findings if f.get("kind") == "dangling_path"]

    fix_code, fixed, _ = h.tarragon("doctor", "--fix")
    check_code, check_data, _ = h.tarragon("check")
    if check_code != 0:
        show(check_data)
    again_code, again, _ = h.tarragon("doctor")

    h.check(
        4,
        "a move made in a shell keeps its uid, is reported, and tarragon doctor --fix repairs the references",
        [
            ("sync reports both moves: %s" % moved, moved == [("res://actors/common.gd", "res://shared/common.gd"), ("res://icon.png", "res://art/icon.png")]),
            ("the sidecars were taken to the moved files and nothing else changed: +%s -%s ~%s" % (added, removed, changed), added == ["art/icon.png.import", "shared/common.gd.uid"] and removed == ["actors/common.gd.uid", "icon.png.import"] and changed == []),
            ("the script kept its uid: %s" % uid_of(h, "res://shared/common.gd"), uid_of(h, "res://shared/common.gd") == script_uid and h.read("shared/common.gd.uid") == sidecar),
            ("the texture kept its uid: %s" % uid_of(h, "res://art/icon.png"), uid_of(h, "res://art/icon.png") == icon_uid),
            ("sync exits 1 (got %s) and names each file with a stale reference: %s" % (sync_code, reference_errors), sync_code == 1 and reference_errors == ["res://actors/enemy.gd", "res://actors/enemy.tscn", "res://levels/arena.gd", "res://project.godot", "res://props/crate.tscn"]),
            ("doctor exits 1 (got %s) and marks them fixable: %s" % (doctor_code, sorted((f.get("path"), f.get("moved_to")) for f in dangling)), doctor_code == 1 and len(dangling) == 5 and all(f.get("fixable") for f in dangling)),
            ("an ext_resource that the uid still finds is a stale path: %s" % [(f.get("path"), f.get("moved_to")) for f in stale], [(f.get("path"), f.get("moved_to")) for f in stale] == [("res://levels/extra.tscn", "res://art/icon.png")]),
            ("doctor --fix repairs all six (exit %s, fixed %s)" % (fix_code, (fixed or {}).get("fixed")), fix_code == 0 and (fixed or {}).get("fixed") == 6),
            ("the references name the new paths", 'preload("../shared/common.gd")' in h.read("actors/enemy.gd") and 'preload("../shared/common.gd")' in h.read("levels/arena.gd") and 'path="res://art/icon.png"' in h.read("actors/enemy.tscn") and 'path="res://art/icon.png"' in h.read("levels/extra.tscn") and 'config/icon="res://art/icon.png"' in h.read("project.godot")),
            ("tarragon check is clean (exit %s)" % check_code, check_code == 0),
            ("doctor finds nothing more (exit %s): %s" % (again_code, (again or {}).get("counts")), again_code == 0 and (again or {}).get("findings") == []),
        ],
    )


def check_remove(s):
    h = s.fresh("rm")
    refused_code, refused, _ = h.tarragon("rm", "--permanent", "actors/enemy.tscn")
    referrers = sorted({r.get("path") for r in (refused or {}).get("referrers", [])})
    still_there = exists(h, "actors/enemy.tscn")
    list_code, listed, _ = h.tarragon("rm", "--permanent", "autoload/unused.gd")
    dry_code, _, _ = h.tarragon("rm", "--dry-run", "--force", "--permanent", "autoload/unused.gd")
    dry_kept = exists(h, "autoload/unused.gd")

    force_code, forced, _ = h.tarragon("rm", "--force", "--permanent", "autoload/unused.gd", "addons/tool", "i18n/text.fr.po")
    project = h.read("project.godot")
    cleaned = sorted((c.get("key"), c.get("removed")) for c in (forced or {}).get("cleaned", []))
    _, status, _ = h.tarragon("status")

    scene_code, scene, _ = h.tarragon("rm", "--force", "--permanent", "actors/enemy.tscn")
    dangling = sorted({r.get("path") for r in (scene or {}).get("dangling", [])})

    h.check(
        5,
        "tarragon rm refuses while something refers to the file, and --force cleans the project lists",
        [
            ("refused with exit 1 (got %s) and the file is still there" % refused_code, refused_code == 1 and still_there and (refused or {}).get("ok") is False),
            ("the referrers are listed: %s" % referrers, referrers == ["res://actors/boss.tscn", "res://export_presets.cfg", "res://levels/arena.gd", "res://levels/arena.tscn"]),
            ("an autoload entry is a reference too (exit %s): %s" % (list_code, [(r.get("path"), r.get("where")) for r in (listed or {}).get("referrers", [])]), list_code == 1 and [(r.get("path"), r.get("where")) for r in (listed or {}).get("referrers", [])] == [("res://project.godot", "autoload/Unused")]),
            ("--dry-run deletes nothing (exit %s)" % dry_code, dry_code == 0 and dry_kept),
            ("--force exits 0 (got %s) and the files and sidecars are gone" % force_code, force_code == 0 and not exists(h, "autoload/unused.gd") and not exists(h, "autoload/unused.gd.uid") and not exists(h, "addons/tool") and not exists(h, "i18n/text.fr.po")),
            ("the autoload line is gone and the other stays", "Unused=" not in project and 'Game="*res://autoload/game.gd"' in project),
            ("the plugin and translation entries are gone", "enabled=PackedStringArray()" in project and 'locale/translations=PackedStringArray("res://i18n/text.en.po")' in project),
            ("project.godot changed in those three places only", project == PROJECT_GODOT.replace('Unused="*res://autoload/unused.gd"\n', "").replace('PackedStringArray("res://addons/tool/plugin.cfg")', "PackedStringArray()").replace(', "res://i18n/text.fr.po"', "")),
            ("the answer says what was cleaned: %s" % cleaned, cleaned == [("autoload/Unused", "res://autoload/unused.gd"), ("editor_plugins/enabled", "res://addons/tool/plugin.cfg"), ("internationalization/locale/translations", "res://i18n/text.fr.po")]),
            ("nothing is left dangling and no dialog was shown: %s" % (status or {}).get("dialogs"), (forced or {}).get("dangling") == [] and (status or {}).get("dialogs") == []),
            ("a forced delete of a scene in use (exit %s) cleans the export preset and lists what dangles: %s" % (scene_code, dangling), scene_code == 0 and not exists(h, "actors/enemy.tscn") and 'export_files=PackedStringArray("res://levels/arena.tscn")' in h.read("export_presets.cfg") and dangling == ["res://actors/boss.tscn", "res://levels/arena.gd", "res://levels/arena.tscn"]),
        ],
    )


def check_copy(s):
    h = s.fresh("cp")
    icon_import = h.read("icon.png.import")
    h.write("icon.png.import", icon_import.replace("mipmaps/generate=false", "mipmaps/generate=true"))
    h.tarragon("sync")
    icon_uid = uid_of(h, "res://icon.png")
    arena_before = h.read("levels/arena.tscn")

    code_1, copied_1, _ = h.tarragon("cp", "props/crate.tscn", "props/crate_two.tscn")
    one = h.read("props/crate_two.tscn") if exists(h, "props/crate_two.tscn") else ""
    code_2, copied_2, _ = h.tarragon("cp", "props", "props2")
    crate = h.read("props2/crate.tscn") if exists(h, "props2/crate.tscn") else ""
    stack = h.read("props2/stack.tscn") if exists(h, "props2/stack.tscn") else ""
    crate_gd = h.read("props2/crate.gd") if exists(h, "props2/crate.gd") else ""
    os.makedirs(os.path.join(h.project, "art"), exist_ok=True)
    code_3, copied_3, _ = h.tarragon("cp", "icon.png", "art/icon2.png")
    copy_import = h.read("art/icon2.png.import") if exists(h, "art/icon2.png.import") else ""
    _, icon_stat, _ = h.tarragon("stat", "res://art/icon2.png")
    exists_code, _, _ = h.tarragon("cp", "props/crate.tscn", "props/stack.tscn")
    check_code, check_data, _ = h.tarragon("check")
    if check_code != 0:
        show(check_data)
    doctor_code, doctor, _ = h.tarragon("doctor")

    uid_sidecars = {name: h.read(name).strip() for name in ("props/crate.gd.uid", "props2/crate.gd.uid") if exists(h, name)}

    h.check(
        6,
        "tarragon cp gives every copy a uid of its own and points copied files at each other",
        [
            ("a scene: exit 0 (got %s), the copy differs in its uid only: %s" % (code_1, header_uid(one)), code_1 == 0 and header_uid(one) not in ("", "uid://b3crate1scene") and one.replace(header_uid(one), "uid://b3crate1scene") == CRATE_TSCN),
            ("the engine knows both under their own uids", uid_of(h, "res://props/crate.tscn") == "uid://b3crate1scene" and uid_of(h, "res://props/crate_two.tscn") == header_uid(one)),
            ("a folder: exit 0 (got %s), %s files" % (code_2, (copied_2 or {}).get("files")), code_2 == 0 and (copied_2 or {}).get("files") == 5),
            ("a copied scene has a new uid and names the copied script: %s" % header_uid(crate), header_uid(crate) not in ("", "uid://b3crate1scene", header_uid(one)) and 'path="res://props2/crate.gd"' in crate and 'path="res://icon.png"' in crate),
            ("a scene that instanced it instances the copy, by path and by uid", 'uid="%s" path="res://props2/crate.tscn"' % header_uid(crate) in stack and header_uid(stack) not in ("", "uid://b3stack1scene")),
            ("a script: the relative preload is as it was, the absolute one leads to the copy", 'preload("helper.gd")' in crate_gd and 'preload("res://props2/helper.gd")' in crate_gd),
            ("the copied script has its own .uid: %s" % uid_sidecars, len(set(uid_sidecars.values())) == 2),
            ("the originals and their users are untouched", h.read("props/crate.tscn") == CRATE_TSCN and h.read("props/stack.tscn") == STACK_TSCN and h.read("levels/arena.tscn") == arena_before),
            ("a texture: exit 0 (got %s), a uid of its own: %s" % (code_3, (icon_stat or {}).get("uid")), code_3 == 0 and (icon_stat or {}).get("uid") not in ("", None, icon_uid)),
            ("it keeps the import settings and imports: valid %s" % (icon_stat or {}).get("import_valid"), "mipmaps/generate=true" in copy_import and 'source_file="res://art/icon2.png"' in copy_import and (icon_stat or {}).get("import_valid") is True),
            ("a copy onto an existing file is refused (exit %s)" % exists_code, exists_code == 1 and h.read("props/stack.tscn") == STACK_TSCN),
            ("tarragon check is clean (exit %s)" % check_code, check_code == 0),
            ("doctor finds no shared uid (exit %s): %s" % (doctor_code, (doctor or {}).get("counts")), doctor_code == 0 and "duplicate_uid" not in (doctor or {}).get("counts", {})),
        ],
    )


def check_rename_members(s):
    h = s.fresh("rename_members")
    slime_before = h.read("data/slime.tres")
    data_before = h.read("data/enemy_data.gd")
    before = snapshot(h.project)
    dry_code, dry, _ = h.tarragon("rename", "--dry-run", "property", "Enemy.hp", "health")
    dry_diff = snapshot_diff(before, snapshot(h.project))

    code_p, prop, _ = h.tarragon("rename", "property", "Enemy.hp", "health")
    unresolved = [(u.get("path"), u.get("text")) for u in (prop or {}).get("unresolved", [])]
    code_s, sig, _ = h.tarragon("rename", "signal", "Enemy.died", "defeated")
    code_m, method, _ = h.tarragon("rename", "method", "Enemy.take_damage", "hurt")
    code_c, callback, _ = h.tarragon("rename", "method", "Enemy._on_hit", "_on_area")
    code_k, klass, _ = h.tarragon("rename", "class", "Enemy", "Monster")
    code_d, data_class, _ = h.tarragon("rename", "class", "EnemyData", "MonsterData")
    wrong_code, wrong, _ = h.tarragon("rename", "signal", "Monster.health", "life")
    taken_code, taken, _ = h.tarragon("rename", "class", "Monster", "Player")
    check_code, check_data, _ = h.tarragon("check")
    if check_code != 0:
        show(check_data)

    enemy = h.read("actors/enemy.gd")
    boss = h.read("actors/boss.gd")
    arena = h.read("levels/arena.gd")
    enemy_tscn = h.read("actors/enemy.tscn")
    arena_tscn = h.read("levels/arena.tscn")
    expected_enemy = (
        ENEMY_GD.replace("class_name Enemy", "class_name Monster")
        .replace("signal died(", "signal defeated(")
        .replace("@export var hp := 3", "@export var health := 3")
        .replace("func take_damage(", "func hurt(")
        .replace("\thp -= amount\n\tif hp <= 0:\n\t\tdied.emit(", "\thealth -= amount\n\tif health <= 0:\n\t\tdefeated.emit(")
        .replace("func _on_hit(", "func _on_area(")
        .replace("\ttake_damage(1)", "\thurt(1)")
    )
    expected_arena = (
        ARENA_GD.replace("var foe: Enemy = $Foe", "var foe: Monster = $Foe")
        .replace("foe.hp = 5", "foe.health = 5")
        .replace("foe.take_damage(1)", "foe.hurt(1)")
        .replace("foe.died.connect(", "foe.defeated.connect(")
    )

    h.check(
        7,
        "tarragon rename rewrites a class and its members where the engine resolves them",
        [
            ("--dry-run exits 0 (got %s), lists edits in %s and writes nothing" % (dry_code, edited_files(dry)), dry_code == 0 and dry_diff == ([], [], []) and edited_files(dry) == ["res://actors/boss.gd", "res://actors/boss.tscn", "res://actors/enemy.gd", "res://actors/enemy.tscn", "res://levels/arena.gd", "res://levels/arena.tscn"]),
            ("each rename exits 0: %s" % [code_p, code_s, code_m, code_c, code_k, code_d], [code_p, code_s, code_m, code_c, code_k, code_d] == [0] * 6),
            ("the declaring script is rewritten in full", enemy == expected_enemy),
            ("a script that extends it by path", boss == BOSS_GD.replace("hp *= 2", "health *= 2").replace("take_damage(0)", "hurt(0)")),
            ("a script that uses it through a typed variable, and nothing else in that script", arena == expected_arena),
            ("a use through an untyped value is listed and left alone: %s" % unresolved, ("res://levels/arena.gd", ".hp") in unresolved and "anything.hp = 1" in arena),
            ("the property on the scene's own node, and the connection's method", "\nhealth = 7\n" in enemy_tscn and 'method="_on_area"' in enemy_tscn and "\nhp = " not in enemy_tscn),
            ("the property on an inheriting scene", "\nhealth = 50\n" in h.read("actors/boss.tscn")),
            ("the property on an instance, and the connection's signal", "\nhealth = 9\n" in arena_tscn and 'signal="defeated" from="Foe"' in arena_tscn),
            ("a property of the same name on another class is untouched", h.read("data/slime.tres") == slime_before.replace('script_class="EnemyData"', 'script_class="MonsterData"') and h.read("data/enemy_data.gd") == data_before.replace("class_name EnemyData", "class_name MonsterData")),
            ("a class rename reaches script_class of a resource", 'script_class="MonsterData"' in h.read("data/slime.tres")),
            ("asking for a signal that is a property is refused (exit %s): %s" % (wrong_code, (wrong or {}).get("message")), wrong_code == 1),
            ("a name that is taken is refused (exit %s): %s" % (taken_code, (taken or {}).get("message")), taken_code == 1),
            ("tarragon check is clean (exit %s)" % check_code, check_code == 0),
        ],
    )


def check_rename_names(s):
    h = s.fresh("rename_names")
    code_a, autoload, _ = h.tarragon("rename", "autoload", "Game", "Session")
    code_i, action, _ = h.tarragon("rename", "action", "fire", "shoot")
    action_unresolved = [(u.get("path"), u.get("text")) for u in (action or {}).get("unresolved", [])]
    code_g, group, _ = h.tarragon("rename", "group", "foes", "monsters")
    missing_code, _, _ = h.tarragon("rename", "action", "nothing", "something")
    check_code, check_data, _ = h.tarragon("check")
    if check_code != 0:
        show(check_data)

    project = h.read("project.godot")
    arena = h.read("levels/arena.gd")
    enemy = h.read("actors/enemy.gd")
    expected_project = PROJECT_GODOT.replace('Game="*res://', 'Session="*res://').replace("fire={", "shoot={").replace('foes="Things', 'monsters="Things')
    expected_arena = (
        ARENA_GD.replace("Game.add(1)", "Session.add(1)")
        .replace('get_node("/root/Game")', 'get_node("/root/Session")')
        .replace('is_action_pressed("fire")', 'is_action_pressed("shoot")')
        .replace('get_nodes_in_group("foes")', 'get_nodes_in_group("monsters")')
    )

    h.check(
        8,
        "tarragon rename rewrites an autoload, an input action and a group",
        [
            ("each rename exits 0: %s" % [code_a, code_i, code_g], [code_a, code_i, code_g] == [0, 0, 0]),
            ("project.godot changed in the three names only", project == expected_project),
            ("the script that uses all three", arena == expected_arena),
            ("the autoload and the group in another script", enemy == ENEMY_GD.replace("Game.add(", "Session.add(").replace('add_to_group("foes")', 'add_to_group("monsters")')),
            ("the action inside a shortcut resource", 'action = &"shoot"' in h.read("data/shortcut.tres")),
            ("the group on a node of a scene", 'groups=["monsters"]' in h.read("levels/arena.tscn")),
            ("a string that only spells the action is listed and left alone: %s" % action_unresolved, action_unresolved == [("res://levels/arena.gd", '"fire"')] and 'print(level, game, "fire")' in arena),
            ("an action that does not exist is refused (exit %s)" % missing_code, missing_code == 1),
            ("tarragon check is clean (exit %s)" % check_code, check_code == 0),
        ],
    )


def check_rename_node(s):
    h = s.fresh("rename_node")
    code_1, first, _ = h.tarragon("rename", "node", "actors/enemy.tscn", "Body/Sprite", "Skin")
    enemy_tscn_1 = h.read("actors/enemy.tscn")
    code_2, second, _ = h.tarragon("rename", "node", "actors/enemy.tscn", "Body", "Torso")
    taken_code, taken, _ = h.tarragon("rename", "node", "actors/enemy.tscn", "Torso/Label", "Skin")
    foreign_code, foreign, _ = h.tarragon("rename", "node", "levels/arena.tscn", "Foe/Torso", "Chest")
    check_code, check_data, _ = h.tarragon("check")
    if check_code != 0:
        show(check_data)

    enemy_tscn = h.read("actors/enemy.tscn")
    expected_first = ENEMY_TSCN.replace('NodePath("Body/Sprite:modulate")', 'NodePath("Body/Skin:modulate")').replace('target = NodePath("Body/Sprite")', 'target = NodePath("Body/Skin")').replace('[node name="Sprite" type="Sprite2D" parent="Body"]', '[node name="Skin" type="Sprite2D" parent="Body"]')
    expected_second = (
        expected_first.replace('NodePath("Body/Skin', 'NodePath("Torso/Skin')
        .replace('[node name="Body" type="Node2D" parent="."]', '[node name="Torso" type="Node2D" parent="."]')
        .replace('parent="Body"', 'parent="Torso"')
        .replace('from="Body/Hitbox"', 'from="Torso/Hitbox"')
    )
    expected_enemy_gd = ENEMY_GD.replace("$Body/Sprite", "$Torso/Skin").replace('get_node("Body/Label")', 'get_node("Torso/Label")').replace("%Sprite.visible", "%Skin.visible")
    expected_arena_tscn = ARENA_TSCN.replace('NodePath("Foe/Body/Sprite")', 'NodePath("Foe/Torso/Skin")').replace('[node name="Sprite" parent="Foe/Body" index="0"]', '[node name="Skin" parent="Foe/Torso" index="0"]')

    h.check(
        9,
        "tarragon rename node rewrites the node paths that name it",
        [
            ("a leaf: exit 0 (got %s); name, NodePath property and animation track" % code_1, code_1 == 0 and enemy_tscn_1 == expected_first),
            ("a parent: exit 0 (got %s); children, connection, paths through it" % code_2, code_2 == 0 and enemy_tscn == expected_second),
            ("$Path, %%Unique and get_node in the attached script", h.read("actors/enemy.gd") == expected_enemy_gd),
            ("a scene that inherits it: the changed node and its script", h.read("actors/boss.tscn") == BOSS_TSCN.replace('[node name="Sprite" parent="Body" index="0"]', '[node name="Skin" parent="Torso" index="0"]') and "$Torso/Skin.scale" in h.read("actors/boss.gd")),
            ("a scene that instances it: the changed node and a NodePath property", h.read("levels/arena.tscn") == expected_arena_tscn),
            ("the script of the instancing scene", "$Foe/Torso/Skin.flip_h = true" in h.read("levels/arena.gd")),
            ("a name a sibling has is refused (exit %s): %s" % (taken_code, (taken or {}).get("message")), taken_code == 1),
            ("a node that comes from an instance is refused with where to rename it (exit %s)" % foreign_code, foreign_code == 1 and "defines" in ((foreign or {}).get("message") or "")),
            ("tarragon check is clean (exit %s)" % check_code, check_code == 0),
        ],
    )


def check_doctor(s):
    broken = {
        "broken/dangling.tscn": '[gd_scene format=3]\n\n[ext_resource type="Texture2D" path="res://broken/nothing.png" id="1"]\n\n[node name="Dangling" type="Sprite2D"]\ntexture = ExtResource("1")\n',
        "broken/stale.tscn": '[gd_scene format=3]\n\n[ext_resource type="PackedScene" uid="uid://b3crate1scene" path="res://old/crate.tscn" id="1"]\n\n[node name="Stale" type="Node2D"]\n\n[node name="Crate" parent="." instance=ExtResource("1")]\n',
        "broken/mismatch.tscn": '[gd_scene format=3]\n\n[ext_resource type="PackedScene" uid="uid://b3crate1scene" path="res://actors/boss.tscn" id="1"]\n\n[node name="Mismatch" type="Node2D"]\n\n[node name="Boss" parent="." instance=ExtResource("1")]\n',
        "broken/unknown.tscn": '[gd_scene format=3]\n\n[ext_resource type="PackedScene" uid="uid://bnobodyhasthis" path="res://actors/boss.tscn" id="1"]\n\n[node name="Unknown" type="Node2D"]\n\n[node name="Boss" parent="." instance=ExtResource("1")]\n',
        "broken/twice.tscn": '[gd_scene format=3]\n\n[sub_resource type="Gradient" id="1"]\n\n[sub_resource type="Gradient" id="1"]\n\n[node name="Twice" type="Node2D"]\n',
        "broken/input.gd": 'extends Node\n\nvar later := "uid://bnothinghere1"\n\n\nfunc _process(_delta: float) -> void:\n\tif Input.is_action_pressed("jump"):\n\t\tpass\n\tif Input.is_action_pressed("fire") or Input.is_action_pressed("ui_accept"):\n\t\tpass\n',
        "broken/ghost.gd.uid": "uid://bghost1script\n",
        "broken/ghost.png.import": '[remap]\n\nimporter="texture"\ntype="CompressedTexture2D"\nuid="uid://bghost1texture"\n',
        # The same file twice, uid and all, as a copy made in a file manager leaves it.
        "broken/twin_a.tscn": '[gd_scene format=3 uid="uid://b3twin1scene"]\n\n[node name="Twin" type="Node2D"]\n',
        "broken/twin_b.tscn": '[gd_scene format=3 uid="uid://b3twin1scene"]\n\n[node name="Twin" type="Node2D"]\n',
    }
    h = s.fresh("doctor", extra=broken, sync=False)
    h.tarragon("sync")
    before = snapshot(h.project)
    code, report, _ = h.tarragon("doctor")
    untouched = snapshot_diff(before, snapshot(h.project))
    findings = (report or {}).get("findings", [])
    by_kind = {}
    for finding in findings:
        by_kind.setdefault(finding.get("kind"), []).append(finding)

    def where(kind):
        return sorted((f.get("path"), f.get("fixable")) for f in by_kind.get(kind, []))

    fix_code, fixed, _ = h.tarragon("doctor", "--fix")
    after_code, after, _ = h.tarragon("doctor")
    left = sorted((after or {}).get("counts", {}).items())
    dup_uids = {header_uid(h.read("broken/twin_a.tscn")), header_uid(h.read("broken/twin_b.tscn"))}
    for kind in sorted(by_kind):
        for finding in by_kind[kind]:
            print("        %-15s %s:%s %s" % (kind, finding.get("path"), finding.get("line"), finding.get("message")))

    h.check(
        10,
        "tarragon doctor finds broken references and identities, and --fix repairs the ones with one answer",
        [
            ("exit 1 (got %s) and no file is written without --fix: %s" % (code, untouched), code == 1 and untouched == ([], [], [])),
            ("a path that names no file: %s" % where("dangling_path"), where("dangling_path") == [("res://broken/dangling.tscn", False)]),
            ("a path out of date while the uid finds the file: %s" % where("stale_path"), where("stale_path") == [("res://broken/stale.tscn", True)]),
            ("a uid that belongs to another file: %s" % where("uid_mismatch"), where("uid_mismatch") == [("res://broken/mismatch.tscn", True)]),
            ("a uid that belongs to no file: %s" % where("unknown_uid"), where("unknown_uid") == [("res://broken/unknown.tscn", True)]),
            ("a uid:// string that finds nothing: %s" % where("dangling_uid"), where("dangling_uid") == [("res://broken/input.gd", False)]),
            ("two files with one uid: %s" % where("duplicate_uid"), len(where("duplicate_uid")) == 1 and where("duplicate_uid")[0][1] is True),
            ("sidecars whose file is gone: %s" % where("orphan_sidecar"), where("orphan_sidecar") == [("res://broken/ghost.gd.uid", True), ("res://broken/ghost.png.import", False)]),
            ("an id used twice in one file: %s" % where("duplicate_id"), where("duplicate_id") == [("res://broken/twice.tscn", False)]),
            ("an input action that is not defined, and only that one: %s" % [(f.get("path"), f.get("line")) for f in by_kind.get("unknown_action", [])], [(f.get("path"), f.get("line")) for f in by_kind.get("unknown_action", [])] == [("res://broken/input.gd", 7)]),
            ("--fix reports five repairs (fixed %s)" % (fixed or {}).get("fixed"), (fixed or {}).get("fixed") == 5 and fix_code == 1),
            ("the stale path is brought up to date", 'uid="uid://b3crate1scene" path="res://props/crate.tscn"' in h.read("broken/stale.tscn")),
            ("the wrong and the unknown uid are replaced with the uid of the file at the path", 'uid="uid://b3boss1scene" path="res://actors/boss.tscn"' in h.read("broken/mismatch.tscn") and 'uid="uid://b3boss1scene" path="res://actors/boss.tscn"' in h.read("broken/unknown.tscn")),
            ("the two files have different uids now: %s" % sorted(dup_uids), len(dup_uids) == 2 and "" not in dup_uids and "uid://b3twin1scene" in dup_uids),
            ("the orphan .uid is deleted and the .import, which may hold settings, is kept", not exists(h, "broken/ghost.gd.uid") and exists(h, "broken/ghost.png.import")),
            ("what has no single answer is left and still reported (exit %s): %s" % (after_code, left), after_code == 1 and left == [("dangling_path", 1), ("dangling_uid", 1), ("duplicate_id", 1), ("orphan_sidecar", 1), ("unknown_action", 1)]),
        ],
    )


def check_window(s):
    h = s.fresh("window", sync=False)
    gui, status = start_window(h)
    try:
        h.tarragon("sync")
        old, new = "res://levels/arena.tscn", "res://stages/arena.tscn"
        open_code, opened, _ = call(h, "scene.open", {"path": old})
        code, moved, _ = h.tarragon("mv", "levels/arena.tscn", "stages/arena.tscn")
        _, state_new, _ = call(h, "scene.state", {"path": new, "node": "Foe", "property": "name"})
        _, state_old, _ = call(h, "scene.state", {"path": old, "node": "Foe", "property": "name"})
        _, stat, _ = h.tarragon("stat", new)

        call(h, "scene.set", {"path": new, "node": "Foe", "property": "position", "text": "Vector2(5, 5)"})
        unsaved_code, unsaved, _ = h.tarragon("mv", "stages/arena.tscn", "final/arena.tscn")
        save_code, _, _ = call(h, "scene.save", {"path": new})
        _, status_end, _ = h.tarragon("status")

        h.check(
            11,
            "in an editor window, a moved scene stays open under its new path",
            [
                ("the window is the owner: %s" % status.get("mode"), status.get("mode") == "gui"),
                ("the scene opened", open_code == 0 and (opened or {}).get("open") is True),
                ("mv exits 0 (got %s) with no errors: %s" % (code, error_list(moved)), code == 0 and (moved or {}).get("errors") == []),
                ("the tab is on the new path", (state_new or {}).get("open") is True and (state_new or {}).get("unsaved") is False),
                ("nothing is open under the old path", (state_old or {}).get("open") is not True),
                ("the FileSystem dock shows the file at the new path", (stat or {}).get("in_dock") is True),
                ("a move of a scene with unsaved edits is refused (exit %s): %s" % (unsaved_code, (unsaved or {}).get("message")), unsaved_code == 1 and exists(h, "stages/arena.tscn")),
                ("the editor saves to the new path (exit %s)" % save_code, save_code == 0 and "Vector2(5, 5)" in h.read("stages/arena.tscn") and not exists(h, "levels/arena.tscn")),
                ("no dialog is open: %s" % (status_end or {}).get("dialogs"), (status_end or {}).get("dialogs") == []),
            ],
        )
    finally:
        h.tarragon("stop", "--force")
        s.current = None
        try:
            gui.wait(timeout=60)
        except subprocess.TimeoutExpired:
            gui.kill()


def error_keys(data):
    return {(e.get("kind"), e.get("path"), e.get("message")) for e in (data or {}).get("errors", [])}


def run_port(engine, client, source, dry_folder, move_folder):
    work = tempfile.mkdtemp(prefix="tarragon-port3-")
    project = os.path.join(work, "project")
    print("Copying %s (without .git) ..." % source)
    shutil.copytree(source, project, ignore=shutil.ignore_patterns(".git", "tarragon"))
    h = Harness(engine, client, project)
    try:
        sync_code, _, sync_seconds = h.tarragon("sync", "--timeout-ms", "3600000", timeout=3700)
        check_code, baseline, check_seconds = h.tarragon("check", "--timeout-ms", "3600000", timeout=3700)
        print("[INFO] porting check on %s: sync exit %s in %.1f s, check exit %s in %.1f s, %d errors before any command" % (os.path.basename(source), sync_code, sync_seconds, check_code, check_seconds, len((baseline or {}).get("errors", []))))

        before = snapshot(project)
        doctor_code, doctor, doctor_seconds = h.tarragon("doctor", "--timeout-ms", "3600000", timeout=3700)
        refs_code, refs_data, refs_seconds = h.tarragon("refs", dry_folder, "--timeout-ms", "3600000", timeout=3700)
        dry_code, dry, dry_seconds = h.tarragon("mv", "--dry-run", dry_folder, dry_folder + "_moved", "--timeout-ms", "3600000", timeout=3700)
        # A class of the project, renamed with --dry-run, to time the scan of every script.
        class_name = None
        for folder, _, names in os.walk(os.path.join(project, dry_folder)):
            for name in sorted(names):
                if name.endswith(".gd") and class_name is None:
                    with open(os.path.join(folder, name), encoding="utf-8", errors="replace") as f:
                        found = re.search(r"^class_name\s+(\w+)", f.read(), re.M)
                    class_name = found.group(1) if found else None
        rename_code, rename, rename_seconds = (None, None, 0.0)
        if class_name:
            rename_code, rename, rename_seconds = h.tarragon("rename", "--dry-run", "class", class_name, class_name + "Renamed", "--timeout-ms", "3600000", timeout=3700)
        added, removed, changed = snapshot_diff(before, snapshot(project))
        read_only = not added and not removed and not changed

        print("      doctor: exit %s, %.1f s, %s files and %s references checked" % (doctor_code, doctor_seconds, (doctor or {}).get("files_checked"), (doctor or {}).get("references_checked")))
        print("        findings by kind: %s, fixable %s, unverifiable %s" % ((doctor or {}).get("counts"), (doctor or {}).get("fixable"), (doctor or {}).get("unverifiable_count")))
        for finding in (doctor or {}).get("findings", [])[:25]:
            print("        %-14s %s:%s %s" % (finding.get("kind"), finding.get("path"), finding.get("line"), finding.get("message")))
        print("      refs %s: exit %s, %.1f s, %s references in %s files" % (dry_folder, refs_code, refs_seconds, (refs_data or {}).get("count"), (refs_data or {}).get("files")))
        print("      mv --dry-run %s: exit %s, %.1f s, %s files, %s references in %d files, %d unverified, %d mentions" % (dry_folder, dry_code, dry_seconds, (dry or {}).get("files"), (dry or {}).get("references"), len((dry or {}).get("rewritten", [])), len((dry or {}).get("unverified", [])), len((dry or {}).get("mentions", []))))
        print("      rename --dry-run class %s: exit %s, %.1f s, %s uses in %d files, %s unresolved" % (class_name, rename_code, rename_seconds, (rename or {}).get("references"), len((rename or {}).get("rewritten", [])), (rename or {}).get("unresolved_count")))
        for item in (dry or {}).get("unverified", [])[:10]:
            print("        unverified %s:%s %s" % (item.get("path"), item.get("line"), item.get("text")))
        print("[%s] doctor, refs, mv --dry-run and rename --dry-run changed no file: +%d -%d ~%d %s" % ("PASS" if read_only else "FAIL", len(added), len(removed), len(changed), (added + removed + changed)[:10]))

        move_code, moved, move_seconds = h.tarragon("mv", move_folder, move_folder + "_moved", "--timeout-ms", "3600000", timeout=3700)
        after_code, after, after_seconds = h.tarragon("check", "--timeout-ms", "3600000", timeout=3700)
        prefix_old = "res://%s/" % move_folder
        prefix_new = "res://%s_moved/" % move_folder

        def carried(key):
            kind, path, message = key
            return (kind, (path or "").replace(prefix_new, prefix_old), (message or "").replace(prefix_new, prefix_old))

        new_errors = sorted({carried(k) for k in error_keys(after)} - {carried(k) for k in error_keys(baseline)}, key=str)
        print("      mv %s: exit %s, %.1f s, %s files, %s references rewritten in %d files, %d unverified" % (move_folder, move_code, move_seconds, (moved or {}).get("files"), (moved or {}).get("references"), len((moved or {}).get("rewritten", [])), len((moved or {}).get("unverified", []))))
        print("      check after the move: exit %s, %.1f s, %d errors" % (after_code, after_seconds, len((after or {}).get("errors", []))))
        for key in new_errors[:25]:
            print("        new: %s %s: %s" % key)
        applied = move_code == 0 and not new_errors
        print("[%s] an applied folder move left no error that was not there before" % ("PASS" if applied else "FAIL"))
        return read_only and applied
    finally:
        h.tarragon("stop")
        shutil.rmtree(work, ignore_errors=True)


def check_move_during_scan(s):
    """Files that move while a scan walks the folders. The delays aim at that moment."""
    h = s.fresh("scan_mv")
    uids = {"common.gd": uid_of(h, "res://actors/common.gd"), "icon.png": uid_of(h, "res://icon.png")}
    places = {"common.gd": "actors", "icon.png": ""}
    h.tarragon("sync")
    lost = []
    rounds = 24
    for i in range(rounds):
        folder = "moved%d" % i
        # This starts a scan about 60 ms later.
        os.makedirs(os.path.join(h.project, folder))
        time.sleep(0.03 + (i % 12) * 0.01)
        for name in places:
            os.rename(os.path.join(h.project, places[name], name), os.path.join(h.project, folder, name))
            places[name] = folder
        h.tarragon("sync")
        for name, folder in places.items():
            now = uid_of(h, "res://%s/%s" % (folder, name))
            if now != uids[name]:
                lost.append("%s in round %d" % (name, i))
                uids[name] = now
    h.check(12, "files that move while a scan runs keep their uids", [("%d moves of 2 files, lost: %s" % (rounds, lost or "none"), not lost)])


CHECKS = [
    (1, check_refs),
    (2, check_move_file),
    (3, check_move_folder),
    (4, check_shell_move),
    (5, check_remove),
    (6, check_copy),
    (7, check_rename_members),
    (8, check_rename_names),
    (9, check_rename_node),
    (10, check_doctor),
    (11, check_window),
    (12, check_move_during_scan),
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
    parser.add_argument("--port-dry", default="game", help="folder of the project to move with --dry-run (default: game)")
    parser.add_argument("--port-move", default="sandbox", help="folder of the project to move for real (default: sandbox)")
    args = parser.parse_args()

    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    print("engine: %s\nclient: %s" % (args.engine, args.tarragon))
    only = {int(n) for n in args.only.split(",")} if args.only else None

    failed = False
    if not args.port_only:
        work = tempfile.mkdtemp(prefix="tarragon-stage3-")
        print("projects: %s\n" % work)
        suite = Suite(args.engine, args.tarragon, work, args.keep)
        try:
            for number, function in CHECKS:
                if only and number not in only:
                    continue
                if number == 11 and args.skip_gui:
                    print("[SKIP] 11. editor window check (--skip-gui)")
                    continue
                function(suite)
        finally:
            suite.close()
            if args.keep:
                print("kept %s" % work)
            else:
                shutil.rmtree(work, ignore_errors=True)
        failed = any(not passed for _, _, passed in suite.results)
        print("\n%d of %d checks passed" % (sum(1 for r in suite.results if r[2]), len(suite.results)))

    if args.port and not run_port(args.engine, args.tarragon, args.port, args.port_dry, args.port_move):
        failed = True
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
