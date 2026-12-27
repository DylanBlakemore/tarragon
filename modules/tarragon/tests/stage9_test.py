#!/usr/bin/env python
"""Acceptance checks for Tarragon stage 9.

    python modules/tarragon/tests/stage9_test.py
    python modules/tarragon/tests/stage9_test.py --only 1,3
    python modules/tarragon/tests/stage9_test.py --only 1 --stock <stock Godot binary>

Check 2 and the end of check 5 open an editor window. --skip-gui leaves them out.
Exit code 0 when every check that ran passed.
"""

import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, HERE)

from acceptance import Harness, default_binary, is_client, is_engine  # noqa: E402
from stage2_test import start_window  # noqa: E402
from stage4_test import brief, message_of, remove_tree  # noqa: E402
from stage4c_test import IMPORTER_GD, PLUGIN_CFG, PLUGIN_GD, free_commit_mb  # noqa: E402

IS_WINDOWS = sys.platform == "win32"

PROJECT = """config_version=5

[application]

config/name="tarragon-stage9"
config/features=PackedStringArray("4.8")

[rendering]

renderer/rendering_method="gl_compatibility"
"""

QUEUE_GD = """extends SceneTree

const PUSHED := 2000000

var called := 0


func bump(_n: int) -> void:
	called += 1


func again(left: int) -> void:
	# The queue is full while it is being emptied, too.
	if left > 0:
		for i in 30000:
			bump.call_deferred(i)
		again.call_deferred(left - 1)


func _init() -> void:
	for i in PUSHED:
		bump.call_deferred(i)
	await process_frame
	await process_frame
	print("FIRST ", called)
	called = 0
	again.call_deferred(3)
	await process_frame
	await process_frame
	print("SECOND ", called)
	called = 0
	for i in 100:
		bump.call_deferred(i)
	await process_frame
	await process_frame
	print("LAST ", called)
	quit()
"""

# Registers a class from the progress step of the scan that registers four others,
# as a tool did whose command arrived in that frame.
NEST_GD = """@tool
extends EditorPlugin

const ROUNDS := 100

var round_number := 0
var frames_in_step := 0
var nested := 0
var waited := 0
var missing: Array = []
var asked := false
var dialog: Node
var used: Array = []


func _enter_tree() -> void:
	DirAccess.make_dir_absolute("res://made")
	process_mode = Node.PROCESS_MODE_ALWAYS


func _hurry() -> void:
	# The editor slows down while its window has no focus.
	OS.low_processor_usage_mode = false
	Engine.max_fps = 0


func _write(path: String, name: String) -> void:
	var file := FileAccess.open(path, FileAccess.WRITE)
	file.store_string("class_name %s\\nextends RefCounted\\n" % name)


func _use_memory() -> void:
	# Stock frees the list it is walking here. A busy editor uses that memory again
	# at once. An empty project does not, and then stock comes through by luck.
	used.clear()
	for i in 20000:
		used.append("x".repeat(1 + i % 40))


func _registering() -> bool:
	if not dialog:
		dialog = get_tree().root.find_children("*", "ProgressDialog", true, false)[0]
	if not dialog.visible:
		return false
	for label in dialog.find_children("*", "Label", true, false):
		if label.text == "Registering global classes...":
			return true
	return false


func _has_all(names: Array) -> bool:
	var known := {}
	for entry in ProjectSettings.get_global_class_list():
		known[String(entry["class"])] = true
	return names.all(func(name): return known.has(name))


func _process(_delta: float) -> void:
	var files := EditorInterface.get_resource_filesystem()
	_hurry()
	if round_number >= ROUNDS or not FileAccess.file_exists("res://.go"):
		return
	if _registering():
		frames_in_step += 1
		if frames_in_step == 2:
			nested += 1
			var path := "res://made/nested_%d.gd" % round_number
			_write(path, "Nested%d" % round_number)
			files.update_file(path)
			_use_memory()
		return
	if files.is_scanning() or files.is_importing():
		return
	if not asked:
		asked = true
		frames_in_step = 0
		waited = 0
		for i in 4:
			_write("res://made/made_%d_%d.gd" % [round_number, i], "Made%dX%d" % [round_number, i])
		files.scan() # After this one is_scanning() is false by the time classes are registered.
		return
	var names := ["Nested%d" % round_number]
	for i in 4:
		names.append("Made%dX%d" % [round_number, i])
	waited += 1
	if not _has_all(names) and waited < 300:
		return
	if waited >= 300:
		missing.append(round_number)
	asked = false
	round_number += 1
	if round_number == ROUNDS:
		var file := FileAccess.open("res://.result.json", FileAccess.WRITE)
		file.store_string(JSON.stringify({"rounds": round_number, "nested": nested, "missing": missing}))
"""

