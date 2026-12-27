#!/usr/bin/env python
"""Checks of the crash protection.

The projects here crash the engine on purpose: from an autoload, from a scene that
is checked, from an importer, and by ending the process from outside.

    python modules/tarragon/tests/stage4c_test.py
    python modules/tarragon/tests/stage4c_test.py --only 1,3
    python modules/tarragon/tests/stage4c_test.py --skip-gui

Exit code 0 when every check that ran passed.
"""

import argparse
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import default_binary, errors_for, is_client, is_engine  # noqa: E402
from mcp_test import Client, structured  # noqa: E402
from stage4_test import PROJECT_GODOT, Suite, message_of, process_windows, remove_tree  # noqa: E402

IS_WINDOWS = sys.platform == "win32"

BOOM_GD = """@tool
extends Node


func _enter_tree() -> void:
	if Engine.is_editor_hint():
		OS.crash("the autoload went off")
"""

TAME_GD = """@tool
extends Node


func _enter_tree() -> void:
	pass
"""

# Crashes the engine when a scene with it is instantiated in the editor.
MINE_GD = """@tool
extends Node2D


func _init() -> void:
	if Engine.is_editor_hint():
		OS.crash("stepped on")
"""

SAFE_GD = """@tool
extends Node2D


func _init() -> void:
	pass
"""

# The same, once a file that no sync sees is there.
ARMED_GD = """@tool
extends Node2D


func _init() -> void:
	if Engine.is_editor_hint() and FileAccess.file_exists("res://.armed"):
		OS.crash("armed")
"""

SCENE = """[gd_scene format=3]

[ext_resource type="Script" path="res://%s" id="1"]

[node name="Root" type="Node2D"]
script = ExtResource("1")
"""

# Valid, and not how the engine writes it.
LOOSE_SCENE = """[gd_scene format=3]

[node name="Loose" type="Node2D"]
position = Vector2(0, 0)
"""

PLUGIN_CFG = """[plugin]

name="Boom"
description="Imports .boom files."
author="test"
version="1"
script="plugin.gd"
"""

PLUGIN_GD = """@tool
extends EditorPlugin

var importer: EditorImportPlugin


func _enter_tree() -> void:
	importer = preload("importer.gd").new()
	add_import_plugin(importer)


func _exit_tree() -> void:
	remove_import_plugin(importer)
"""

IMPORTER_GD = """@tool
extends EditorImportPlugin


func _get_importer_name() -> String:
	return "test.boom"


func _get_visible_name() -> String:
	return "Boom"


func _get_recognized_extensions() -> PackedStringArray:
	return ["boom"]


func _get_save_extension() -> String:
	return "res"


func _get_resource_type() -> String:
	return "Resource"


func _get_preset_count() -> int:
	return 0


func _get_import_order() -> int:
	return 0


func _get_priority() -> float:
	return 1.0


func _get_import_options(_path: String, _preset: int) -> Array[Dictionary]:
	return []


func _can_import_threaded() -> bool:
	return %s


func _import(source: String, save: String, _options: Dictionary, _variants: Array[String], _files: Array[String]) -> Error:
	if FileAccess.get_file_as_string(source).contains("CRASH"):
		OS.crash("bad import")
	return ResourceSaver.save(Resource.new(), save + ".res")
"""


def with_autoload(h, script):
    text = h.read("project.godot")
    h.write("project.godot", text.replace('Game="*res://game.gd"\n', 'Game="*res://game.gd"\nBoom="*res://boom.gd"\n'))
    h.write("boom.gd", script)


def kill(pid):
    if IS_WINDOWS:
        subprocess.run(["taskkill", "/F", "/PID", str(pid)], capture_output=True)
    else:
        os.kill(pid, 9)


def pid_of(h):
    return (h.tarragon("status")[1] or {}).get("pid")


def crash_paths(data):
    return sorted(e.get("path") for e in (data or {}).get("errors", []) if e.get("kind") == "crash")


def recovery_file(h):
    return os.path.exists(os.path.join(h.project, ".godot", "tarragon", "recovery.json"))


