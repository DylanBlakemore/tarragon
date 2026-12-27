#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 7.

The store of imports that projects share, and imports by copying in a git worktree.
Every check uses a store of its own in the temporary folder.

    python modules/tarragon/tests/stage7_test.py
    python modules/tarragon/tests/stage7_test.py --only 1,3

Exit code 0 when every check that ran passed.
"""

import argparse
import base64
import glob
import hashlib
import json
import math
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import Harness, default_binary, is_client, is_engine, png_bytes  # noqa: E402
from stage4_test import brief, message_of, remove_tree  # noqa: E402
from stage5_test import make_glb  # noqa: E402

GIT = shutil.which("git") or "C:/Program Files/Git/cmd/git.exe"

PROJECT = """config_version=5

[application]

config/name="tarragon-stage7"
config/features=PackedStringArray("4.8")

[rendering]

renderer/rendering_method="gl_compatibility"
"""

# An autoload is loaded before the first scan, and so is what it preloads.
BOOTED = PROJECT.replace("[rendering]", '[autoload]\n\nBoot="*res://boot.gd"\n\n[rendering]')

BOOT_GD = """extends Node

const PICTURE := preload("res://art/stays.png")
const MODEL := preload("res://models/plain.glb")
"""

POST_GD = """@tool
extends EditorScenePostImport


func _post_import(scene: Node) -> Object:
	scene.name = "Changed"
	return scene
"""

RED_TRES = """[gd_resource type="StandardMaterial3D" format=3]

