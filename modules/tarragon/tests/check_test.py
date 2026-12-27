#!/usr/bin/env python
"""Checks that "tarragon sync" finds the scripts a change breaks.

A sync checks the changed scripts and those that can see the change. Every edit
here has to give the same errors from "tarragon sync" as from a full "tarragon check", and
none after it is undone.

    python modules/tarragon/tests/check_test.py
    python modules/tarragon/tests/check_test.py --only 1,3

Exit code 0 when every check that ran passed.
"""

import argparse
import os
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

from acceptance import default_binary, is_client, is_engine  # noqa: E402
from stage4_test import PROJECT_GODOT, Suite, remove_tree  # noqa: E402

BASE = """class_name Base
extends RefCounted

signal struck(amount: int)

enum Mood { CALM, ANGRY }

const DIVIDER := 2

var speed := 1.5
var part: Part


class Pocket:
	var size := 3


func hit(amount: int) -> int:
	return amount


static func make() -> Base:
	return null


func guess():
	return 1
"""

FILES = {
    "project.godot": PROJECT_GODOT % "tarragon-check",
    "base.gd": BASE,
    "part.gd": "class_name Part\nextends RefCounted\n\n\nfunc weigh(count: int) -> float:\n\treturn count * 1.5\n",
    "caller.gd": "extends RefCounted\n\n\nfunc go(base: Base) -> int:\n\treturn base.hit(3)\n",
    "constant.gd": "extends RefCounted\n\nconst HALF := 10 / Base.DIVIDER\n",
    "enumerated.gd": "extends RefCounted\n\nvar mood := Base.Mood.ANGRY\n",
    "typed.gd": "extends RefCounted\n\n\nfunc go(base: Base) -> float:\n\tvar speed: float = base.speed\n\treturn speed\n",
    "pocket.gd": "extends RefCounted\n\n\nfunc go() -> int:\n\treturn Base.Pocket.new().size\n",
    "maker.gd": "extends RefCounted\n\n\nfunc go() -> Base:\n\treturn Base.make()\n",
    # Reaches Part only through a member of Base.
    "through.gd": "extends RefCounted\n\n\nfunc go(base: Base) -> float:\n\treturn base.part.weigh(2)\n",
    "child.gd": "class_name Child\nextends Base\n\nvar extra := 1\n",
    # Knows Base only as what Child inherits from.
    "grandchild.gd": 'extends "res://child.gd"\n\nvar tail := 2\n\n\nfunc go() -> int:\n\treturn hit(1)\n',
    # The type of "copied" comes from link.gd, whose type comes from Base.
    "link.gd": "class_name Link\nextends RefCounted\n\nvar passed := Base.new().speed\n",
    "chained.gd": "extends RefCounted\n\n\nfunc go(link: Link) -> float:\n\tvar copied: float = link.passed\n\treturn copied\n",
    "loaded.gd": 'extends RefCounted\n\nconst BaseScript := preload("res://base.gd")\n\n\nfunc go() -> int:\n\treturn BaseScript.new().hit(1)\n',
    "ring_a.gd": "class_name RingA\nextends RefCounted\n\nvar other: RingB\n\n\nfunc turn(count: int) -> int:\n\treturn count\n",
    "ring_b.gd": "class_name RingB\nextends RefCounted\n\nvar back: RingA\n\n\nfunc go() -> int:\n\treturn back.turn(3)\n",
    "ring_user.gd": "extends RefCounted\n\n\nfunc go(b: RingB, a: RingA) -> int:\n\treturn a.other.back.turn(3) + b.back.turn(4)\n",
    "service.gd": "extends Node\n\n\nfunc ring() -> int:\n\treturn 1\n",
    "table.gd": "class_name Table\nextends Resource\n\n@export var rows := 1\n",
    "one.tres": '[gd_resource type="Resource" script_class="Table" format=3]\n\n[ext_resource type="Script" path="res://table.gd" id="1"]\n\n[resource]\nscript = ExtResource("1")\nrows = 4\n',
    "rows.gd": 'extends RefCounted\n\nconst ONE: Table = preload("res://one.tres")\n\n\nfunc go() -> int:\n\treturn ONE.rows\n',
    "holder.gd": "extends RefCounted\n\n\nclass Badge:\n\tvar level := 1\n\n\nfunc go() -> int:\n\treturn Badge.new().level\n",
    "alone.gd": "extends RefCounted\n\n\nfunc go() -> int:\n\treturn 1\n",
}


def listed(data):
    return sorted({(e.get("path"), e.get("line"), e.get("message")) for e in (data or {}).get("errors", [])}, key=str)


def names(errors):
    return sorted({(path or "").replace("res://", "") for path, _, _ in errors})


def checks_run(h):
    return (h.tarragon("status")[1] or {}).get("script_checks", -1)