def check_recovery(s):
    h = s.fresh("recovery", sync=False)
    with_autoload(h, BOOM_GD)
    h.write("broken.gd", "extends Node\n\nfunc f() -> int:\n\treturn \"no\"\n")
    code, data, seconds = h.tarragon("sync")
    notice = (data or {}).get("recovery") or {}
    rows = [
        ("the first command is answered, in %.1f s (exit %s)" % (seconds, code), code == 1),
        ("it says why: %s" % notice.get("reason"), "crashed" in (notice.get("reason") or "")),
        ("and shows the end of the log: %s" % str(notice.get("log"))[-160:], "autoload went off" in json.dumps(notice.get("log"))),
        ("errors of the project are still found: %s" % [e.get("path") for e in (data or {}).get("errors", [])], len(errors_for(data, "res://broken.gd")) > 0),
    ]
    first = pid_of(h)
    h.write("plain.gd", "extends Node\n")
    h.write("broken.gd", "extends Node\n")
    code, data, seconds = h.tarragon("sync")
    rows.append(("a change that has no part in the crash keeps this owner, %.1f s" % seconds, code == 0 and "recovery" in (data or {}) and pid_of(h) == first))
    code, data, _ = h.tarragon("fmt")
    rows.append(("fmt writes nothing meanwhile: %s" % message_of(data), code == 1 and "recovery" in str(message_of(data))))
    code, data, _ = h.tarragon("read", "res://missing.tres")
    rows.append(("an error says so too: %s" % message_of(data), "recovery mode" in str(message_of(data))))

    h.write("boom.gd", TAME_GD)
    code, data, seconds = h.tarragon("sync")
    rows.append(("after the fix the same command is answered by a normal owner, %.1f s (exit %s)" % (seconds, code), code == 0 and "recovery" not in (data or {}) and pid_of(h) != first))
    time.sleep(3)
    rows.append(("nothing of it is left", not recovery_file(h)))

    # The owner is down while the cause is there, and while it is fixed.
    h.tarragon("stop")
    h.write("boom.gd", BOOM_GD)
    code, data, _ = h.tarragon("sync")
    rows.append(("it comes back when the autoload does", "recovery" in (data or {})))
    kill(pid_of(h))
    code, data, seconds = h.tarragon("sync")
    rows.append(("an owner killed in recovery mode starts in it again, %.1f s" % seconds, code == 0 and "recovery" in (data or {})))
    kill(pid_of(h))
    h.write("boom.gd", TAME_GD)
    code, data, _ = h.tarragon("sync")
    rows.append(("fixed while no owner ran: a normal start", code == 0 and "recovery" not in (data or {})))

    h.tarragon("stop")
    h.write("boom.gd", BOOM_GD)
    h.tarragon("sync")
    h.tarragon("stop")
    rows.append(("\"tarragon stop\" forgets it", not recovery_file(h)))
    h.check(1, "a project that crashes the engine at its start runs in recovery mode until it is fixed", rows)


def check_skipped(s):
    h = s.fresh("skipped", {"mine.gd": SAFE_GD, "field.tscn": SCENE % "mine.gd"})
    first = pid_of(h)
    h.write("mine.gd", MINE_GD)
    h.write("broken.gd", "extends Node\n\nfunc f() -> int:\n\treturn \"no\"\n")
    code, data, seconds = h.tarragon("check")
    found = errors_for(data, "res://field.tscn")
    rows = [
        ("the command is answered, in %.1f s (exit %s)" % (seconds, code), code == 1),
        ("by another owner, in normal mode", pid_of(h) != first and "recovery" not in (data or {})),
        ("the scene is an error of the project: %s" % [e.get("message") for e in found], crash_paths(data) == ["res://field.tscn"]),
        ("the rest of the project was checked: %s" % [e.get("path") for e in (data or {}).get("errors", [])], len(errors_for(data, "res://broken.gd")) > 0),
        ("the crash is in the report: %s" % (data or {}).get("crashes"), "field.tscn" in json.dumps((data or {}).get("crashes"))),
    ]
    second = pid_of(h)
    code, data, seconds = h.tarragon("check")
    rows.append(("the next check meets no crash, %.1f s" % seconds, pid_of(h) == second and crash_paths(data) == ["res://field.tscn"] and "crashes" not in (data or {})))
    code, data, _ = h.tarragon("read", "res://field.tscn")
    rows.append(("reading the scene is refused: %s" % message_of(data), code == 1 and "crashed" in str(message_of(data))))
    h.tarragon("stop")
    code, data, _ = h.tarragon("sync")
    rows.append(("another owner knows it as well", crash_paths(data) == ["res://field.tscn"]))
    third = pid_of(h)
    code, data, seconds = h.tarragon("check", "--retry")
    rows.append(("--retry tries it, and it crashes again, %.1f s" % seconds, code == 1 and pid_of(h) != third and crash_paths(data) == ["res://field.tscn"]))
    h.write("mine.gd", SAFE_GD)
    h.write("broken.gd", "extends Node\n")
    code, data, _ = h.tarragon("sync")
    rows.append(("a fix in the script it uses clears it: exit %s, %s" % (code, (data or {}).get("errors")), code == 0))
    h.check(2, "a scene that crashes the check is skipped and reported", rows)


