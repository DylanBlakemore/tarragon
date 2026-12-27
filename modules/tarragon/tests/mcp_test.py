#!/usr/bin/env python
"""Checks of the engine's built-in Model Context Protocol server.

Drives "tarragon mcp" over pipes the way an MCP client does, with two clients at
once: one speaking the 2026-07-28 revision (stateless, server/discover) and one
speaking 2025-06-18 (initialize handshake).

    python modules/tarragon/tests/mcp_test.py
    python modules/tarragon/tests/mcp_test.py --bench C:/path/to/a/project

--bench also starts a cold owner on a copy of that project and measures how
fast the protocol answers while the engine imports.

Exit code 0 when every check passed.
"""

import argparse
import ctypes
import json
import os
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import acceptance  # noqa: E402  (binary discovery and the PNG helper)

MODERN = "2026-07-28"

if sys.platform == "win32":
    # Processes started from here inherit this. A crash then ends the process with
    # its exit code, which the checks look at, and no dialog waits for a click.
    SEM_FAILCRITICALERRORS, SEM_NOGPFAULTERRORBOX = 0x0001, 0x0002
    ctypes.windll.kernel32.SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX)

META = {
    "io.modelcontextprotocol/protocolVersion": MODERN,
    "io.modelcontextprotocol/clientInfo": {"name": "tarragon-mcp-test", "version": "1"},
    "io.modelcontextprotocol/clientCapabilities": {},
}


