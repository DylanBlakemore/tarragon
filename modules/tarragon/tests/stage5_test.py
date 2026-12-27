#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 5.

Contact sheets of animations, and pictures of scenes. The skinned model is made
here, a red column with two bones, so that every pose has a known shape.

    python modules/tarragon/tests/stage5_test.py
    python modules/tarragon/tests/stage5_test.py --only 1,3

Exit code 0 when every check that ran passed.
"""

import argparse
import json
import math
import os
import struct
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import default_binary, is_client, is_engine, png_bytes  # noqa: E402
from mcp_test import Client, structured  # noqa: E402
from stage4_test import Suite, brief, errors_of, message_of, near, read_png, remove_tree  # noqa: E402
from stage4b_test import read_webp  # noqa: E402


def make_glb():
    """A red column 2 units high on two bones, Lower at 0 and Upper at 1. "bend" lays
    the upper half down towards +X in one second, "sway-loop" rocks it."""
    positions, joints, weights, indices = [], [], [], []
    for ring in range(9):
        y = ring * 0.25
        for x, z in ((-0.15, -0.15), (0.15, -0.15), (0.15, 0.15), (-0.15, 0.15)):
            positions.append((x, y, z))
            joints.append((0, 1, 0, 0))
            upper = 1.0 if y > 1.0 else 0.5 if y == 1.0 else 0.0
            weights.append((1.0 - upper, upper, 0.0, 0.0))
    for ring in range(8):
        for side in range(4):
            a, b = ring * 4 + side, ring * 4 + (side + 1) % 4
            indices += [a, a + 4, b, b, a + 4, b + 4]
    indices += [0, 1, 2, 0, 2, 3, 32, 34, 33, 32, 35, 34]

    def turn(degrees):
        half = math.radians(degrees) / 2
        return (0.0, 0.0, math.sin(half), math.cos(half))

    blob, views, accessors = b"", [], []

    def add(kind, component, code, rows, bounds=False):
        nonlocal blob
        blob += b"\0" * (-len(blob) % 4)
        flat = [value for row in rows for value in row]
        body = struct.pack("<%d%s" % (len(flat), code), *flat)
        views.append({"buffer": 0, "byteOffset": len(blob), "byteLength": len(body)})
        blob += body
        accessor = {"bufferView": len(views) - 1, "componentType": component, "count": len(rows), "type": kind}
        if bounds:
            accessor["min"] = [min(row[i] for row in rows) for i in range(len(rows[0]))]
            accessor["max"] = [max(row[i] for row in rows) for i in range(len(rows[0]))]
        accessors.append(accessor)
        return len(accessors) - 1

    def identity(y):
        return (1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, y, 0, 1)

    primitive = {
        "attributes": {"POSITION": add("VEC3", 5126, "f", positions, True), "JOINTS_0": add("VEC4", 5121, "B", joints), "WEIGHTS_0": add("VEC4", 5126, "f", weights)},
        "indices": add("SCALAR", 5123, "H", [(i,) for i in indices]),
        "material": 0,
    }
    binds = add("MAT4", 5126, "f", [identity(0.0), identity(-1.0)])
    animations = []
    for name, keys in (("bend", ((0.0, 0), (1.0, -90))), ("sway-loop", ((0.0, 0), (0.25, 30), (0.5, 0)))):
        times = add("SCALAR", 5126, "f", [(time,) for time, _ in keys], True)
        turns = add("VEC4", 5126, "f", [turn(degrees) for _, degrees in keys])
        animations.append({"name": name, "samplers": [{"input": times, "output": turns}], "channels": [{"sampler": 0, "target": {"node": 1, "path": "rotation"}}]})
    blob += b"\0" * (-len(blob) % 4)
    document = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0, 2]}],
        "nodes": [{"name": "Lower", "children": [1]}, {"name": "Upper", "translation": [0, 1, 0]}, {"name": "Column", "mesh": 0, "skin": 0}],
        "meshes": [{"primitives": [primitive]}],
        "materials": [{"name": "Red", "pbrMetallicRoughness": {"baseColorFactor": [1, 0, 0, 1]}, "extensions": {"KHR_materials_unlit": {}}, "doubleSided": True}],
        "extensionsUsed": ["KHR_materials_unlit"],
        "skins": [{"joints": [0, 1], "inverseBindMatrices": binds}],
        "animations": animations,
        "buffers": [{"byteLength": len(blob)}],
        "bufferViews": views,
        "accessors": accessors,
    }
    text = json.dumps(document).encode()
    text += b" " * (-len(text) % 4)
    chunks = struct.pack("<I4s", len(text), b"JSON") + text + struct.pack("<I4s", len(blob), b"BIN\0") + blob
    return struct.pack("<4sII", b"glTF", 2, 12 + len(chunks)) + chunks


# Clips kept apart from the model. The model has no bone called Tail.
CLIPS_TRES = """[gd_resource type="AnimationLibrary" format=3]