def check_import(s, number, threaded):
    h = s.fresh("import_threaded" if threaded else "import", sync=False)
    h.write("project.godot", h.read("project.godot") + '\n[editor_plugins]\n\nenabled=PackedStringArray("res://addons/boom/plugin.cfg")\n')
    h.write("addons/boom/plugin.cfg", PLUGIN_CFG)
    h.write("addons/boom/plugin.gd", PLUGIN_GD)
    h.write("addons/boom/importer.gd", IMPORTER_GD % ("true" if threaded else "false"))
    for name in ("a", "c", "e"):
        h.write("data/%s.boom" % name, "fine")
    for name in ("b", "d"):
        h.write("data/%s.boom" % name, "CRASH")
    bad = ["res://data/b.boom", "res://data/d.boom"]
    code, data, seconds = h.tarragon("sync")
    rows = [
        ("the first command is answered, in %.1f s (exit %s)" % (seconds, code), code == 1),
        ("in normal mode", data is not None and "recovery" not in data),
        ("the two bad files are errors: %s" % crash_paths(data), crash_paths(data) == bad),
        ("nothing else is: %s" % [(e.get("kind"), e.get("path")) for e in (data or {}).get("errors", [])], len((data or {}).get("errors", [])) == 2),
    ]
    good = [h.tarragon("stat", "res://data/%s.boom" % name)[1] or {} for name in ("a", "c", "e")]
    rows.append(("the others are imported", all(g.get("import_valid") for g in good)))
    pid = pid_of(h)
    h.write("data/b.boom", "fine")
    code, data, _ = h.tarragon("sync")
    rows.append(("a file that is fixed is imported: %s, left %s" % ((data or {}).get("imported"), crash_paths(data)), "res://data/b.boom" in (data or {}).get("imported", []) and crash_paths(data) == bad[1:] and pid_of(h) == pid))
    h.write("data/d.boom", "fine")
    code, data, _ = h.tarragon("sync")
    rows.append(("and so is the other: exit %s" % code, code == 0))
    h.check(number, "a file that crashes its importer%s is skipped and reported" % (" on a worker thread" if threaded else ""), rows)


def check_import_main(s):
    check_import(s, 3, False)


def check_import_threaded(s):
    check_import(s, 4, True)


def many_scripts(count=500):
    body = "extends Node\n\n\nfunc f(x: int) -> int:\n" + "".join("\tx += %d\n" % i for i in range(60)) + "\treturn x\n"
    return {"many/s%d.gd" % i: body for i in range(count)}


def check_resend(s):
    h = s.fresh("resend", many_scripts() | {"armed.gd": ARMED_GD, "a_loose.tscn": LOOSE_SCENE, "z_armed.tscn": SCENE % "armed.gd"})
    pid = pid_of(h)
    running = h.tarragon_async("check", "--full")
    time.sleep(0.15)
    early = running.poll() is not None
    kill(pid)
    out = json.loads(running.communicate(timeout=300)[0].decode("utf-8", "replace") or "{}")
    rows = [
        ("the check was still running when its owner was killed", not early),
        ("it is answered all the same: exit %s, %s" % (running.returncode, list(out)[:3]), running.returncode == 0 and out.get("ok") is True),
        ("by another owner", pid_of(h) != pid),
    ]
    # One file at a time leaves a trace, so a kill during a check looks like that
    # file's fault once. It is not skipped for that.
    rows.append(("no file is blamed for the kill: %s" % crash_paths(out), crash_paths(out) == []))

    h.write(".armed", "")
    before = h.read("a_loose.tscn")
    code, data, seconds = h.tarragon("fmt")
    said = str(message_of(data))
    rows += [
        ("a command that writes is not repeated: exit %s in %.1f s" % (code, seconds), code == 3),
        ("it says that the engine crashed, and where: %s" % said[:140], "crashed" in said and "z_armed.tscn" in said),
        ("and what it had written: ...%s" % said[-170:], "wrote res://a_loose.tscn" in said and h.read("a_loose.tscn") != before),
    ]
    code, data, _ = h.tarragon("sync")
    rows.append(("the next command works and reports the crash: exit %s, %s" % (code, crash_paths(data)), code == 1 and crash_paths(data) == ["res://z_armed.tscn"] and "crashes" in (data or {})))
    os.remove(os.path.join(h.project, ".armed"))
    code, data, _ = h.tarragon("check", "--retry")
    rows.append(("--retry clears it once it no longer crashes: exit %s" % code, code == 0))
    h.check(5, "a command that only reads is sent again when its owner dies", rows)