CRASH_GD = """extends Node


func _ready() -> void:
	OS.crash("on purpose")
"""

BALLAST_GD = """extends Node

var held := PackedByteArray()


func _ready() -> void:
	held.resize(400 * 1024 * 1024)
	held.fill(1)
"""

NODE_SCENE = """[gd_scene format=3]

[ext_resource type="Script" path="res://%s" id="1"]

[node name="Root" type="Node"]
script = ExtResource("1")
"""

IDLE_SCENE = '[gd_scene format=3]\n\n[node name="Idle" type="Node"]\n'

WITH_PLUGIN = PROJECT + '\n[editor_plugins]\n\nenabled=PackedStringArray("res://addons/boom/plugin.cfg")\n'

# Writes which version of the plugin did the import into what it makes.
VERSIONED_IMPORTER = (IMPORTER_GD % "false").replace('return "res"', 'return "tres"').replace(
    'return ResourceSaver.save(Resource.new(), save + ".res")',
    'var made := Resource.new()\n\tmade.resource_name = preload("version.gd").VERSION\n\treturn ResourceSaver.save(made, save + ".tres")',
)
VERSION_GD = '@tool\nextends RefCounted\n\nconst VERSION := "%s"\n'

LIBRARY_C = """#include <stddef.h>
#include "gdextension_interface.gen.h"

static GDExtensionInterfaceGetProcAddress proc;
static GDExtensionClassLibraryPtr library;

static void release(void *userdata, GDExtensionClassInstancePtr instance) {}

static void name(const char *text, void **r_name) {
	((GDExtensionInterfaceStringNameNewWithLatin1Chars)proc("string_name_new_with_latin1_chars"))(r_name, text, 1);
}

static void up(void *userdata, GDExtensionInitializationLevel level) {
	if (level != GDEXTENSION_INITIALIZATION_SCENE) {
		return;
	}
	void *own = NULL;
	void *parent = NULL;
	name(CLASS_NAME, &own);
	name("RefCounted", &parent);
	GDExtensionClassCreationInfo5 info = { 0 };
	info.is_abstract = 1;
	info.is_exposed = 1;
	info.free_instance_func = release;
	((GDExtensionInterfaceClassdbRegisterExtensionClass5)proc("classdb_register_extension_class5"))(library, &own, &parent, &info);
}

static void down(void *userdata, GDExtensionInitializationLevel level) {
	if (level != GDEXTENSION_INITIALIZATION_SCENE) {
		return;
	}
	void *own = NULL;
	name(CLASS_NAME, &own);
	((GDExtensionInterfaceClassdbUnregisterExtensionClass)proc("classdb_unregister_extension_class"))(library, &own);
}

__declspec(dllexport) GDExtensionBool native_init(GDExtensionInterfaceGetProcAddress get_proc, GDExtensionClassLibraryPtr lib, GDExtensionInitialization *r_init) {
	proc = get_proc;
	library = lib;
	r_init->minimum_initialization_level = GDEXTENSION_INITIALIZATION_SCENE;
	r_init->initialize = up;
	r_init->deinitialize = down;
	return 1;
}
"""

EXTENSION = """[configuration]

entry_symbol = "native_init"
compatibility_minimum = "4.5"
reloadable = %s

[libraries]

windows.debug.x86_64 = "native.dll"
"""