def try_edit(h, label, edits, expected, removed=(), at_least=False):
    """Applies edits, compares sync with check, undoes them. Returns check rows."""
    before = {}
    for name in list(edits) + list(removed):
        path = os.path.join(h.project, name)
        before[name] = open(path, encoding="utf-8").read() if os.path.exists(path) else None
    for name, text in edits.items():
        h.write(name, text)
    for name in removed:
        os.remove(os.path.join(h.project, name))
    code, data, _ = h.tarragon("sync")
    found = listed(data)
    _, full, _ = h.tarragon("check", "--full")
    complete = listed(full)
    for name, text in before.items():
        if text is None:
            os.remove(os.path.join(h.project, name))
            if os.path.exists(os.path.join(h.project, name + ".uid")):
                os.remove(os.path.join(h.project, name + ".uid"))
        else:
            h.write(name, text)
    undone_code, undone, _ = h.tarragon("sync")
    right = set(expected) <= set(names(found)) if at_least else names(found) == sorted(expected)
    return [
        ("%s: errors in %s" % (label, ", ".join(names(found)) or "nothing"), right and code == (1 if expected else 0)),
        ("%s: a full check says the same%s" % (label, "" if found == complete else ": %s" % sorted(set(complete) ^ set(found), key=str)[:4]), found == complete),
        ("%s: undone%s" % (label, "" if undone_code == 0 else ": %s" % listed(undone)[:3]), undone_code == 0),
    ]


def swap(name, old, new):
    text = FILES[name]
    assert text.count(old) == 1, (name, old)
    return {name: text.replace(old, new)}


def check_members(s):
    h = s.fresh("members", FILES)
    rows = [("the project starts clean: %s" % listed(h.tarragon("check")[1])[:3], h.tarragon("check")[0] == 0)]
    rows += try_edit(h, "a new parameter", swap("base.gd", "hit(amount: int)", "hit(amount: int, kind: String)"), ["caller.gd", "grandchild.gd", "loaded.gd"])
    rows += try_edit(h, "an optional parameter", swap("base.gd", "hit(amount: int)", 'hit(amount: int, kind := "")'), [])
    rows += try_edit(h, "a parameter's type", swap("base.gd", "hit(amount: int)", "hit(amount: Vector2)").copy() | {"base.gd": BASE.replace("hit(amount: int) -> int:\n\treturn amount", "hit(amount: Vector2) -> int:\n\treturn int(amount.x)")}, ["caller.gd", "grandchild.gd", "loaded.gd"])
    rows += try_edit(h, "a constant's value", swap("base.gd", "DIVIDER := 2", "DIVIDER := 0"), ["constant.gd"])
    rows += try_edit(h, "an enum value", swap("base.gd", "CALM, ANGRY", "CALM, CROSS"), ["enumerated.gd"])
    rows += try_edit(h, "an inferred type, two scripts away", swap("base.gd", "speed := 1.5", 'speed := "fast"'), ["typed.gd", "chained.gd"])
    rows += try_edit(h, "a function that stops being static", swap("base.gd", "static func make", "func make"), ["maker.gd"])
    # A subclass could still have the method, so for the callers of an object the engine only warns.
    rows += try_edit(h, "a method that goes", {"base.gd": BASE.replace("func hit(", "func strike(")}, ["grandchild.gd"])
    h.check(1, "a changed member is reported where it is used", rows)


def check_classes(s):
    h = s.fresh("classes", FILES)
    rows = [("the project starts clean", h.tarragon("check")[0] == 0)]
    rows += try_edit(h, "through another script's member", swap("part.gd", "weigh(count: int)", "weigh(count: int, unit: String)"), ["through.gd"])
    rows += try_edit(h, "a name the grandchild already has", swap("base.gd", "var speed := 1.5", "var speed := 1.5\nvar tail := 1"), ["grandchild.gd"])
    rows += try_edit(h, "a name the child already has", swap("base.gd", "var speed := 1.5", "var speed := 1.5\nvar extra := 1"), ["child.gd"], at_least=True)
    rows += try_edit(h, "a new abstract method", {"base.gd": BASE.replace("class_name Base", "@abstract\nclass_name Base") + "\n\n@abstract func must() -> void\n"}, ["child.gd", "link.gd", "loaded.gd"], at_least=True)
    rows += try_edit(h, "a new base class", swap("child.gd", "extends Base", "extends Node"), ["grandchild.gd"])
    rows += try_edit(h, "an inner class that goes", swap("base.gd", "class Pocket:", "class Bag:"), ["pocket.gd"])
    rows += try_edit(h, "two scripts that use each other", swap("ring_a.gd", "turn(count: int)", "turn(count: int, back: bool)"), ["ring_b.gd", "ring_user.gd"])
    rows += try_edit(h, "a script that does not parse", {"part.gd": FILES["part.gd"] + "\nfunc broken(:\n"}, ["part.gd"])
    # Both at once: the script that is only named has to be read again.
    both = swap("base.gd", "class Pocket:", "class Purse:\n\tvar size := 3\n\n\nclass Pocket:") | swap("loaded.gd", "BaseScript.new().hit(1)", "BaseScript.Purse.new().size")
    rows += try_edit(h, "a new inner class of a preloaded script", both, [])
    h.check(2, "a changed class is reported in the scripts that depend on it", rows)