def check_bridge(s):
    h = s.fresh("bridge", many_scripts() | {"armed.gd": ARMED_GD, "a_loose.tscn": LOOSE_SCENE, "z_armed.tscn": SCENE % "armed.gd"})
    client = Client(h.client, h.engine, h.project, modern=False)
    try:
        client.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}})
        client.call("tarragon_status")
        pid = pid_of(h)
        waiting = [client.start("tools/call", {"name": name, "arguments": {}}) for name in ("tarragon_check", "tarragon_sync")]
        time.sleep(0.15)
        kill(pid)
        answers = [client.wait(request) for request in waiting]
        rows = [("both calls that were waiting are answered: %s" % [list(a.get("result", a))[:2] for a in answers], all(structured(a).get("ok") is True for a in answers) and pid_of(h) != pid)]

        h.write(".armed", "")
        answer = client.call("tarragon_format")
        said = str((answer.get("error") or {}).get("message"))
        rows.append(("a write is not repeated and says what was written: ...%s" % said[-170:], "wrote res://a_loose.tscn" in said))
        os.remove(os.path.join(h.project, ".armed"))
        answer = client.call("tarragon_check", {"retry": True})
        rows.append(("the next call works", structured(answer).get("ok") is True))

        # Into recovery mode and out of it, over one connection.
        with_autoload(h, TAME_GD)
        client.call("tarragon_sync")
        h.write("boom.gd", BOOM_GD)
        kill(pid_of(h))
        answer = client.call("tarragon_sync")
        rows.append(("in recovery mode a result says so: %s" % (structured(answer).get("recovery") or {}).get("reason"), "recovery" in structured(answer)))
        h.write("boom.gd", TAME_GD)
        waiting = [client.start("tools/call", {"name": name, "arguments": {}}) for name in ("tarragon_sync", "tarragon_check")]
        answers = [client.wait(request) for request in waiting]
        rows.append(("after the fix a normal engine answers, and the client notices nothing: %s" % [str(a.get("error"))[:80] for a in answers], all(structured(a).get("ok") is True and "recovery" not in structured(a) for a in answers)))
    finally:
        rows.append(("the bridge ends cleanly", client.close() == 0))
    h.check(6, "an MCP connection outlives its engine and repeats what is safe", rows)


def titles(pid):
    import ctypes

    out = []
    for handle, visible in process_windows(pid):
        buffer = ctypes.create_unicode_buffer(256)
        ctypes.windll.user32.GetClassNameW(ctypes.c_void_p(handle), buffer, 256)
        out.append((buffer.value, visible))
    return out