[resource]
albedo_color = Color(1, 0, 0, 1)
"""

CUBE_OBJ = """mtllib cube.mtl
v 0 0 0
v 1 0 0
v 0 1 0
v 0 0 1
usemtl skin
f 1 2 3
f 1 3 4
"""


def noise_png(size, seed):
    """A picture that does not compress."""
    rng = random.Random(seed)
    rows = b"".join(b"\0" + rng.randbytes(size * 3) for _ in range(size))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows, 1)) + chunk(b"IEND", b"")


def wav_bytes():
    samples = b"".join(struct.pack("<h", int(8000 * math.sin(i / 8.0))) for i in range(4000))
    return b"RIFF" + struct.pack("<I", 36 + len(samples)) + b"WAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 22050, 44100, 2, 16) + b"data" + struct.pack("<I", len(samples)) + samples


def make_gltf(buffer_uri, image):
    """The column of stage 5 as text. Returns (gltf text, buffer)."""
    glb = make_glb()
    size = struct.unpack_from("<I", glb, 12)[0]
    document = json.loads(glb[20 : 20 + size])
    buffer = glb[20 + size + 8 :]
    document["buffers"][0]["uri"] = buffer_uri or "data:application/octet-stream;base64," + base64.b64encode(buffer).decode()
    document["images"] = [image]
    document["textures"] = [{"source": 0}]
    document["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"] = {"index": 0}
    return json.dumps(document), buffer


def data_uri(png):
    return "data:image/png;base64," + base64.b64encode(png).decode()


PARTED, PARTED_BIN = make_gltf("parted.bin", {"uri": "parted.png"})

FILES = {
    "project.godot": BOOTED,
    "boot.gd": BOOT_GD,
    ".gitignore": ".godot/\n",
    ".gitattributes": "* -text\n",
    "art/stays.png": png_bytes(8, 8, (10, 20, 30)),
    "art/source.png": png_bytes(8, 8, (40, 50, 60)),
    "art/setting.png": png_bytes(8, 8, (70, 80, 90)),
    "art/vram.png": png_bytes(16, 16, (200, 30, 40)),
    "art/red.tres": RED_TRES,
    "sound/beep.wav": wav_bytes(),
    "models/post.gd": POST_GD,
    "models/plain.glb": make_glb(),
    "models/cached.glb": make_glb(),
    "models/worn.glb": make_glb(),
    "models/scripted.glb": make_glb(),
    "models/parted.gltf": PARTED,
    "models/parted.bin": PARTED_BIN,
    "models/parted.png": png_bytes(8, 8, (0, 200, 0)),
    "models/packed.gltf": make_gltf("", {"uri": data_uri(png_bytes(8, 8, (0, 0, 200))), "name": "skin"})[0],
    "models/broken.gltf": make_gltf("", {"uri": "nowhere.png"})[0],
    "models/cube.obj": CUBE_OBJ,
    "models/cube.mtl": "newmtl skin\nKd 0 1 0\n",
}

# Imported by a script, or with an error to report. Never stored.
NEVER = {"res://models/scripted.glb", "res://models/broken.gltf"}


class Suite:
    def __init__(self, engine, client, work):
        self.engine = engine
        self.client = client
        self.work = work
        self.results = []
        self.open = []

    def project(self, name, store, source=None, files=None, limit_gb=None):
        """A project with files, or a copy of another one without its .godot folder."""
        path = os.path.join(self.work, name)
        if source:
            shutil.copytree(source, path, ignore=shutil.ignore_patterns(".godot", ".git"))
        else:
            os.makedirs(path, exist_ok=True)
        h = Harness(self.engine, self.client, path)
        h.results = self.results
        h.env["TARRAGON_IMPORT_CACHE"] = store
        if limit_gb:
            h.env["TARRAGON_IMPORT_CACHE_GB"] = str(limit_gb)
        for relative, content in (files or {}).items():
            h.write(relative, content)
        self.open.append(h)
        return h

    def close(self):
        for h in self.open:
            h.tarragon("--no-start", "stop", "--force")
        self.open = []


def counts(h):
    return (h.tarragon("status")[1] or {}).get("import_cache") or {}


def reasons(cache):
    return {reason["reason"]: (reason["count"], set(reason["paths"])) for reason in cache.get("not_stored", [])}


def outputs(project):
    """The files under .godot/imported with their content."""
    found = {}
    for path in glob.glob(os.path.join(project, ".godot", "imported", "*")):
        with open(path, "rb") as f:
            found[os.path.basename(path)] = f.read()
    return found


def sidecars(project):
    found = {}
    for path in glob.glob(os.path.join(project, "**", "*.import"), recursive=True):
        with open(path, "rb") as f:
            found[os.path.relpath(path, project).replace("\\", "/")] = f.read()
    return found


def imported_files(project):
    return {"res://" + name[: -len(".import")] for name in sidecars(project)}


def differences(a, b):
    return sorted(name for name in set(a) | set(b) if a.get(name) != b.get(name))


def set_import(h, relative, old, new):
    text = h.read(relative + ".import")
    assert old in text, "%s has no %s" % (relative, old)
    h.write(relative + ".import", text.replace(old, new))


def fill(s, store, name="first"):
    """The fixture, imported with its settings in place."""
    h = s.project(name, store, files=FILES)
    h.tarragon("sync")
    set_import(h, "art/vram.png", "compress/mode=0", "compress/mode=2")
    set_import(h, "models/scripted.glb", 'import_script/path=""', 'import_script/path="res://models/post.gd"')
    parts = '_subresources={\n"materials": {\n"Red": {\n"use_external/enabled": true,\n"use_external/fallback_path": "res://art/red.tres",\n"use_external/path": "res://art/red.tres"\n}\n}\n}'
    set_import(h, "models/worn.glb", "_subresources={}", parts)
    code, data, _ = h.tarragon("sync")
    return h, code, data


def stop(h):
    h.tarragon("--no-start", "stop", "--force")


def is_sound(store):
    """(blobs, damaged blobs, temporary files, unreadable records) of a store."""
    blobs, damaged, records, bad = 0, [], 0, []
    for path in glob.glob(os.path.join(store, "v1", "blobs", "*", "*")):
        with open(path, "rb") as f:
            content = f.read()
        blobs += 1
        if os.path.basename(path) != "%s-%d" % (hashlib.md5(content).hexdigest(), len(content)):
            damaged.append(os.path.basename(path))
    for path in glob.glob(os.path.join(store, "v1", "entries", "*", "*", "*.json")):
        records += 1
        try:
            with open(path, encoding="utf-8") as f:
                assert json.load(f)["outputs"]
        except (ValueError, KeyError, AssertionError):
            bad.append(os.path.basename(path))
    return blobs, damaged, len(glob.glob(os.path.join(store, "v1", "temp", "*"))), records, bad


def check_copy(s):
    store = os.path.join(s.work, "store1")
    a, _, _ = fill(s, store, "one-a")
    first = counts(a)
    all_files = imported_files(a.project)
    a_outputs, a_sidecars = outputs(a.project), sidecars(a.project)

    b = s.project("one-b", store, a.project)
    before = sidecars(b.project)
    code, data, seconds = b.tarragon("sync")
    second = counts(b)
    b_outputs, b_sidecars = outputs(b.project), sidecars(b.project)

    c = s.project("one-c", store, b.project)
    c.tarragon("sync")
    third = counts(c)
    stop(c)
    _, again, _ = c.tarragon("sync")
    fourth = counts(c)
    run = subprocess.run([s.engine, "--headless", "--path", c.project, "--script", "res://look.gd"], capture_output=True, timeout=120) if c.write("look.gd", LOOK_GD) is None else None
    seen = run.stdout.decode("utf-8", "replace")
    once = {"res://models/packed.gltf"}  # Wrote its picture into the first project.
    anew = tuple(os.path.basename(path) for path in NEVER | once)
    restored = {name: content for name, content in b_outputs.items() if not name.startswith(anew)}
    wrong = sorted(name for name, content in restored.items() if a_outputs.get(name) != content)
    # The first project was imported twice, and Godot leaves the file of the first setting there.
    left = [name.split("-")[0] for name in set(a_outputs) - set(b_outputs)]
    s.open[0].check(
        1,
        "a second copy of a project takes its imports from the store",
        [
            ("the first project ran the importers and stored: %s" % brief(first, 500), first.get("restored") == 0 and first.get("imported", 0) >= len(all_files) and first.get("stored", 0) >= len(all_files) - 3),
            ("the copy ran only those that cannot be stored, or were not yet: %s" % second.get("last_imported"), set(second.get("last_imported", [])) == NEVER | once),
            ("and restored the other %d: %s" % (len(all_files) - 3, second.get("restored")), second.get("restored") == len(all_files) - 3),
            ("all %d restored outputs are byte for byte the same: %s, only in the first: %s" % (len(restored), wrong, left), len(restored) >= 2 * (len(all_files) - 3) and not wrong and left == ["vram.png"]),
            ("no .import file changed: %s" % differences(before, b_sidecars), before == b_sidecars == a_sidecars),
            # What the autoload preloads is in place before the sync looks.
            ("the sync lists the others as imported: %d of %d" % (len(set((data or {}).get("imported", []))), len(all_files)), all_files - {"res://art/stays.png", "res://models/plain.glb"} <= set((data or {}).get("imported", []))),
            ("in the third copy the model with a picture inside is restored too: %s" % third.get("last_imported"), set(third.get("last_imported", [])) == NEVER and third.get("restored") == len(all_files) - 2),
            ("the next owner finds nothing left to import: %s" % brief(fourth), fourth.get("imported") == 0 and fourth.get("restored") == 0 and not (again or {}).get("imported")),
            ("the restored files load in a game: %s" % seen.strip()[-200:], "LOADED 11 of 11" in seen),
            ("the second sync took %.1f s" % seconds, True),
        ],
    )


LOOK_GD = """extends SceneTree


