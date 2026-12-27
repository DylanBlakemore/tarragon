#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 10.

    python modules/tarragon/tests/stage10_test.py
    python modules/tarragon/tests/stage10_test.py --only 1,3

Checks 2, 3, 6 and 7 need git on the PATH. No check opens a window.
Exit code 0 when every check that ran passed.
"""

import argparse
import hashlib
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import Harness, default_binary, is_client, is_engine, png_bytes  # noqa: E402
from stage4_test import brief, message_of, remove_tree  # noqa: E402

PROJECT = """config_version=5

[application]

config/name="tarragon-stage10"
config/features=PackedStringArray("4.8")

[rendering]

renderer/rendering_method="gl_compatibility"
"""

NOISE_INC = """float noise(vec2 at) {
	return fract(sin(dot(at, vec2(12.9, 78.2))) * 43758.5);
}

#ifdef WITH_GLOW
float glow(vec2 at) {
	return noise(at) * 2.0;
}
#endif
"""
WAVE_INC = '#include "noise.gdshaderinc"\n\nfloat wave(vec2 at) {\n\treturn noise(at) * sin(TIME);\n}\n'
PLAIN_SHADER = '%sshader_type canvas_item;\n\n#include "%s"\n\nvoid fragment() {\n\tCOLOR.a = %s;\n}\n'


class Suite:
    def __init__(self, engine, client, work):
        self.engine = engine
        self.client = client
        self.work = work
        self.results = []
        self.open = []

    def project(self, name, files, settings=PROJECT, sync=True):
        path = os.path.join(self.work, name)
        os.makedirs(path)
        h = Harness(self.engine, self.client, path)
        h.results = self.results
        h.env["TARRAGON_IMPORT_CACHE"] = "0"
        h.write("project.godot", settings)
        for relative, content in files.items():
            h.write(relative, content)
        self.open.append(h)
        if sync:
            h.tarragon("sync")
        return h

    def close(self):
        for h in self.open:
            h.tarragon("--no-start", "stop", "--force")
        self.open = []


def told(data, key="errors"):
    """The findings as (kind, path without res://, line)."""
    return sorted((e.get("kind"), e.get("path", "")[6:], e.get("line")) for e in (data or {}).get(key, []))


def line_of(text, needle):
    return text[: text.index(needle)].count("\n") + 1


def git(h, *args, env=None):
    done = subprocess.run(
        ["git", "-c", "user.name=tarragon", "-c", "user.email=tarragon@example.invalid", "-c", "core.autocrlf=false", *args],
        cwd=h.project,
        env=env or h.env,
        capture_output=True,
        timeout=300,
    )
    return done.returncode, (done.stdout + done.stderr).decode("utf-8", "replace")


def state_of(h):
    """A digest of the files, what is staged, and a digest of the index file. git
    writes the last one again itself when a commit starts."""
    digest = hashlib.md5()
    for folder, folders, files in os.walk(h.project):
        folders[:] = sorted(f for f in folders if f not in (".godot", ".git"))
        for name in sorted(files):
            with open(os.path.join(folder, name), "rb") as f:
                digest.update(name.encode() + b"\0" + f.read())
    with open(os.path.join(h.project, ".git", "index"), "rb") as f:
        return digest.hexdigest(), git(h, "ls-files", "--stage")[1], hashlib.md5(f.read()).hexdigest()


def repository(s, name, files, settings=PROJECT):
    """A synced project with everything committed."""
    h = s.project(name, dict(files, **{".gitignore": ".godot/\nlocal/\n"}), settings)
    git(h, "init", "--quiet")
    git(h, "add", "--all")
    code, out = git(h, "commit", "--quiet", "-m", "first")
    if code:
        raise RuntimeError(out)
    return h


def install_hook(s, h):
    h.write("hooks/pre-commit", "#!/bin/sh\nexec \"%s\" check --staged\n" % s.client.replace("\\", "/"))
    git(h, "config", "core.hooksPath", "hooks")
    git(h, "add", "hooks")
    git(h, "commit", "--quiet", "-m", "hook")


def check_shaders(s):
    glowing = PLAIN_SHADER % ("", "../shared/noise.gdshaderinc", "glow(UV)")
    glowing = glowing.replace("\n#include", "\n#define WITH_GLOW\n#include", 1)
    h = s.project(
        "shaders",
        {
            "shared/noise.gdshaderinc": NOISE_INC,
            "shared/wave.gdshaderinc": WAVE_INC,
            "fx/plain.gdshader": PLAIN_SHADER % ("", "res://shared/noise.gdshaderinc", "noise(UV)"),
            "fx/waving.gdshader": PLAIN_SHADER % ("", "res://shared/wave.gdshaderinc", "wave(UV)"),
            "fx/glowing.gdshader": glowing,
            "fx/apart.gdshader": "shader_type spatial;\n\nvoid fragment() {\n\tALBEDO = vec3(1.0);\n}\n",
        },
        sync=False,
    )
    code, first, _ = h.tarragon("sync")
    rows = [("a project whose shaders compile is fine: exit %s %s" % (code, brief(told(first))), code == 0)]

    broken = NOISE_INC.replace("43758.5);", "43758.5) + missing;", 1)
    h.write("shared/noise.gdshaderinc", broken)
    code, data, seconds = h.tarragon("sync")
    errors = {e["path"][6:]: e for e in (data or {}).get("errors", [])}
    users = ["fx/glowing.gdshader", "fx/plain.gdshader", "fx/waving.gdshader"]
    where = line_of(broken, "missing")
    rows += [
        ("an error in the include is reported for the three shaders that reach it: %s" % sorted(errors), code == 1 and sorted(errors) == users),
        ("with the line in the include", bool(errors) and all((e.get("source"), e.get("source_line")) == ("res://shared/noise.gdshaderinc", where) for e in errors.values())),
        ("and the cause: %s" % [e.get("message") for e in errors.values()][:1], bool(errors) and all("missing" in e["message"] for e in errors.values())),
        ("in %.2f s" % seconds, True),
    ]
    h.write("shared/noise.gdshaderinc", NOISE_INC)
    code, data, _ = h.tarragon("sync")
    rows.append(("mending it clears them: exit %s %s" % (code, told(data)), code == 0 and told(data) == []))

    h.write("shared/noise.gdshaderinc", NOISE_INC.replace("* 2.0", "* two", 1))
    _, data, _ = h.tarragon("sync")
    rows.append(("an error inside #ifdef is reported for the one shader that has it: %s" % told(data), [e[1] for e in told(data)] == ["fx/glowing.gdshader"]))
    h.write("shared/noise.gdshaderinc", NOISE_INC)

    own = PLAIN_SHADER % ("", "res://shared/noise.gdshaderinc", "noise(UV) + UV")
    h.write("fx/plain.gdshader", own)
    _, data, _ = h.tarragon("sync")
    rows.append(("an error in the shader itself has its line: %s" % told(data), told(data) == [("shader", "fx/plain.gdshader", line_of(own, "COLOR.a"))]))
    h.write("fx/plain.gdshader", PLAIN_SHADER % ("", "res://shared/noise.gdshaderinc", "noise(UV)"))
    h.tarragon("sync")

    os.remove(os.path.join(h.project, "shared/wave.gdshaderinc"))
    _, data, _ = h.tarragon("sync")
    rows.append(("so does an include that is gone: %s" % told(data), ("shader", "fx/waving.gdshader", 3) in told(data)))
    code, data, _ = h.tarragon("check")
    rows.append(("tarragon check has the same: %s" % told(data), code == 1 and ("shader", "fx/waving.gdshader", 3) in told(data)))
    h.check(1, "an error in a shader include is reported for each shader it breaks", rows)


SCENE_WITH = """[gd_scene format=3]

[ext_resource type="Script" path="res://%s" id="1"]

[node name="Root" type="Node"]
script = ExtResource("1")
"""
GOOD_GD = "extends Node\n\n\nfunc speed() -> int:\n\treturn 3\n"
BAD_GD = "extends Node\n\n\nfunc speed() -> int:\n\treturn 3 +\n"


def check_staged(s):
    h = repository(s, "staged", {"player.gd": GOOD_GD, "base.gd": "class_name Base\nextends RefCounted\n\n\nfunc size() -> int:\n\treturn 1\n"})
    install_hook(s, h)
    rows = []

    # The staged script does not parse, and the one on disk does.
    h.write("player.gd", BAD_GD)
    git(h, "add", "player.gd")
    h.write("player.gd", GOOD_GD.replace("3", "4"))
    before = state_of(h)
    code, out = git(h, "commit", "-m", "broken")
    rows += [
        ("a staged script that does not parse is refused: exit %s" % code, code != 0 and "player.gd" in out),
        ("the files and what is staged are as they were", state_of(h)[:2] == before[:2]),
    ]
    before = state_of(h)
    code, data, seconds = h.tarragon("check", "--staged")
    rows += [
        ("the answer has the file and line: %s" % told(data), code == 1 and told(data) == [("script", "player.gd", 5)] or told(data) == [("script", "player.gd", 6)]),
        ("the check wrote to no file and not to the index", state_of(h) == before),
        ("it took %.2f s, %s" % (seconds, brief((data or {}).get("checked"))), True),
        ("tarragon sync finds nothing in the files on disk", h.tarragon("sync")[0] == 0),
    ]
    git(h, "add", "player.gd")
    code, out = git(h, "commit", "-m", "mended")
    rows.append(("staging the good version lets the commit through: %s" % out.strip()[-80:], code == 0))

    # A scene is staged and the script it names is not.
    h.write("left/thing.gd", GOOD_GD)
    h.write("thing.tscn", SCENE_WITH % "left/thing.gd")
    h.tarragon("sync")
    git(h, "add", "thing.tscn")
    before = state_of(h)
    code, out = git(h, "commit", "-m", "half")
    staged_code, data, _ = h.tarragon("check", "--staged")
    rows += [
        ("a commit that leaves out a file its scene names is refused: exit %s" % code, code != 0),
        ("and says which: %s" % [e.get("message") for e in (data or {}).get("errors", [])], told(data) == [("reference", "thing.tscn", 3)] and "left/thing.gd" in data["errors"][0]["message"] and "not staged" in data["errors"][0]["message"]),
        ("again nothing was touched", state_of(h)[:2] == before[:2]),
    ]
    git(h, "add", "left")
    code, out = git(h, "commit", "-m", "whole")
    rows.append(("with the script and its sidecar staged it goes through: exit %s" % code, code == 0))

    # A class that only the disk has.
    h.write("wanted.gd", "class_name Wanted\nextends RefCounted\n")
    h.write("player.gd", GOOD_GD + "\n\nfunc make() -> Wanted:\n\treturn Wanted.new()\n")
    h.tarragon("sync")
    git(h, "add", "player.gd")
    code, data, _ = h.tarragon("check", "--staged")
    rows.append(("a script that uses a class which is not staged is an error: %s" % brief([e.get("message") for e in (data or {}).get("errors", [])]), code == 1 and any(e[1] == "player.gd" for e in told(data))))
    git(h, "add", "wanted.gd", "wanted.gd.uid")
    rows.append(("and is none once it is", h.tarragon("check", "--staged")[0] == 0))
    git(h, "commit", "--quiet", "-m", "wanted")

    # A changed signature breaks a script the commit does not hold.
    h.write("uses.gd", "extends RefCounted\n\n\nfunc total(base: Base) -> int:\n\treturn base.size()\n")
    git(h, "add", "uses.gd")
    h.tarragon("sync")
    git(h, "add", "uses.gd.uid")
    git(h, "commit", "--quiet", "-m", "uses")
    old = h.read("base.gd")
    h.write("base.gd", old.replace("size()", "size(of: String)"))
    git(h, "add", "base.gd")
    h.write("base.gd", old)
    code, data, _ = h.tarragon("check", "--staged")
    rows.append(("a staged change reaches the scripts that use it: %s" % told(data), code == 1 and told(data) == [("script", "uses.gd", 5)]))
    git(h, "checkout", "--quiet", "HEAD", "--", "base.gd")

    # What was broken before is told apart.
    h.write("ruin.gd", BAD_GD)
    h.tarragon("sync")
    git(h, "add", "ruin.gd", "ruin.gd.uid")
    git(h, "commit", "--quiet", "--no-verify", "-m", "ruin")
    h.write("player.gd", GOOD_GD)
    git(h, "add", "player.gd")
    code, data, _ = h.tarragon("check", "--staged")
    rows.append(("an error that an earlier commit made is listed and refuses nothing: exit %s %s" % (code, told(data, "other_errors")), code == 0 and [e[1] for e in told(data, "other_errors")] == ["ruin.gd"]))
    git(h, "commit", "--quiet", "-m", "player")
    h.write("ruin.gd", "extends Base\n\n\nfunc go() -> int:\n\treturn missing_thing\n")
    git(h, "add", "ruin.gd")
    git(h, "commit", "--quiet", "--no-verify", "-m", "ruin again")
    h.write("base.gd", old + "\n\nfunc added() -> int:\n\treturn 1\n")
    git(h, "add", "base.gd")
    h.write("base.gd", old)
    h.tarragon("sync")
    code, data, seconds = h.tarragon("check", "--staged")
    rows.append(("so is one in a script that uses what is staged: exit %s %s in %.2f s" % (code, told(data, "other_errors"), seconds), code == 0 and [e[1] for e in told(data, "other_errors")] == ["ruin.gd"]))
    h.write("base.gd", old + "\n\nfunc go(count: int) -> int:\n\treturn count\n")
    git(h, "add", "base.gd")
    code, data, _ = h.tarragon("check", "--staged")
    rows.append(("and a new error in the same script is told from it: %s, before %s" % (told(data), told(data, "other_errors")), code == 1 and {e[1] for e in told(data)} == {"ruin.gd"} and {e[2] for e in told(data, "other_errors")} == {5}))
    git(h, "checkout", "--quiet", "HEAD", "--", "base.gd")

    # "git commit -a" stages into an index of its own.
    h.write("player.gd", BAD_GD)
    code, out = git(h, "commit", "-a", "-m", "all")
    rows.append(("git commit -a is checked too: exit %s" % code, code != 0 and "player.gd" in out))
    h.check(2, "a commit with a broken script or a missing file is refused", rows)


def check_commit(s):
    settings = PROJECT + '\n[autoload]\n\nGame="*res://game.gd"\n'
    h = repository(
        s,
        "commit",
        {
            "game.gd": "extends Node\n\nvar score := 1\n",
            "hud.gd": "extends Node\n\n\nfunc _ready() -> void:\n\tprint(Game.score)\n",
            "old.gd": "class_name Old\nextends RefCounted\n",
            "icon.png": png_bytes(8, 8, (200, 40, 40)),
            "icon.tscn": '[gd_scene format=3]\n\n[ext_resource type="Texture2D" path="res://icon.png" id="1"]\n\n[node name="Icon" type="Sprite2D"]\ntexture = ExtResource("1")\n',
            "fx/shared.gdshaderinc": NOISE_INC,
            "fx/plain.gdshader": PLAIN_SHADER % ("", "shared.gdshaderinc", "noise(UV)"),
        },
        settings,
    )
    rows = []
    code, data, seconds = h.tarragon("check", "--commit", "HEAD")
    rows.append(("the first commit is fine: exit %s %s in %.2f s" % (code, brief(told(data)), seconds), code == 0 and data.get("base") is None and data.get("files", 0) > 8))

    # A commit that breaks several things, then a disk where all of it is mended.
    git(h, "rm", "--quiet", "old.gd", "old.gd.uid")
    h.write("uses_old.gd", "extends RefCounted\n\n\nfunc make():\n\treturn Old.new()\n")
    h.write("project.godot", settings.replace("Game=", "Match="))
    h.write("fx/shared.gdshaderinc", NOISE_INC.replace("43758.5);", "43758.5) + missing;", 1))
    git(h, "add", "uses_old.gd", "project.godot", "fx")
    git(h, "commit", "--quiet", "-m", "breaks")
    h.write("old.gd", "class_name Old\nextends RefCounted\n")
    h.write("project.godot", settings)
    h.write("fx/shared.gdshaderinc", NOISE_INC)
    clean, _, _ = h.tarragon("sync")
    before = state_of(h)
    code, data, seconds = h.tarragon("check", "--commit", "HEAD")
    found = told(data)
    rows += [
        ("nothing is wrong with the files on disk", clean == 0),
        ("the commit is judged by what it holds: exit %s %s in %.2f s" % (code, found, seconds), code == 1),
        ("a script it deletes is missing from the one that uses it", ("script", "uses_old.gd", 5) in found),
        ("the autoload it renames is missing from the script that uses it", ("script", "hud.gd", 5) in found),
        ("the shader that includes what it broke is reported", ("shader", "fx/plain.gdshader", 3) in found),
        ("and nothing else", len(found) == 3),
        ("the files and the index are as they were", state_of(h) == before),
        ("no scratch files stay", os.listdir(os.path.join(h.project, ".godot", "tarragon", "trees")) == []),
    ]
    code, data, _ = h.tarragon("check", "--commit", "HEAD~1")
    rows.append(("the commit before it is still fine: exit %s %s" % (code, brief(told(data))), code == 0))

    # The commit deletes a file that a scene still names, and one it leaves out has no sidecar.
    git(h, "stash", "--quiet", "--include-untracked")
    git(h, "rm", "--quiet", "--cached", "icon.png", "icon.png.import")
    h.write("later.gd", "extends RefCounted\n")
    git(h, "add", "later.gd")
    git(h, "commit", "--quiet", "-m", "icon")
    h.tarragon("sync")
    code, data, _ = h.tarragon("check", "--commit", "HEAD")
    warned = [w.get("path") for w in (data or {}).get("warnings", [])]
    rows += [
        ("a file it deletes that a scene still names: %s" % told(data), ("reference", "icon.tscn", 3) in told(data)),
        ("a new script without its .uid file is a warning: %s" % warned, warned == ["res://later.gd.uid"]),
    ]
    code, data, _ = h.tarragon("check", "--commit", "nonsense")
    rows.append(("an unknown name is refused in words: %s" % message_of(data), code != 0 and "no commit" in str(message_of(data))))
    h.check(3, "a commit is checked by its own content", rows)


HOLDER_GD = """extends Node

enum Mode { A, B }

@export var scale_min: float = 0.5
@export var mode: Mode = Mode.B
@export var label: String = "x"
@export var curve: Curve
@export var target: Node
@export var anything = null
@export var list: Array[int] = [1]
"""
DATA_GD = "class_name Data\nextends Resource\n\n@export var amount: int = 4\n@export var next: Data\n@export var free: Variant\n"
HOLDER_TSCN = """[gd_scene format=3]

[ext_resource type="Script" path="res://holder.gd" id="1"]
[ext_resource type="Script" path="res://data.gd" id="2"]
[ext_resource type="Shader" path="res://tint.gdshader" id="3"]

[sub_resource type="Resource" id="part"]
script = ExtResource("2")
amount = null
next = null
free = null

[sub_resource type="ShaderMaterial" id="mat"]
shader = ExtResource("3")
shader_parameter/strength = null

[node name="Root" type="Node"]
script = ExtResource("1")
scale_min = null
curve = null
anything = null

[node name="Arm" type="Node2D" parent="."]
position = null
material = SubResource("mat")
metadata/part = SubResource("part")

[node name="Hand" type="Node" parent="Arm"]
script = ExtResource("1")
mode = null
label = "kept"
list = null
target = null

[node name="Text" type="Label" parent="Arm"]
theme_override_colors/font_color = null
"""
DATA_TRES = '[gd_resource type="Resource" script_class="Data" format=3]\n\n[ext_resource type="Script" path="res://data.gd" id="1"]\n\n[resource]\nscript = ExtResource("1")\namount = null\nnext = null\n'


def check_nulls(s):
    h = s.project(
        "nulls",
        {
            "holder.gd": HOLDER_GD,
            "data.gd": DATA_GD,
            "tint.gdshader": "shader_type canvas_item;\n\nuniform float strength = 0.5;\n\nvoid fragment() {\n\tCOLOR.a = strength;\n}\n",
            "holder.tscn": HOLDER_TSCN,
            "data.tres": DATA_TRES,
        },
        sync=False,
    )
    h.tarragon("sync")
    code, data, _ = h.tarragon("check")
    wanted = [
        ("null_value", "data.tres", line_of(DATA_TRES, "amount = null")),
        ("null_value", "holder.tscn", line_of(HOLDER_TSCN, "amount = null")),
        ("null_value", "holder.tscn", line_of(HOLDER_TSCN, "scale_min = null")),
        ("null_value", "holder.tscn", line_of(HOLDER_TSCN, "position = null")),
        ("null_value", "holder.tscn", line_of(HOLDER_TSCN, "mode = null")),
        ("null_value", "holder.tscn", line_of(HOLDER_TSCN, "list = null")),
    ]
    errors = (data or {}).get("errors", [])
    where = {e.get("where") for e in errors}
    rows = [
        ("null where the type has none is an error with its line: %s" % told(data), code == 1 and told(data) == sorted(wanted)),
        ("and its node or resource: %s" % sorted(where), where == {"resource", "sub_resource part", ".", "Arm", "Arm/Hand"}),
        ("in words: %s" % [e["message"] for e in errors][:2], all("null" in e["message"] for e in errors)),
    ]
    _, found, _ = h.tarragon("doctor")
    nulls = [f for f in (found or {}).get("findings", []) if f.get("kind") == "null_value"]
    rows.append(("tarragon doctor finds the same six and can fix them", len(nulls) == 6 and all(f.get("fixable") for f in nulls)))
    code, fixed, _ = h.tarragon("doctor", "--fix")
    expected = HOLDER_TSCN
    for line in ("amount = null\n", "scale_min = null\n", "position = null\n", "mode = null\n", "list = null\n"):
        expected = expected.replace(line, "", 1)
    rows += [
        ("tarragon doctor --fix removes those lines and no other", h.read("holder.tscn") == expected and h.read("data.tres") == DATA_TRES.replace("amount = null\n", "")),
        ("tarragon check finds nothing after it: %s" % told(h.tarragon("check")[1]), h.tarragon("check")[0] == 0),
    ]
    h.check(4, "null in a property whose type has no null is an error, and doctor removes it", rows)


COUNTED_GD = """@tool
class_name Counted
extends Resource

@export var amount: int = 4


func _init() -> void:
	print("COUNTED MADE")
"""
USER_GD = "class_name User\nextends Resource\n\n@export var part: Resource\n@export var size: int = 1\n"
USER_TRES = '[gd_resource type="Resource" script_class="User" format=3]\n\n[ext_resource type="Script" path="res://user.gd" id="1"]\n%s\n[resource]\nscript = ExtResource("1")\n%ssize = %d\n'


def check_holding(s):
    """What many files use is loaded once, and a check that still stands is kept."""
    files = {
        "counted.gd": COUNTED_GD,
        "user.gd": USER_GD,
        "base.gd": "class_name Base\nextends Node\n\n@export var reach: int = 1\n",
        "arm.gd": "extends Base\n",
        "arm.tscn": '[gd_scene format=3]\n\n[ext_resource type="Script" path="res://arm.gd" id="1"]\n\n[node name="Arm" type="Node"]\nscript = ExtResource("1")\nreach = 3\n',
        "zz/part.tres": '[gd_resource type="Resource" script_class="Counted" format=3]\n\n[ext_resource type="Script" path="res://counted.gd" id="1"]\n\n[resource]\nscript = ExtResource("1")\namount = 5\n',
    }
    uses = ('[ext_resource type="Resource" path="res://zz/part.tres" id="2"]\n', 'part = ExtResource("2")\n')
    for i in range(300):
        # The two that use the part have more files between them than were held before.
        files["data/%03d.tres" % i] = USER_TRES % ((uses if i in (0, 299) else ("", "")) + (i + 2,))
    h = s.project("holding", files, sync=False)
    h.tarragon("sync")

    def made():
        with open(os.path.join(h.project, ".godot", "tarragon", "owner.log"), encoding="utf-8", errors="replace") as f:
            return f.read().count("COUNTED MADE")

    def check(*args):
        before = made()
        code, data, seconds = h.tarragon("check", *args)
        now = (data or {}).get("checked_now", {})
        return code, now.get("scripts"), now.get("resources"), made() - before, data, seconds

    code, scripts, resources, times, _, first = check()
    rows = [("the first check looks at all 302 scenes and resources: %s in %.2f s" % (resources, first), code == 0 and resources == 302)]
    code, scripts, resources, again, _, second = check()
    rows.append(("the next one at none: %s scripts, %s resources in %.2f s" % (scripts, resources, second), code == 0 and scripts == 0 and resources == 0 and again == 0))
    code, scripts, resources, full, _, _ = check("--full")
    rows.append(("--full looks at all of them: %s scripts, %s resources" % (scripts, resources), code == 0 and scripts == 4 and resources == 302))
    h.write("data/299.tres", USER_TRES % ("", "", 7))
    h.tarragon("sync")
    _, _, _, one, _, _ = check("--full")
    rows.append(("what two files use is loaded once: made %d times for two, %d for one" % (full, one), full == one and one > 0))

    # A change reaches the files that load it, through what lies between.
    h.write("data/299.tres", files["data/299.tres"])
    h.tarragon("sync")
    check()
    h.write("zz/part.tres", files["zz/part.tres"].replace("amount = 5", "amount = 6"))
    h.tarragon("sync")
    code, _, resources, _, _, _ = check()
    rows.append(("a changed part has its two users looked at again: %s" % resources, code == 0 and 2 <= resources <= 3))
    h.write("base.gd", files["base.gd"] + "\n\nfunc stretch() -> int:\n\treturn reach + 1\n")
    code, scripts, resources, _, _, _ = check()
    rows.append(("a new method, which no scene can see, has none looked at: %s" % resources, code == 0 and resources == 0))
    h.write("base.gd", "class_name Base\nextends Node\n")
    code, _, resources, _, data, _ = check()
    rows.append(("a property that left the base of a script is missed in the scene: %s %s" % (resources, told(data)), code == 1 and [e[1] for e in told(data)] == ["arm.tscn"]))
    code, _, resources, _, data, _ = check()
    rows.append(("and still told when nothing is looked at: %s %s" % (resources, told(data)), code == 1 and resources == 0 and [e[1] for e in told(data)] == ["arm.tscn"]))
    h.write("base.gd", files["base.gd"])
    h.tarragon("sync")
    code, _, resources, _, data, _ = check()
    rows.append(("and gone once it is back: %s %s" % (resources, told(data)), code == 0))
    os.remove(os.path.join(h.project, "zz", "part.tres"))
    h.tarragon("sync")
    code, _, _, _, data, _ = check()
    users = sorted({e[1] for e in told(data)})
    rows.append(("a file that is gone is missed by both: %s" % users, code == 1 and users == ["data/000.tres", "data/299.tres"]))
    h.write("zz/part.tres", files["zz/part.tres"])
    h.tarragon("sync")
    code, _, _, _, data, _ = check()
    rows.append(("and found when it is back: %s" % told(data), code == 0))
    # Others can write the files that are being read. Windows refuses to put
    # another file in the place of one that anybody has open, so that is counted.
    running = h.tarragon_async("check", "--full")
    writes = refused = replaced = 0
    while running.poll() is None and writes < 3000:
        name = "data/%03d.tres" % (writes % 300)
        try:
            if writes % 3:
                h.write(name, files[name])
            else:
                with open(os.path.join(h.project, "swap.txt"), "w", newline="") as f:
                    f.write(files[name])
                os.replace(os.path.join(h.project, "swap.txt"), os.path.join(h.project, name))
        except PermissionError:
            if writes % 3:
                refused += 1
            else:
                replaced += 1
        writes += 1
    running.communicate(timeout=300)
    rows.append(("%d writes to the files a check reads, %d refused, and %d of the replacements" % (writes, refused, replaced), writes > 100 and refused == 0))
    h.check(5, "what files share is loaded once, and a check that still stands is kept", rows)


def check_agreement(s):
    """The process that checks a tree finds what the owner finds in the same files."""
    h = repository(
        s,
        "agree",
        {
            "base.gd": "class_name Base\nextends Node\n\nsignal done(at: int)\n\nenum Kind { A, B }\n\n@export var kind: Kind\n\n\nfunc size() -> int:\n\treturn 1\n",
            "arm.gd": 'extends Base\n\nconst Part = preload("res://part.gd")\n\n\nfunc go() -> void:\n\tdone.emit(Part.new().count)\n\tGame.score += size()\n',
            "part.gd": "extends RefCounted\n\nvar count := 2\n",
            "game.gd": "extends Node\n\nvar score := 1\n",
            "wrong_type.gd": 'extends Base\n\n\nfunc go() -> int:\n\treturn "x"\n',
            "wrong_call.gd": "extends RefCounted\n\n\nfunc go(base: Base) -> void:\n\tbase.size(1)\n",
            "tool.gd": "@tool\nextends EditorScript\n\n\nfunc _run() -> void:\n\tprint(EditorInterface.get_edited_scene_root())\n",
            "plugin.gd": "@tool\nextends EditorPlugin\n\n\nfunc _enter_tree() -> void:\n\tvar dock := EditorDock.new()\n\tdock.title = 1\n",
            "scene.tscn": '[gd_scene format=3]\n\n[ext_resource type="Script" path="res://arm.gd" id="1"]\n\n[node name="Arm" type="Node"]\nscript = ExtResource("1")\n',
            "user.gd": 'extends Node\n\nconst SCENE = preload("res://scene.tscn")\nconst ICON = preload("res://icon.png")\n\n\nfunc go() -> void:\n\tadd_child(SCENE.instantiate())\n\tprint(ICON.get_width())\n',
            "icon.png": png_bytes(8, 8, (40, 200, 40)),
            "fx/noise.gdshaderinc": NOISE_INC,
            "fx/good.gdshader": PLAIN_SHADER % ("", "noise.gdshaderinc", "noise(UV)"),
            "fx/bad.gdshader": PLAIN_SHADER % ("", "noise.gdshaderinc", "noise(TIME)"),
        },
        PROJECT + '\n[autoload]\n\nGame="*res://game.gd"\n',
    )
    _, owner, _ = h.tarragon("check")
    code, child, seconds = h.tarragon("call", "check", '{"commit": "HEAD", "all": true}')

    def plain(data):
        return sorted((e["kind"], e["path"], e["line"], e["message"]) for e in (data or {}).get("errors", []) if e["kind"] in ("script", "shader"))

    checked = (child or {}).get("checked", {})
    rows = [
        ("the owner finds the four that are wrong: %s" % told(owner), sorted({e[1] for e in told(owner)}) == ["fx/bad.gdshader", "plugin.gd", "wrong_call.gd", "wrong_type.gd"]),
        ("the other process checks all of them: %s in %.2f s" % (checked, seconds), checked.get("scripts") == 9 and checked.get("shaders") == 2),
        ("with the same words", plain(owner) == plain(child)),
    ]
    if plain(owner) != plain(child):
        rows.append(("only in the owner %s, only in the other %s" % ([e for e in plain(owner) if e not in plain(child)], [e for e in plain(child) if e not in plain(owner)]), False))
    h.check(6, "the check of a tree agrees with the owner", rows)


def check_unusable(s):
    """A script that does not parse is one error, whoever uses it."""
    base = "class_name Base\nextends Node\n\n\nfunc size() -> int:\n\treturn 1\n"
    files = {"base.gd": base}
    for i in range(30):
        files["use/u%02d.gd" % i] = "extends RefCounted\n\n\nfunc total(base: Base) -> int:\n\treturn base.size() + %d\n" % i
    h = repository(s, "unusable", files)
    checks = lambda: h.tarragon("status")[1]["script_checks"]  # noqa: E731

    before = checks()
    h.write("base.gd", base + "\nfunc broken(\n")
    code, data, _ = h.tarragon("sync")
    waiting = [e.get("users_not_checked") for e in (data or {}).get("errors", []) if e.get("users_not_checked")]
    rows = [
        ("the errors are all in that script: %s" % brief(told(data)), code == 1 and {e[1] for e in told(data)} == {"base.gd"}),
        ("with the number of scripts that wait for it: %s" % waiting, waiting == [30]),
        ("and it alone was checked: %d" % (checks() - before), checks() - before == 1),
    ]
    h.write("use/u00.gd", files["use/u00.gd"] + "\n\nfunc more() -> int:\n\treturn 2\n")
    code, data, _ = h.tarragon("sync")
    rows.append(("a script edited meanwhile says that its base is broken", {e[1] for e in told(data)} == {"base.gd", "use/u00.gd"}))
    before = checks()
    h.write("base.gd", base)
    code, data, _ = h.tarragon("sync")
    rows.append(("mending it clears both and checks no other: %d, %s" % (checks() - before, told(data)), code == 0 and checks() - before <= 3))
    h.write("base.gd", base + "\nfunc broken(\n")
    h.tarragon("sync")
    h.write("base.gd", base.replace("size()", "size(of: String)"))
    code, data, _ = h.tarragon("sync")
    rows.append(("mended in a way they see, all 30 are checked: %d errors" % len(told(data)), code == 1 and len({e[1] for e in told(data)}) == 30))
    h.write("base.gd", base)
    h.write("use/u00.gd", files["use/u00.gd"])
    h.tarragon("sync")

    # A script that uses two others, of which one breaks and the other changes.
    h.write("side.gd", "class_name Side\nextends RefCounted\n\n\nfunc turn() -> int:\n\treturn 1\n")
    h.write("use/both.gd", "extends RefCounted\n\n\nfunc go(base: Base, side: Side) -> int:\n\treturn base.size() + side.turn()\n")
    h.tarragon("sync")
    h.write("base.gd", base + "\nfunc broken(\n")
    h.tarragon("sync")
    h.write("side.gd", "class_name Side\nextends RefCounted\n\n\nfunc turn(back: bool) -> int:\n\treturn int(back)\n")
    _, data, _ = h.tarragon("sync")
    first = {e[1] for e in told(data)}
    h.write("base.gd", base)
    _, data, _ = h.tarragon("sync")
    rows.append(("a change it could not be checked for is caught up with: %s, then %s" % (sorted(first), told(data)), first == {"base.gd"} and [e[1] for e in told(data)] == ["use/both.gd"]))
    for name in ("side.gd", "use/both.gd"):
        os.remove(os.path.join(h.project, name))
        os.remove(os.path.join(h.project, name + ".uid"))
    h.tarragon("sync")

    # The same in a commit, with a whole and with a broken file on disk.
    h.write("base.gd", base + "\nfunc broken(\n")
    git(h, "add", "base.gd")
    h.write("base.gd", base)
    code, data, _ = h.tarragon("check", "--staged")
    waiting = [e.get("users_not_checked") for e in (data or {}).get("errors", []) if e.get("users_not_checked")]
    rows.append(("staged, it is one script with 30 that use it: %s, checked %s" % (waiting, (data or {}).get("checked", {}).get("scripts")), code == 1 and waiting == [30] and data["checked"]["scripts"] == 1 and {e[1] for e in told(data)} == {"base.gd"}))
    git(h, "checkout", "--quiet", "HEAD", "--", "base.gd")
    h.write("use/u01.gd", files["use/u01.gd"].replace("+ 1", "+ 11"))
    git(h, "add", "use/u01.gd")
    h.write("base.gd", base + "\nfunc broken(\n")
    h.write("use/u02.gd", files["use/u02.gd"].replace("+ 2", "+ 22"))
    code, data, _ = h.tarragon("check", "--staged")
    rows.append(("an edit in progress on disk does not refuse a commit that is whole: exit %s %s" % (code, told(data)), code == 0 and not (data or {}).get("other_errors")))
    h.check(7, "a script that does not parse is one error, whoever uses it", rows)


CHECKS = [(1, check_shaders), (2, check_staged), (3, check_commit), (4, check_nulls), (5, check_holding), (6, check_agreement), (7, check_unusable)]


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
    work = tempfile.mkdtemp(prefix="tarragon-stage10-")
    print("engine: %s\nclient: %s\nprojects: %s\n" % (args.engine, args.tarragon, work))
    suite = Suite(args.engine, args.tarragon, work)
    try:
        for number, function in CHECKS:
            if only and number not in only:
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
    print("\n%d of %d checks passed" % (sum(1 for r in suite.results if r[2]), len(suite.results)))
    return 0 if all(passed for _, _, passed in suite.results) else 1


if __name__ == "__main__":
    sys.exit(main())
