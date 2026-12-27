#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 6.

Tables of resources, scenes and import settings, and edits to their cells.

    python modules/tarragon/tests/stage6_test.py
    python modules/tarragon/tests/stage6_test.py --only 1,3

Exit code 0 when every check that ran passed.
"""

import argparse
import base64
import difflib
import http.client as http_client
import json
import os
import re
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import default_binary, is_client, is_engine, png_bytes  # noqa: E402
from mcp_test import Client, structured  # noqa: E402
from stage2_test import start_window  # noqa: E402
from stage4_test import Suite, brief, message_of, remove_tree  # noqa: E402
from stage5_test import make_glb  # noqa: E402

ENEMY_GD = """class_name EnemyDef
extends Resource

enum Kind { GRUNT, ELITE, BOSS }

@export var title: String = "none"
@export var kind: Kind = Kind.GRUNT
@export_range(0, 10) var tier: int = 1
@export_range(0.0, 500.0, 0.5, "suffix:hp") var hp: float = 10.0
@export_flags("Fire", "Ice", "Wind") var resist: int = 0
@export var combat: AttackStats
@export var tags: Array[String] = []
@export var drops: Array[Loot] = []
@export_file("*.tscn") var body: String = ""
@export var tint: Color = Color.WHITE
@export var size: Vector2 = Vector2.ONE
@export var weights: Dictionary[String, int] = {}
@export var flying: bool = false
"""

BOSS_GD = """class_name BossDef
extends EnemyDef

@export var phases: int = 2
"""

COMBAT_GD = """class_name AttackStats
extends Resource

@export var max_range: float = 5.0
@export var damage: int = 3
"""

LOOT_GD = """class_name Loot
extends Resource

@export var item: String = ""
@export_range(0.0, 1.0) var chance: float = 0.5
"""

DROP_LIST_GD = """class_name DropList
extends Resource

@export var entries: Array[Loot] = []
"""

MOB_GD = """class_name Mob
extends CharacterBody2D