[sub_resource type="Animation" id="slam"]
resource_name = "slam"
length = 0.8
tracks/0/type = "rotation_3d"
tracks/0/imported = false
tracks/0/enabled = true
tracks/0/path = NodePath("%(skeleton)s:Upper")
tracks/0/interp = 1
tracks/0/loop_wrap = true
tracks/0/keys = PackedFloat32Array(0, 1, 0, 0, 0, 1, 0.8, 1, 0, 0, 0.70710677, 0.70710677)
tracks/1/type = "rotation_3d"
tracks/1/imported = false
tracks/1/enabled = true
tracks/1/path = NodePath("%(skeleton)s:Tail")
tracks/1/interp = 1
tracks/1/loop_wrap = true
tracks/1/keys = PackedFloat32Array(0, 1, 0, 0, 0, 1)

[sub_resource type="Animation" id="lost"]
resource_name = "lost"
length = 0.5
tracks/0/type = "position_3d"
tracks/0/imported = false
tracks/0/enabled = true
tracks/0/path = NodePath("Nowhere:Bone")
tracks/0/interp = 1
tracks/0/loop_wrap = true
tracks/0/keys = PackedFloat32Array(0, 1, 0, 0, 0)

[resource]
_data = {
&"lost": SubResource("lost"),
&"slam": SubResource("slam")
}
"""

SPRITES_TRES = """[gd_resource type="SpriteFrames" format=3]

[ext_resource type="Texture2D" path="res://red.png" id="1"]
[ext_resource type="Texture2D" path="res://green.png" id="2"]
[ext_resource type="Texture2D" path="res://blue.png" id="3"]

[resource]
animations = [{
"frames": [{
"duration": 1.0,
"texture": ExtResource("1")
}, {
"duration": 2.0,
"texture": ExtResource("2")
}, {
"duration": 1.0,
"texture": ExtResource("3")
}],
"loop": true,
"name": &"blink",
"speed": 10.0
}]
"""

FLAT_TSCN = """[gd_scene format=3]

[ext_resource type="Texture2D" path="res://green.png" id="1"]

[node name="Flat" type="Node2D"]

[node name="Left" type="Sprite2D" parent="."]
position = Vector2(-500, 2000)
texture = ExtResource("1")

[node name="Right" type="Sprite2D" parent="."]
position = Vector2(-468, 2000)
texture = ExtResource("1")
"""

SPARKS_TSCN = """[gd_scene format=3]

[sub_resource type="StandardMaterial3D" id="1"]
shading_mode = 0
albedo_color = Color(0, 1, 0, 1)

[sub_resource type="BoxMesh" id="2"]
material = SubResource("1")
size = Vector3(0.2, 0.2, 0.2)

[node name="Sparks" type="Node3D"]

[node name="Cpu" type="CPUParticles3D" parent="."]
amount = 20
mesh = SubResource("2")
direction = Vector3(0, 1, 0)
spread = 20.0
gravity = Vector3(0, 0, 0)
initial_velocity_min = 3.0
initial_velocity_max = 3.0
"""

# As effects are often kept: a burst that waits for a script.
BURST_TSCN = SPARKS_TSCN.replace("amount = 20\n", "emitting = false\namount = 20\nlifetime = 0.5\none_shot = true\nexplosiveness = 1.0\n")

# A resource of the project's own type that holds a library.
CLIP_SET_GD = "class_name ClipSet\nextends Resource\n\n@export var library: AnimationLibrary\n"
CLIP_SET_TRES = """[gd_resource type="Resource" script_class="ClipSet" format=3]

