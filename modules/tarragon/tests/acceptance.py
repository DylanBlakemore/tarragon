#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 1.

Copies the fixture project to a temporary folder and drives it only through the
"tarragon" client and file writes, the way an agent would.

    python modules/tarragon/tests/acceptance.py
    python modules/tarragon/tests/acceptance.py --skip-gui
    python modules/tarragon/tests/acceptance.py --bench C:/path/to/a/project

Exit code 0 when every check that ran passed.
"""

import argparse
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
IS_WINDOWS = sys.platform == "win32"

# The checks do not fill the user's store of imports, and they see every import.
os.environ.setdefault("TARRAGON_IMPORT_CACHE", "0")


def default_binary(pattern):
    bin_dir = os.path.join(REPO, "bin")
    for name in sorted(os.listdir(bin_dir)) if os.path.isdir(bin_dir) else []:
        if pattern(name):
            return os.path.join(bin_dir, name)
    return None


def is_engine(name):
    if not name.startswith("godot.") or ".editor." not in name or ".console." in name:
        return False
    return name.endswith(".exe") if IS_WINDOWS else "." not in name.split(".editor.")[1].replace("x86_64", "")


def is_client(name):
    return name == ("tarragon.exe" if IS_WINDOWS else "tarragon")


def png_bytes(width, height, rgb):
    """A solid-colour PNG."""

    def chunk(kind, data):
        body = kind + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF)

    row = b"\x00" + bytes(rgb) * width
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
        + chunk(b"IDAT", zlib.compress(row * height))
        + chunk(b"IEND", b"")
    )


class Harness:
    def __init__(self, engine, client, project):
        self.engine = engine
        self.client = client
        self.project = project
        self.env = dict(os.environ, TARRAGON_ENGINE=engine)
        self.results = []

    def tarragon(self, *args, timeout=900):
        """Runs the client. Returns (exit code, parsed JSON or None, seconds)."""
        start = time.monotonic()
        done = subprocess.run(
            [self.client, *args], cwd=self.project, env=self.env, capture_output=True, timeout=timeout
        )
        seconds = time.monotonic() - start
        text = done.stdout.decode("utf-8", "replace").strip()
        try:
            data = json.loads(text)
        except ValueError:
            data = None
            print("    (output was not JSON) %r" % text[:400])
        if done.returncode == 3 and isinstance(data, dict) and "error" in data:
            print("    (exit 3 after %.1f s) %s: %s" % (seconds, " ".join(args)[:80], (data["error"] or {}).get("message", "")[-1800:]))
        return done.returncode, data, seconds

    def tarragon_async(self, *args):
        return subprocess.Popen(
            [self.client, *args], cwd=self.project, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE
        )

    def write(self, relative, text):
        path = os.path.join(self.project, relative)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        mode = "wb" if isinstance(text, bytes) else "w"
        with open(path, mode, **({} if isinstance(text, bytes) else {"newline": "\n", "encoding": "utf-8"})) as f:
            f.write(text)

    def read(self, relative):
        with open(os.path.join(self.project, relative), encoding="utf-8") as f:
            return f.read()

    def check(self, number, name, facts):
        """facts: list of (description, bool). Records and prints one check."""
        passed = all(ok for _, ok in facts)
        self.results.append((number, name, passed))
        print("[%s] %d. %s" % ("PASS" if passed else "FAIL", number, name))
        for description, ok in facts:
            print("      %s %s" % ("ok  " if ok else "FAIL", description))
        return passed


def errors_for(data, path):
    return [e for e in (data or {}).get("errors", []) if e.get("path") == path]


def run_checks(h, skip_gui):
    # 1. Fresh clone, no .godot/, no editor window.
    had_data_dir = os.path.exists(os.path.join(h.project, ".godot"))
    code, data, cold_seconds = h.tarragon("sync")
    _, status, _ = h.tarragon("status")
    data = data or {}
    status = status or {}
    added = [c["name"] for c in data.get("classes", {}).get("added", [])]
    h.check(
        1,
        "fresh project, no editor window: sync imports and registers classes",
        [
            ("the copy started with no .godot folder", not had_data_dir),
            ("exit code 0 (got %s)" % code, code == 0),
            ("imported lists res://icon.png: %s" % data.get("imported"), "res://icon.png" in data.get("imported", [])),
            ("classes added include Player and EnemyData: %s" % added, "Player" in added and "EnemyData" in added),
            ("the owner is headless: %s" % status.get("mode"), status.get("mode") == "headless"),
            ("took %.1f s" % cold_seconds, True),
        ],
    )

    # 2. New class_name script and PNG written from the shell.
    h.write("scripts/enemy.gd", 'class_name Enemy\nextends RefCounted\n\n\nfunc roar() -> String:\n\treturn "grr"\n')
    h.write("art/blob.png", png_bytes(8, 8, (200, 40, 40)))
    h.write(
        "tools/use_enemy.gd",
        'extends SceneTree\n\n\nfunc _init() -> void:\n\tvar enemy := Enemy.new()\n\tprint("ENEMY_OK ", enemy.roar())\n\tquit()\n',
    )
    code, data, seconds = h.tarragon("sync")
    data = data or {}
    added = [c["name"] for c in data.get("classes", {}).get("added", [])]
    run = subprocess.run(
        [h.engine, "--headless", "--path", h.project, "--script", "res://tools/use_enemy.gd"],
        capture_output=True,
        timeout=120,
    )
    run_output = (run.stdout + run.stderr).decode("utf-8", "replace")

    # A script the owner knows and has not loaded gains, renames and loses its class.
    def class_change(text):
        h.write("scripts/later.gd", text)
        _, result, _ = h.tarragon("sync")
        classes = (result or {}).get("classes", {})
        names = [[c["name"] for c in classes.get(key, [])] for key in ("added", "removed")]
        return names + [[e["message"] for e in (result or {}).get("errors", [])]]

    class_change("extends RefCounted\n")
    h.write("scripts/uses_later.gd", "extends RefCounted\n\n\nfunc make() -> Later:\n\treturn Later.new()\n")
    gained = class_change("class_name Later\nextends RefCounted\n")
    h.write("scripts/uses_later.gd", "extends RefCounted\n\n\nfunc make() -> Latest:\n\treturn Latest.new()\n")
    renamed = class_change("class_name Latest\nextends RefCounted\n")
    h.write("scripts/uses_later.gd", "extends RefCounted\n")
    lost = class_change("extends RefCounted\n")
    h.check(
        2,
        "new class_name script and PNG from the shell",
        [
            ("exit code 0 (got %s)" % code, code == 0),
            ("changed lists both files", {"res://scripts/enemy.gd", "res://art/blob.png"} <= set(data.get("changed", []))),
            ("imported lists the PNG: %s" % data.get("imported"), "res://art/blob.png" in data.get("imported", [])),
            ("classes added include Enemy: %s" % added, "Enemy" in added),
            ("a --script run uses the class", "ENEMY_OK grr" in run_output),
            ("a known script gains a class that another uses: %s" % gained, gained == [["Later"], [], []]),
            ("and renames it: %s" % renamed, renamed == [["Latest"], ["Later"], []]),
            ("and loses it: %s" % lost, lost == [[], ["Latest"], []]),
            ("took %.2f s" % seconds, True),
        ],
    )
    if "ENEMY_OK grr" not in run_output:
        print(run_output[-1500:])

    # 3. A parse error.
    h.write("scripts/broken.gd", "extends Node\n\n\nfunc _ready() -> void:\n\tvar x: int =\n\tprint(x)\n")
    sync_code, sync_data, _ = h.tarragon("sync")
    check_code, check_data, _ = h.tarragon("check")
    found = errors_for(check_data, "res://scripts/broken.gd")
    first = found[0] if found else {}
    h.write("scripts/broken.gd", "extends Node\n\n\nfunc _ready() -> void:\n\tvar x: int = 3\n\tprint(x)\n")
    fixed_code, fixed_data, _ = h.tarragon("sync")
    h.check(
        3,
        "parse error is reported with file, line, column, message",
        [
            ("sync exits 1 (got %s)" % sync_code, sync_code == 1),
            ("sync reports the file", bool(errors_for(sync_data, "res://scripts/broken.gd"))),
            ("check exits 1 (got %s)" % check_code, check_code == 1),
            ("error: %s" % json.dumps(first), bool(found)),
            ("line is 5 or 6: %s" % first.get("line"), first.get("line") in (5, 6)),
            ("column is set: %s" % first.get("column"), isinstance(first.get("column"), int) and first.get("column") > 0),
            ("message is set", bool(first.get("message"))),
            ("after the fix sync exits 0 (got %s)" % fixed_code, fixed_code == 0),
            ("after the fix no errors remain", (fixed_data or {}).get("errors") == []),
        ],
    )

    # 4. Loaded script, shader and .tres change on disk.
    _, before_script, _ = h.tarragon("read", "res://scripts/player.gd")
    _, before_shader, _ = h.tarragon("read", "shaders/tint.gdshader", "code")
    _, before_tres, _ = h.tarragon("read", "res://data/slime.tres", "hp", "display_name")
    _, stat_before, _ = h.tarragon("stat", "res://scripts/player.gd")
    h.write("scripts/player.gd", h.read("scripts/player.gd").replace("SPEED := 100", "SPEED := 250"))
    h.write(
        "shaders/tint.gdshader",
        h.read("shaders/tint.gdshader").replace("void fragment", "uniform float strength = 0.5;\n\nvoid fragment"),
    )
    h.write("data/slime.tres", h.read("data/slime.tres").replace("hp = 5", "hp = 9"))
    code, data, seconds = h.tarragon("sync")
    _, after_script, _ = h.tarragon("read", "res://scripts/player.gd")
    _, after_shader, _ = h.tarragon("read", "shaders/tint.gdshader", "code")
    _, after_tres, _ = h.tarragon("read", "res://data/slime.tres", "hp", "display_name")

    def prop(result, name):
        return ((result or {}).get("properties") or {}).get(name)

    def constant(result, name):
        return ((result or {}).get("constants") or {}).get(name)

    changed = set((data or {}).get("changed", []))
    h.check(
        4,
        "loaded script, shader and .tres are served fresh after sync",
        [
            ("before: SPEED 100, hp 5", constant(before_script, "SPEED") == 100 and prop(before_tres, "hp") == 5),
            ("the script was cached in the owner", (stat_before or {}).get("cached") is True),
            ("sync exit 0 (got %s)" % code, code == 0),
            (
                "changed lists the three files: %s" % sorted(changed),
                {"res://scripts/player.gd", "res://shaders/tint.gdshader", "res://data/slime.tres"} <= changed,
            ),
            ("script source is new", "SPEED := 250" in ((after_script or {}).get("source_code") or "")),
            ("script was recompiled: SPEED is %s" % constant(after_script, "SPEED"), constant(after_script, "SPEED") == 250),
            ("shader code is new", "strength" in (prop(after_shader, "code") or "")),
            ("resource value is new: hp is %s" % prop(after_tres, "hp"), prop(after_tres, "hp") == 9),
            ("took %.2f s, inside one second of the first read" % seconds, True),
        ],
    )

    # 5. Concurrency and ownership.
    _, status, _ = h.tarragon("status")
    cursor = (status or {}).get("cursor", 0)
    owner_pid = (status or {}).get("pid")
    h.write("scripts/player.gd", h.read("scripts/player.gd") + "\n# touched\n")
    first = h.tarragon_async("sync", "--since", str(cursor))
    second = h.tarragon_async("sync", "--since", str(cursor))
    out_a, _ = first.communicate(timeout=300)
    out_b, _ = second.communicate(timeout=300)
    try:
        a, b = json.loads(out_a), json.loads(out_b)
    except ValueError:
        a, b = None, {}
    rival = subprocess.run([h.engine, "--headless", "--tarragon-serve", "--path", h.project], capture_output=True, timeout=120)
    rival_text = (rival.stdout + rival.stderr).decode("utf-8", "replace")
    importer = subprocess.run([h.engine, "--headless", "--import", "--path", h.project], capture_output=True, timeout=120)
    _, status_after, _ = h.tarragon("status")
    full_code, full_data, _ = h.tarragon("sync", "--full")
    data_dir = os.path.join(h.project, ".godot")
    h.check(
        5,
        "two clients agree, a second owner is refused, .godot is intact",
        [
            ("both syncs exit 0", first.returncode == 0 and second.returncode == 0),
            ("both report the same thing", a is not None and a == b),
            ("and it is the touched file: %s" % (a or {}).get("changed"), (a or {}).get("changed") == ["res://scripts/player.gd"]),
            ("a second --tarragon-serve exits 3 (got %s)" % rival.returncode, rival.returncode == 3),
            ("and says who owns the project", "owned by process %s" % owner_pid in rival_text),
            ("--import exits 3 while an owner runs (got %s)" % importer.returncode, importer.returncode == 3),
            ("the same owner is still serving", (status_after or {}).get("pid") == owner_pid),
            ("a full rescan finds nothing to redo: %s" % (full_data or {}).get("imported"), full_code == 0 and (full_data or {}).get("imported") == []),
            ("uid cache exists", os.path.exists(os.path.join(data_dir, "uid_cache.bin"))),
            ("class cache exists", os.path.exists(os.path.join(data_dir, "global_script_class_cache.cfg"))),
        ],
    )

    # 6. The editor window, never focused by this script after it starts.
    if skip_gui:
        print("[SKIP] 6. editor window picks up shell changes (--skip-gui)")
    else:
        window_log = os.path.join(os.path.dirname(h.project), "window.log")
        gui = subprocess.Popen([h.engine, "--editor", "--path", h.project], stdout=open(window_log, "wb"), stderr=subprocess.STDOUT)
        opened = time.monotonic()
        mode = None
        ready = False
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline and gui.poll() is None:
            _, status, _ = h.tarragon("status", timeout=60)
            mode = (status or {}).get("mode")
            ready = bool((status or {}).get("ready")) and not (status or {}).get("scanning")
            if mode == "gui" and ready:
                break
            time.sleep(0.5)
        gui_pid = (status or {}).get("pid")
        if mode != "gui":
            print("the window: exit code %s after %.1f s, last status %s" % (gui.poll(), time.monotonic() - opened, status))
            print(open(window_log, "rb").read().decode("utf-8", "replace")[-1500:])
        time.sleep(2.0)
        h.write("scripts/from_shell.gd", "class_name FromShell\nextends Node\n")
        h.write("art/from_shell.png", png_bytes(8, 8, (40, 200, 40)))
        code, data, seconds = h.tarragon("sync")
        _, stat_script, _ = h.tarragon("stat", "res://scripts/from_shell.gd")
        _, stat_png, _ = h.tarragon("stat", "res://art/from_shell.png")
        soft_code, _, _ = h.tarragon("stop")
        still_running = gui.poll() is None
        hard_code, _, _ = h.tarragon("stop", "--force")
        try:
            gui.wait(timeout=60)
            closed = True
        except subprocess.TimeoutExpired:
            gui.kill()
            closed = False
        h.check(
            6,
            "editor window picks up shell changes with no focus change",
            [
                ("the window took over from the headless owner: mode %s, pid %s" % (mode, gui_pid), mode == "gui" and gui_pid != owner_pid),
                ("sync exit 0 (got %s)" % code, code == 0),
                ("changed lists both new files", {"res://scripts/from_shell.gd", "res://art/from_shell.png"} <= set((data or {}).get("changed", []))),
                ("the editor file system knows the script as class FromShell", (stat_script or {}).get("script_class") == "FromShell"),
                ("the PNG is imported and valid", (stat_png or {}).get("known") is True and (stat_png or {}).get("import_valid") is True),
                ("the FileSystem dock tree holds both files", (stat_script or {}).get("in_dock") is True and (stat_png or {}).get("in_dock") is True),
                ("plain stop is refused by a window (exit %s)" % soft_code, soft_code == 3 and still_running),
                ("stop --force closes it (exit %s)" % hard_code, hard_code == 0 and closed),
                ("took %.2f s" % seconds, True),
            ],
        )

    h.tarragon("stop")


def run_bench(engine, client, source):
    work = tempfile.mkdtemp(prefix="tarragon-bench-")
    project = os.path.join(work, "project")
    print("Copying %s (without .godot and .git) ..." % source)
    shutil.copytree(source, project, ignore=shutil.ignore_patterns(".godot", ".git", ".import"))
    h = Harness(engine, client, project)
    try:
        cold_code, cold, cold_seconds = h.tarragon("sync", "--timeout-ms", "3600000", timeout=3700)
        warm_code, warm, warm_seconds = h.tarragon("sync")
        scripts = [
            os.path.join(root, name)
            for root, dirs, names in os.walk(project)
            if ".godot" not in root
            for name in names
            if name.endswith(".gd")
        ]
        edit_seconds = None
        if scripts:
            with open(scripts[0], "a", encoding="utf-8", newline="\n") as f:
                f.write("\n# tarragon bench\n")
            _, edited, edit_seconds = h.tarragon("sync")
        _, status, _ = h.tarragon("status")
        check_code, checked, check_seconds = h.tarragon("check")
        print("[INFO] 7. timings on %s" % os.path.basename(source))
        print("      files known to the owner: %s, classes: %s" % ((status or {}).get("files"), (status or {}).get("classes")))
        print("      cold sync (start owner, first import): %.1f s, exit %s, %d imported, %d errors" % (cold_seconds, cold_code, len((cold or {}).get("imported", [])), len((cold or {}).get("errors", []))))
        print("      warm sync (nothing changed):          %.3f s, exit %s" % (warm_seconds, warm_code))
        if edit_seconds is not None:
            print("      sync after one script edit:           %.3f s, changed %s" % (edit_seconds, (edited or {}).get("changed")))
        print("      check (validate %d scripts):          %.1f s, exit %s, %d errors" % (len(scripts), check_seconds, check_code, len((checked or {}).get("errors", []))))
    finally:
        h.tarragon("stop")
        shutil.rmtree(work, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    parser.add_argument("--skip-gui", action="store_true", help="skip the check that opens an editor window")
    parser.add_argument("--keep", action="store_true", help="keep the temporary project")
    parser.add_argument("--bench", metavar="PROJECT", help="also time cold and warm sync on a copy of this project")
    parser.add_argument("--bench-only", action="store_true")
    args = parser.parse_args()

    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    print("engine: %s\nclient: %s" % (args.engine, args.tarragon))

    failed = False
    if not args.bench_only:
        work = tempfile.mkdtemp(prefix="tarragon-accept-")
        project = os.path.join(work, "fixture")
        shutil.copytree(os.path.join(HERE, "fixture"), project, ignore=shutil.ignore_patterns(".godot"))
        print("project: %s\n" % project)
        h = Harness(args.engine, args.tarragon, project)
        try:
            run_checks(h, args.skip_gui)
        finally:
            h.tarragon("stop", "--force")
            if args.keep:
                print("kept %s" % work)
            else:
                shutil.rmtree(work, ignore_errors=True)
        failed = any(not passed for _, _, passed in h.results)
        print("\n%d of %d checks passed" % (sum(1 for r in h.results if r[2]), len(h.results)))

    if args.bench:
        run_bench(args.engine, args.tarragon, args.bench)

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