@export var speed: float = 100.0
@export var combat: AttackStats
"""


def resource(script, body="", references="", inside="", cls="Resource"):
    return (
        '[gd_resource type="Resource" script_class="%s" format=3]\n\n[ext_resource type="Script" path="res://%s" id="1_script"]\n%s%s\n[resource]\nscript = ExtResource("1_script")\n%s'
        % (cls, script, references, "\n" + inside if inside else "", body)
    )


FILES = {
    "defs/enemy_def.gd": ENEMY_GD,
    "defs/boss_def.gd": BOSS_GD,
    "defs/attack_stats.gd": COMBAT_GD,
    "defs/loot.gd": LOOT_GD,
    "defs/drop_list.gd": DROP_LIST_GD,
    "defs/mob.gd": MOB_GD,
    "combat/near.tres": resource("defs/attack_stats.gd", "damage = 7\n", cls="AttackStats"),
    "combat/far.tres": resource("defs/attack_stats.gd", "max_range = 40.0\n", cls="AttackStats"),
    "enemies/rat.tres": resource("defs/enemy_def.gd", 'title = "Rat"\nhp = 4.5\ncombat = ExtResource("2_near")\n', '[ext_resource type="Resource" path="res://combat/near.tres" id="2_near"]\n', cls="EnemyDef"),
    "enemies/wolf.tres": resource("defs/enemy_def.gd", 'title = "Wolf"\nkind = 1\ntier = 3\nhp = 20.0\nresist = 5\ncombat = ExtResource("2_near")\n', '[ext_resource type="Resource" path="res://combat/near.tres" id="2_near"]\n', cls="EnemyDef"),
    "enemies/bat.tres": resource(
        "defs/enemy_def.gd",
        'title = "Bat"\ntier = 2\ndrops = Array[ExtResource("2_loot")]([SubResource("Loot_wing")])\nbody = "res://mobs/fast_mob.tscn"\nflying = true\n',
        '[ext_resource type="Script" path="res://defs/loot.gd" id="2_loot"]\n',
        '[sub_resource type="Resource" id="Loot_wing"]\nscript = ExtResource("2_loot")\nitem = "wing"\nchance = 0.25\n',
        cls="EnemyDef",
    ),
    "enemies/dragon.tres": resource("defs/boss_def.gd", 'phases = 4\ntitle = "Dragon"\nkind = 2\ntier = 9\nhp = 400.0\ncombat = ExtResource("2_far")\n', '[ext_resource type="Resource" path="res://combat/far.tres" id="2_far"]\n', cls="BossDef"),
    "loot/floor.tres": resource(
        "defs/drop_list.gd",
        'entries = Array[ExtResource("2_loot")]([SubResource("Loot_a"), SubResource("Loot_b")])\n',
        '[ext_resource type="Script" path="res://defs/loot.gd" id="2_loot"]\n',
        '[sub_resource type="Resource" id="Loot_a"]\nscript = ExtResource("2_loot")\nitem = "coin"\n\n[sub_resource type="Resource" id="Loot_b"]\nscript = ExtResource("2_loot")\nitem = "gem"\nchance = 0.1\n',
        cls="DropList",
    ),
    "mobs/mob.tscn": '[gd_scene format=3]\n\n[ext_resource type="Script" path="res://defs/mob.gd" id="1"]\n[ext_resource type="Resource" path="res://combat/near.tres" id="2"]\n\n[node name="Mob" type="CharacterBody2D"]\nscript = ExtResource("1")\ncombat = ExtResource("2")\n\n[node name="Eyes" type="Node2D" parent="."]\nposition = Vector2(1, 2)\n',
    "mobs/fast_mob.tscn": '[gd_scene format=3]\n\n[ext_resource type="PackedScene" path="res://mobs/mob.tscn" id="1"]\n\n[node name="FastMob" instance=ExtResource("1")]\nspeed = 250.0\n',
    "mobs/level.tscn": '[gd_scene format=3]\n\n[ext_resource type="PackedScene" path="res://mobs/mob.tscn" id="1"]\n\n[node name="Level" type="Node2D"]\n\n[node name="First" parent="." instance=ExtResource("1")]\nspeed = 5.0\n\n[node name="Second" parent="." instance=ExtResource("1")]\n',
}


def text_of(h, path):
    with open(os.path.join(h.project, path), encoding="utf-8", newline="") as file:
        return file.read()


def changed_lines(before, after):
    return [line for line in difflib.unified_diff(before.splitlines(), after.splitlines(), lineterm="", n=0) if line[:1] in "+-" and line[:3] not in ("+++", "---")]


def rows_of(data):
    return {row["id"].replace("res://", ""): row for row in (data or {}).get("rows", [])} if isinstance((data or {}).get("rows"), list) else {}


def value(data, row, column):
    return rows_of(data).get(row, {}).get("values", {}).get(column)


def columns_of(data):
    return {column["name"]: column for column in (data or {}).get("columns", [])}


def problems_of(data):
    return [(p.get("row", "").replace("res://", ""), p.get("column"), p.get("message")) for p in (data or {}).get("problems", [])]


def snapshot(h):
    out = {}
    for folder, _, names in os.walk(h.project):
        if ".godot" in folder.split(os.sep):
            continue
        for name in names:
            path = os.path.join(folder, name)
            with open(path, "rb") as file:
                out[os.path.relpath(path, h.project).replace("\\", "/")] = file.read()
    return out


def differing(before, after):
    return sorted(path for path in set(before) | set(after) if before.get(path) != after.get(path))


def tables(s, name):
    h = s.fresh(name, FILES)
    h.tarragon("fmt")  # The first one gives scenes their UIDs, the second writes them into the scenes that use them.
    code, data, _ = h.tarragon("fmt")
    if code != 0:
        print("    (fmt: %s)" % brief(data))
    return h


def check_read(s):
    h = tables(s, "read")
    code, every, _ = h.tarragon("table")
    classes = {c["class"]: c for c in (every or {}).get("classes", [])}
    code_all, data, _ = h.tarragon("table", "EnemyDef")
    rows, columns = rows_of(data), columns_of(data)
    bat = rows.get("enemies/bat.tres", {})
    hp = columns.get("hp", {})
    _, filtered, _ = h.tarragon("table", "EnemyDef", "--where", "tier >= 2 and not flying", "--sort", "-hp", "--columns", "title,hp,combat.max_range,combat.damage")
    _, by_text, _ = h.tarragon("table", "EnemyDef", "--where", 'title.begins_with("W") or name == "rat"')
    _, by_ref, _ = h.tarragon("table", "EnemyDef", "--where", "combat.max_range > 10")
    _, through, _ = h.tarragon("table", "enemies/bat.tres", "--columns", "body.speed,body.combat.damage,body.$Eyes.position")
    _, mobs, _ = h.tarragon("table", "Mob", "--columns", "speed,combat.damage,$Eyes.position")
    fast = rows_of(mobs).get("mobs/fast_mob.tscn", {})
    _, placed, _ = h.tarragon("table", "Mob", "--inline")
    _, loot, _ = h.tarragon("table", "Loot")
    _, loot_in, _ = h.tarragon("table", "Loot", "--in", "loot")
    unknown_code, unknown, _ = h.tarragon("table", "EnemyDeff")
    column_code, column, _ = h.tarragon("table", "EnemyDef", "--columns", "hpp")
    _, engine_class, _ = h.tarragon("table", "CharacterBody2D", "--columns", "speed")
    h.check(
        1,
        "tables of resources, subclasses, scene roots and resources inside files",
        [
            ("the overview counts rows with subclasses: %s" % brief(classes.get("EnemyDef")), code == 0 and classes.get("EnemyDef", {}).get("rows") == 4 and classes["EnemyDef"].get("of_subclasses") == 1 and classes.get("BossDef", {}).get("extends") == "EnemyDef" and classes.get("Mob", {}).get("rows") == 2 and classes["Mob"].get("kind") == "scene"),
            ("four rows: %s" % sorted(rows), code_all == 0 and sorted(rows) == ["enemies/bat.tres", "enemies/dragon.tres", "enemies/rat.tres", "enemies/wolf.tres"]),
            ("a default is filled in and named as one: %s" % brief(bat, 700), bat.get("values", {}).get("hp") == 10.0 and "hp" in bat.get("at_default", []) and "tier" not in bat.get("at_default", [])),
            ("the range, step, unit and default of hp: %s" % brief(hp), (hp.get("min"), hp.get("max"), hp.get("step"), hp.get("unit"), hp.get("default")) == (0.0, 500.0, 0.5, "hp", 10.0)),
            ("the names of an enum and of flags", columns.get("kind", {}).get("names") == {"Grunt": 0, "Elite": 1, "Boss": 2} and columns.get("resist", {}).get("flags") == {"Fire": 1, "Ice": 2, "Wind": 4}),
            ("a reference is the path of its file, one inside the file has its id: %s" % value(data, "enemies/bat.tres", "drops"), value(data, "enemies/rat.tres", "combat") == "res://combat/near.tres" and value(data, "enemies/bat.tres", "drops") == ["res://enemies/bat.tres::Loot_wing"]),
            ("a column only the subclass has, and columns nobody sets: %s" % (data or {}).get("unset_columns"), value(data, "enemies/dragon.tres", "phases") == 4 and "phases" not in rows.get("enemies/rat.tres", {}).get("values", {}) and "tags" in (data or {}).get("unset_columns", [])),
            ("where, sort and columns that follow a reference: %s" % brief((filtered or {}).get("rows"), 500), [r["values"] for r in (filtered or {}).get("rows", [])] == [{"title": "Dragon", "hp": 400.0, "combat.max_range": 40.0, "combat.damage": 3}, {"title": "Wolf", "hp": 20.0, "combat.max_range": 5.0, "combat.damage": 7}]),
            ("where with a call on a text column and the row's name: %s" % sorted(rows_of(by_text)), sorted(rows_of(by_text)) == ["enemies/rat.tres", "enemies/wolf.tres"]),
            ("where through a reference skips the row without one: %s" % sorted(rows_of(by_ref)), sorted(rows_of(by_ref)) == ["enemies/dragon.tres"]),
            ("a path in a string leads into a scene, and to a node of it: %s" % brief(rows_of(through)), rows_of(through).get("enemies/bat.tres", {}).get("values") == {"body.speed": 250.0, "body.combat.damage": 7, "body.$Eyes.position": "Vector2(1, 2)"}),
            ("scenes whose root has the class, an inherited one too: %s" % brief(rows_of(mobs), 600), sorted(rows_of(mobs)) == ["mobs/fast_mob.tscn", "mobs/mob.tscn"] and value(mobs, "mobs/mob.tscn", "speed") == 100.0 and fast.get("values") == {"speed": 250.0, "combat.damage": 7, "$Eyes.position": "Vector2(1, 2)"}),
            ("nodes of the class inside other scenes: %s" % brief(rows_of(placed), 500), sorted(rows_of(placed)) == ["mobs/level.tscn::First", "mobs/level.tscn::Second"] and value(placed, "mobs/level.tscn::First", "speed") == 5.0 and value(placed, "mobs/level.tscn::Second", "speed") == 100.0),
            ("a class that has no files of its own shows the ones inside files: %s" % sorted(rows_of(loot)), sorted(rows_of(loot)) == ["enemies/bat.tres::Loot_wing", "loot/floor.tres::Loot_a", "loot/floor.tres::Loot_b"] and len(rows_of(loot_in)) == 2 and value(loot, "loot/floor.tres::Loot_a", "chance") == 0.5),
            ("an unknown class names similar ones: %s" % message_of(unknown), unknown_code == 1 and "EnemyDef" in (message_of(unknown) or "")),
            ("an unknown column names the known ones: %s" % message_of(column), column_code == 1 and "tier" in (message_of(column) or "")),
            ("a class of the engine works as well: %s" % sorted(rows_of(engine_class)), len(rows_of(engine_class)) == 2),
        ],
    )


def check_edit(s):
    h = tables(s, "edit")
    before = snapshot(h)
    rat = text_of(h, "enemies/rat.tres")
    code, data, _ = h.tarragon("table", "set", "enemies/rat.tres", "hp=6")
    one = changed_lines(rat, text_of(h, "enemies/rat.tres"))
    wrote = differing(before, snapshot(h))
    loaded = h.tarragon("read", "enemies/rat.tres", "hp", "title")[1]

    rat = text_of(h, "enemies/rat.tres")
    h.tarragon("table", "set", "enemies/rat.tres", "tier=4", "kind=Elite", "resist=Fire,Wind", "tint=Color(1, 0, 0, 1)", "size=[2, 3]", 'tags=["a", "b"]', 'weights={"x": 2}', "flying=true", "title=5")
    many = changed_lines(rat, text_of(h, "enemies/rat.tres"))
    many_loaded = h.tarragon("read", "enemies/rat.tres", "tier", "kind", "resist", "tags", "size", "title", "weights")[1]
    formatted = h.tarragon("fmt", "--check")

    # Defaults leave, and a reference that nothing uses goes with them.
    h.tarragon("table", "set", "enemies/rat.tres", "--reset", "tier,kind,resist,tint,size,tags,weights,flying,combat,title")
    bare = text_of(h, "enemies/rat.tres")
    h.tarragon("table", "set", "enemies/rat.tres", "combat=combat/far.tres")
    far = text_of(h, "enemies/rat.tres")
    h.tarragon("table", "set", "enemies/wolf.tres", "hp=10")
    wolf = text_of(h, "enemies/wolf.tres")
    h.tarragon("table", "set", "enemies/bat.tres", "drops=[]")
    bat = text_of(h, "enemies/bat.tres")
    formatted_after = h.tarragon("fmt", "--check")

    # Inside a file, on a scene's root, on a placed instance, and through a reference.
    floor = text_of(h, "loot/floor.tres")
    h.tarragon("table", "set", "loot/floor.tres::Loot_a", "chance=0.75")
    floor_lines = changed_lines(floor, text_of(h, "loot/floor.tres"))
    fast = text_of(h, "mobs/fast_mob.tscn")
    h.tarragon("table", "set", "mobs/fast_mob.tscn", "speed=100")
    fast_lines = changed_lines(fast, text_of(h, "mobs/fast_mob.tscn"))
    level = text_of(h, "mobs/level.tscn")
    h.tarragon("table", "set", "mobs/level.tscn::Second", "speed=9")
    level_lines = changed_lines(level, text_of(h, "mobs/level.tscn"))
    near = text_of(h, "combat/near.tres")
    shared_code, shared, _ = h.tarragon("table", "set", "Mob", "combat.damage=11", "--where", 'name == "mob"')
    near_lines = changed_lines(near, text_of(h, "combat/near.tres"))
    clean = h.tarragon("check")
    formatted_last = h.tarragon("fmt", "--check")
    h.check(
        2,
        "an edit changes the lines it is about and the file stays in the engine's form",
        [
            ("one value is one line: %s" % one, code == 0 and one == ["-hp = 4.5", "+hp = 6.0"]),
            ("no other file changes: %s" % wrote, wrote == ["enemies/rat.tres"]),
            ("the engine loads the new value: %s" % brief(loaded), (loaded or {}).get("properties", {}).get("hp") == 6.0),
            ("the answer names what changed and how to undo it: %s" % brief(data), (data or {}).get("undo") and (data or {}).get("changed") == [{"row": "res://enemies/rat.tres", "column": "hp", "from": 4.5, "to": 6.0}]),
            ("values of every type by name and notation: %s" % many, many[0:1] == ['-title = "Rat"'] and '+tags = Array[String](["a", "b"])' in many and "+tint = Color(1, 0, 0, 1)" in many and "+resist = 5" in many and "+size = Vector2(2, 3)" in many and "+weights = Dictionary[String, int]({" in many and "+flying = true" in many),
            ("they load: %s" % brief(many_loaded), {k: (many_loaded or {}).get("properties", {}).get(k) for k in ("tier", "kind", "resist", "tags", "title")} == {"tier": 4, "kind": 1, "resist": 5, "tags": ["a", "b"], "title": "5"}),
            ("the file is what the engine would save: %s" % brief(formatted[1]), formatted[0] == 0),
            ("a reset takes the lines and the unused reference out:\n%s" % bare, "near.tres" not in bare and "tier" not in bare and "hp = 6.0" in bare),
            ("a new reference has its own line: %s" % [line for line in far.splitlines() if "far.tres" in line], sum(1 for line in far.splitlines() if "far.tres" in line and line.startswith("[ext_resource") and 'uid="uid://' in line) <= 1 and "combat = ExtResource(" in far),
            ("a value equal to the default leaves the file", "hp =" not in wolf),
            ("a resource inside the file goes with the last use of it. The script stays, as in a save by the engine: it is the type of an array:\n%s" % bat, "sub_resource" not in bat and "loot.gd" in bat),
            ("still in the engine's form: %s" % brief(formatted_after[1]), formatted_after[0] == 0),
            ("a resource inside a file: %s" % floor_lines, floor_lines == ["+chance = 0.75"]),
            ("an inherited scene given its base's value holds none: %s" % fast_lines, fast_lines == ["-speed = 250.0"]),
            ("an instance in a level: %s" % level_lines, level_lines == ["+speed = 9.0"]),
            ("through a reference, the file it leads to: %s" % near_lines, shared_code == 0 and near_lines == ["-damage = 7", "+damage = 11"]),
            ("the answer names the other row that shares it: %s" % brief((shared or {}).get("changed")), (shared or {}).get("changed", [{}])[0].get("also") == ["res://mobs/fast_mob.tscn"] and (shared or {}).get("files") == ["res://combat/near.tres"]),
            ("the project is without errors: %s" % brief((clean[1] or {}).get("errors")), clean[0] == 0),
            ("and still in the engine's form: %s" % brief(formatted_last[1]), formatted_last[0] == 0),
        ],
    )


def check_refuse(s):
    h = tables(s, "refuse")
    before = snapshot(h)
    facts = []

    def refused(what, needle, *args):
        code, data, _ = h.tarragon("table", "set", *args)
        found = problems_of(data)
        text = (message_of(data) or "") + json.dumps(found)
        after = snapshot(h)
        facts.append(("%s: %s" % (what, brief(found) if found else message_of(data)), code == 1 and needle in text and differing(before, after) == []))

    refused("a text for a number", "is not a value of type int", "enemies/rat.tres", "tier=lots")
    refused("a fraction for a whole number", "whole number", "enemies/rat.tres", "tier=1.5")
    refused("outside the range", "outside the range", "enemies/rat.tres", "hp=501")
    refused("an unknown enum name", "Elite", "enemies/rat.tres", "kind=Giant")
    refused("an enum number that has no name", "Elite", "enemies/rat.tres", "kind=7")
    refused("an unknown flag", "Wind", "enemies/rat.tres", "resist=Fire,Mud")
    refused("a resource of another class", "holds a AttackStats", "enemies/rat.tres", "combat=loot/floor.tres")
    refused("a missing resource", "not a resource", "enemies/rat.tres", "combat=combat/none.tres")
    refused("a wrong element in a typed array", "Element 1", "enemies/rat.tres", 'tags=["a", 2]')
    refused("an unknown column", "no property", "enemies/rat.tres", "hpp=2")
    refused("a missing file", "does not exist", "enemies/none.tres", "hp=2")
    refused("a node that belongs to the scene below", "Edit it there", "mobs/fast_mob.tscn", "$Eyes.position=[3, 4]")
    refused("one bad cell among good ones", "outside the range", "EnemyDef", "hp:=hp * 100")
    refused("two values for one shared cell", "different values", "EnemyDef", "combat.damage:=int(hp)", "--where", 'name == "rat" or name == "wolf"')
    refused("a cell that changed since it was read", "has changed", "--edits", json.dumps([{"row": "res://enemies/rat.tres", "column": "tier", "value": 2}, {"row": "res://enemies/rat.tres", "column": "hp", "value": 9, "was": 3}]))
    refused("an expression that cannot be read", "cannot be read", "EnemyDef", "hp:=hp +* 2")

    code, forced, _ = h.tarragon("table", "set", "enemies/rat.tres", "hp=501", "--any-range")
    after = snapshot(h)
    was_code, _, _ = h.tarragon("table", "set", "--edits", json.dumps([{"row": "res://enemies/rat.tres", "column": "hp", "value": 9, "was": 501.0}]))
    facts.append(("--any-range writes it all the same (exit %s)" % code, code == 0 and differing(before, after) == ["enemies/rat.tres"]))
    facts.append(("the right \"was\" passes (exit %s)" % was_code, was_code == 0 and "hp = 9.0" in text_of(h, "enemies/rat.tres")))
    h.check(3, "a bad cell refuses the whole request and no file changes", facts)


def check_bulk(s):
    extra = {"many/e%03d.tres" % i: resource("defs/enemy_def.gd", 'title = "E%d"\nhp = %s.0\ntier = %d\n' % (i, i + 1, i % 5), cls="EnemyDef") for i in range(200)}
    h = s.fresh("bulk", dict(FILES, **extra))
    h.tarragon("fmt")
    before = snapshot(h)
    dry_code, dry, _ = h.tarragon("table", "set", "EnemyDef", "hp:=hp * 1.25", "tier=5", "--in", "many", "--where", "tier == 2", "--dry-run")
    after_dry = snapshot(h)
    code, data, seconds = h.tarragon("table", "set", "EnemyDef", "hp:=hp * 1.25", "tier=5", "--in", "many", "--where", "tier == 2")
    after = snapshot(h)
    changed = differing(before, after)
    _, listed, _ = h.tarragon("table", "EnemyDef", "--in", "many", "--where", "tier == 5", "--columns", "hp", "--sort", "hp", "--limit", "3")
    undo_code, undone, _ = h.tarragon("table", "undo", (data or {}).get("undo", ""))
    after_undo = snapshot(h)
    redo_code, _, _ = h.tarragon("table", "undo", (undone or {}).get("undo", ""))
    after_redo = snapshot(h)
    second = h.tarragon("table", "set", "many/e002.tres", "hp=1")[1] or {}
    h.write("many/e002.tres", text_of(h, "many/e002.tres").replace("hp = 1.0", "hp = 2.0"))
    late_code, late, _ = h.tarragon("table", "undo", second.get("undo", ""))
    again_code, again, _ = h.tarragon("table", "undo", (data or {}).get("undo", ""))
    mixed_code, mixed, _ = h.tarragon("table", "set", "EnemyDef", "phases:=phases + 1", "--in", "enemies")
    dragon = text_of(h, "enemies/dragon.tres")
    round_code, rounded, _ = h.tarragon("table", "set", "Loot", "chance:=chance + 0.2", "--in", "loot")
    floor = text_of(h, "loot/floor.tres")

    # An edit of plain values is not checked again. What others write is.
    def names_it(result):
        return any(e.get("path") == "res://many/e003.tres" for e in (result or {}).get("errors", []))

    h.tarragon("table", "set", "many/e003.tres", "hp=3")
    edited = text_of(h, "many/e003.tres")
    h.write("many/e003.tres", edited + "no_such_property = 1\n")
    _, spoiled, _ = h.tarragon("sync")
    _, beside, _ = h.tarragon("table", "set", "many/e004.tres", "hp=3")
    h.write("many/e003.tres", edited)
    clean_code, clean, _ = h.tarragon("sync")
    h.check(
        4,
        "a bulk edit, its dry run and its undo",
        [
            ("the dry run says what would change and writes nothing: %s cells in %d files" % ((dry or {}).get("cells"), len((dry or {}).get("files", []))), dry_code == 0 and (dry or {}).get("cells") == 80 and len(dry["files"]) == 40 and differing(before, after_dry) == []),
            ("40 of 200 files change in %.1f s" % seconds, code == 0 and len(changed) == 40 and all(path.startswith("many/") for path in changed)),
            ("the value is the expression, stepped as the property asks: %s" % [r["values"] for r in (listed or {}).get("rows", [])], [r["values"]["hp"] for r in (listed or {}).get("rows", [])] == [4.0, 10.0, 16.5]),
            ("undo gives back the same bytes (exit %s)" % undo_code, undo_code == 0 and differing(before, after_undo) == []),
            ("the undo can be undone (exit %s)" % redo_code, redo_code == 0 and differing(after, after_redo) == []),
            ("an undo over a later change is refused: %s" % message_of(late), late_code == 1 and (late or {}).get("changed_since") == ["res://many/e002.tres"]),
            ("an undo happens once: %s" % message_of(again), again_code == 1),
            ("rows of a class without the column stay out and are counted: %s" % (mixed or {}).get("without_column"), mixed_code == 0 and (mixed or {}).get("without_column") == {"phases": 3} and (mixed or {}).get("files") == ["res://enemies/dragon.tres"] and "phases = 5" in dragon),
            ("a fault somebody else writes after an edit is found, stays listed beside another edit, and goes with its cause: %s" % clean_code, names_it(spoiled) and names_it(beside) and (beside or {}).get("ok") is True and clean_code == 0 and not names_it(clean)),
            ("0.1 + 0.2 is written as 0.3: %s" % [l for l in floor.splitlines() if "chance" in l], round_code == 0 and "chance = 0.3\n" in floor and "chance = 0.7\n" in floor),
        ],
    )


def wav(seconds=0.1):
    import struct

    count = int(8000 * seconds)
    data = b"".join(struct.pack("<h", (i % 40) * 500 - 10000) for i in range(count))
    return b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 8000, 16000, 2, 16) + b"data" + struct.pack("<I", len(data)) + data


def check_import(s):
    h = s.fresh("import", {}, sync=False)
    os.makedirs(os.path.join(h.project, "art"))
    for name, body in (("red.png", png_bytes(16, 16, (255, 0, 0))), ("green.png", png_bytes(8, 8, (0, 255, 0))), ("beep.wav", wav()), ("column.glb", make_glb())):
        with open(os.path.join(h.project, "art", name), "wb") as file:
            file.write(body)
    h.tarragon("sync")
    _, every, _ = h.tarragon("import")
    importers = {i["importer"]: i for i in (every or {}).get("importers", [])}
    _, textures, _ = h.tarragon("import", "art", "--importer", "texture", "--columns", "compress/mode,mipmaps/generate,process/size_limit")
    whole = [len(rows_of(h.tarragon("import", path, "--importer", "texture")[1])) for path in ("res://", ".", "art/", "res://art", "art/*.png")]
    code, data, _ = h.tarragon("import", "set", "art", "mipmaps/generate=true", "compress/mode=VRAM Compressed", "--importer", "texture", "--where", 'name.begins_with("red")')
    red = text_of(h, "art/red.png.import")
    green = text_of(h, "art/green.png.import")
    _, filtered, _ = h.tarragon("import", "art", "--where", "mipmaps/generate", "--importer", "texture")
    undo_code, _, _ = h.tarragon("import", "undo", (data or {}).get("undo", ""))
    red_back = text_of(h, "art/red.png.import")
    preset_code, preset, _ = h.tarragon("import", "set", "art/green.png", "--preset", "3D", "process/size_limit=4")
    green_3d = text_of(h, "art/green.png.import")
    loop_code, loop, _ = h.tarragon("import", "set", "art/beep.wav", "edit/loop_mode=Forward")
    beep = h.tarragon("read", "art/beep.wav", "loop_mode")[1]
    bad_code, bad, _ = h.tarragon("import", "set", "art", "compress/mode=Best", "--importer", "texture")

    _, parts, _ = h.tarragon("import", "art/column.glb", "--parts", "nodes,meshes,materials,animations")
    kinds = sorted(row.split("::")[1] for row in rows_of(parts))
    part_code, part, _ = h.tarragon("import", "set", "art/column.glb", "--parts", "animations", "settings/loop_mode=Linear", "--where", 'name == "bend"')
    glb = text_of(h, "art/column.glb.import")
    code_run, looped, _ = h.tarragon("render", "anim", "art/column.glb", "--anim", "bend", "--frames", "2", "--size", "64")
    skip_code, skipped, _ = h.tarragon("import", "set", "art/column.glb::nodes/PATH:Nothing", "import/skip_import=true")
    drop_code, drop, _ = h.tarragon("import", "set", "art/column.glb", "--parts", "animations", "--reset", "settings/loop_mode")
    glb_back = text_of(h, "art/column.glb.import")
    as_code, as_image, _ = h.tarragon("import", "set", "art/green.png", "--as", "image")
    green_type = h.tarragon("stat", "art/green.png")[1]
    keep_code, keep, _ = h.tarragon("import", "set", "art/red.png", "--as", "keep")
    h.write("prop.gd", "class_name Prop\nextends Node3D\n\n@export var weight: float = 1.0\n")
    h.write("heavy_prop.gd", "extends Prop\n")
    h.write("column_prop.tscn", '[gd_scene format=3]\n\n[ext_resource type="PackedScene" path="res://art/column.glb" id="1"]\n[ext_resource type="Script" path="res://prop.gd" id="2"]\n\n[node name="Column" instance=ExtResource("1")]\nscript = ExtResource("2")\nweight = 3.0\n')
    h.write("heavy.tscn", '[gd_scene format=3]\n\n[ext_resource type="Script" path="res://heavy_prop.gd" id="1"]\n\n[node name="Heavy" type="Node3D"]\nscript = ExtResource("1")\n')
    _, props, _ = h.tarragon("table", "Prop", "--columns", "weight")
    prop_class = next((c for c in (h.tarragon("table")[1] or {}).get("classes", []) if c["class"] == "Prop"), {})
    prop_code, _, _ = h.tarragon("table", "set", "Prop", "weight:=weight * 2")
    column_prop = text_of(h, "column_prop.tscn")
    check_code, check, _ = h.tarragon("check")
    h.check(
        5,
        "import settings of files and of parts of models",
        [
            ("a scene whose root is a model, and one with a script that extends the class: %s, %s" % (brief(rows_of(props)), prop_class), sorted(rows_of(props)) == ["column_prop.tscn", "heavy.tscn"] and value(props, "column_prop.tscn", "weight") == 3.0 and prop_class.get("rows") == 2 and prop_code == 0 and "weight = 6.0" in column_prop),
            ("the overview: %s" % brief(importers), importers.get("texture", {}).get("files") == 2 and importers.get("scene", {}).get("files") == 1 and importers.get("wav", {}).get("files") == 1),
            ("the ways to name the whole project and a folder: %s" % whole, whole == [2, 2, 2, 2, 2]),
            ("two textures with the names of the modes: %s" % brief(columns_of(textures).get("compress/mode")), len(rows_of(textures)) == 2 and "VRAM Compressed" in columns_of(textures).get("compress/mode", {}).get("names", {}) and value(textures, "art/red.png", "mipmaps/generate") is False),
            ("set for one of them, by name, and imported: %s" % brief(data, 600), code == 0 and "mipmaps/generate=true" in red and "compress/mode=2" in red and "mipmaps/generate=false" in green and "res://art/red.png" in (data or {}).get("imported", [])),
            ("an option in where: %s" % sorted(rows_of(filtered)), sorted(rows_of(filtered)) == ["art/red.png"]),
            ("undo (exit %s)" % undo_code, undo_code == 0 and "mipmaps/generate=false" in red_back and "compress/mode=0" in red_back),
            ("a preset with an option on top (exit %s): %s" % (preset_code, brief(preset)), preset_code == 0 and "mipmaps/generate=true" in green_3d and "process/size_limit=4" in green_3d),
            ("a sound loops (exit %s): %s" % (loop_code, brief(beep)), loop_code == 0 and (beep or {}).get("properties", {}).get("loop_mode") == 1),
            ("an unknown mode is refused: %s" % problems_of(bad)[:1], bad_code == 1 and "VRAM Compressed" in json.dumps(bad)),
            ("the parts of a model: %s" % kinds, "animations/bend" in kinds and "animations/sway" in kinds and "materials/Red" in kinds and any(k.startswith("nodes/PATH:") and "Column" in k for k in kinds) and any(k.startswith("meshes/") for k in kinds)),
            ("one animation loops (exit %s): %s" % (part_code, brief(part)), part_code == 0 and '"settings/loop_mode": 1' in glb and '"bend"' in glb),
            ("the imported animation has it: %s" % brief(looped, 500), code_run == 0),
            ("an unknown part is refused: %s" % message_of(skipped), skip_code == 1 and "There is no" in (message_of(skipped) or "")),
            ("a reset takes the part's settings out (exit %s): %s" % (drop_code, [line for line in glb_back.splitlines() if "_subresources" in line]), drop_code == 0 and "_subresources={}" in glb_back),
            ("another importer (exit %s): %s" % (as_code, brief(green_type)), as_code == 0 and (green_type or {}).get("type") == "Image"),
            ("a file that is kept as it is (exit %s): %s" % (keep_code, brief(keep)), keep_code == 0 and 'importer="keep"' in text_of(h, "art/red.png.import")),
            ("no errors at the end: %s" % brief((check or {}).get("errors")), check_code == 0),
        ],
    )


PAGE = "ui://tarragon/page.html"


def http(port, method, path, headers=None, body=None):
    """One request, as a browser would send it. Returns the status, headers and body."""
    connection = http_client.HTTPConnection("127.0.0.1", port, timeout=60)
    try:
        connection.request(method, path, body=body, headers=headers or {})
        answer = connection.getresponse()
        return answer.status, dict((k.lower(), v) for k, v in answer.getheaders()), answer.read()
    finally:
        connection.close()


def check_page(s):
    h = tables(s, "page")
    h.write("art/red.png", png_bytes(16, 16, (255, 0, 0)))
    h.tarragon("sync")
    client = Client(h.client, h.engine, h.project, modern=True)
    old = Client(h.client, h.engine, h.project, modern=False)
    try:
        discover = client.request("server/discover").get("result") or {}
        tools = {t["name"]: t for t in (client.request("tools/list").get("result") or {}).get("tools", [])}
        listed = client.request("resources/list").get("result") or {}
        templates = client.request("resources/templates/list").get("result") or {}
        read = client.request("resources/read", {"uri": PAGE}).get("result") or {}
        missing = client.request("resources/read", {"uri": "ui://tarragon/other.html"})
        hello = old.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}}).get("result") or {}
        old.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        old_read = old.request("resources/read", {"uri": PAGE}).get("result") or {}
        table = structured(client.call("tarragon_table", {"class": "EnemyDef", "where": "tier > 2"}))
        edit = structured(client.call("tarragon_table_set", {"class": "EnemyDef", "edits": [{"row": "res://enemies/rat.tres", "column": "hp", "value": 7, "was": 4.5}]}))
        late = structured(client.call("tarragon_table_set", {"class": "EnemyDef", "edits": [{"row": "res://enemies/rat.tres", "column": "hp", "value": 9, "was": 4.5}]}))
        undone = structured(client.call("tarragon_table_set", {"undo": edit.get("undo")}))
        shown = client.call("tarragon_ui", {"view": "tables", "class": "EnemyDef"})
        file = structured(client.call("tarragon_ui_file", {"path": "res://art/red.png", "width": 64}))
        outside = client.call("tarragon_ui_file", {"path": "C:/Windows/win.ini"})
        escaped = client.call("tarragon_ui_file", {"path": "res://../secret.png"})
        script = client.call("tarragon_ui_file", {"path": "res://defs/mob.gd"})
    finally:
        client.close()
        old.close()
    contents = (read.get("contents") or [{}])[0]
    text = contents.get("text", "")

    with open(os.path.join(h.project, ".godot", "tarragon", "endpoint.json"), encoding="utf-8") as endpoint_file:
        endpoint = json.load(endpoint_file)
    port, token = endpoint["port"], endpoint["token"]
    own = {"Host": "127.0.0.1:%d" % port, "Content-Type": "application/json"}
    call = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": "tarragon_table", "arguments": {"class": "EnemyDef"}}})
    page_status, page_headers, page = http(port, "GET", "/")
    good_status, _, good = http(port, "POST", "/rpc", dict(own, **{"X-Tarragon-Token": token, "Origin": "http://127.0.0.1:%d" % port}), call)
    refused = {
        "no token": http(port, "POST", "/rpc", own, call),
        "a wrong token": http(port, "POST", "/rpc", dict(own, **{"X-Tarragon-Token": "0" * 32}), call),
        "another origin": http(port, "POST", "/rpc", dict(own, **{"X-Tarragon-Token": token, "Origin": "http://evil.example"}), call),
        "another host name": http(port, "POST", "/rpc", dict(own, **{"X-Tarragon-Token": token, "Host": "evil.example:%d" % port}), call),
        "the page under another host name": http(port, "GET", "/", {"Host": "evil.example"}),
        "another path": http(port, "GET", "/endpoint.json"),
        "a preflight": http(port, "OPTIONS", "/rpc", {"Host": own["Host"], "Origin": "http://evil.example", "Access-Control-Request-Method": "POST"}),
        "another method": http(port, "POST", "/rpc", dict(own, **{"X-Tarragon-Token": token}), json.dumps({"jsonrpc": "2.0", "id": 1, "method": "stop"})),
    }
    answer = json.loads(good or b"{}").get("result", {})
    _, status, _ = h.tarragon("status")
    h.check(
        6,
        "the page as an MCP resource and over HTTP",
        [
            ("the server says it has resources, in both revisions", "resources" in discover.get("capabilities", {}) and "resources" in hello.get("capabilities", {})),
            ("one page is listed: %s" % brief(listed.get("resources")), [(r.get("uri"), r.get("mimeType")) for r in listed.get("resources", [])] == [(PAGE, "text/html;profile=mcp-app")] and templates.get("resourceTemplates") == []),
            ("it reads as HTML of %d KB" % (len(text) // 1024), text.startswith("<!DOCTYPE html>") and text.rstrip().endswith("</html>") and contents.get("mimeType") == "text/html;profile=mcp-app" and "ui" in contents.get("_meta", {})),
            ("the older revision gets the same", (old_read.get("contents") or [{}])[0].get("text") == text),
            ("it loads nothing from elsewhere", not re.search(r"(src|href)=[\"']?(https?:)?//|@import|url\(", text)),
            ("another uri is an error: %s" % brief(missing.get("error")), (missing.get("error") or {}).get("code") == -32602),
            ("tarragon_ui names the page, and the page's own tool is hidden from the model", tools.get("tarragon_ui", {}).get("_meta", {}).get("ui", {}).get("resourceUri") == PAGE and tools.get("tarragon_ui_file", {}).get("_meta", {}).get("ui", {}).get("visibility") == ["app"] and "_meta" not in tools.get("tarragon_table", {})),
            ("tarragon_ui answers", structured(shown).get("ok") is True),
            ("tarragon_table as a tool: %s" % sorted(rows_of(table)), sorted(rows_of(table)) == ["enemies/dragon.tres", "enemies/wolf.tres"]),
            ("an edit with the value that was read, and its undo", edit.get("ok") is True and edit.get("files") == ["res://enemies/rat.tres"] and undone.get("ok") is True),
            ("an edit from an outdated view is refused: %s" % brief(late.get("problems") or late.get("message")), late.get("ok") is False and not late.get("undo")),
            ("a picture as WebP: %s, %s bytes" % (file.get("mime"), file.get("size")), file.get("mime") == "image/webp" and base64.b64decode(file.get("data", ""))[:4] == b"RIFF" and file.get("next") == 0),
            ("files outside the project and scripts are refused", all((r.get("result") or {}).get("isError") for r in (outside, escaped, script))),
            ("a browser gets the page: %s" % page_status, page_status == 200 and page.decode("utf-8") == text and "default-src 'none'" in page_headers.get("content-security-policy", "") and page_headers.get("cache-control") == "no-store"),
            ("the page does not hold the token", token not in text),
            ("a call with the token is answered: %s" % good_status, good_status == 200 and len((answer.get("structuredContent") or {}).get("rows", [])) == 4),
        ]
        + [("%s: %d" % (what, got[0]), got[0] in (400, 401, 403, 404) and b"structuredContent" not in got[2] and b"<html" not in got[2] and token.encode() not in got[2]) for what, got in refused.items()]
        + [("the owner is still up", (status or {}).get("ready") is True)],
    )


def check_window(s):
    h = tables(s, "window")
    h.write("art/red.png", png_bytes(16, 16, (255, 0, 0)))
    h.tarragon("sync")
    before = text_of(h, "enemies/rat.tres")
    gui, status = start_window(h)

    def drive(act="", **more):
        """Does something on the screen and waits until it has the answer."""
        h.tarragon("call", "debug.tables", json.dumps(dict(more, act=act)))
        state = {}
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            time.sleep(0.3)
            _, state, _ = h.tarragon("call", "debug.tables", "{}")
            if state and not state.get("busy"):
                return state
        return state or {}

    def cell(state, row, column):
        at = (state.get("columns") or []).index(column) + 1
        return next((r[at] for r in state.get("rows", []) if r[0] == row), None)

    try:
        opened = drive("open")
        picked = drive("pick", what="EnemyDef")
        time.sleep(1.5)  # Until it is drawn.
        _, drawn, _ = h.tarragon("call", "debug.tables", '{"act":"picture"}')
        edited = drive("edit", row="res://enemies/rat.tres", column="hp", value="8.5")
        after_edit = text_of(h, "enemies/rat.tres")
        kind = drive("edit", row="res://enemies/rat.tres", column="kind", value=1)
        after_kind = text_of(h, "enemies/rat.tres")
        wrong = drive("edit", row="res://enemies/rat.tres", column="hp", value="lots")
        after_wrong = text_of(h, "enemies/rat.tres")
        drive("undo")
        undone = drive("undo")
        after_undo = text_of(h, "enemies/rat.tres")
        redone = drive("redo")
        after_redo = text_of(h, "enemies/rat.tres")
        drive("undo")
        by_name = drive("edit", row="res://enemies/rat.tres", column="combat", value="far.tres")
        after_name = text_of(h, "enemies/rat.tres")
        drive("edit", row="res://enemies/rat.tres", column="combat", value="far.tres")
        after_same = text_of(h, "enemies/rat.tres")
        drive("undo")
        after_name_undo = text_of(h, "enemies/rat.tres")
        # Another session edits through the command line while the screen is open.
        h.tarragon("table", "set", "EnemyDef", "--where", 'name == "wolf"', "hp=33")
        time.sleep(1.5)
        followed = drive()
        filtered = drive("filter", text="tier >= 2")
        drive("bulk", column="hp", expr="hp + 33")
        waiting = text_of(h, "enemies/wolf.tres")
        bulk = drive("confirm")
        after_bulk = text_of(h, "enemies/wolf.tres")
        imports = drive("pick", what="texture")
        _, end, _ = h.tarragon("sync")
        alive = gui.poll() is None
    finally:
        h.tarragon("stop", "--force", timeout=60)
        try:
            gui.wait(timeout=60)
        except Exception:
            gui.kill()
    h.check(
        7,
        "the Tables screen of the editor window",
        [
            ("the window is the owner: %s" % status.get("mode"), status.get("mode") == "gui"),
            ("the screen opens and lists what there is: %s" % brief(opened.get("sources"), 500), opened.get("visible") is True and any(t.startswith("EnemyDef") for t in opened.get("sources", [])) and any(t.startswith("texture") for t in opened.get("sources", []))),
            ("rows of a class: %s, %s" % (picked.get("count"), brief(picked.get("rows"), 400)), picked.get("count") == "4 rows" and cell(picked, "rat", "hp") == "4.5" and cell(picked, "bat", "flying") is True and cell(picked, "wolf", "kind") == 1),
            ("a picture of the window: %s" % (drawn or {}).get("picture"), os.path.isfile((drawn or {}).get("picture") or "")),
            ("typing in a cell changes the one line: %s" % changed_lines(before, after_edit), changed_lines(before, after_edit) == ["-hp = 4.5", "+hp = 8.5"] and cell(edited, "rat", "hp") == "8.5"),
            ("choosing an enum value: %s" % changed_lines(after_edit, after_kind), changed_lines(after_edit, after_kind) == ["+kind = 1"] and cell(kind, "rat", "kind") == 1),
            ("a wrong value is not written and the cell goes back", after_wrong == after_kind and cell(wrong, "rat", "hp") == "8.5"),
            ("two steps back in the editor's history give the first text, byte for byte", after_undo == before and cell(undone, "rat", "hp") == "4.5"),
            ("and one forward again", after_redo == after_edit and cell(redone, "rat", "hp") == "8.5"),
            ("a reference shows the name of its file, and a name stands for a file beside it: %s, %s" % (cell(picked, "rat", "combat"), cell(by_name, "rat", "combat")), cell(picked, "rat", "combat") == "near.tres" and cell(by_name, "rat", "combat") == "far.tres" and "res://combat/far.tres" in after_name and "near.tres" not in after_name and after_same == after_name and after_name_undo == before),
            ("an edit by another session shows by itself: %s" % cell(followed, "wolf", "hp"), cell(followed, "wolf", "hp") == "33.0"),
            ("a filter: %s" % filtered.get("count"), filtered.get("count") == "3 rows"),
            ("a bulk edit writes only after the question: %s, %s" % (cell(bulk, "wolf", "hp"), changed_lines(waiting, after_bulk)), changed_lines(waiting, after_bulk) == ["-hp = 33.0", "+hp = 66.0"] and cell(bulk, "wolf", "hp") == "66.0"),
            ("import settings: %s" % imports.get("count"), imports.get("count", "").startswith("1 ")),
            ("no errors, and the window ran to the end", (end or {}).get("ok") is True and alive),
        ],
    )


CHECKS = [
    (1, check_read),
    (2, check_edit),
    (3, check_refuse),
    (4, check_bulk),
    (5, check_import),
    (6, check_page),
    (7, check_window),
]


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
    work = tempfile.mkdtemp(prefix="tarragon-stage6-")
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