class Suite:
    def __init__(self, engine, client, work, stock, skip_gui):
        self.engine = engine
        self.client = client
        self.work = work
        self.stock = stock
        self.skip_gui = skip_gui
        self.results = []
        self.open = []

    def project(self, name, files=None, settings=PROJECT, sync=True):
        path = os.path.join(self.work, name)
        os.makedirs(path)
        h = Harness(self.engine, self.client, path)
        h.results = self.results
        h.env["TARRAGON_IMPORT_CACHE"] = "0"
        h.write("project.godot", settings)
        for relative, content in (files or {}).items():
            h.write(relative, content)
        self.open.append(h)
        if sync:
            h.tarragon("sync")
        return h

    def close(self):
        for h in self.open:
            h.tarragon("--no-start", "stop", "--force")
        self.open = []


def pid_of(h):
    return (h.tarragon("status")[1] or {}).get("pid")


def paths(items):
    return [item.get("path") for item in items or []]


def run_script(engine, h, script, *args, env=None):
    start = time.monotonic()
    done = subprocess.run([engine, "--headless", "--path", h.project, *args, "--script", script], capture_output=True, timeout=120, env=env)
    return done.returncode, (done.stdout + done.stderr).decode("utf-8", "replace"), time.monotonic() - start


def check_queue(s):
    h = s.project("queue", {"queue.gd": QUEUE_GD}, PROJECT + "\n[memory]\n\nlimits/message_queue/max_size_mb=1\n", sync=False)
    code, out, seconds = run_script(s.engine, h, "queue.gd", "--tarragon-user-dir", os.path.join(h.project, "user"))
    said = {line.split()[0]: int(line.split()[1]) for line in out.splitlines() if line.split(" ")[0] in ("FIRST", "SECOND", "LAST")}
    rows = [
        ("two million deferred calls and a 1 MB queue: exit %s in %.1f s" % (code, seconds), code == 0),
        ("the calls that fit were made: %s" % said.get("FIRST"), 10000 < said.get("FIRST", 0) < 2000000),
        ("a queue that fills while it is emptied goes on too: %s" % said.get("SECOND"), said.get("SECOND", 0) > 10000),
        ("the next hundred calls all arrive: %s" % said.get("LAST"), said.get("LAST") == 100),
        ("the overflow is an error with the method and the setting, once for each time", 1 <= out.count("The queue of deferred calls is full. Try increasing 'memory/limits/message_queue/max_size_mb'") <= 5 and "bump" in out),
        ("and the number of lost calls", "deferred calls were lost because their queue was full" in out),
        ("the contents are listed: %s" % [line for line in out.splitlines() if line.startswith("CALL ")][:1], any(line.startswith("CALL ") and "bump" in line for line in out.splitlines())),
    ]
    run_code, data, _ = h.tarragon("run", "queue.gd")
    errors = [e.get("message", "") for e in (data or {}).get("errors", [])]
    rows.append(("a run reports it among its errors: %s" % [e[:60] for e in errors], run_code == 1 and any("queue of deferred calls is full" in e for e in errors)))
    if s.stock:
        copy = os.path.join(s.work, "queue_stock")
        os.makedirs(copy)
        for name in ("project.godot", "queue.gd"):
            shutil.copy(os.path.join(h.project, name), copy)
        g = Harness(s.engine, s.client, copy)
        stock_code, stock_out, _ = run_script(s.stock, g, "queue.gd", env=dict(os.environ, APPDATA=copy, LOCALAPPDATA=copy))
        rows.append(("the stock build crashes on it: exit %s, %s" % (stock_code, "LAST" in stock_out), stock_code != 0 and "LAST" not in stock_out))
    h.check(1, "a full queue of deferred calls refuses calls and the engine goes on", rows)