def check_open(s):
    h = s.fresh("open")
    headless = pid_of(h)
    code, data, seconds = h.tarragon("open")
    data = data or {}
    rows = [
        ("the window opens from the command line in %.1f s: exit %s" % (seconds, code), code == 0 and data.get("open") is True),
        ("it took over from the headless owner", pid_of(h) == data.get("pid") != headless and (h.tarragon("status")[1] or {}).get("mode") == "gui"),
        ("normally", data.get("recovery_mode") is False),
    ]
    code, again, _ = h.tarragon("open")
    rows.append(("a second \"tarragon open\" finds it: %s" % (again or {}).get("started"), code == 0 and (again or {}).get("started") is False and (again or {}).get("pid") == data.get("pid")))

    # Stock Godot would show a message box here and wait for a click.
    start = time.monotonic()
    second = subprocess.run([h.engine, "--tarragon-window", "--path", h.project], capture_output=True, timeout=120)
    text = (second.stdout + second.stderr).decode("utf-8", "replace")
    rows.append(("a window that is refused says so in its output and ends: exit %s in %.1f s" % (second.returncode, time.monotonic() - start), second.returncode == 3 and "owned by" in text))

    kill(data.get("pid"))
    with_autoload(h, BOOM_GD)
    code, data, seconds = h.tarragon("open")
    data = data or {}
    rows.append(("a project that crashes the editor opens in recovery mode, %.1f s: exit %s" % (seconds, code), code == 0 and data.get("recovery_mode") is True))
    if IS_WINDOWS and data.get("pid"):
        found = titles(data["pid"])
        rows.append(("with no message box: %s" % sorted({name for name, visible in found if visible}), not any(name == "#32770" and visible for name, visible in found)))
    code, synced, _ = h.tarragon("sync")
    rows.append(("and answers", code == 0 and "recovery" in (synced or {})))
    h.tarragon("stop", "--force")
    h.write("boom.gd", TAME_GD)
    code, data, _ = h.tarragon("open")
    rows.append(("fixed, it opens normally: exit %s" % code, code == 0 and (data or {}).get("recovery_mode") is False))
    h.check(7, "\"tarragon open\" gets the editor window up without anybody's help", rows)


def check_memory(s):
    h = s.fresh("memory", {"tests/test_one.gd": "extends RefCounted\n\n\nfunc test_one() -> void:\n\tassert(true)\n"}, sync=False)
    h.env["TARRAGON_MIN_FREE_MB"] = "100000000"
    h.env["TARRAGON_MEMORY_WAIT_SEC"] = "8"
    h.tarragon("sync")
    code, data, _ = h.tarragon("run", "arena.tscn", "--frames", "5", "--detach")
    rows = [("a run waits in the queue: %s" % (data or {}).get("state"), (data or {}).get("state") == "queued")]
    time.sleep(1)
    state = h.tarragon("run", "status", (data or {}).get("id", ""))[1] or {}
    rows.append(("and says why: %s" % state.get("waiting_for"), state.get("state") == "queued" and "memory" in str(state.get("waiting_for"))))
    code, data, seconds = h.tarragon("--timeout-ms", "2000", "run", "arena.tscn", "--frames", "5")
    rows.append(("so does an answer that ran out of time: %s" % message_of(data), code == 4 and "memory" in str(message_of(data))))
    code, data, seconds = h.tarragon("run", "arena.tscn", "--frames", "5")
    largest = (data or {}).get("largest_processes") or []
    rows.append(("it gives up in the end, %.1f s: exit %s, %s" % (seconds, code, (data or {}).get("message")), code == 1 and (data or {}).get("reason") == "no_memory"))
    rows.append(("and names the processes that hold the most: %s" % [p.get("mb") for p in largest], len(largest) == 5 and largest[0]["mb"] >= largest[4]["mb"] and all(p.get("pid") for p in largest)))
    code, data, seconds = h.tarragon("test")
    rows.append(("tests wait the same way, %.1f s: exit %s, %s" % (seconds, code, message_of(data)), code == 1 and "memory" in str(message_of(data)) and seconds < 30))
    h.tarragon("stop")
    h.env["TARRAGON_MIN_FREE_MB"] = "64"
    code, data, _ = h.tarragon("run", "arena.tscn", "--frames", "5")
    rows.append(("with memory it runs: exit %s, %s" % (code, (data or {}).get("reason")), code == 0))
    code, data, _ = h.tarragon("test")
    rows.append(("and so do the tests: exit %s" % code, code == 0))
    # A host that crashes while it starts would crash again.
    h.write("game.gd", 'extends Node\n\n\nfunc _ready() -> void:\n\tif not Engine.is_editor_hint():\n\t\tOS.crash("no game today")\n')
    code, data, seconds = h.tarragon("test")
    rows.append(("a test host that crashes at its start ends the command, %.1f s: exit %s, %s" % (seconds, code, message_of(data)), code == 1 and seconds < 60 and "ended while it was starting" in str(message_of(data)) and "no game today" in json.dumps((data or {}).get("log_tail"))))
    h.check(8, "runs and tests wait while memory is short", rows)