def check_project(s):
    h = s.fresh("project", FILES)
    rows = [("the project starts clean", h.tarragon("check")[0] == 0)]
    rows += try_edit(h, "a class that is renamed", swap("part.gd", "class_name Part", "class_name Piece"), ["base.gd"], at_least=True)
    rows += try_edit(h, "a class whose file goes", {}, ["base.gd"], removed=["part.gd"], at_least=True)
    rows += try_edit(h, "a preloaded script that goes", {}, ["loaded.gd"], removed=["base.gd"], at_least=True)
    rows += try_edit(h, "a class with the name of an inner class", {"badge.gd": "class_name Badge\nextends RefCounted\n"}, ["holder.gd"])
    rows += try_edit(h, "a preloaded resource that gets another script", {"one.tres": FILES["one.tres"].replace("table.gd", "other.gd").replace("rows = 4\n", ""), "other.gd": "extends Resource\n\n@export var columns := 1\n"}, ["rows.gd"], at_least=True)

    project = FILES["project.godot"]
    with_service = project + '\n[autoload]\n\nService="*res://service.gd"\n'
    h.write("asks.gd", "extends RefCounted\n\n\nfunc go() -> int:\n\treturn Service.ring()\n")
    code, data, _ = h.tarragon("sync")
    rows.append(("an autoload that does not exist is an error: %s" % names(listed(data)), code == 1 and names(listed(data)) == ["asks.gd"]))
    h.write("project.godot", with_service)
    code, data, _ = h.tarragon("sync")
    rows.append(("it goes when the autoload is added: %s" % listed(data)[:2], code == 0))
    rows += try_edit(h, "an autoload's function", swap("service.gd", "ring()", "ring(times: int)"), ["asks.gd"])
    rows += try_edit(h, "an autoload that is removed", {"project.godot": project}, ["asks.gd"])
    strict = with_service + "\n[debug]\n\ngdscript/warnings/untyped_declaration=2\n"
    rows += try_edit(h, "a warning that becomes an error", {"project.godot": strict}, ["base.gd"], at_least=True)
    h.check(3, "changes to classes, files and settings reach the scripts they affect", rows)


def check_counts(s):
    h = s.fresh("counts", FILES)
    h.tarragon("sync")
    total = checks_run(h)
    scripts = sum(1 for _, _, found in os.walk(h.project) for name in found if name.endswith(".gd"))
    rows = [("the first sync checks each of the %d scripts once: %d" % (scripts, total), total == scripts)]

    def cost(edits):
        start = checks_run(h)
        for name, text in edits.items():
            h.write(name, text)
        code, _, _ = h.tarragon("sync")
        return checks_run(h) - start, code

    count, code = cost(swap("base.gd", "return amount", "return amount + 1 - 1"))
    rows.append(("a change inside a function checks that script alone: %d" % count, (count, code) == (1, 0)))
    count, code = cost({"base.gd": "# A comment.\n" + BASE})
    rows.append(("so do a comment and moved lines: %d" % count, (count, code) == (1, 0)))
    count, code = cost(swap("alone.gd", "go() -> int", "go(more: int) -> int"))
    rows.append(("a script nobody uses is checked alone: %d" % count, (count, code) == (1, 0)))
    count, code = cost(swap("part.gd", "weigh(count: int)", "weigh(count: int, twice := false)"))
    # part.gd, base.gd and through.gd use Part. Others only pass a Base around.
    rows.append(("a visible change does not reach the scripts that cannot see it: %d of %d" % (count, scripts), 3 <= count <= 14 and code == 0))
    # A change that no file event told the owner about.
    h.write("base.gd", BASE.replace("hit(amount: int)", "hit(amount: int, kind: String)"))
    code, data, _ = h.tarragon("sync", "--full")
    rows.append(("a full sync finds it too: %s" % names(listed(data)), code == 1 and names(listed(data)) == ["caller.gd", "grandchild.gd", "loaded.gd"]))
    h.check(4, "only the scripts that can see a change are checked again", rows)


CHECKS = [(1, check_members), (2, check_classes), (3, check_project), (4, check_counts)]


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
    work = tempfile.mkdtemp(prefix="tarragon-check-")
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