def check_nested(s):
    if s.skip_gui:
        return
    plugin = PLUGIN_CFG
    h = s.project("nested", {"addons/nest/plugin.cfg": plugin, "addons/nest/plugin.gd": NEST_GD}, PROJECT + '\n[editor_plugins]\n\nenabled=PackedStringArray("res://addons/nest/plugin.cfg")\n', sync=False)
    log = os.path.join(h.project, ".log.txt")
    with open(log, "wb") as out:
        gui = subprocess.Popen([h.engine, "--editor", "--path", h.project], stdout=out, stderr=subprocess.STDOUT, env=h.env)
    result = {}
    seconds = 0.0
    try:
        deadline = time.monotonic() + 120
        while time.monotonic() < deadline and gui.poll() is None:
            status = h.tarragon("--no-start", "status")[1] or {}
            if status.get("ready") and not status.get("scanning"):
                break
            time.sleep(0.5)
        h.write(".go", "")
        start = time.monotonic()
        while time.monotonic() - start < 150 and gui.poll() is None and not os.path.exists(os.path.join(h.project, ".result.json")):
            time.sleep(0.5)
        seconds = time.monotonic() - start
        time.sleep(1.0)
        if os.path.exists(os.path.join(h.project, ".result.json")):
            result = json.loads(h.read(".result.json"))
        alive = gui.poll() is None
        code, data, _ = h.tarragon("--no-start", "sync")
    finally:
        h.tarragon("--no-start", "stop", "--force")
        try:
            gui.wait(30)
        except subprocess.TimeoutExpired:
            gui.kill()
    with open(log, encoding="utf-8", errors="replace") as f:
        text = f.read()
    rows = []
    if s.stock:
        g = s.project("nested_stock", {"addons/nest/plugin.cfg": plugin, "addons/nest/plugin.gd": NEST_GD}, PROJECT.replace('"4.8"', '"4.7"') + '\n[editor_plugins]\n\nenabled=PackedStringArray("res://addons/nest/plugin.cfg")\n', sync=False)
        s.open.remove(g)  # It has no owner.
        stock = subprocess.Popen([s.stock, "--editor", "--path", g.project], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=dict(os.environ, APPDATA=g.project, LOCALAPPDATA=g.project))
        time.sleep(15)
        g.write(".go", "")
        try:
            stock_code = stock.wait(30)
        except subprocess.TimeoutExpired:
            stock_code = None
            stock.kill()
            stock.wait(20)
        rows.append(("the stock build crashes on it: exit %s" % stock_code, stock_code not in (None, 0)))
    cache = h.read(".godot/global_script_class_cache.cfg")
    kept = sum(1 for n in range(100) for name in ["Nested%d" % n] + ["Made%dX%d" % (n, i) for i in range(4)] if '&"%s"' % name in cache)
    h.check(
        2,
        "a file registered inside the class scan's progress step loses nothing",
        [
            ("100 scans in %.0f s, each with a file registered inside its progress step: %s" % (seconds, brief(result)), result.get("rounds") == 100 and result.get("nested") == 100),
            ("every class was registered each time: missing in %s" % result.get("missing"), result.get("missing") == []),
            ("the saved list has all 500: %d" % kept, kept == 500),
            ("the window is still up and its sync has no errors: exit %s, %s" % (code, brief((data or {}).get("errors"))), alive and code == 0),
            ("no step met a task that was there already or gone", "already exists" not in text and "tasks.has" not in text),
        ]
        + rows,
    )


def check_backtrace(s):
    h = s.project("crash", {"crash.gd": CRASH_GD, "crash.tscn": NODE_SCENE % "crash.gd"})
    code, data, seconds = h.tarragon("run", "crash.tscn", "--frames", "5")
    tail = [str(line) for line in (data or {}).get("log_tail", [])]
    frames = [line for line in tail if line.startswith("[") and "] " in line]
    own = [line for line in frames if "(main+" in line]
    named = [line for line in own if not line.rstrip().endswith("???")]
    symbols = s.engine + ".debugsymbols"
    size = os.path.getsize(symbols) / 1e6 if os.path.exists(symbols) else 0
    h.check(
        3,
        "a crash report names the engine's functions",
        [
            ("the run crashed, %.1f s: exit %s, %s" % (seconds, code, (data or {}).get("reason")), code == 1 and (data or {}).get("reason") == "crashed"),
            ("%d of %d addresses in the engine have a name" % (len(named), len(own)), len(own) > 4 and len(named) >= len(own) - 1),
            ("among them the one that crashed: %s" % [line for line in named if "crash" in line.lower()][:2], any("CoreBind::OS::crash" in line or "core_bind::OS::crash" in line.lower() for line in named)),
            ("the names are in a file beside the executable, %.0f MB, and the executable is %.0f MB" % (size, os.path.getsize(s.engine) / 1e6), size > 1),
        ],
    )