func _init() -> void:
	var paths := ["art/stays.png", "art/vram.png", "sound/beep.wav", "models/plain.glb", "models/cached.glb", "models/worn.glb", "models/scripted.glb", "models/parted.gltf", "models/packed.gltf", "models/packed_skin.png", "models/cube.obj"]
	var loaded := 0
	for path in paths:
		var resource := load("res://" + path)
		if resource != null and (not resource is PackedScene or resource.can_instantiate()):
			loaded += 1
		else:
			print("MISSING ", path)
	print("LOADED %d of %d" % [loaded, paths.size()])
	quit()
"""


def check_inputs(s):
    store = os.path.join(s.work, "store2")
    a, _, _ = fill(s, store, "two-a")
    stop(a)
    all_files = imported_files(a.project)

    b = s.project("two-b", store, a.project)
    b.write("art/source.png", png_bytes(8, 8, (41, 50, 60)))
    set_import(b, "art/setting.png", "mipmaps/generate=false", "mipmaps/generate=true")
    b.write("models/cube.mtl", "newmtl skin\nKd 0 0 1\n")
    b.write("models/parted.png", png_bytes(8, 8, (0, 201, 0)))
    b.write("models/cached.glb.unwrap_cache", b"\0\0\0\0")
    b.write("art/red.tres", RED_TRES.replace("Color(1", "Color(0.5"))  # Only referred to by worn.glb.
    b.write("project.godot", BOOTED + "textures/vram_compression/import_etc2_astc=true\n")
    b.tarragon("sync")
    changed = counts(b)
    expected = {"res://art/source.png", "res://art/setting.png", "res://models/cube.obj", "res://models/parted.png", "res://models/parted.gltf", "res://models/cached.glb", "res://art/vram.png", "res://models/packed.gltf"}
    names = " ".join(outputs(b.project))

    # The same changes in one more copy: now all of it is known.
    c = s.project("two-c", store, b.project)
    c.tarragon("sync")
    known = counts(c)
    # And the first state again. Its records are still there beside the new ones.
    d = s.project("two-d", store, a.project)
    d.tarragon("sync")
    old = counts(d)

    # An edit in a live project, and the way back.
    set_import(c, "art/stays.png", "mipmaps/generate=false", "mipmaps/generate=true")
    c.tarragon("sync")
    there = counts(c)
    set_import(c, "art/stays.png", "mipmaps/generate=true", "mipmaps/generate=false")
    c.tarragon("sync")
    back = counts(c)
    a.check(
        2,
        "a change of any input runs the importer",
        [
            (
                "source, setting, .mtl, picture beside a .gltf, a file that was missing, a project setting: %s" % sorted(set(changed.get("last_imported", [])) - NEVER),
                set(changed.get("last_imported", [])) - NEVER == expected,
            ),
            ("the rest was restored, the model whose material changed included: %s" % changed.get("restored"), changed.get("restored") == len(all_files) - len(expected | NEVER)),
            ("the project setting took effect: vram.png has a variant for phones", "vram.png" in names and ".etc2.ctex" in names),
            ("the changed state is known in the next copy: %s" % known.get("last_imported"), set(known.get("last_imported", [])) == NEVER),
            ("and the first state still is: %s" % old.get("last_imported"), set(old.get("last_imported", [])) == NEVER),
            ("a setting changed in a live project imports: %s" % there.get("last_imported"), there.get("imported") == known.get("imported") + 1),
            ("and changed back is restored: %s, %s" % (back.get("imported"), back.get("restored")), back.get("imported") == there.get("imported") and back.get("restored") == there.get("restored") + 1),
        ],
    )


def check_reasons(s):
    store = os.path.join(s.work, "store3")
    a, code, data = fill(s, store, "three-a")
    why = reasons(counts(a))
    stored = {json.load(open(path, encoding="utf-8"))["source"] for path in glob.glob(os.path.join(store, "v1", "entries", "*", "*", "*.json"))}
    b = s.project("three-b", store, a.project)
    _, second, _ = b.tarragon("sync")
    a.check(
        3,
        "what cannot be used again is not stored, and the status says why",
        [
            ("a script takes part: %s" % (why.get("runs a script"),), "res://models/scripted.glb" in why.get("runs a script", (0, set()))[1]),
            ("a picture is written into the project: %s" % (why.get("writes into the project"),), "res://models/packed.gltf" in why.get("writes into the project", (0, set()))[1]),
            ("an error is reported: %s" % (why.get("reports an error"),), "res://models/broken.gltf" in why.get("reports an error", (0, set()))[1]),
            ("no other reason: %s" % sorted(why), set(why) == {"runs a script", "writes into the project", "reports an error"}),
            ("a record exists for the picture and for a plain model", {"res://models/packed_skin.png", "res://models/plain.glb"} <= stored),
            ("the model with the script has one only from before the script was set", counts(b).get("last_imported", []).count("res://models/scripted.glb") == 1),
        ],
    )


def git(project, *args):
    done = subprocess.run([GIT, "-c", "user.name=tarragon", "-c", "user.email=tarragon@example.com", "-c", "core.autocrlf=false", *args], cwd=project, capture_output=True, timeout=120)
    if done.returncode != 0:
        raise RuntimeError("git %s: %s" % (args[0], done.stderr.decode("utf-8", "replace")))
    return done.stdout.decode("utf-8", "replace")


def check_worktree(s):
    store = os.path.join(s.work, "store4")
    top = os.path.join(s.work, "four")
    # The project lies in a folder of its repository, and was imported without a store.
    main = s.project("four/game", "0", files=FILES)
    main.tarragon("sync")
    main.write("models/scripted.glb.import", main.read("models/scripted.glb.import").replace('import_script/path=""', 'import_script/path="res://models/post.gd"'))
    main.tarragon("sync")
    off = counts(main)
    stop(main)
    git(top, "init", "-q")
    git(top, "add", "-A")
    git(top, "commit", "-q", "-m", "all")
    tree = os.path.join(s.work, "four-tree")
    git(top, "worktree", "add", "-q", tree)

    # Since then the main checkout changed a source, and a setting that is not imported yet.
    main.write("art/source.png", png_bytes(8, 8, (1, 2, 3)))
    main.tarragon("sync")
    stop(main)
    time.sleep(1.1)
    set_import(main, "art/setting.png", "mipmaps/generate=false", "mipmaps/generate=true")
    work = s.project("four-tree/game", store)
    work.write("art/setting.png.import", main.read("art/setting.png.import"))

    before = {path: (os.stat(path).st_mtime_ns, os.stat(path).st_size) for path in glob.glob(os.path.join(main.project, "**", "*"), recursive=True) + glob.glob(os.path.join(main.project, ".godot", "imported", "*"))}
    work.tarragon("sync")
    cache = counts(work)
    after = {path: (os.stat(path).st_mtime_ns, os.stat(path).st_size) for path in before}
    copied = {"stays.png", "vram.png", "parted.png", "packed_skin.png", "beep.wav", "plain.glb", "cached.glb", "worn.glb"}
    expected = {"source.png", "setting.png", "parted.gltf", "packed.gltf", "broken.gltf", "scripted.glb", "cube.obj"}
    same, mine = ({name: content for name, content in outputs(h.project).items() if name.startswith(tuple(copied))} for h in (main, work))
    _, described, _ = work.tarragon("cache")

    # A worktree of the worktree's branch finds the store and both checkouts.
    other = os.path.join(s.work, "four-other")
    git(tree, "worktree", "add", "-q", other)
    third = s.project("four-other/game", store)
    third.tarragon("sync")
    last = counts(third)
    status = git(tree, "status", "--porcelain").split()
    main.check(
        4,
        "a git worktree takes its imports from the other checkouts",
        [
            ("the main checkout used no store: %s" % off.get("off"), "off" in off and off.get("stored") == 0),
            ("copied from it: %s of %d" % (cache.get("copied_from_checkouts"), len(copied)), cache.get("copied_from_checkouts") == len(copied) and cache.get("restored") == 0),
            ("imported: what differs, what was not imported there yet, and what reads other files: %s" % cache.get("last_imported"), {path.split("/")[-1] for path in cache.get("last_imported", [])} == expected),
            ("the outputs are the same: %s" % differences(same, mine), len(mine) >= 16 and not differences(same, mine)),
            ("nothing in the main checkout was touched", before == after),
            ("the command names the other checkout: %s" % brief(described), [os.path.normcase(os.path.normpath(path)) for path in (described or {}).get("other_checkouts", [])] == [os.path.normcase(os.path.normpath(main.project))]),
            # The committed setting of setting.png is in neither checkout any more, and was never stored.
            ("a second worktree imports only what neither has: %s" % last.get("last_imported"), {path.split("/")[-1] for path in last.get("last_imported", [])} == {"scripted.glb", "broken.gltf", "setting.png"}),
            ("git sees no change but the one made here: %s" % status, status == ["M", "game/art/setting.png.import"]),
        ],
    )


def check_damage(s):
    store = os.path.join(s.work, "store5")
    # Two owners import the same files into an empty store at once.
    a = s.project("five-a", store, files=FILES)
    b = s.project("five-b", store, files=FILES)
    both = [a.tarragon_async("sync"), b.tarragon_async("sync")]
    codes = [process.wait(timeout=300) for process in both]
    for process in both:
        process.stdout.close()
        process.stderr.close()
    after_both = is_sound(store)
    good, good_too = outputs(a.project), outputs(b.project)
    # Two imports of one model differ in a few bytes, so either of the two is right.
    plain = {name for name in good if not name.startswith(tuple(os.path.basename(path) for path in FILES if path.endswith((".glb", ".gltf"))))}
    files = imported_files(a.project)

    # Damage: a changed byte, a file cut short, a missing file, half a record.
    records = {}
    for path in glob.glob(os.path.join(store, "v1", "entries", "*", "*", "*.json")):
        with open(path, encoding="utf-8") as f:
            records.setdefault(json.load(f)["source"], []).append(path)

    def blob_of(source):
        with open(records[source][0], encoding="utf-8") as f:
            name = json.load(f)["outputs"][0][1]
        return os.path.join(store, "v1", "blobs", name[:2], name)

    flipped, cut, gone = blob_of("res://art/stays.png"), blob_of("res://art/source.png"), blob_of("res://sound/beep.wav")
    with open(flipped, "r+b") as f:
        f.seek(20)
        byte = f.read(1)
        f.seek(20)
        f.write(bytes([byte[0] ^ 255]))
    os.truncate(cut, 10)
    os.remove(gone)
    for path in records["res://models/plain.glb"]:
        os.truncate(path, 40)
    c = s.project("five-c", store, a.project)
    code, data, _ = c.tarragon("sync")
    repaired = counts(c)
    mended = outputs(c.project)
    wrong = sorted({name.rsplit("-", 1)[0] for name in good if mended.get(name) not in (good[name], good_too[name])} - {"broken.gltf"})
    after_repair = is_sound(store)
    d = s.project("five-d", store, c.project)
    d.tarragon("sync")
    last = counts(d)

    e = s.project("five-e", "0", a.project)
    e.tarragon("sync")
    off = counts(e)
    off_code, off_clear, _ = e.tarragon("cache", "clear")
    never = {"res://models/broken.gltf"}
    hurt = {"res://art/stays.png", "res://art/source.png", "res://sound/beep.wav", "res://models/plain.glb"}
    # The two copies of one model share their output, except for the name inside.
    a.check(
        5,
        "damage in the store costs an import and nothing else",
        [
            ("two owners at once: exit codes %s, %d files, damaged %s, temporary %d, bad records %s" % (codes, after_both[0], after_both[1], after_both[2], after_both[4]), after_both[0] > 10 and not after_both[1] and after_both[2] == 0 and not after_both[4]),
            ("both have the same outputs: %s" % [name for name in differences(good, good_too) if name in plain], set(good) == set(good_too) and not plain & set(differences(good, good_too))),
            ("damaged entries are imported again: %s" % repaired.get("last_imported"), hurt | never <= set(repaired.get("last_imported", [])) and repaired.get("restored") == len(files) - len(repaired.get("last_imported", []))),
            ("with the right outputs: %s" % wrong, len(mended) == len(good) and set(wrong) <= {"plain.glb", "packed.gltf"}),
            ("and the store is whole again: %s" % (after_repair,), not after_repair[1] and not after_repair[4] and after_repair[2] == 0),
            ("the next copy restores them: %s" % last.get("last_imported"), set(last.get("last_imported", [])) == never),
            ("TARRAGON_IMPORT_CACHE=0 turns it off: %s" % brief(off), off.get("restored") == 0 and off.get("stored") == 0 and off.get("imported", 0) >= len(files) and "off" in off),
            ("and says so when asked to clear it: %s" % message_of(off_clear), off_code != 0 and "TARRAGON_IMPORT_CACHE" in str(message_of(off_clear))),
        ],
    )


def check_limit(s):
    store = os.path.join(s.work, "store6")
    limit_mb = 4.0
    h = s.project("six", store, files={"project.godot": PROJECT}, limit_gb=limit_mb / 1024)
    h.tarragon("sync")

    def add(batch):
        for i in range(2):
            h.write("noise/b%d_%d.png" % (batch, i), noise_png(510, batch * 10 + i))
        h.tarragon("sync")

    def sources():
        found = {}
        for path in glob.glob(os.path.join(store, "v1", "entries", "*", "*", "*.json")):
            with open(path, encoding="utf-8") as f:
                found.setdefault(json.load(f)["source"].split("/")[-1][:2], []).append(path)
        return found

    def size_mb():
        return sum(os.path.getsize(path) for path in glob.glob(os.path.join(store, "v1", "blobs", "*", "*"))) / 1048576

    add(1)
    add(2)
    _, described, _ = h.tarragon("cache")
    full = size_mb()
    now = time.time()
    for batch, age in (("b1", 3), ("b2", 9)):  # The second batch was of use longer ago.
        for path in sources()[batch]:
            os.utime(path, (now - age * 86400, now - age * 86400))
    # Restoring the first batch in another project counts as use.
    other = s.project("six-b", store, h.project, limit_gb=limit_mb / 1024)
    other.tarragon("sync")
    stop(other)
    for path in sources()["b2"]:
        os.utime(path, (now - 9 * 86400, now - 9 * 86400))
    touched = min(os.path.getmtime(path) for path in sources()["b1"]) > now - 3600
    add(3)
    stop(h)  # Waits for the cleanup.
    left, after = sources(), size_mb()
    code, cleared, _ = h.tarragon("cache", "clear")
    _, empty, _ = h.tarragon("cache")
    h.check(
        6,
        "the store stays under its limit and drops what was of use longest ago",
        [
            ("two batches fit: %.2f MB on disk, and the command says %s" % (full, brief(described)), full < limit_mb and abs((described or {}).get("mb", 0) - full) < 0.05 and (described or {}).get("limit_mb") == 4),
            ("a restore marks an entry as used", touched),
            ("the third batch went over the limit, and after the cleanup it holds %.2f MB" % after, 1.0 < after <= limit_mb * 0.8 + 0.01),
            ("the oldest are gone and the others stay: %s" % {key: len(value) for key, value in left.items()}, len(left.get("b3", [])) == 2 and len(left.get("b2", [])) < 2 and len(left.get("b1", [])) >= 1),
            ("clear empties it: %s, %s" % (brief(cleared), brief(empty)), code == 0 and (cleared or {}).get("deleted_mb", 0) > 1.0 and (empty or {}).get("mb") == 0 and size_mb() == 0),
        ],
    )


CHECKS = [
    (1, check_copy),
    (2, check_inputs),
    (3, check_reasons),
    (4, check_worktree),
    (5, check_damage),
    (6, check_limit),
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
    work = tempfile.mkdtemp(prefix="tarragon-stage7-")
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