def check_reset(s):
    """An owner that is going away still accepts a connection and then resets it."""
    h = s.fresh("reset", sync=False)
    listener = socket.socket()
    listener.bind(("127.0.0.1", 0))
    listener.listen(64)

    def reset_all():
        while True:
            try:
                connection, _ = listener.accept()
            except OSError:
                return
            connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("hh", 1, 0))
            connection.close()

    threading.Thread(target=reset_all, daemon=True).start()
    endpoint = {"port": listener.getsockname()[1], "token": "x", "pid": os.getpid(), "mode": "headless"}
    h.write(".godot/tarragon/endpoint.json", json.dumps(endpoint))
    codes = []
    slowest = 0.0
    deadline = time.monotonic() + 40
    for _ in range(200):
        start = time.monotonic()
        try:
            done = subprocess.run([h.client, "--no-start", "status"], cwd=h.project, env=h.env, capture_output=True, timeout=10)
            codes.append(done.returncode)
        except subprocess.TimeoutExpired:
            codes.append("hung")
        slowest = max(slowest, time.monotonic() - start)
        if time.monotonic() > deadline or codes[-1] == "hung":
            break
    listener.close()
    os.remove(os.path.join(h.project, ".godot", "tarragon", "endpoint.json"))
    h.check(9, "a connection that is reset counts as no owner", [("%d commands, exit codes %s, slowest %.1f s" % (len(codes), sorted(set(codes), key=str), slowest), set(codes) == {3})])


def check_stat(s):
    h = s.fresh("stat", many_scripts(200))
    stop = threading.Event()

    def churn():
        n = 0
        while not stop.is_set():
            n += 1
            h.write("new_%d.gd" % n, "extends Node\nvar b := %d\n" % n)
            time.sleep(0.05)

    thread = threading.Thread(target=churn, daemon=True)
    thread.start()
    asked = unknown = 0
    slowest = 0.0
    deadline = time.monotonic() + 10
    while time.monotonic() < deadline:
        code, data, seconds = h.tarragon("stat", "res://arena.tscn")
        asked += 1
        unknown += 0 if code == 0 and (data or {}).get("known") else 1
        slowest = max(slowest, seconds)
    stop.set()
    thread.join()
    h.check(10, "a known file is known while other files are scanned", [("%d of %d answers did not know it, slowest %.1f s" % (unknown, asked, slowest), asked > 10 and unknown == 0)])


def check_restart(s):
    """Stands in for a graphics driver that crashes while its device is created."""
    h = s.fresh("restart")

    def kill_early(times):
        """Kills the run's process before the game begins. None when it was too late."""
        code, data, _ = h.tarragon("run", "arena.tscn", "--frames", "5", "--detach")
        run_id = (data or {}).get("id", "")
        killed = []
        state = {}
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            state = h.tarragon("run", "status", run_id)[1] or {}
            if state.get("state") == "done":
                break
            pid = state.get("pid")
            if pid and pid not in killed and len(killed) < times:
                kill(pid)
                killed.append(pid)
                if os.path.exists(os.path.join(state.get("dir", ""), "began")):
                    return None
        return state if len(killed) == times else None

    rows = []
    for times, label in ((1, "a run whose process dies before the game begins starts again"), (2, "it does so once")):
        state = None
        for _ in range(6):
            state = kill_early(times)
            if state:
                break
        state = state or {}
        kept = os.path.exists(os.path.join(state.get("dir", ""), "log.first.txt"))
        wanted = "frames" if times == 1 else "crashed"
        rows.append(("%s: %s, first log kept: %s" % (label, state.get("reason"), kept), state.get("reason") == wanted and "restarted" in state and kept == ("log.first.txt" in state["restarted"])))
    h.write("game.gd", "extends Node\n\n\nfunc _init() -> void:\n\tif not Engine.is_editor_hint():\n\t\tOS.crash(\"mine\")\n")
    code, data, _ = h.tarragon("run", "arena.tscn", "--frames", "5")
    rows.append(("a crash of the game itself is not repeated: %s" % (data or {}).get("reason"), code == 1 and (data or {}).get("reason") == "crashed" and "restarted" not in (data or {})))
    h.check(11, "a run that dies before its game begins is started once more", rows)


HOLD_TURN = """
import ctypes, sys, time
k = ctypes.WinDLL("kernel32")
k.CreateMutexW.restype = ctypes.c_void_p
k.WaitForSingleObject.argtypes = [ctypes.c_void_p, ctypes.c_ulong]
print(k.WaitForSingleObject(k.CreateMutexW(None, False, "Local\\\\tarragon-start-0"), 60000), flush=True)
time.sleep(600)
"""