def check_memory(s):
    files = {"idle.tscn": IDLE_SCENE, "ballast.gd": BALLAST_GD, "ballast.tscn": NODE_SCENE % "ballast.gd"}
    one = s.project("memory_one", files)
    two = s.project("memory_two", files)
    code, data, _ = one.tarragon("run", "ballast.tscn", "--frames", "5")
    peak = (data or {}).get("peak_memory_mb", 0)
    record = json.loads(one.read(".godot/tarragon/memory.json"))
    rows = [("a run that takes 400 MB says so: %s MB, and it is recorded: %s" % (peak, record.get("res://ballast.tscn", {}).get("peaks_mb")), code == 0 and peak >= 400 and record.get("res://ballast.tscn", {}).get("peaks_mb") == [peak])]

    # Each fits alone. The record stands in for games of that size.
    # Large enough that both do not fit when other programs free some memory meanwhile.
    large = int(free_commit_mb() * 0.8)
    for h in (one, two):
        h.write(".godot/tarragon/memory.json", json.dumps({"res://idle.tscn": {"peaks_mb": [large], "at": 1}}))
    first = one.tarragon_async("run", "idle.tscn", "--seconds", "6", "--realtime")
    deadline = time.monotonic() + 30
    live = []
    while time.monotonic() < deadline and not live:
        live = [r for r in ((two.tarragon("status")[1] or {}).get("memory") or {}).get("runs", []) if r.get("project") == "memory_one"]
    rows.append(("the other project's owner sees what it reserves: %s" % brief(live), len(live) == 1 and live[0].get("target") == "res://idle.tscn" and live[0].get("reserved_mb") == large))
    second_id = (two.tarragon("run", "idle.tscn", "--frames", "10", "--detach")[1] or {}).get("id", "")
    time.sleep(3)
    waiting = two.tarragon("run", "status", second_id)[1] or {}
    rows.append(("a second run that needs as much waits: %s, %s" % (waiting.get("state"), waiting.get("waiting_for")), waiting.get("state") == "queued" and "memory_one" in str(waiting.get("waiting_for"))))
    a = json.loads(first.communicate(timeout=120)[0].decode("utf-8", "replace") or "{}")
    b = two.tarragon("run", "wait", second_id)[1] or {}
    began = os.path.getmtime(os.path.join(b.get("dir", ""), "began")) if b.get("ok") else 0
    ended = os.path.getmtime(os.path.join(a.get("dir", ""), "result.json")) if a.get("ok") else 0
    rows.append(("both finish, the second after the first: %s %s, %.1f s later" % (a.get("reason"), b.get("reason"), began - ended), bool(began) and bool(ended) and began > ended))
    rows.append(("its answer says what it waited for: %.1f s, %s" % (b.get("waited_for_memory_seconds", 0), b.get("waited_for")), b.get("waited_for_memory_seconds", 0) > 1 and "idle.tscn in memory_one" in str(b.get("waited_for"))))
    rows.append(("nothing stays reserved: %s" % brief(((two.tarragon("status")[1] or {}).get("memory") or {}).get("runs")), (((two.tarragon("status")[1] or {}).get("memory") or {}).get("runs")) == []))

    # More than the computer has.
    two.tarragon("stop", "--force")
    two.env["TARRAGON_MEMORY_WAIT_SEC"] = "2"
    two.write(".godot/tarragon/memory.json", json.dumps({"res://idle.tscn": {"peaks_mb": [free_commit_mb() * 10], "at": 1}}))
    code, data, seconds = two.tarragon("run", "idle.tscn", "--frames", "5")
    rows.append(("a run that can never start ends with the reason, %.1f s: %s" % (seconds, (data or {}).get("message")), code == 1 and (data or {}).get("reason") == "no_memory" and "the most it used before" in str((data or {}).get("message")) and "--memory" in str((data or {}).get("message"))))
    code, data, _ = two.tarragon("run", "idle.tscn", "--frames", "5", "--memory", "300")
    rows.append(("--memory replaces the record: exit %s, %s" % (code, (data or {}).get("reason")), code == 0))
    one.check(4, "runs that together need more memory than is free run one after the other", rows)


def imported_version(h):
    folder = os.path.join(h.project, ".godot", "imported")
    for name in os.listdir(folder) if os.path.isdir(folder) else []:
        if name.startswith("a.boom") and name.endswith(".tres"):
            with open(os.path.join(folder, name), encoding="utf-8") as f:
                text = f.read()
            return next((v for v in ("one", "two", "three", "four", "five") if '"%s"' % v in text), None)
    return None