class Client:
    """One MCP client: a "tarragon mcp" process and its pipes."""

    def __init__(self, tarragon, engine, project, modern):
        self.modern = modern
        self.next_id = 1
        self.responses = {}
        self.unmatched = queue.Queue()
        self.process = subprocess.Popen(
            [tarragon, "mcp"],
            cwd=project,
            env=dict(os.environ, TARRAGON_ENGINE=engine),
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
        self.raw_lines = []
        self.arrived = threading.Condition()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for raw in self.process.stdout:
            line = raw.decode("utf-8", "replace").strip()
            if not line:
                continue
            with self.arrived:
                self.raw_lines.append(line)
                try:
                    message = json.loads(line)
                except ValueError:
                    message = {"unparsed": line}
                if "id" in message and "method" not in message:
                    self.responses[json.dumps(message["id"])] = message
                self.arrived.notify_all()

    def send(self, message):
        self.process.stdin.write((json.dumps(message) + "\n").encode("utf-8"))
        self.process.stdin.flush()

    def start(self, method, params=None, meta=True):
        """Sends a request and returns its id without waiting."""
        request_id = self.next_id
        self.next_id += 1
        params = dict(params or {})
        if self.modern and meta:
            params["_meta"] = META
        self.send({"jsonrpc": "2.0", "id": request_id, "method": method, "params": params})
        return request_id

    def wait(self, request_id, timeout=300):
        key = json.dumps(request_id)
        deadline = time.monotonic() + timeout
        with self.arrived:
            while key not in self.responses:
                left = deadline - time.monotonic()
                if left <= 0:
                    return {"error": {"code": "timeout", "message": "no response in %s s" % timeout}}
                self.arrived.wait(left)
            return self.responses.pop(key)

    def request(self, method, params=None, timeout=300, meta=True):
        start = time.monotonic()
        response = self.wait(self.start(method, params, meta), timeout)
        response["_seconds"] = time.monotonic() - start
        return response

    def call(self, tool, arguments=None, timeout=300):
        return self.request("tools/call", {"name": tool, "arguments": arguments or {}}, timeout)

    def close(self):
        try:
            self.process.stdin.close()
            return self.process.wait(timeout=20)
        except Exception:
            self.process.kill()
            return None


def disconnect_many(tarragon, engine, project, rounds=10, at_once=6):
    """Exit codes of clients that connect and leave, half with a request in flight."""
    codes = []
    for _ in range(rounds):
        clients = [Client(tarragon, engine, project, modern=True) for _ in range(at_once)]
        for client in clients:
            client.request("tools/list")
        for index, client in enumerate(clients):
            if index % 2:
                client.start("tools/call", {"name": "tarragon_check", "arguments": {}})
        codes += [client.close() for client in clients]
    return codes


def structured(response):
    return (response.get("result") or {}).get("structuredContent") or {}


def run(tarragon, engine, project):
    results = []

    def check(name, facts):
        passed = all(ok for _, ok in facts)
        results.append(passed)
        print("[%s] %s" % ("PASS" if passed else "FAIL", name))
        for description, ok in facts:
            print("      %s %s" % ("ok  " if ok else "FAIL", description))

    def cli(*args):
        done = subprocess.run([tarragon, *args], cwd=project, env=dict(os.environ, TARRAGON_ENGINE=engine), capture_output=True, timeout=300)
        try:
            return done.returncode, json.loads(done.stdout.decode("utf-8", "replace"))
        except ValueError:
            return done.returncode, None

    a = Client(tarragon, engine, project, modern=True)

    # Discovery, on a project with no owner running: the bridge starts one.
    discover = a.request("server/discover")
    result = discover.get("result") or {}
    check(
        "2026-07-28: server/discover starts the engine and answers",
        [
            ("answered in %.1f s, engine start included" % discover["_seconds"], "result" in discover),
            ("resultType is complete", result.get("resultType") == "complete"),
            ("supportedVersions: %s" % result.get("supportedVersions"), MODERN in result.get("supportedVersions", [])),
            ("capabilities has tools", "tools" in result.get("capabilities", {})),
            ("ttlMs and cacheScope are set", isinstance(result.get("ttlMs"), int) and result.get("cacheScope") in ("public", "private")),
            ("serverInfo in _meta: %s" % (result.get("_meta") or {}).get("io.modelcontextprotocol/serverInfo"), "name" in ((result.get("_meta") or {}).get("io.modelcontextprotocol/serverInfo") or {})),
            ("instructions are set", bool(result.get("instructions"))),
            ("the id came back as the integer sent", discover.get("id") == 1 and isinstance(discover.get("id"), int)),
            ("no \"exit\" member in the envelope", "exit" not in discover),
        ],
    )

    tools = a.request("tools/list")
    listed = (tools.get("result") or {}).get("tools") or []
    names = [t.get("name") for t in listed]
    check(
        "2026-07-28: tools/list",
        [
            ("tools: %s" % names, {"tarragon_sync", "tarragon_check", "tarragon_status", "tarragon_read_resource", "tarragon_stat", "tarragon_class_info"} <= set(names)),
            ("every tool has a description and an object inputSchema", all(t.get("description") and (t.get("inputSchema") or {}).get("type") == "object" for t in listed)),
            ("every tool has annotations", all("readOnlyHint" in (t.get("annotations") or {}) for t in listed)),
            ("resultType, ttlMs, cacheScope are set", (tools.get("result") or {}).get("resultType") == "complete" and "ttlMs" in tools["result"] and "cacheScope" in tools["result"]),
            ("answered in %.3f s" % tools["_seconds"], True),
        ],
    )

    no_meta = a.request("tools/list", meta=False)
    wrong = dict(META)
    wrong["io.modelcontextprotocol/protocolVersion"] = "1900-01-01"
    request_id = a.next_id
    a.next_id += 1
    a.send({"jsonrpc": "2.0", "id": request_id, "method": "tools/list", "params": {"_meta": wrong}})
    wrong_version = a.wait(request_id)
    unknown_tool = a.call("no_such_tool")
    unknown_method = a.request("prompts/list")
    check(
        "2026-07-28: malformed requests are refused as the spec says",
        [
            ("no _meta: error -32602 (got %s)" % (no_meta.get("error") or {}).get("code"), (no_meta.get("error") or {}).get("code") == -32602),
            ("unknown version: error -32022 (got %s)" % (wrong_version.get("error") or {}).get("code"), (wrong_version.get("error") or {}).get("code") == -32022),
            ("with data.supported and data.requested", MODERN in ((wrong_version.get("error") or {}).get("data") or {}).get("supported", []) and ((wrong_version.get("error") or {}).get("data") or {}).get("requested") == "1900-01-01"),
            ("unknown tool: error -32602 (got %s)" % (unknown_tool.get("error") or {}).get("code"), (unknown_tool.get("error") or {}).get("code") == -32602),
            ("unknown method: error -32601 (got %s)" % (unknown_method.get("error") or {}).get("code"), (unknown_method.get("error") or {}).get("code") == -32601),
        ],
    )

    sync = a.call("tarragon_sync")
    content = (sync.get("result") or {}).get("content") or [{}]
    check(
        "tools/call tarragon_sync on a fresh project",
        [
            ("isError is false", (sync.get("result") or {}).get("isError") is False),
            ("structuredContent.ok is true", structured(sync).get("ok") is True),
            ("imported lists res://icon.png: %s" % structured(sync).get("imported"), "res://icon.png" in structured(sync).get("imported", [])),
            ("the text block is the same JSON", content[0].get("type") == "text" and json.loads(content[0].get("text", "null")) == structured(sync)),
            ("resultType is complete", (sync.get("result") or {}).get("resultType") == "complete"),
            ("took %.1f s" % sync["_seconds"], True),
        ],
    )

    with open(os.path.join(project, "scripts", "broken.gd"), "w", newline="\n") as f:
        f.write("extends Node\n\n\nfunc _ready() -> void:\n\tvar x: int =\n")
    broken = a.call("tarragon_sync")
    errors = structured(broken).get("errors", [])
    os.remove(os.path.join(project, "scripts", "broken.gd"))
    fixed = a.call("tarragon_sync")
    missing_argument = a.call("tarragon_read_resource")
    check(
        "project errors are a result, tool failures are isError",
        [
            ("a parse error gives ok false with isError false", structured(broken).get("ok") is False and (broken.get("result") or {}).get("isError") is False),
            ("with path, line and message: %s" % json.dumps(errors[:1]), bool(errors) and errors[0].get("path") == "res://scripts/broken.gd" and errors[0].get("line", 0) > 0),
            ("removing the file clears it", structured(fixed).get("ok") is True and "res://scripts/broken.gd" in structured(fixed).get("removed", [])),
            ("a call with a missing argument gives isError true", (missing_argument.get("result") or {}).get("isError") is True),
        ],
    )

    info = a.call("tarragon_class_info", {"class": "Node", "member": "add_child"})
    signatures = [m.get("signature", "") for m in structured(info).get("methods", [])]
    typo = a.call("tarragon_class_info", {"class": "AnimationTre"})
    typo_text = ((typo.get("result") or {}).get("content") or [{}])[0].get("text", "")
    check(
        "tools/call tarragon_class_info",
        [
            ("Node.add_child: %s" % signatures[:1], any(s.startswith("func add_child(node: Node") for s in signatures)),
            ("with documentation text", any(m.get("description") for m in structured(info).get("methods", []))),
            ("a wrong name suggests AnimationTree", (typo.get("result") or {}).get("isError") is True and "AnimationTree" in typo_text),
        ],
    )

    stage3 = {"tarragon_refs", "tarragon_move", "tarragon_copy", "tarragon_remove", "tarragon_rename", "tarragon_doctor"}
    found = a.call("tarragon_refs", {"path": "res://data/enemy_data.gd"})
    referrers = [(r.get("path"), r.get("kind")) for r in structured(found).get("references", [])]
    dry_move = a.call("tarragon_move", {"from": ["res://data/enemy_data.gd"], "to": "res://types/enemy_data.gd", "dry_run": True})
    dry_rename = a.call("tarragon_rename", {"kind": "class", "from": "EnemyData", "to": "FoeData", "dry_run": True})
    refused = a.call("tarragon_move", {"from": ["res://data/nothing.gd"], "to": "res://types/nothing.gd"})
    doctor = a.call("tarragon_doctor")
    check(
        "tools/call for the stage 3 tools",
        [
            ("they are listed: %s" % sorted(stage3 & set(names)), stage3 <= set(names)),
            ("tarragon_refs finds the resource that uses a script: %s" % referrers, referrers == [("res://data/slime.tres", "ext_resource")]),
            ("tarragon_move with dry_run plans the edit and moves nothing", structured(dry_move).get("ok") is True and structured(dry_move).get("references") == 1 and os.path.exists(os.path.join(project, "data", "enemy_data.gd")) and not os.path.exists(os.path.join(project, "types"))),
            ("tarragon_rename with dry_run plans the script and the resource: %s" % [f.get("path") for f in structured(dry_rename).get("rewritten", [])], [f.get("path") for f in structured(dry_rename).get("rewritten", [])] == ["res://data/enemy_data.gd", "res://data/slime.tres"]),
            ("a refused move is a result with ok false and its reason: %s" % structured(refused).get("message"), structured(refused).get("ok") is False and (refused.get("result") or {}).get("isError") is False and "does not exist" in (structured(refused).get("message") or "")),
            ("tarragon_doctor finds nothing wrong in the fixture: %s" % structured(doctor).get("counts"), structured(doctor).get("ok") is True and structured(doctor).get("findings") == []),
        ],
    )

    # A second client, of an earlier protocol revision, on the same engine.
    b = Client(tarragon, engine, project, modern=False)
    init = b.request("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "old", "version": "1"}})
    b.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
    ping = b.request("ping")
    old_tools = b.request("tools/list")
    old_status = b.call("tarragon_status")
    new_status = a.call("tarragon_status")
    check(
        "a 2025-06-18 client beside the 2026-07-28 one",
        [
            ("initialize echoes 2025-06-18: %s" % (init.get("result") or {}).get("protocolVersion"), (init.get("result") or {}).get("protocolVersion") == "2025-06-18"),
            ("with serverInfo and tools capability", "name" in ((init.get("result") or {}).get("serverInfo") or {}) and "tools" in ((init.get("result") or {}).get("capabilities") or {})),
            ("ping answers {}", ping.get("result") == {}),
            ("tools/list lists the same tools", [t.get("name") for t in (old_tools.get("result") or {}).get("tools", [])] == names),
            ("both clients reach the same engine process: pid %s" % structured(old_status).get("pid"), structured(old_status).get("pid") and structured(old_status).get("pid") == structured(new_status).get("pid")),
            ("which reports two clients or more: %s" % structured(new_status).get("clients"), structured(new_status).get("clients", 0) >= 2),
        ],
    )

    with open(os.path.join(project, "scripts", "player.gd"), "a", newline="\n") as f:
        f.write("\n# touched\n")
    cursor = structured(new_status).get("cursor", 0)
    id_a = a.start("tools/call", {"name": "tarragon_sync", "arguments": {"since": cursor}})
    id_b = b.start("tools/call", {"name": "tarragon_sync", "arguments": {"since": cursor}})
    sync_a = a.wait(id_a)
    sync_b = b.wait(id_b)
    check(
        "both clients sync at once",
        [
            ("both report the touched file", structured(sync_a).get("changed") == ["res://scripts/player.gd"] and structured(sync_b).get("changed") == ["res://scripts/player.gd"]),
            ("with the same report", structured(sync_a) == structured(sync_b)),
        ],
    )

    # The owner goes away under both clients. Each bridge starts or finds a new
    # one on the next request, and the old-revision client need not initialize again.
    old_pid = structured(new_status).get("pid")
    stop_code, _ = cli("stop")
    again_a = a.call("tarragon_status")
    again_b = b.request("tools/list")
    again_b_status = b.call("tarragon_status")
    check(
        "the engine process is replaced under connected clients",
        [
            ("tarragon stop exits 0 (got %s)" % stop_code, stop_code == 0),
            ("the 2026-07-28 client gets an answer from a new process: pid %s, was %s" % (structured(again_a).get("pid"), old_pid), structured(again_a).get("pid") not in (None, old_pid)),
            ("the 2025-06-18 client lists tools without a new handshake", len((again_b.get("result") or {}).get("tools", [])) == len(names)),
            ("and reaches the same new process", structured(again_b_status).get("pid") == structured(again_a).get("pid")),
        ],
    )

    codes = disconnect_many(tarragon, engine, project)
    bad = [code for code in codes if code != 0]
    check("a client can leave at any moment", [("%d of %d bridges exit 0, others: %s" % (len(codes) - len(bad), len(codes), [hex(code) if code is not None else "hung" for code in bad]), not bad)])

    code_a = a.close()
    code_b = b.close()
    status_code, status = cli("status")
    check(
        "closing the clients leaves the engine running",
        [
            ("both bridges exit 0 (got %s, %s)" % (code_a, code_b), code_a == 0 and code_b == 0),
            ("the owner still answers: exit %s" % status_code, status_code == 0 and (status or {}).get("pid") == structured(again_a).get("pid")),
        ],
    )
    cli("stop")
    return results


def bench(tarragon, engine, source):
    work = tempfile.mkdtemp(prefix="tarragon-mcp-bench-")
    project = os.path.join(work, "project")
    print("Copying %s (without .godot and .git) ..." % source)
    shutil.copytree(source, project, ignore=shutil.ignore_patterns(".godot", ".git", ".import"))
    client = Client(tarragon, engine, project, modern=True)
    try:
        discover = client.request("server/discover")
        sync_id = client.start("tools/call", {"name": "tarragon_sync", "arguments": {"timeout_ms": 3600000}})
        sync_started = time.monotonic()
        probes = []
        busy_seen = False
        while json.dumps(sync_id) not in client.responses and time.monotonic() - sync_started < 3600:
            time.sleep(5)
            listed = client.request("tools/list", timeout=60)
            status = client.call("tarragon_status", timeout=60)
            probes.append((listed["_seconds"], status["_seconds"]))
            busy_seen = busy_seen or structured(status).get("busy") is True
        sync = client.wait(sync_id, timeout=10)
        print("[INFO] MCP while a cold project imports (%s)" % os.path.basename(source))
        print("      server/discover, engine start included: %.1f s" % discover["_seconds"])
        print("      first tarragon_sync (import of %d files): %.1f s, ok %s" % (len(structured(sync).get("imported", [])), time.monotonic() - sync_started, structured(sync).get("ok")))
        if probes:
            print("      during the import, %d probes: tools/list worst %.3f s, tarragon_status worst %.3f s" % (len(probes), max(p[0] for p in probes), max(p[1] for p in probes)))
            print("      tarragon_status reported busy during the import: %s" % busy_seen)
    finally:
        client.close()
        subprocess.run([tarragon, "stop"], cwd=project, env=dict(os.environ, TARRAGON_ENGINE=engine), capture_output=True, timeout=120)
        shutil.rmtree(work, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--engine", default=acceptance.default_binary(acceptance.is_engine))
    parser.add_argument("--tarragon", default=acceptance.default_binary(acceptance.is_client))
    parser.add_argument("--bench", metavar="PROJECT")
    parser.add_argument("--bench-only", action="store_true")
    args = parser.parse_args()
    if not args.engine or not args.tarragon:
        print("Build first: bin/ needs the editor binary and the tarragon client.")
        return 2
    print("engine: %s\nclient: %s\n" % (args.engine, args.tarragon))

    results = []
    if not args.bench_only:
        work = tempfile.mkdtemp(prefix="tarragon-mcp-")
        project = os.path.join(work, "fixture")
        shutil.copytree(os.path.join(acceptance.HERE, "fixture"), project, ignore=shutil.ignore_patterns(".godot"))
        try:
            results = run(args.tarragon, args.engine, project)
        finally:
            subprocess.run([args.tarragon, "stop"], cwd=project, env=dict(os.environ, TARRAGON_ENGINE=args.engine), capture_output=True, timeout=120)
            shutil.rmtree(work, ignore_errors=True)
        print("\n%d of %d checks passed" % (sum(results), len(results)))

    if args.bench:
        bench(args.tarragon, args.engine, args.bench)
    return 0 if all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
