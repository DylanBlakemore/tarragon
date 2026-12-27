/**************************************************************************/
/*  tarragon_owner_tools.cpp                                              */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// The owner methods offered to MCP clients as tools, with the text a model
// reads to decide when to call them. An owner method becomes a tool by being
// listed in _register_tools(); the tarragon client reaches the same methods by name.

#include "tarragon_owner.h"

#include "core/config/engine.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "editor/doc/doc_tools.h"
#include "editor/doc/editor_help.h"

static Dictionary _property(const String &p_type, const String &p_description) {
	Dictionary property;
	property["type"] = p_type;
	property["description"] = p_description;
	return property;
}

static Dictionary _string_list(const String &p_description) {
	Dictionary items;
	items["type"] = "string";
	Dictionary property = _property("array", p_description);
	property["items"] = items;
	return property;
}

static Dictionary _schema(const Dictionary &p_properties, const PackedStringArray &p_required = PackedStringArray()) {
	Dictionary schema;
	schema["type"] = "object";
	schema["properties"] = p_properties;
	if (!p_required.is_empty()) {
		Array required;
		for (const String &name : p_required) {
			required.push_back(name);
		}
		schema["required"] = required;
	}
	schema["additionalProperties"] = false;
	return schema;
}

void TarragonOwner::_register_tools() {
	server.set_identity("tarragon", Engine::get_singleton()->get_version_info().get("string", ""),
			"This server is the Godot engine process that owns this project. Several clients can use it at once and they share one engine. "
			"The files on disk are the source of truth: edit scripts, scenes, resources and project.godot with your own file tools, then call tarragon_sync. "
			"tarragon_sync imports new and changed assets, registers class_name classes, reloads what the engine has loaded, and returns script and import errors with file, line and column. "
			"It also loads each changed scene and resource and reports, as errors of kind \"loss\", data in the file that the engine would silently drop: a property the class does not have, a change to a node that no longer exists, a reference to a missing file. "
			"tarragon_sync never rewrites a project file. tarragon_format rewrites scenes and resources in the engine's own form. "
			"Move, copy, delete and rename with tarragon_move, tarragon_copy, tarragon_remove and tarragon_rename instead of a shell: they keep UIDs and rewrite every reference. "
			"A move made in a shell or by git is noticed by tarragon_sync, which reports the references it broke; tarragon_doctor with fix repairs them. "
			"No editor window needs focus and no restart is needed after an edit. "
			"If the engine crashes it is started again by itself and a sync or read is sent to the new process. A file that crashed it is skipped and reported as an error of kind \"crash\" until the file changes. While a result has a \"recovery\" member, the engine crashes on a normal start with this project and runs without tool scripts, plugins and extensions: fix the cause named there first. "
			"Look at and change game data across many resources or scenes with tarragon_table and tarragon_table_set, and import options with tarragon_import and tarragon_import_set. tarragon_ui shows the user a page for the same. "
			"Run the game with tarragon_run and tests with tarragon_test: neither shows a window or takes focus, and several clients can run at once. Paths are res:// paths. Call tarragon_class_info for the API of an engine class in this exact engine build before guessing a method name.");

	{
		Dictionary properties;
		properties["full"] = _property("boolean", "Scan the whole project by timestamp even when the file watcher reports nothing. Use after a git checkout or when a change seems to have been missed.");
		properties["warnings"] = _property("boolean", "Include script warnings in the result. Errors are always included.");
		properties["since"] = _property("integer", "A cursor from an earlier result. The report then covers everything after that point. Without it the report starts where the previous sync ended.");
		properties["timeout_ms"] = _property("integer", "How long to wait for imports to finish. Default 600000.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_sync";
		tool.title = "Sync project files into the engine";
		tool.description = "Bring the engine up to date with the project files on disk and report what changed. "
						   "Call it after you create, edit, move or delete project files and before you run, inspect or test anything. "
						   "Returns: changed and removed paths, imported files, classes added and removed, and errors (script parse and type errors, failed imports, scenes and resources that do not load or that hold data the engine drops) each with path and message, and line and column where there is one. "
						   "\"unformatted\" lists changed scenes and resources that are valid and that the engine would write differently. "
						   "\"restart_needed\" lists changed editor plugins and native libraries that this process cannot take up, and \"restart\" says when it will; a headless owner restarts by itself when nothing runs, and lists them under \"restarted_for\". "
						   "\"ok\" is false when the project has errors. It validates the scripts that changed, the scripts that use something that changed in them, and the ones that already had errors. The scripts that use one that does not parse wait until it does, and \"users_not_checked\" of its error counts them. A scene broken by a change to a script shows up in tarragon_check.";
		tool.input_schema = _schema(properties);
		tool.method = "sync";
		server.add_tool(tool);

		properties.erase("since");
		properties["full"] = _property("boolean", "Check every file again. Without it a file that was checked before is looked at again when it, or something it uses, has changed.");
		properties["retry"] = _property("boolean", "Also try the files again that were skipped because they crashed the engine.");
		properties["staged"] = _property("boolean", "Check what is staged in git, in place of the files on disk: scripts, shaders, and references to files that are not staged. \"errors\" has what this change breaks, \"other_errors\" what was broken before it.");
		properties["commit"] = _property("string", "The same for a commit: a hash, a branch or HEAD.");
		tool.name = "tarragon_check";
		tool.title = "Check every script";
		tool.description = "Sync, then validate every script and load every scene and resource in the project. Use it before you call work done, and after a change to a class, signal, node or property that scenes and resources use. "
						   "Returns the same report as tarragon_sync with the errors of the whole project. The first one in a large project takes minutes, later ones look only at what changed since.";
		tool.input_schema = _schema(properties);
		tool.method = "check";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["paths"] = _string_list("res:// paths of .tscn and .tres files, or of folders. The whole project when omitted.");
		properties["check"] = _property("boolean", "Only report which files would change. Nothing is written.");
		properties["timeout_ms"] = _property("integer", "How long to wait for the sync that runs first. Default 600000.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_format";
		tool.title = "Rewrite scenes and resources in the engine's form";
		tool.description = "Sync, then rewrite .tscn and .tres files as the engine itself would save them: its property order, its defaults left out, ids and uids filled in. "
						   "Use it on scenes and resources you wrote by hand, so that a later save from the editor changes nothing else. "
						   "A file that holds data the engine would drop is left untouched and listed in \"skipped\" with the problems in \"errors\". So is a file with comment lines, which the engine cannot write back. "
						   "Read a file again after formatting it before you edit it further.";
		tool.input_schema = _schema(properties);
		tool.method = "fmt";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["path"] = _property("string", "res:// path of a file or a folder.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_refs";
		tool.title = "Who refers to a file";
		tool.description = "Every place in the project that refers to a file, or to anything under a folder: ext_resource lines of scenes and resources, preload and load calls, extends, shader includes, path strings in scripts and properties, uid:// references, project.godot, export presets. "
						   "Each has the referring file, the line, the kind and the text as written. For a file it also returns \"uses\": what the file itself refers to and whether each target exists. "
						   "Use it before you move or delete something, and to find what loads a scene or script. Paths built at run time are marked \"dynamic\".";
		tool.input_schema = _schema(properties, { "path" });
		tool.method = "refs";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		Dictionary from = _string_list("res:// paths of the files or folders to move. With more than one, \"to\" is the folder they go into.");
		properties["from"] = from;
		properties["to"] = _property("string", "The new res:// path. When it is an existing folder the source is moved into it.");
		properties["dry_run"] = _property("boolean", "Report what would be moved and rewritten. Nothing is written.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_move";
		tool.title = "Move or rename files and folders";
		tool.description = "Move or rename files and folders and keep the project working. The .import and .uid files follow, so UIDs and import settings stay. "
						   "Every reference by path is rewritten: ext_resource lines, preload and load, extends, shader includes, path strings in scripts and in scene and resource properties, autoloads, the main scene, plugin and translation lists, export presets. Relative paths are respelled. "
						   "\"rewritten\" lists each edit by file and line. \"unverified\" lists paths put together at run time that could not be followed. \"mentions\" lists documentation files that name the old path and were left alone. "
						   "The answer carries the errors of the project after the move. Use this instead of moving files with a shell or with git mv.";
		tool.input_schema = _schema(properties, { "from", "to" });
		tool.method = "mv";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["from"] = _property("string", "res:// path of the file or folder to copy.");
		properties["to"] = _property("string", "res:// path of the copy. When it is an existing folder the copy goes into it.");
		properties["dry_run"] = _property("boolean", "Report what would be copied. Nothing is written.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_copy";
		tool.title = "Copy a file or folder";
		tool.description = "Copy a file or a folder. Every copy gets a UID of its own, which a plain file copy does not do: two files with one UID make references by uid reach the wrong one. "
						   "Imported assets keep their import settings. In a copied folder, references between the copied files lead to the copies; references to files outside stay as they are.";
		tool.input_schema = _schema(properties, { "from", "to" });
		tool.method = "cp";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["paths"] = _string_list("res:// paths of the files and folders to delete.");
		properties["force"] = _property("boolean", "Delete even when something still refers to the files. The references left dangling are returned.");
		properties["permanent"] = _property("boolean", "Delete outright. By default the files go to the system trash.");
		properties["dry_run"] = _property("boolean", "Report what would be deleted and who refers to it. Nothing is written.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_remove";
		tool.title = "Delete files and folders";
		tool.description = "Delete files and folders together with their .import and .uid files. "
						   "When anything outside still refers to them, nothing is deleted and \"referrers\" lists each reference with file and line; fix those or pass force. "
						   "Entries for the deleted files in the autoload, plugin and translation lists of project.godot and in export presets are removed with them and listed in \"cleaned\".";
		tool.input_schema = _schema(properties, { "paths" });
		tool.method = "rm";
		server.add_tool(tool);
	}

	{
		Dictionary kind = _property("string", "What is renamed.");
		Array kinds;
		for (const char *name : { "class", "property", "signal", "method", "autoload", "action", "group", "node" }) {
			kinds.push_back(name);
		}
		kind["enum"] = kinds;
		Dictionary properties;
		properties["kind"] = kind;
		properties["from"] = _property("string", "The current name. A class_name, autoload, input action or group by its name. A member as Class.member, or res://script.gd:member for a script with no class_name. A node as its path from the scene root, such as Body/Sprite.");
		properties["to"] = _property("string", "The new name, without class or path.");
		properties["scene"] = _property("string", "For a node: the res:// path of the scene that defines it.");
		properties["dry_run"] = _property("boolean", "Report what would be rewritten. Nothing is written.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_rename";
		tool.title = "Rename a symbol across the project";
		tool.description = "Rename a class, a property, signal or method of a script class, an autoload, an input action, a group or a node, and rewrite what refers to it across scripts, scenes, resources and project.godot. "
						   "A member is rewritten where the engine's own analysis resolves a use to that class or a class that extends it, and in scenes and resources: property values on nodes and resources with that script, [connection] signals and methods. "
						   "A node rename covers the scene, the paths of its children, connections, NodePath properties, animation tracks, $Path and get_node in attached scripts, and scenes that instance or inherit the scene. "
						   "\"unresolved\" lists uses that could not be decided, such as a member read from an untyped value or a name inside a string. They are left as they are: read them and fix the ones that apply. "
						   "The answer carries the errors of the project after the rename.";
		tool.input_schema = _schema(properties, { "kind", "from", "to" });
		tool.method = "rename";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["fix"] = _property("boolean", "Repair the findings marked fixable. Without it nothing is written.");
		properties["paths"] = _string_list("Only findings in these res:// files or folders. The whole project when omitted.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_doctor";
		tool.title = "Find and repair broken references";
		tool.description = "Check every reference and identity in the project. Findings: a path that names no file (dangling_path), an ext_resource whose path is out of date while its uid still finds the file (stale_path), a uid that belongs to a different file than the path next to it (uid_mismatch) or to none (unknown_uid, dangling_uid), two files with the same uid (duplicate_uid), .import and .uid files whose file is gone (orphan_sidecar), duplicate ids inside a scene or resource (duplicate_id), and input actions used in scripts that are not defined (unknown_action). "
						   "Each has file, line, severity and whether it is fixable. With fix, the fixable ones are repaired: paths are brought up to date from the uid or from a move the engine saw, uids are brought in line with paths, a duplicate uid is replaced with a new one. "
						   "Run it after files were moved, copied or merged outside the engine. \"ok\" is false while errors remain.";
		tool.input_schema = _schema(properties);
		tool.method = "doctor";
		server.add_tool(tool);
	}

	{
		TarragonServer::Tool tool;
		tool.name = "tarragon_status";
		tool.title = "Engine status";
		tool.description = "What the engine process is doing: whether it is ready, scanning or importing, how many files and classes it knows, how many scripts have errors, and whether it is a headless owner or an editor window. \"memory\" shows what is free and what the live runs of all projects use and are expected to. Answers at once even during a long import.";
		tool.input_schema = _schema(Dictionary());
		tool.method = "status";
		tool.read_only = true;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["path"] = _property("string", "res:// path of a resource: .tres, .res, .tscn, .gd, .gdshader, or an imported asset such as a .png.");
		properties["properties"] = _string_list("Only these properties. All stored properties when omitted.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_read_resource";
		tool.title = "Read a resource as the engine has it";
		tool.description = "Load a resource in the engine and return its class and stored property values as the engine sees them, after import and after defaults are applied. "
						   "For a script it also returns the source, whether it compiled, and its constants. Use it to confirm that an edit took effect or to read values a file leaves at their defaults. "
						   "Call tarragon_sync first if you have just written the file.";
		tool.input_schema = _schema(properties, { "path" });
		tool.method = "resource.read";
		tool.read_only = true;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["path"] = _property("string", "res:// path of a file.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_stat";
		tool.title = "What the engine knows about a file";
		tool.description = "Whether the engine's file index knows a file, its resource type, its UID, whether its import is valid, the class_name it declares, and whether it is loaded.";
		tool.input_schema = _schema(properties, { "path" });
		tool.method = "fs.stat";
		tool.read_only = true;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["class"] = _property("string", "Class name, for example Node3D, AnimationTree, Vector2 or @GDScript.");
		properties["member"] = _property("string", "Only members whose name contains this text. Use it to look up one method or property.");
		properties["inherited"] = _property("boolean", "Also list members of the base classes. Default false.");
		properties["descriptions"] = _property("boolean", "Include the documentation text of each member. Default true. Pass false for a compact list of signatures.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_class_info";
		tool.title = "API of an engine class";
		tool.description = "The documented API of a class in this exact engine build: base classes, methods with full signatures, properties with types and defaults, signals, constants and enums. "
						   "Use it before you call a method you are unsure of. An unknown name returns the closest class names.";
		tool.input_schema = _schema(properties, { "class" });
		tool.method = "class.info";
		tool.read_only = true;
		server.add_tool(tool);
	}

	/* Stage 4: runs, gyms and tests */

	const String events_text = "Input events on a timeline. Each is an object with a time (\"at\": a physics tick counted from the start of the run, or \"t\": seconds of game time) and one of: "
							   "\"tap\": an input action pressed for one tick; \"hold\": an action, with \"for\": ticks; \"action\" with \"pressed\" and optional \"strength\"; "
							   "\"key\": a key name such as \"Space\" or \"A\", with \"pressed\" or \"for\"; \"mouse_button\": 1 left, 2 right, 3 middle, with \"position\": [x, y] and \"pressed\" or \"for\"; "
							   "\"mouse_motion\": [x, y] in viewport pixels.";
	{
		Dictionary int_list;
		int_list["type"] = "array";
		int_list["description"] = "Physics ticks at which to save a PNG of the viewport.";
		Dictionary int_item;
		int_item["type"] = "integer";
		int_list["items"] = int_item;

		Dictionary leak_marks = int_list.duplicate();
		leak_marks["description"] = "Ticks at which to compare the objects alive in one play, for a scene that should not grow while it runs. The objects that became more come back under \"leaks\".";

		Dictionary event_list;
		event_list["type"] = "array";
		event_list["description"] = events_text;
		Dictionary event_item;
		event_item["type"] = "object";
		event_list["items"] = event_item;

		Dictionary properties;
		properties["target"] = _property("string", "What to run: a scene (res://x.tscn), a script that extends SceneTree or MainLoop (res://x.gd), a gym file (res://x.tres of class TarragonGym) or a gym's id, which is its file name without the extension.");
		properties["set"] = _property("object", "Properties to set on the scene's root node before its first tick, by name. A value is a GDScript literal as text (\"3\", \"Vector2(4, 0)\", \"\\\"fire\\\"\"); a res:// path for a property that holds a resource is loaded. \"Child/Path:property\" sets a property of a node below the root. For a gym, these are added to its overrides.");
		properties["frames"] = _property("integer", "Stop after this many physics ticks.");
		properties["seconds"] = _property("number", "Stop after this much game time. Game time is ticks, so a run finishes much faster than the wall clock.");
		properties["until"] = _property("string", "Stop when this expression is true. It is evaluated on the scene's root node each tick, with frame, time, tree and root available, for example \"enemies_left == 0\" or \"frame > 120 and $Player.health < 50\".");
		properties["start_when"] = _property("string", "Tick 0 of the timeline, the captures and the stop conditions is the first tick on which this expression is true. Use it to skip a loading screen.");
		properties["timeout"] = _property("number", "Wall-clock seconds after which the run is ended with reason \"timeout\". Default 120, or 600 for a detached run.");
		properties["seed"] = _property("integer", "Seed of the global random number generator. The same seed, timeline and code give the same run.");
		properties["capture"] = int_list;
		properties["film"] = _property("string", "Film a stretch of the run, as \"from-to/every\" in ticks: \"40-160/4\" is every 4th tick from 40 to 160. The result is a contact sheet, one PNG that holds the frames in order with the tick on each. This is the cheap way to see movement: the frames are scaled down on the graphics card and one file is read instead of thirty. At most 300 frames.");
		properties["film_while"] = _property("string", "Film from the tick on which this expression becomes true until it is false again. Alone it films every 4th tick.");
		properties["film_label"] = _property("string", "An expression whose value is written on each frame beside the tick, for example \"$Player.state\".");
		properties["film_crop"] = _property("string", "Path of a node below the root. The frames are the area around it at full size instead of the whole window scaled down.");
		properties["film_size"] = _property("string", "Size of one frame, as a width or WIDTHxHEIGHT. Default 400 wide.");
		properties["video"] = _property("boolean", "Also save the film as an animated WebP, which a browser plays. Default false.");
		properties["draw"] = _property("string", "\"filmed\" draws only the ticks that are filmed or captured, which is faster. Effects that build up over drawn frames then look different. Default \"all\".");
		properties["play"] = _property("string", "A script with a method play(play: TarragonPlay) that drives the scene: it awaits ticks and conditions, sends input, clicks, films and checks. The run ends when it returns, with reason \"played\". tarragon_class_info has the API of TarragonPlay.");
		properties["record"] = _property("string", "Write the input that arrives during the run to this JSON file, with the seed and the checkpoint values. With show, that is what a person plays.");
		properties["checkpoints"] = _string_list("Expressions to read every checkpoint_every ticks, for a recording. A replay reads them again and reports the first tick on which one differs.");
		properties["checkpoint_every"] = _property("integer", "Ticks between checkpoints. Default 30.");
		properties["replay"] = _property("string", "A file written by record. The run gets its input, seed, resolution and length, and \"replay\" in the result says whether the checkpoints were the same.");
		properties["capture_every"] = _property("integer", "Also save a PNG every this many ticks.");
		properties["capture_end"] = _property("boolean", "Save a PNG when the run ends. Default true.");
		properties["input"] = event_list;
		properties["report"] = _property("object", "Values to read when the run ends: a name for each, with the expression that gives it, evaluated like \"until\". They come back under \"report\".");
		properties["expect"] = _property("object", "Checks made when the run ends: a name for each, with an expression that must be true. The ones that are not come back under \"failed\", and \"ok\" is false.");
		properties["resolution"] = _property("string", "Window size as \"WIDTHxHEIGHT\". The project's own size when omitted.");
		properties["args"] = _string_list("Arguments for the game, as it reads them with OS.get_cmdline_user_args().");
		Dictionary as_exported;
		as_exported["type"] = Array({ "boolean", "string" });
		as_exported["description"] = "true, or the name of an export preset: the run finds the project as an exported game does. res:// cannot be written, folders list the names an export has (x.tres.remap, x.png.import), files the preset leaves out are missing, and OS.has_feature(\"editor\") is false. true takes the first runnable preset of this system. Use it for code that lists folders, saves files or checks features. Third-party export plugins are not consulted; tarragon_export builds the game itself.";
		properties["as_exported"] = as_exported;
		properties["show"] = _property("boolean", "Show the window and run in real time. Default false: the window is never shown, takes no focus, and the game runs as fast as it can at a fixed step.");
		properties["real_user_dir"] = _property("boolean", "Let the run read and write the project's real user:// folder. Default false: each run gets an empty user:// of its own, so it cannot touch saved games.");
		properties["memory_mb"] = _property("integer", "Memory in MB to reserve for this run in place of the most its target used before (peak_memory_mb in the result). A run starts once that much is free and not expected by other runs.");
		properties["leaks"] = _property("boolean", "Look for leaks: play the scene three times in one process, free it after each, and compare what is alive. \"leaks.grew\" in the result names the objects that became more every time, by class, script and scene file, with the variable, signal or script that keeps them, or the circle they form. Finding any makes \"ok\" false. \"left_at_exit\" lists what was never freed. Give frames, until or play so that each time does what you suspect.");
		properties["leak_passes"] = _property("integer", "Play the scene this many times for \"leaks\", 3 to 50. Default 3.");
		properties["leak_marks"] = leak_marks;
		properties["detach"] = _property("boolean", "Return at once with the run's id instead of waiting for it to end. Drive it with tarragon_run_input, tarragon_run_eval and tarragon_run_capture and end it with tarragon_run_stop. A detached run keeps real time, like a played game.");
		properties["realtime"] = _property("boolean", "Keep real time instead of stepping as fast as the machine goes. Default: true for a detached run, false otherwise. Exact tick numbers for input hold only when this is false.");
		properties["client"] = _property("string", "A name for the owner of this run. Defaults to this connection. Another owner's run is not stopped, restarted or sent input without force.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_run";
		tool.title = "Run a scene, a script or a gym";
		tool.description = "Sync, then run the game from a scene, a script or a gym in a process of its own and return what happened. "
						   "The window is never shown and takes no focus; the game runs at a fixed step as fast as the machine allows, and any number of clients may run at once (a few run together, the rest queue). "
						   "Returns: \"ok\", \"reason\" (frames, until, played, quit, stopped, timeout, crashed), ticks, the errors the game logged each with file, line, backtrace and a count, the paths of the PNG captures, \"report\" values and \"failed\" expectations, and the end of the log. "
						   "\"ok\" is true when the run ended as asked, logged no error and no expectation failed. "
						   "Without frames, seconds or until, a scene runs for one second of game time; a script runs until it quits. "
						   "The run uses an empty user:// of its own. Files changed while a run is live are reloaded into it by the next tarragon_sync: scripts keep their state, and resources are replaced in place.";
		tool.input_schema = _schema(properties, { "target" });
		tool.method = "run";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["all"] = _property("boolean", "Include runs that are over. Default false.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_run_list";
		tool.title = "List runs";
		tool.description = "The runs this engine process knows: id, state (queued, running, done), who owns each, its target, tick and error count.";
		tool.input_schema = _schema(properties);
		tool.method = "run.list";
		tool.read_only = true;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["id"] = _property("string", "The run's id.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_run_status";
		tool.title = "Status or result of a run";
		tool.description = "Where a run is: its state, tick and error count while it runs, and its full result once it is over.";
		tool.input_schema = _schema(properties, { "id" });
		tool.method = "run.status";
		tool.read_only = true;
		server.add_tool(tool);

		properties["wait_ms"] = _property("integer", "How long to wait. Without it the wait lasts until the run ends.");
		tool.name = "tarragon_run_wait";
		tool.title = "Wait for a run to end";
		tool.description = "Wait for a detached run to end and return its result, as tarragon_run returns it.";
		tool.input_schema = _schema(properties, { "id" });
		tool.method = "run.wait";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["id"] = _property("string", "The run's id.");
		properties["force"] = _property("boolean", "Act on a run that another client owns.");
		properties["client"] = _property("string", "The owner name this request comes from. Defaults to this connection.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_run_stop";
		tool.title = "Stop a run";
		tool.description = "End a run and return its result. The game is asked to stop and writes its result; a game that does not answer is ended after three seconds.";
		tool.input_schema = _schema(properties, { "id" });
		tool.method = "run.stop";
		tool.idempotent = false;
		server.add_tool(tool);

		tool.name = "tarragon_run_restart";
		tool.title = "Restart a run's scene";
		tool.description = "Reload the scene of a live run in the same process, with the run's overrides applied again and its timeline at tick 0. Much faster than a new run, since the project's autoloads stay up.";
		tool.input_schema = _schema(properties, { "id" });
		tool.method = "run.restart";
		server.add_tool(tool);

		Dictionary event_list;
		event_list["type"] = "array";
		event_list["description"] = events_text + " Here \"at\" counts from the tick on which the events arrive; without a time an event happens on the next tick.";
		Dictionary event_item;
		event_item["type"] = "object";
		event_list["items"] = event_item;
		properties["events"] = event_list;
		tool.name = "tarragon_run_input";
		tool.title = "Send input to a run";
		tool.description = "Send input events to a live run. They go through the engine's Input singleton, so actions, _input callbacks and UI controls all see them. Returns the tick at which the first one is applied.";
		tool.input_schema = _schema(properties, { "id", "events" });
		tool.method = "run.input";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["id"] = _property("string", "The run's id.");
		properties["name"] = _property("string", "A name for the file. The tick number when omitted.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_run_capture";
		tool.title = "Capture a frame of a run";
		tool.description = "Save a PNG of what a live run draws now and return its path and tick. Read the file to look at it.";
		tool.input_schema = _schema(properties, { "id" });
		tool.method = "run.capture";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["id"] = _property("string", "The run's id.");
		properties["reset"] = _property("boolean", "Forget the mark and take a new one.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_run_leaks";
		tool.title = "What became more in a live run";
		tool.description = "The first request takes a mark of the objects alive in a live run. Every later one compares with it: which classes, scripts and scenes have more objects now, how many, and which variable, signal or script keeps them. To find leaks without a live run, use tarragon_run with leaks.";
		tool.input_schema = _schema(properties, { "id" });
		tool.method = "run.leaks";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["id"] = _property("string", "The run's id.");
		properties["expression"] = _property("string", "An expression evaluated on the scene's root node, with frame, time, tree and root available. It may read state and call methods, for example \"$Player.position\" or \"get_tree().get_node_count()\".");

		TarragonServer::Tool tool;
		tool.name = "tarragon_run_eval";
		tool.title = "Evaluate an expression in a run";
		tool.description = "Evaluate an expression inside a live run and return its value. An expression that calls a method can change the game's state.";
		tool.input_schema = _schema(properties, { "id", "expression" });
		tool.method = "run.eval";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	{
		TarragonServer::Tool tool;
		tool.name = "tarragon_play_verbs";
		tool.title = "List the verbs of the game";
		tool.description = "The project's own commands for driving the game (start a floor, spawn an enemy, give an item), with arguments and descriptions. They are the public methods of the script that extends TarragonPlayDriver and is named by the setting tarragon/play/driver. "
						   "Call one with tarragon_play_call, or as play.game.<verb>() from a play script or a test.";
		tool.input_schema = _schema(Dictionary());
		tool.method = "play.verbs";
		tool.read_only = true;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["id"] = _property("string", "The run's id.");
		properties["verb"] = _property("string", "The verb's name.");
		properties["args"] = _property("object", "Arguments by name.");
		properties["timeout"] = _property("number", "Seconds to wait for it. Default 60.");
		properties["force"] = _property("boolean", "Act on a run that another client owns.");
		properties["client"] = _property("string", "The owner name this request comes from. Defaults to this connection.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_play_call";
		tool.title = "Call a verb of the game in a run";
		tool.description = "Call one of the game's verbs inside a live run (tarragon_run with detach) and wait until it is done, awaits included. Returns its value and the tick.";
		tool.input_schema = _schema(properties, { "id", "verb" });
		tool.method = "run.play";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["a"] = _property("string", "The run to compare against: its id, or a folder of PNG files such as a kept reference.");
		properties["b"] = _property("string", "The run to check: its id or a folder.");
		properties["tolerance"] = _property("integer", "How far a colour channel may be off, of 255, before a pixel counts as changed. Default 2.");
		properties["share"] = _property("number", "The share of changed pixels a picture may have and still be the same. Default 0.00005.");
		properties["out"] = _property("string", "Folder for the difference pictures. Default: one under .godot/tarragon.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_diff";
		tool.title = "Compare the pictures of two runs";
		tool.description = "Compare the captures and contact sheets of two runs by file name. For each: whether they are the same, how many pixels changed, the area they are in, and a difference picture with the changed pixels in red.";
		tool.input_schema = _schema(properties, { "a", "b" });
		tool.method = "diff";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	for (const bool anim : { true, false }) {
		Dictionary properties;
		if (anim) {
			properties["target"] = _property("string", "The scene (.tscn), model (.glb, .gltf, .fbx, .blend) or SpriteFrames whose animations to draw, as a res:// path.");
			properties["animations"] = _string_list("Names of the animations to draw. Without it every animation gets a row, which is the way to see what a model has.");
			properties["clips"] = _property("string", "A file with other animations to play on the target: an AnimationLibrary, an Animation, or a scene or model that has some. Use it when a project keeps its clips apart from its models.");
			properties["frames"] = _property("integer", "Pictures for each animation, spread evenly. Default 12 for one animation and 8 for several. Sprites show each of their frames.");
			properties["from"] = _property("number", "Start this many seconds into the animation.");
			properties["to"] = _property("number", "End this many seconds into the animation.");
			properties["video"] = _property("boolean", "Also save one animation as an animated WebP at 30 frames a second, for a person to watch. Default false.");
		} else {
			properties["targets"] = _string_list("Scenes, models, meshes, materials or textures to draw, as res:// paths. A folder stands for the scenes and models directly in it. Several share one sheet with their names.");
			properties["at"] = _property("number", "Seconds to play before the picture is taken. Default 0, or 1 for a scene with particles.");
		}
		properties["views"] = _string_list("From where to look at a 3D scene: corner (the default), front (the side that faces +Z, as imported characters do), back, side (from +X), other_side, top, or two angles in degrees as \"YAW:PITCH\". Up to four, each in a row or column of its own.");
		properties["node"] = _property("string", "Draw only this node of the scene, by its path from the root.");
		properties["size"] = _property("string", "Pixels of the longer side of one picture, or \"WIDTHxHEIGHT\".");
		properties["scripts"] = _property("boolean", "Run the scene's scripts. Default false: only tool scripts run, as in the editor. A scene that builds itself in _ready needs this, or tarragon_run.");
		properties["out"] = _property("string", "Folder for the pictures. Default: a new one under .godot/tarragon/renders, where the last 40 are kept.");
		properties["timeout"] = _property("number", "Seconds for the whole request. Default 180.");

		TarragonServer::Tool tool;
		tool.name = anim ? "tarragon_render_anim" : "tarragon_render_scene";
		tool.title = anim ? "Draw animations as a contact sheet" : "Draw scenes and models";
		tool.description = String(anim ? "Sync, then draw an animation as a contact sheet: one PNG with the poses in order and the time on each. The camera holds still and is fitted to all poses, so movement shows. "
									   : "Sync, then draw a picture of a scene, model, mesh, material or texture, or one sheet of several. A scene with a camera is seen through it unless views or node is given. Otherwise the camera is fitted to the scene. ") +
				"Works on files directly: nothing has to be opened or written, and no window shows. The process that draws stays up, so the first call takes some seconds and the next ones a fraction of one. "
				"Returns \"sheets\", the paths of the PNG files to read, and for each scene its size in units and the spacing of the floor grid. " +
				(anim ? "\"animations\" lists all the scene has with their lengths. \"missing\" names tracks that find no node, bone or property in the scene, the usual reason for a model that does not move." : "\"errors\" lists what the engine logged meanwhile.");
		tool.input_schema = _schema(properties, { anim ? "target" : "targets" });
		tool.method = anim ? "render.anim" : "render.scene";
		server.add_tool(tool);
	}

	/* Tables and import settings */

	const String where_text = "An expression over the columns, for example \"tier >= 2 and not flying\", \"combat.max_range > 10\" or \"title.begins_with('Big')\". name, path, id and type stand for the row's own. Rows that lack a column do not match.";
	const String columns_text = "Columns to show. A dot follows a reference into the file it leads to: \"combat.max_range\", also through a uid:// or res:// text and to a node of a scene with \"$Body/Arm.position\". Default: every property that at least one row sets.";
	Dictionary cell_edit = _property("object", "A cell and its new value.");
	{
		Dictionary cell;
		cell["row"] = _property("string", "The row's id.");
		cell["column"] = _property("string", "The column.");
		cell["value"] = Dictionary();
		cell["was"] = Dictionary();
		cell["reset"] = _property("boolean", "Back to the default, instead of a value.");
		cell_edit["properties"] = cell;
	}
	Dictionary cell_edits = _property("array", "Single cells: {\"row\", \"column\", \"value\"}. With \"was\", the value you read, the request is refused when the cell has another one by now.");
	cell_edits["items"] = cell_edit;
	const String values_text = "The same value for every row, by column. JSON values, or text in the engine's notation: 5, true, \"Fire, Ice\" for flags, \"Elite\" for an enum, \"Color(1, 0, 0, 1)\", [1, 2] for a vector, \"res://x.tres\" for a resource, null for none.";
	const String formulas_text = "An expression for each row, by column: {\"hp\": \"hp * 1.2\"}. The result is stepped as the property's range asks.";
	auto add_common = [&](Dictionary &r_properties, bool p_edit) {
		r_properties["where"] = _property("string", where_text);
		if (p_edit) {
			r_properties["set"] = _property("object", values_text);
			r_properties["expr"] = _property("object", formulas_text);
			r_properties["reset"] = _string_list("Columns to set back to their default.");
			r_properties["edits"] = cell_edits;
			r_properties["dry_run"] = _property("boolean", "Check and list the changes, and write nothing.");
			r_properties["any_range"] = _property("boolean", "Allow numbers outside the property's range and enum.");
			r_properties["undo"] = _property("string", "Take back an earlier edit, by the \"undo\" id its answer had. Files that changed since are not touched. Give nothing else with it.");
		} else {
			r_properties["columns"] = _string_list(columns_text);
			r_properties["sort"] = _property("string", "Column to sort by. A \"-\" in front sorts downwards.");
			r_properties["limit"] = _property("integer", "Rows to return. Default: as many as make a readable answer. \"total\" says how many there are.");
			r_properties["offset"] = _property("integer", "Rows to leave out at the start.");
		}
	};
	{
		Dictionary properties;
		properties["class"] = _property("string", "A class_name, an engine class, or the res:// path of a script. Without it the answer lists the classes that have rows, with counts.");
		properties["in"] = _string_list("Only rows in these folders or files. * and ? are allowed.");
		properties["rows"] = _string_list("These rows, by id, instead of a class.");
		properties["inline"] = _property("boolean", "The resources and nodes inside other files instead of whole files. Without it they are shown when the class has no files of its own.");
		add_common(properties, false);

		TarragonServer::Tool tool;
		tool.name = "tarragon_table";
		tool.title = "Many resources or scenes as one table";
		tool.description = "Sync, then show the resources (.tres) of a class, or the scenes whose root has it, as rows with their exported properties. Use it to compare or look up game data such as enemies, items or sounds, instead of reading the files one by one. "
						   "Values are filled in where a file leaves them at the default: \"at_default\" names those, \"inherited\" those that come from the scene below. \"columns\" gives each one's type, range, unit, default and enum names. \"unset_columns\" are properties at the default in every row. "
						   "A reference shows as the path of its file, and a resource inside a file as path::id, which is also its row id.";
		tool.input_schema = _schema(properties);
		tool.method = "table";
		tool.read_only = true;
		server.add_tool(tool);
	}
	{
		Dictionary properties;
		properties["class"] = _property("string", "The class whose rows to change, as in tarragon_table.");
		properties["in"] = _string_list("Only rows in these folders or files.");
		properties["rows"] = _string_list("These rows, by id, instead of a class.");
		properties["inline"] = _property("boolean", "The resources and nodes inside other files.");
		add_common(properties, true);

		TarragonServer::Tool tool;
		tool.name = "tarragon_table_set";
		tool.title = "Change cells of a table";
		tool.description = "Change properties of many resources or scenes at once. Every value is checked for type, range, enum name and resource class before anything is written, and one bad cell refuses the whole request with a list of \"problems\". "
						   "Only the lines of the changed values change in the files. A value equal to the default is removed, and [ext_resource] lines follow. A column that follows a reference changes the file it leads to; \"also\" names the other rows that share it. "
						   "Returns \"changed\" with old and new values, \"files\", \"undo\" to take it back, and the errors of the project afterwards. Rows whose own class lacks the column stay out and are counted in \"without_column\". Without where, set, expr and reset apply to every row of the class: try dry_run first.";
		tool.input_schema = _schema(properties);
		tool.method = "table.set";
		tool.idempotent = false;
		server.add_tool(tool);
	}
	{
		Dictionary properties;
		properties["paths"] = _string_list("Imported files or folders. * and ? are allowed. Without paths, rows and importer the answer counts the files of each importer and lists its presets.");
		properties["importer"] = _property("string", "Only files with this importer: texture, wav, scene, ...");
		properties["parts"] = _property("string", "Rows are the parts of models instead of files: nodes, meshes, materials or animations, or several with commas. These are the settings of the Advanced Import Settings window.");
		properties["rows"] = _string_list("These rows, by id.");
		add_common(properties, false);

		TarragonServer::Tool tool;
		tool.name = "tarragon_import";
		tool.title = "Import settings as a table";
		tool.description = "Sync, then show the import options of textures, sounds, models and other assets as rows, with the type, names and default of each option. Without columns, the options that differ from the default in at least one row.";
		tool.input_schema = _schema(properties);
		tool.method = "import";
		tool.read_only = true;
		server.add_tool(tool);
	}
	{
		Dictionary properties;
		properties["paths"] = _string_list("Imported files or folders.");
		properties["importer"] = _property("string", "Only files with this importer.");
		properties["parts"] = _property("string", "Change parts of models: nodes, meshes, materials or animations.");
		properties["rows"] = _string_list("These rows, by id.");
		properties["preset"] = _property("string", "Set every option to this preset of the importer first.");
		properties["as"] = _property("string", "Change to this importer first, with its defaults. \"keep\" leaves the file as it is and \"skip\" leaves it out of exports.");
		add_common(properties, true);

		TarragonServer::Tool tool;
		tool.name = "tarragon_import_set";
		tool.title = "Change import settings and import again";
		tool.description = "Change import options of many assets, or of the nodes, meshes, materials and animations inside models, and import them again before the answer. Works like tarragon_table_set: all or nothing, checked first, with dry_run and undo. \"failed_imports\" lists assets that did not import with the new settings.";
		tool.input_schema = _schema(properties);
		tool.method = "import.set";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	/* The page */

	{
		Dictionary properties;
		properties["view"] = _property("string", "tables, imports, pictures, runs or problems. Default tables.");
		properties["class"] = _property("string", "For tables: the class to show.");
		properties["where"] = _property("string", "For tables and imports: the filter to start with.");
		properties["importer"] = _property("string", "For imports: the importer to show.");
		properties["path"] = _property("string", "For pictures: the scene or model to draw. For imports: the folder.");
		properties["animations"] = _property("boolean", "For pictures: draw its animations.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_ui";
		tool.title = "Show the project page to the user";
		tool.description = "Show the user a page where they can look at and edit tables of game data and import settings, see scenes and animations drawn, play sounds, start and stop runs and read the project's errors. Call it when the user wants to see or change such things themselves. For your own work use the other tools.";
		tool.input_schema = _schema(properties);
		tool.method = "ui";
		tool.read_only = true;
		tool.meta = _page_meta(false);
		server.add_tool(tool);
	}
	{
		Dictionary properties;
		properties["path"] = _property("string", "The file.");
		properties["width"] = _property("integer", "Scale a picture down to this width.");
		properties["offset"] = _property("integer", "Where to go on.");
		properties["piece"] = _property("integer", "Bytes in one answer.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_ui_file";
		tool.title = "Picture or sound for the page";
		tool.description = "For the page of tarragon_ui only: a picture or sound as base64.";
		tool.input_schema = _schema(properties, { "path" });
		tool.method = "ui.file";
		tool.read_only = true;
		tool.meta = _page_meta(true);
		server.add_tool(tool);
	}
	_register_page();

	{
		Dictionary properties;
		properties["bakes"] = _string_list("Bakes by id (the file name without the extension) or path. All of them when omitted.");
		properties["list"] = _property("boolean", "Run none, and return each bake with whether it is stale and why.");
		properties["force"] = _property("boolean", "Run them although they are up to date, and write over outputs that something else edited.");
		properties["accept"] = _property("boolean", "Run none, and take the outputs as they are now for up to date.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_bake";
		tool.title = "Run the bakes whose inputs changed";
		tool.description = "Sync, then bring files that are made from other files up to date. A bake is a resource file of class TarragonBake that names inputs, outputs and the script or program that makes them. "
						   "Stale ones run one after another, those whose outputs others need first, and what they write is imported before the next starts. "
						   "tarragon_sync lists stale bakes under \"stale_bakes\" and runs none. Files a script read without naming them count as inputs from then on and come back under \"unnamed_inputs\". "
						   "Returns \"baked\", \"failed\" with the cause, and \"up_to_date\". Commit the .lock file beside each bake with its outputs.";
		tool.input_schema = _schema(properties);
		tool.method = "bake";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["preset"] = _property("string", "Name of the export preset. Default: the first runnable one of this system.");
		properties["path"] = _property("string", "The file to write. Default: the preset's own path, or a folder under .godot/tarragon/exports.");
		properties["release"] = _property("boolean", "A release build. Default false.");
		properties["template"] = _property("string", "An export template to use in place of the installed one.");
		properties["seconds"] = _property("number", "How long the built game runs, at 60 frames a second, to see that it opens. Default 5. 0 does not start it.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_export";
		tool.title = "Export the game and see whether it opens";
		tool.description = "Sync, then build the game with an export preset and start it for a few seconds without a visible window and with an empty user:// folder. "
						   "Returns the path, the exporter's messages, \"opened\", and the errors the game logged. Needs an export template of this engine version. "
						   "To test many scenes or scripts against what an export holds, tarragon_run with as_exported is faster and needs no template.";
		tool.input_schema = _schema(properties);
		tool.method = "export";
		tool.idempotent = false;
		server.add_tool(tool);
	}

	{
		TarragonServer::Tool tool;
		tool.name = "tarragon_gym_list";
		tool.title = "List gyms";
		tool.description = "The gyms of the project. A gym is a resource file of class TarragonGym that names a scene, the property values to start it with, a timeline of input, when to stop, what to capture and what to report. tarragon_run takes a gym's id as its target. "
						   "Returns each gym's id, path, scene, description and the properties it overrides.";
		tool.input_schema = _schema(Dictionary());
		tool.method = "gym.list";
		tool.read_only = true;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["paths"] = _string_list("Test files or folders as res:// paths. Default res://tests. In a folder, test files are .gd files named test_*, *_test, *_cases or *Test.");
		properties["case"] = _property("string", "Only cases whose name contains this text.");
		properties["fresh"] = _property("boolean", "Start a new host process first. Use it when a test left state behind in an autoload.");
		properties["render"] = _property("boolean", "Run in a host with a renderer and a window that is never shown, for tests that read pixels. Default false: the host is headless.");
		properties["timeout"] = _property("number", "Seconds for the whole request. Default 300.");
		properties["case_timeout"] = _property("number", "Seconds one case may take, awaits included. Default 10.");

		TarragonServer::Tool tool;
		tool.name = "tarragon_test";
		tool.title = "Run tests in a warm game process";
		tool.description = "Sync, then run test scripts inside a game process that stays up between calls, so the project's start-up cost is paid once. Changed scripts are reloaded into it first. "
						   "A test file is a script with methods named test_*, each a case, or with one run() method that returns a bool. A case fails when it logs an error (a failed assert, a script error, push_error), returns false, or runs out of time. "
						   "A case that takes one argument is given a TarragonPlay, which awaits ticks and conditions, sends input, clicks buttons, films and checks; what it recorded comes back under \"plays\". "
						   "Cases may await. Optional hooks: before_all, before_each, after_each, after_all. A script that extends Node is added to the tree while its cases run. "
						   "Returns counts, and for each failure the file, case, message, file:line and backtrace. gdUnit4 suites run too, through the project's own addon (5.1 or later), with their hooks, parameters and fuzzers. GUT suites are listed under \"skipped\". "
						   "The host is replaced by itself when project.godot or an autoload script changes.";
		tool.input_schema = _schema(properties);
		tool.method = "test";
		tool.idempotent = false;
		server.add_tool(tool);
	}
}

static String _signature(const DocData::MethodDoc &p_method, bool p_is_signal) {
	String text = (p_is_signal ? "signal " : "func ") + p_method.name + "(";
	for (int i = 0; i < p_method.arguments.size(); i++) {
		const DocData::ArgumentDoc &argument = p_method.arguments[i];
		if (i > 0) {
			text += ", ";
		}
		text += argument.name + ": " + argument.type;
		if (!argument.default_value.is_empty()) {
			text += " = " + argument.default_value;
		}
	}
	if (p_method.qualifiers.contains("vararg")) {
		text += p_method.arguments.is_empty() ? "..." : ", ...";
	}
	text += ")";
	if (!p_is_signal) {
		text += " -> " + (p_method.return_type.is_empty() ? String("void") : p_method.return_type);
	}
	return text;
}

void TarragonOwner::_class_info(const TarragonServer::Request &p_request) {
	const String name = p_request.params.get("class", "");
	const String member = String(p_request.params.get("member", "")).to_lower();
	const bool inherited = p_request.params.get("inherited", false);
	const bool descriptions = p_request.params.get("descriptions", true);

	if (name.is_empty()) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_INVALID_PARAMS, "Missing \"class\" (a class name such as Node3D).", TarragonServer::EXIT_USAGE);
		return;
	}
	DocTools *docs = EditorHelp::get_doc_data();
	if (!docs) {
		server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_REFUSED, "The class documentation is not loaded in this process.", TarragonServer::EXIT_UNAVAILABLE);
		return;
	}

	const DocData::ClassDoc *found = docs->class_list.getptr(name);
	if (!found && ClassDB::class_exists(name)) {
		// The editor documents the classes of extensions some time after it loads them.
		docs->generate(DocTools::GENERATE_FLAG_SKIP_BASIC_TYPES | DocTools::GENERATE_FLAG_EXTENSION_CLASSES_ONLY);
		found = docs->class_list.getptr(name);
	}
	if (!found) {
		// Wrong case is the usual mistake. Otherwise offer the names that contain
		// the text, shortest first.
		Vector<String> similar;
		const String wanted = name.to_lower();
		for (const KeyValue<String, DocData::ClassDoc> &E : docs->class_list) {
			const String candidate = E.key.to_lower();
			if (candidate == wanted) {
				found = &E.value;
				break;
			}
			if (candidate.contains(wanted)) {
				similar.push_back(E.key);
			}
		}
		if (!found) {
			if (ScriptServer::is_global_class(name)) {
				Dictionary result;
				result["name"] = name;
				result["inherits"] = ScriptServer::get_global_class_base(name);
				result["script_path"] = ScriptServer::get_global_class_path(name);
				result["note"] = "A class of this project. Its API is its script; read the file.";
				server.reply(p_request.client, p_request.id, result);
				return;
			}
			struct ByLength {
				bool operator()(const String &p_a, const String &p_b) const {
					return p_a.length() == p_b.length() ? p_a < p_b : p_a.length() < p_b.length();
				}
			};
			similar.sort_custom<ByLength>();
			similar.resize(MIN(similar.size(), 20));
			const String hint = similar.is_empty() ? String("No class name contains that text.") : "Classes with that text in their name: " + String(", ").join(similar) + ".";
			server.reply_error(p_request.client, p_request.id, TarragonServer::RPC_NOT_FOUND, vformat("No class named \"%s\". %s", name, hint), TarragonServer::EXIT_USAGE);
			return;
		}
	}

	Array chain;
	Array methods;
	Array properties;
	Array signals;
	Array constants;

	const DocData::ClassDoc *doc = found;
	while (doc) {
		const bool own = doc == found;
		if (!own) {
			chain.push_back(doc->name);
		}
		if (own || inherited) {
			for (const DocData::MethodDoc &method : doc->methods) {
				if (!member.is_empty() && !method.name.to_lower().contains(member)) {
					continue;
				}
				Dictionary item;
				item["signature"] = _signature(method, false);
				if (!method.qualifiers.is_empty()) {
					item["qualifiers"] = method.qualifiers;
				}
				if (!own) {
					item["from"] = doc->name;
				}
				if (method.is_deprecated) {
					item["deprecated"] = method.deprecated_message.is_empty() ? String("Deprecated.") : method.deprecated_message;
				}
				if (descriptions) {
					item["description"] = method.description.strip_edges();
				}
				methods.push_back(item);
			}
			for (const DocData::PropertyDoc &property : doc->properties) {
				if (!member.is_empty() && !property.name.to_lower().contains(member)) {
					continue;
				}
				Dictionary item;
				item["name"] = property.name;
				item["type"] = property.type;
				if (!property.default_value.is_empty()) {
					item["default"] = property.default_value;
				}
				if (!own) {
					item["from"] = doc->name;
				}
				if (property.is_deprecated) {
					item["deprecated"] = property.deprecated_message.is_empty() ? String("Deprecated.") : property.deprecated_message;
				}
				if (descriptions) {
					item["description"] = property.description.strip_edges();
				}
				properties.push_back(item);
			}
			for (const DocData::MethodDoc &signal : doc->signals) {
				if (!member.is_empty() && !signal.name.to_lower().contains(member)) {
					continue;
				}
				Dictionary item;
				item["signature"] = _signature(signal, true);
				if (!own) {
					item["from"] = doc->name;
				}
				if (descriptions) {
					item["description"] = signal.description.strip_edges();
				}
				signals.push_back(item);
			}
			for (const DocData::ConstantDoc &constant : doc->constants) {
				if (!member.is_empty() && !constant.name.to_lower().contains(member)) {
					continue;
				}
				Dictionary item;
				item["name"] = constant.name;
				item["value"] = constant.value;
				if (!constant.enumeration.is_empty()) {
					item["enum"] = constant.enumeration;
				}
				if (!own) {
					item["from"] = doc->name;
				}
				if (descriptions) {
					item["description"] = constant.description.strip_edges();
				}
				constants.push_back(item);
			}
		}
		doc = doc->inherits.is_empty() ? nullptr : docs->class_list.getptr(doc->inherits);
	}

	Dictionary result;
	result["name"] = found->name;
	result["inherits"] = chain;
	result["brief"] = found->brief_description.strip_edges();
	if (descriptions && member.is_empty()) {
		result["description"] = found->description.strip_edges();
	}
	if (found->is_deprecated) {
		result["deprecated"] = found->deprecated_message.is_empty() ? String("Deprecated.") : found->deprecated_message;
	}
	result["methods"] = methods;
	result["properties"] = properties;
	result["signals"] = signals;
	result["constants"] = constants;
	server.reply(p_request.client, p_request.id, result);
}