def check_plugin(s):
    addon = {
        "addons/boom/plugin.cfg": PLUGIN_CFG,
        "addons/boom/plugin.gd": PLUGIN_GD,
        "addons/boom/importer.gd": VERSIONED_IMPORTER,
        "addons/boom/version.gd": VERSION_GD % "one",
        "a.boom": "first",
        "idle.tscn": IDLE_SCENE,
        "other_tool.gd": "@tool\nextends Node\n",
    }
    h = s.project("plugin", addon, WITH_PLUGIN)
    version_path = "res://addons/boom/version.gd"
    rows = [("the plugin imports: %s" % imported_version(h), imported_version(h) == "one")]
    pid = pid_of(h)

    h.write("other_tool.gd", "@tool\nextends Node\n\nvar more := 1\n")
    code, data, _ = h.tarragon("sync")
    rows.append(("another tool script needs no restart: %s" % (data or {}).get("restart_needed"), code == 0 and "restart_needed" not in (data or {}) and pid_of(h) == pid))

    h.write("addons/boom/version.gd", VERSION_GD % "two")
    h.write("a.boom", "second")
    code, data, seconds = h.tarragon("sync")
    new_pid = pid_of(h)
    rows.append(("a script the plugin uses changes with a file it imports: the sync restarts the owner, %.1f s: exit %s, %s" % (seconds, code, brief((data or {}).get("restarted_for"))), code == 0 and paths((data or {}).get("restarted_for")) == [version_path] and new_pid != pid))
    rows.append(("and the file is imported by the new version: %s" % imported_version(h), imported_version(h) == "two"))
    code, data, _ = h.tarragon("sync")
    rows.append(("the next sync says nothing of it", code == 0 and "restarted_for" not in (data or {}) and "restart_needed" not in (data or {}) and pid_of(h) == new_pid))

    # Left alone for a while, an owner scans by itself.
    h.write("addons/boom/version.gd", VERSION_GD % "three")
    h.write("a.boom", "third")
    time.sleep(3)
    status = h.tarragon("--no-start", "status")[1] or {}
    rows.append(("an owner nobody asks waits with the import: %s, %s" % (paths(status.get("restart_needed")), imported_version(h)), paths(status.get("restart_needed")) == [version_path] and imported_version(h) == "two"))
    code, data, _ = h.tarragon("sync")
    rows.append(("until the next command: %s" % imported_version(h), code == 0 and imported_version(h) == "three"))
    pid = pid_of(h)

    run_id = (h.tarragon("run", "idle.tscn", "--detach", "--as", "me")[1] or {}).get("id", "")
    h.write("addons/boom/version.gd", VERSION_GD % "four")
    code, data, _ = h.tarragon("sync")
    rows.append(("while a run is live the sync reports it and says when: %s, %s" % (paths((data or {}).get("restart_needed")), (data or {}).get("restart")), code == 0 and paths((data or {}).get("restart_needed")) == [version_path] and run_id in str((data or {}).get("restart")) and pid_of(h) == pid))
    h.tarragon("run", "stop", run_id, "--as", "me")
    code, data, _ = h.tarragon("sync")
    rows.append(("and after the run it restarts: %s" % paths((data or {}).get("restarted_for")), code == 0 and paths((data or {}).get("restarted_for")) == [version_path] and pid_of(h) != pid))
    pid = pid_of(h)

    h.write("project.godot", PROJECT)
    code, data, _ = h.tarragon("sync")
    rows.append(("so does turning a plugin off: %s" % paths((data or {}).get("restarted_for")), paths((data or {}).get("restarted_for")) == ["res://project.godot"] and pid_of(h) != pid))
    h.check(5, "a changed plugin is in use after the next sync", rows)


def build_library(h, gcc, class_name):
    source = os.path.join(h.project, ".native.c")
    h.write(".native.c", LIBRARY_C)
    target = os.path.join(h.project, "native", "native.dll")
    include = os.path.join(ROOT, "core", "extension")
    done = subprocess.run([gcc, "-shared", "-O1", "-s", "-I", include, '-DCLASS_NAME="%s"' % class_name, source, "-o", target], capture_output=True, text=True)
    if done.returncode != 0:
        print("    (gcc) " + done.stderr[-600:])
    return done.returncode == 0