[ext_resource type="Script" path="res://clip_set.gd" id="1"]
[ext_resource type="AnimationLibrary" path="res://clips.tres" id="2"]

[resource]
script = ExtResource("1")
library = ExtResource("2")
"""

MENU_TSCN = """[gd_scene format=3]

[node name="Menu" type="Control"]
layout_mode = 3
anchors_preset = 15
anchor_right = 1.0
anchor_bottom = 1.0

[node name="Left" type="ColorRect" parent="."]
layout_mode = 1
anchor_right = 0.5
anchor_bottom = 1.0
color = Color(1, 0, 0, 1)

[node name="Right" type="ColorRect" parent="."]
layout_mode = 1
anchor_left = 0.5
anchor_right = 1.0
anchor_bottom = 1.0
color = Color(0, 0, 1, 1)
"""

# Its script paints it green, leaves a file and logs an error. Its animation moves an
# exported property and calls a method.
LIVE_GD = """extends Sprite2D

@export var power := 0.0


func _ready() -> void:
	texture = load("res://green.png")
	touch("ready")


func touch(what: String) -> void:
	var file := FileAccess.open("res://touched_%s.txt" % what, FileAccess.WRITE)
	file.store_string(what)
	push_error("the script ran: " + what)
"""

LIVE_TSCN = """[gd_scene format=3]

[ext_resource type="Script" path="res://live.gd" id="1"]
[ext_resource type="Texture2D" path="res://red.png" id="2"]

[sub_resource type="Animation" id="1"]
resource_name = "charge"
length = 0.2
tracks/0/type = "value"
tracks/0/imported = false
tracks/0/enabled = true
tracks/0/path = NodePath(".:power")
tracks/0/interp = 1
tracks/0/loop_wrap = true
tracks/0/keys = {
"times": PackedFloat32Array(0, 0.2),
"transitions": PackedFloat32Array(1, 1),
"update": 0,
"values": [0.0, 1.0]
}
tracks/1/type = "method"
tracks/1/imported = false
tracks/1/enabled = true
tracks/1/path = NodePath(".")
tracks/1/interp = 1
tracks/1/loop_wrap = true
tracks/1/keys = {
"times": PackedFloat32Array(0.1),
"transitions": PackedFloat32Array(1),
"values": [{
"args": ["method"],
"method": &"touch"
}]
}

[sub_resource type="AnimationLibrary" id="2"]
_data = {
&"charge": SubResource("1")
}

[node name="Live" type="Sprite2D"]
texture = ExtResource("2")
script = ExtResource("1")

[node name="Player" type="AnimationPlayer" parent="."]
libraries = {
&"": SubResource("2")
}
"""

BOX_TSCN = """[gd_scene format=3]

[ext_resource type="Material" path="res://paint.tres" id="1"]

[sub_resource type="BoxMesh" id="1"]
material = ExtResource("1")

[node name="Box" type="MeshInstance3D"]
mesh = SubResource("1")
"""

SHOT_TSCN = BOX_TSCN + """
[node name="Camera3D" type="Camera3D" parent="."]
transform = Transform3D(1, 0, 0, 0, 1, 0, 0, 0, 1, 3, 0, 10)
"""

PAINT_TRES = """[gd_resource type="StandardMaterial3D" format=3]