def free_commit_mb():
    import ctypes

    status = (ctypes.c_ulonglong * 8)()
    ctypes.cast(status, ctypes.POINTER(ctypes.c_ulong))[0] = 64
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status))
    return status[4] >> 20


def check_turns(s):
    projects = []
    rows = []
    try:
        # Enough for one start and never for two.
        needed = str(int(free_commit_mb() * 0.6)) if IS_WINDOWS else "1536"
        for name in ("one", "two", "three"):
            other = Suite(s.engine, s.client, os.path.join(s.work, "turns_" + name), s.keep)
            projects.append(other)
            h = other.fresh("p", sync=False)
            h.env["TARRAGON_MIN_FREE_MB"] = needed
            h.tarragon("sync")
        homes = [p.current for p in projects]
        running = [h.tarragon_async("run", "arena.tscn", "--frames", "20") for h in homes for _ in range(2)]
        ended = [json.loads(r.communicate(timeout=300)[0].decode("utf-8", "replace") or "{}") for r in running]
        starts = []
        for data in ended:
            folder = data.get("dir", "")
            if os.path.exists(os.path.join(folder, "began")):
                starts.append((os.path.getmtime(os.path.join(folder, "spec.json")), os.path.getmtime(os.path.join(folder, "began"))))
        starts.sort()
        overlaps = sum(1 for a, b in zip(starts, starts[1:]) if b[0] < a[1] - 0.05)
        rows.append(("two runs in each of three projects at once all finish: %s" % [d.get("reason") for d in ended], len(starts) == 6 and all(d.get("ok") for d in ended)))
        rows.append(("with memory for one start, one starts after the other, %.1f s for each: %d of %d overlap" % (sum(b - a for a, b in starts) / max(1, len(starts)), overlaps, len(starts)), overlaps == 0))
        if IS_WINDOWS:
            holder = subprocess.Popen([sys.executable, "-c", HOLD_TURN], stdout=subprocess.PIPE)
            holder.stdout.readline()
            h = homes[0]
            run_id = (h.tarragon("run", "arena.tscn", "--frames", "5", "--detach")[1] or {}).get("id", "")
            time.sleep(1.5)
            state = h.tarragon("run", "status", run_id)[1] or {}
            rows.append(("while another process is starting a run waits and says so: %s, %s" % (state.get("state"), state.get("waiting_for")), state.get("state") == "queued" and "other runs are starting" in str(state.get("waiting_for"))))
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(holder.pid)], capture_output=True)
            deadline = time.monotonic() + 60
            while time.monotonic() < deadline and state.get("state") != "done":
                state = h.tarragon("run", "status", run_id)[1] or {}
                time.sleep(0.2)
            rows.append(("a process that is killed gives its place up: %s" % state.get("reason"), state.get("reason") == "frames"))
    finally:
        for other in projects:
            other.close()
    s.results.append((12, "turns", all(ok for _, ok in rows)))
    print("[%s] 12. runs of all projects queue together for the memory to start" % ("PASS" if s.results[-1][2] else "FAIL"))
    for text, ok in rows:
        print("      %s %s" % ("ok  " if ok else "FAIL", text))


CHECKS = [(1, check_recovery), (2, check_skipped), (3, check_import_main), (4, check_import_threaded), (5, check_resend), (6, check_bridge), (7, check_open), (8, check_memory), (9, check_reset), (10, check_stat), (11, check_restart), (12, check_turns)]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=default_binary(is_engine))
    parser.add_argument("--tarragon", default=default_binary(is_client))
    parser.add_argument("--only", help="comma-separated numbers of the checks to run")
    parser.add_argument("--skip-gui", action="store_true", help="leave out the check that opens windows")
    parser.add_argument("--keep", action="store_true", help="keep the temporary projects")
    args = parser.parse_args()
    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    only = {int(n) for n in args.only.split(",")} if args.only else None
    work = tempfile.mkdtemp(prefix="tarragon-stage4c-")
    print("engine: %s\nclient: %s\nprojects: %s\n" % (args.engine, args.tarragon, work))
    suite = Suite(args.engine, args.tarragon, work, args.keep)
    try:
        for number, function in CHECKS:
            if (only and number not in only) or (args.skip_gui and number == 7):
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