def knows(h, class_name):
    code, data, _ = h.tarragon("class", class_name)
    return code == 0


def check_library(s):
    gcc = shutil.which("gcc")
    if not IS_WINDOWS or not gcc:
        print("[SKIP] 6. needs gcc on Windows")
        return
    rows = []
    for reloadable in ("false", "true"):
        h = s.project("library_" + reloadable, {"native/native.gdextension": EXTENSION % reloadable, "idle.tscn": IDLE_SCENE}, sync=False)
        built = build_library(h, gcc, "NativeOne")
        code, data, _ = h.tarragon("sync")
        pid = pid_of(h)
        first = knows(h, "NativeOne")
        rows.append(("reloadable=%s: a library is loaded, and the first question about its class is answered: exit %s, %s" % (reloadable, code, first), built and code == 0 and first and not knows(h, "NativeTwo")))
        time.sleep(1.1)  # File times are compared in seconds.
        built = build_library(h, gcc, "NativeTwo")
        rows.append(("it can be built again while the owner has it loaded", built))
        code, data, seconds = h.tarragon("sync")
        rows.append(("the next sync restarts the owner, %.1f s: %s" % (seconds, brief((data or {}).get("restarted_for"))), code == 0 and paths((data or {}).get("restarted_for")) == ["res://native/native.dll"] and pid_of(h) != pid))
        rows.append(("and the new one is in use", knows(h, "NativeTwo") and not knows(h, "NativeOne")))
        pid = pid_of(h)
        h.tarragon("sync")
        rows.append(("once", pid_of(h) == pid))
        h.tarragon("stop", "--force")
    h.check(6, "a native library that was built again is in use after the next sync", rows)


def check_window(s):
    if s.skip_gui:
        return
    h = s.project(
        "window",
        {"addons/boom/plugin.cfg": PLUGIN_CFG, "addons/boom/plugin.gd": PLUGIN_GD, "addons/boom/importer.gd": VERSIONED_IMPORTER, "addons/boom/version.gd": VERSION_GD % "one", "a.boom": "first"},
        WITH_PLUGIN,
    )
    gui, status = start_window(h)
    try:
        h.tarragon("sync")
        h.write("addons/boom/version.gd", VERSION_GD % "two")
        code, data, _ = h.tarragon("sync")
        data = data or {}
        time.sleep(1.5)
        after = h.tarragon("status")[1] or {}
        h.check(
            7,
            "an editor window reports the restart it needs and stays up",
            [
                ("the window owns the project: %s" % status.get("mode"), status.get("mode") == "gui"),
                ("the sync names the file: %s" % brief(data.get("restart_needed")), code == 0 and paths(data.get("restart_needed")) == ["res://addons/boom/version.gd"]),
                ("and leaves it to the person: %s" % data.get("restart"), "closed and opened again" in str(data.get("restart"))),
                ("the same window is still up", gui.poll() is None and after.get("pid") == status.get("pid")),
            ],
        )
    finally:
        h.tarragon("--no-start", "stop", "--force")
        try:
            gui.wait(30)
        except subprocess.TimeoutExpired:
            gui.kill()


CHECKS = [(1, check_queue), (2, check_nested), (3, check_backtrace), (4, check_memory), (5, check_plugin), (6, check_library), (7, check_window)]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    parser.add_argument("--stock", help="a stock Godot binary, to show that checks 1 and 2 crash it")
    parser.add_argument("--only", help="comma-separated numbers of the checks to run")
    parser.add_argument("--skip-gui", action="store_true", help="leave out what opens an editor window")
    parser.add_argument("--keep", action="store_true", help="keep the temporary projects")
    args = parser.parse_args()
    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    only = {int(n) for n in args.only.split(",")} if args.only else None
    work = tempfile.mkdtemp(prefix="tarragon-stage9-")
    print("engine: %s\nclient: %s\nprojects: %s\n" % (args.engine, args.tarragon, work))
    suite = Suite(args.engine, args.tarragon, work, args.stock, args.skip_gui)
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