[resource]
shading_mode = 0
albedo_color = Color(%s, 1)
"""

RED, GREEN, BLUE = (255, 0, 0), (0, 255, 0), (0, 0, 255)


def write_bytes(h, relative, data):
    path = os.path.join(h.project, relative)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)


def fixture(s, name, texts=None):
    h = s.fresh(name, sync=False)
    write_bytes(h, "arm.glb", make_glb())
    for colour, rgb in (("red", RED), ("green", GREEN), ("blue", BLUE)):
        write_bytes(h, colour + ".png", png_bytes(32, 32, rgb))
    files = {"sprites.tres": SPRITES_TRES, "flat.tscn": FLAT_TSCN, "sparks.tscn": SPARKS_TSCN, "burst.tscn": BURST_TSCN, "menu.tscn": MENU_TSCN, "live.gd": LIVE_GD, "live.tscn": LIVE_TSCN, "props/box.tscn": BOX_TSCN, "shot.tscn": SHOT_TSCN, "paint.tres": PAINT_TRES % "1, 0, 0"}
    for relative, text in dict(files, **(texts or {})).items():
        h.write(relative, text)
    code, data, _ = h.tarragon("sync")
    if code != 0:
        print("    (the first sync reported errors: %s)" % brief(data, 1200))
    return h


def render(h, *args):
    code, data, _ = h.tarragon("render", *args)
    data = data or {}
    if code != 0:
        print("    (render %s: exit %s, %s)" % (" ".join(args), code, brief(data, 900)))
    if data.get("cell"):
        data["cell"] = [int(n) for n in data["cell"]]
    return code, data


def sheet_of(data):
    sheets = (data or {}).get("sheets") or []
    return read_png(sheets[0]) if sheets else (0, 0, 3, [])


def bounds(png, left, top, width, height, colour, tolerance=40):
    """The box around the pixels of a colour in one cell: (left, top, right, bottom), or None."""
    _, _, channels, rows = png
    xs, ys = [], []
    for y in range(height):
        row = rows[top + y]
        for x in range(width):
            at = (left + x) * channels
            if near(row[at : at + 3], colour, tolerance):
                xs.append(x)
                ys.append(y)
    return (min(xs), min(ys), max(xs), max(ys)) if xs else None


def cells(png, data, colour, count):
    width, height = data.get("cell") or (1, 1)
    columns = max(1, png[0] // width)
    return [bounds(png, (i % columns) * width, (i // columns) * height, width, height, colour) for i in range(count)]


def at(png, data, index, fx, fy):
    """The colour at a point of a cell."""
    width, height = data.get("cell") or (1, 1)
    columns = max(1, png[0] // width)
    x = (index % columns) * width + int(width * fx)
    y = (index // columns) * height + int(height * fy)
    if y >= len(png[3]):
        return None
    return tuple(png[3][y][x * png[2] : x * png[2] + 3])


def snapshot(project):
    found = {}
    for folder, folders, names in os.walk(project):
        folders[:] = [f for f in folders if f != ".godot"]
        for name in names:
            path = os.path.join(folder, name)
            with open(path, "rb") as f:
                found[os.path.relpath(path, project)] = f.read()
    return found


def file_bytes(path):
    with open(path, "rb") as f:
        return f.read()


def check_poses(s):
    h = fixture(s, "poses")
    code, data = render(h, "anim", "arm.glb", "--anim", "bend", "--view", "front", "--frames", "5")
    png = sheet_of(data)
    width, height = data.get("cell") or (1, 1)
    boxes = cells(png, data, RED, 5) if png[0] else [None]
    whole = all(boxes)
    wide = [b[2] - b[0] for b in boxes] if whole else []
    tall = [b[3] - b[1] for b in boxes] if whole else []
    strip = int(data.get("label_height") or 0)
    inside = whole and strip > 0 and all(b[0] > 0 and b[1] > strip and b[2] < width - 1 and b[3] < height - 1 for b in boxes)
    fill = 0.0
    if whole:
        fill = max((max(b[2] for b in boxes) - min(b[0] for b in boxes)) / width, (max(b[3] for b in boxes) - min(b[1] for b in boxes)) / (height - strip))
    drawn = (data.get("drawn") or [{}])[0]
    _, corner = render(h, "anim", "arm.glb", "--anim", "bend", "--view", "corner,top", "--frames", "4")
    corner_png = sheet_of(corner)
    corner_boxes = cells(corner_png, corner, RED, 8) if corner_png[0] else [None]
    corner_cell = corner.get("cell") or (1, 1)
    corner_inside = all(b and b[0] > 0 and b[1] > int(corner.get("label_height") or 0) and b[2] < corner_cell[0] - 1 and b[3] < corner_cell[1] - 1 for b in corner_boxes)
    _, video, = render(h, "anim", "arm.glb", "--anim", "bend", "--video")
    webp = read_webp(video["video"]) if video.get("video") else (0, 0, [])
    print("    sheet %s, cell %s" % (data.get("sheets"), data.get("cell")))
    h.check(
        1,
        "a skinned model's sheet shows the pose of each moment, uncut",
        [
            ("it is ok: %s" % brief(data.get("problems") or errors_of(data)), code == 0 and data.get("ok") is True),
            ("five poses are there: %s" % boxes, whole and len(boxes) == 5),
            ("the column lies down from cell to cell: widths %s, heights %s" % (wide, tall), whole and wide == sorted(set(wide)) and tall == sorted(set(tall), reverse=True)),
            ("no pose touches the edge of its cell", inside),
            ("all poses together fill the cell: %.2f" % fill, fill > 0.8),
            ("the size is that of all poses: %s" % drawn.get("size"), abs((drawn.get("size") or [0])[0] - 1.15) < 0.1 and abs((drawn.get("size") or [0, 0])[1] - 2.0) < 0.1),
            ("two views give two rows, uncut: %s %s" % (corner_png[:2], corner_boxes), corner_inside and corner_png[1] == 2 * corner_cell[1]),
            ("the video lasts one second: %d frames, %d ms" % (len(webp[2]), sum(webp[2])), len(webp[2]) == 30 and abs(sum(webp[2]) - 1000) <= 10),
        ],
    )


def check_warm(s):
    h = fixture(s, "warm")
    first_code, first = render(h, "anim", "arm.glb", "--anim", "bend")
    second_code, second = render(h, "anim", "arm.glb", "--anim", "bend")
    a, b = (first.get("sheets") or [None])[0], (second.get("sheets") or [None])[0]
    print("    first %.2f s, second %.2f s" % (first.get("wall_seconds") or -1, second.get("wall_seconds") or -1))
    h.check(
        2,
        "two calls give the same picture, the second from the running host",
        [
            ("both are ok", first_code == 0 and second_code == 0),
            ("two files, the same bytes", a is not None and b is not None and a != b and file_bytes(a) == file_bytes(b)),
            ("the host stayed: %s %s" % (first.get("host"), second.get("host")), (first.get("host") or {}).get("pid") == (second.get("host") or {}).get("pid") and (second.get("host") or {}).get("started") is False),
            ("the second took under 2 s: %s" % second.get("wall_seconds"), 0 < (second.get("wall_seconds") or 99) < 2.0),
        ],
    )


def check_names(s):
    h = fixture(s, "names")
    code, data = render(h, "anim", "arm.glb", "--view", "front")
    png = sheet_of(data)
    height = (data.get("cell") or (1, 1))[1]
    known = {a.get("name"): (a.get("length"), a.get("loops")) for a in data.get("animations") or []}
    drawn = [d.get("animation") for d in data.get("drawn") or []]
    wrong_code, wrong = render(h, "anim", "arm.glb", "--anim", "wlak")
    text = message_of(wrong) or ""
    any_case, _ = render(h, "anim", "arm.glb", "--anim", "BEND", "--frames", "2")
    none_code, none = render(h, "anim", "props/box.tscn")
    missing_code, missing = render(h, "anim", "nothing.glb")
    h.check(
        3,
        "every animation has a row, and an unknown name is answered with the known ones",
        [
            ("both animations are known: %s" % known, code == 0 and set(known) == {"bend", "sway"} and known["bend"] == (1.0, False) and known["sway"] == (0.5, True)),
            ("both are drawn, a row each: %s, %s by cells of %s" % (drawn, png[:2], height), len(drawn) == 2 and png[1] == 2 * height),
            ("the unknown name fails with the names: %s" % text, wrong_code != 0 and "wlak" in text and "bend" in text and "sway" in text),
            ("the case of a name does not matter", any_case == 0),
            ("a scene without animations says so: %s" % message_of(none), none_code != 0 and "no animations" in (message_of(none) or "")),
            ("a missing file says so: %s" % message_of(missing), missing_code != 0 and "does not exist" in (message_of(missing) or "")),
        ],
    )


def check_clips(s):
    h = fixture(s, "clips", {"clips.tres": CLIPS_TRES % {"skeleton": "Skeleton3D"}, "clip_set.gd": CLIP_SET_GD, "set.tres": CLIP_SET_TRES})
    code, data = render(h, "anim", "arm.glb", "--clips", "clips.tres", "--anim", "slam", "--view", "front", "--frames", "4")
    drawn = (data.get("drawn") or [{}])[0]
    png = sheet_of(data)
    boxes = cells(png, data, RED, 4) if png[0] else [None]
    wide = [b[2] - b[0] for b in boxes] if all(boxes) else []
    lost_code, lost = render(h, "anim", "arm.glb", "--clips", "clips.tres", "--anim", "lost", "--frames", "2")
    set_code, from_set = render(h, "anim", "arm.glb", "--clips", "set.tres", "--anim", "slam", "--view", "front", "--frames", "4")
    names = [a.get("name") for a in data.get("animations") or []]
    h.check(
        4,
        "clips of another file play on the model, and what fits nothing is listed",
        [
            ("it is ok, with one bone missing: %s" % brief(data.get("notes") or data.get("problems") or message_of(data)), code == 0 and data.get("ok") is True),
            ("the names of both files are known: %s" % names, {"slam", "lost", "bend", "sway"} == set(names)),
            ("the column moves: widths %s" % wide, len(wide) == 4 and wide == sorted(set(wide))),
            ("the track without a bone is named: %s" % drawn.get("missing"), drawn.get("missing_tracks") == 1 and "Tail" in str(drawn.get("missing"))),
            ("a resource that holds the library gives the same sheet", set_code == 0 and sheet_of(from_set) == png),
            ("a clip that fits nowhere fails: %s" % brief(lost.get("problems")), lost_code != 0 and lost.get("ok") is False and "Nowhere:Bone" in str(lost.get("problems"))),
        ],
    )


def check_kinds(s):
    h = fixture(s, "kinds")
    _, sprites = render(h, "anim", "sprites.tres")
    sprites_png = sheet_of(sprites)
    middles = [at(sprites_png, sprites, i, 0.5, 0.5) for i in range(3)] if sprites_png[0] else []
    _, flat = render(h, "scene", "flat.tscn")
    flat_png = sheet_of(flat)
    flat_box = bounds(flat_png, 0, 0, flat_png[0], flat_png[1], GREEN) if flat_png[0] else None
    _, sparks = render(h, "scene", "sparks.tscn")
    sparks_png = sheet_of(sparks)
    sparks_box = bounds(sparks_png, 0, 0, sparks_png[0], sparks_png[1], GREEN) if sparks_png[0] else None
    _, burst = render(h, "scene", "burst.tscn")
    burst_png = sheet_of(burst)
    burst_box = bounds(burst_png, 0, 0, burst_png[0], burst_png[1], GREEN) if burst_png[0] else None
    burst_scene = (burst.get("scenes") or [{}])[0]
    _, course = render(h, "anim", "burst.tscn", "--frames", "6")
    course_boxes = cells(sheet_of(course), course, GREEN, 6) if course.get("sheets") else []
    _, menu = render(h, "scene", "menu.tscn")
    menu_png = sheet_of(menu)
    sides = [at(menu_png, menu, 0, x, 0.5) for x in (0.1, 0.45, 0.55, 0.9)] if menu_png[0] else []
    _, shot = render(h, "scene", "shot.tscn")
    shot_png = sheet_of(shot)
    shot_box = bounds(shot_png, 0, 0, shot_png[0], shot_png[1], RED) if shot_png[0] else None
    _, fitted = render(h, "scene", "shot.tscn", "--view", "front")
    fitted_png = sheet_of(fitted)
    fitted_box = bounds(fitted_png, 0, 0, fitted_png[0], fitted_png[1], RED) if fitted_png[0] else None
    _, folder = render(h, "scene", "props", "arm.glb", "paint.tres", "green.png")
    names = [d.get("target") for d in folder.get("scenes") or []]
    blink = (sprites.get("drawn") or [{}])[0]
    particles = (sparks.get("scenes") or [{}])[0]
    h.check(
        5,
        "2D scenes, sprites, particles, controls and scene cameras are drawn",
        [
            ("sprites show their frames, red, green, blue: %s" % middles, middles == [RED, GREEN, BLUE]),
            ("and are 0.4 s long: %s" % blink.get("length"), abs((blink.get("length") or 0) - 0.4) < 0.001 and blink.get("frames") == 3),
            ("a 2D scene far from the origin fills the picture: %s of %s, size %s" % (flat_box, flat_png[:2], (flat.get("scenes") or [{}])[0].get("size")), flat_box is not None and flat_box[2] - flat_box[0] > 0.85 * flat_png[0] and (flat.get("scenes") or [{}])[0].get("size") == [64, 32]),
            ("particles are there after 1 s: %s, %s" % (sparks_box, particles), sparks_box is not None and particles.get("at") == 1 and 2.0 < (particles.get("size") or [0, 0])[1] < 4.0),
            ("and are inside the picture", sparks_box is not None and sparks_box[0] > 0 and sparks_box[1] > 0 and sparks_box[2] < sparks_png[0] - 1 and sparks_box[3] < sparks_png[1] - 1),
            ("a burst that waits for a script is started, and seen early: %s, %s" % (burst_box, burst_scene), burst_box is not None and burst_scene.get("emission_started") is True and abs((burst_scene.get("at") or 0) - 0.2) < 0.001),
            ("its course can be drawn as an animation: %s" % course_boxes, len(course_boxes) == 6 and all(course_boxes[1:5])),
            ("controls fill the project's window: %s, %s" % (sides, menu.get("cell")), sides == [RED, RED, BLUE, BLUE] and abs((menu.get("cell") or [0, 1])[0] / (menu.get("cell") or [0, 1])[1] - 16 / 9) < 0.02),
            ("a scene is seen through its own camera, left of the middle: %s" % (shot_box,), (shot.get("scenes") or [{}])[0].get("camera") == "scene" and shot_box is not None and shot_box[2] < shot_png[0] / 2),
            ("and with --view the camera is fitted: %s" % (fitted_box,), fitted_box is not None and abs(fitted_box[0] + fitted_box[2] - fitted_png[0]) < 0.05 * fitted_png[0]),
            ("a folder and three files share a sheet: %s" % names, folder.get("ok") is True and names == ["res://props/box.tscn", "res://arm.glb", "res://paint.tres", "res://green.png"] and len(folder.get("sheets") or []) == 1),
        ],
    )


def check_scripts(s):
    h = fixture(s, "scripts")
    before = snapshot(h.project)
    code, data = render(h, "anim", "live.tscn", "--anim", "charge", "--frames", "4")
    still_code, still = render(h, "scene", "live.tscn")
    after = snapshot(h.project)
    changed = sorted(p for p in set(before) | set(after) if before.get(p) != after.get(p))
    colour = at(sheet_of(still), still, 0, 0.5, 0.5)
    drawn = (data.get("drawn") or [{}])[0]
    ran_code, ran = render(h, "anim", "live.tscn", "--anim", "charge", "--frames", "4", "--scripts")
    ran_colour = at(sheet_of(ran), ran, 0, 0.5, 0.5)
    messages = [e.get("message") for e in ran.get("errors") or []]
    touched = sorted(n for n in os.listdir(h.project) if n.startswith("touched_") and n.endswith(".txt"))
    h.check(
        6,
        "scripts run only with --scripts, and nothing outside .godot changes",
        [
            ("both pictures are ok: %s" % brief([errors_of(data), errors_of(still)]), code == 0 and still_code == 0),
            ("no file changed: %s" % changed, not changed),
            ("the picture is the scene as saved, red: %s" % (colour,), colour == RED),
            ("the exported property is found: %s" % drawn.get("missing"), not drawn.get("missing_tracks")),
            ("with --scripts it is green: %s" % (ran_colour,), ran_colour == GREEN),
            ("_ready and the method track ran: %s" % touched, touched == ["touched_method.txt", "touched_ready.txt"]),
            ("and their errors are in the answer: %s" % messages, ran_code == 1 and any("ready" in (m or "") for m in messages)),
        ],
    )


def check_changes(s):
    h = fixture(s, "changes")
    seen, hosts = [], []

    def look(label):
        _, data = render(h, "scene", "props/box.tscn")
        png = sheet_of(data)
        seen.append((label, at(png, data, 0, 0.5, 0.5)))
        hosts.append((data.get("host") or {}).get("pid"))

    look("red")
    h.write("paint.tres", PAINT_TRES % "0, 1, 0")
    look("green")
    h.write("props/box.tscn", BOX_TSCN.replace('material = ExtResource("1")\n', "size = Vector3(1, 1, 1)\n").replace('mesh = SubResource("1")', 'mesh = SubResource("1")\nmaterial_override = ExtResource("2")').replace("[sub_resource", '[ext_resource type="Material" path="res://other.tres" id="2"]\n\n[sub_resource'))
    h.write("other.tres", PAINT_TRES % "0, 0, 1")
    look("blue")
    _, first = render(h, "scene", "red.png")
    write_bytes(h, "red.png", png_bytes(32, 32, BLUE))
    _, second = render(h, "scene", "red.png")
    texture = [at(sheet_of(d), d, 0, 0.5, 0.5) for d in (first, second)]
    print("    hosts %s" % hosts)
    h.check(
        7,
        "a changed file is in the next picture",
        [
            ("a material: %s" % seen, len(seen) == 3 and near(seen[0][1] or (9, 9, 9), RED) and near(seen[1][1] or (9, 9, 9), GREEN)),
            ("the scene: %s" % (seen[-1],), near(seen[-1][1] or (9, 9, 9), BLUE)),
            ("an imported texture: %s" % texture, texture == [RED, BLUE]),
        ],
    )


def check_tools(s):
    h = fixture(s, "tools")
    _, cli = render(h, "anim", "arm.glb", "--anim", "bend")
    _, cli_scene = render(h, "scene", "menu.tscn")
    client = Client(s.client, s.engine, h.project, True)
    try:
        listed = client.request("tools/list")
        names = {t["name"]: t for t in (listed.get("result") or {}).get("tools", [])}
        anim = structured(client.call("tarragon_render_anim", {"target": "res://arm.glb", "animations": ["bend"]})) or {}
        scene = structured(client.call("tarragon_render_scene", {"targets": ["res://menu.tscn"]})) or {}
        bad = client.call("tarragon_render_anim", {"target": "res://arm.glb", "animations": ["wlak"]})
    finally:
        client.close()

    def same(a, b):
        return bool(a.get("sheets")) and bool(b.get("sheets")) and file_bytes(a["sheets"][0]) == file_bytes(b["sheets"][0])

    h.check(
        8,
        "the MCP tools give the same answers",
        [
            ("both tools are listed", "tarragon_render_anim" in names and "tarragon_render_scene" in names),
            ("the same animation sheet: %s" % brief(anim), same(cli, anim) and anim.get("drawn") == cli.get("drawn")),
            ("the same scene: %s" % brief(scene), same(cli_scene, scene) and scene.get("scenes") == cli_scene.get("scenes")),
            ("a wrong name is answered with the known ones: %s" % message_of(structured(bad)), "bend" in (message_of(structured(bad)) or "") and structured(bad).get("ok") is False),
        ],
    )


def check_compatibility(s):
    h = fixture(s, "compatibility")
    h.tarragon("stop", "--force")
    with open(os.path.join(h.project, "project.godot"), encoding="utf-8") as f:
        settings = f.read()
    h.write("project.godot", settings + '\n[rendering]\n\nrenderer/rendering_method="gl_compatibility"\n')
    code, data = render(h, "anim", "arm.glb", "--anim", "bend", "--view", "front", "--frames", "5")
    png = sheet_of(data)
    boxes = cells(png, data, RED, 5) if png[0] else [None]
    wide = [b[2] - b[0] for b in boxes] if all(boxes) else []
    burst_code, burst = render(h, "scene", "burst.tscn")
    burst_png = sheet_of(burst)
    burst_box = bounds(burst_png, 0, 0, burst_png[0], burst_png[1], GREEN) if burst_png[0] else None
    print("    sheets %s %s" % (data.get("sheets"), burst.get("sheets")))
    h.check(
        9,
        "projects with the Compatibility renderer get the same pictures",
        [
            ("the poses are drawn: %s" % boxes, code == 0 and wide == sorted(set(wide)) and len(wide) == 5),
            ("the burst is found and fills the picture: %s of %s" % (burst_box, burst_png[:2]), burst_code == 0 and burst_box is not None and max((burst_box[2] - burst_box[0]) / burst_png[0], (burst_box[3] - burst_box[1]) / burst_png[1]) > 0.7),
        ],
    )


CHECKS = [
    (1, check_poses),
    (2, check_warm),
    (3, check_names),
    (4, check_clips),
    (5, check_kinds),
    (6, check_scripts),
    (7, check_changes),
    (8, check_tools),
    (9, check_compatibility),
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
    work = tempfile.mkdtemp(prefix="tarragon-stage5-")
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
