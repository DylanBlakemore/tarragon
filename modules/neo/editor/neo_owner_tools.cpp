/**************************************************************************/
/*  neo_owner_tools.cpp                                                   */
/**************************************************************************/
/*  neogodot: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// The owner methods offered to MCP clients as tools, with the text a model
// reads to decide when to call them. An owner method becomes a tool by being
// listed in _register_tools(); the neo client reaches the same methods by name.

#include "neo_owner.h"

#include "core/config/engine.h"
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

void NeoOwner::_register_tools() {
	server.set_identity("neogodot", Engine::get_singleton()->get_version_info().get("string", ""),
			"This server is the Godot engine process that owns this project. Several clients can use it at once and they share one engine. "
			"The files on disk are the source of truth: edit scripts, scenes, resources and project.godot with your own file tools, then call neo_sync. "
			"neo_sync imports new and changed assets, registers class_name classes, reloads what the engine has loaded, and returns script and import errors with file, line and column. "
			"It also loads each changed scene and resource and reports, as errors of kind \"loss\", data in the file that the engine would silently drop: a property the class does not have, a change to a node that no longer exists, a reference to a missing file. "
			"neo_sync never rewrites a project file. neo_format rewrites scenes and resources in the engine's own form. "
			"Move, copy, delete and rename with neo_move, neo_copy, neo_remove and neo_rename instead of a shell: they keep UIDs and rewrite every reference. "
			"A move made in a shell or by git is noticed by neo_sync, which reports the references it broke; neo_doctor with fix repairs them. "
			"No editor window needs focus and no restart is needed after an edit. "
			"Paths are res:// paths. Call neo_class_info for the API of an engine class in this exact engine build before guessing a method name.");

	{
		Dictionary properties;
		properties["full"] = _property("boolean", "Scan the whole project by timestamp even when the file watcher reports nothing. Use after a git checkout or when a change seems to have been missed.");
		properties["warnings"] = _property("boolean", "Include script warnings in the result. Errors are always included.");
		properties["since"] = _property("integer", "A cursor from an earlier result. The report then covers everything after that point. Without it the report starts where the previous sync ended.");
		properties["timeout_ms"] = _property("integer", "How long to wait for imports to finish. Default 600000.");

		NeoServer::Tool tool;
		tool.name = "neo_sync";
		tool.title = "Sync project files into the engine";
		tool.description = "Bring the engine up to date with the project files on disk and report what changed. "
						   "Call it after you create, edit, move or delete project files and before you run, inspect or test anything. "
						   "Returns: changed and removed paths, imported files, classes added and removed, and errors (script parse and type errors, failed imports, scenes and resources that do not load or that hold data the engine drops) each with path and message, and line and column where there is one. "
						   "\"unformatted\" lists changed scenes and resources that are valid and that the engine would write differently. "
						   "\"ok\" is false when the project has errors. It validates the scripts that changed and the ones that already had errors; neo_check validates all of them.";
		tool.input_schema = _schema(properties);
		tool.method = "sync";
		server.add_tool(tool);

		properties.erase("since");
		tool.name = "neo_check";
		tool.title = "Check every script";
		tool.description = "Sync, then validate every script and load every scene and resource in the project. Use it before you call work done, and after a change to a class, signal, function, node or property that other files use. "
						   "Returns the same report as neo_sync with the errors of the whole project.";
		tool.input_schema = _schema(properties);
		tool.method = "check";
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["paths"] = _string_list("res:// paths of .tscn and .tres files, or of folders. The whole project when omitted.");
		properties["check"] = _property("boolean", "Only report which files would change. Nothing is written.");
		properties["timeout_ms"] = _property("integer", "How long to wait for the sync that runs first. Default 600000.");

		NeoServer::Tool tool;
		tool.name = "neo_format";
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

		NeoServer::Tool tool;
		tool.name = "neo_refs";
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

		NeoServer::Tool tool;
		tool.name = "neo_move";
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

		NeoServer::Tool tool;
		tool.name = "neo_copy";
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

		NeoServer::Tool tool;
		tool.name = "neo_remove";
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

		NeoServer::Tool tool;
		tool.name = "neo_rename";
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

		NeoServer::Tool tool;
		tool.name = "neo_doctor";
		tool.title = "Find and repair broken references";
		tool.description = "Check every reference and identity in the project. Findings: a path that names no file (dangling_path), an ext_resource whose path is out of date while its uid still finds the file (stale_path), a uid that belongs to a different file than the path next to it (uid_mismatch) or to none (unknown_uid, dangling_uid), two files with the same uid (duplicate_uid), .import and .uid files whose file is gone (orphan_sidecar), duplicate ids inside a scene or resource (duplicate_id), and input actions used in scripts that are not defined (unknown_action). "
						   "Each has file, line, severity and whether it is fixable. With fix, the fixable ones are repaired: paths are brought up to date from the uid or from a move the engine saw, uids are brought in line with paths, a duplicate uid is replaced with a new one. "
						   "Run it after files were moved, copied or merged outside the engine. \"ok\" is false while errors remain.";
		tool.input_schema = _schema(properties);
		tool.method = "doctor";
		server.add_tool(tool);
	}

	{
		NeoServer::Tool tool;
		tool.name = "neo_status";
		tool.title = "Engine status";
		tool.description = "What the engine process is doing: whether it is ready, scanning or importing, how many files and classes it knows, how many scripts have errors, and whether it is a headless owner or an editor window. Answers at once even during a long import.";
		tool.input_schema = _schema(Dictionary());
		tool.method = "status";
		tool.read_only = true;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["path"] = _property("string", "res:// path of a resource: .tres, .res, .tscn, .gd, .gdshader, or an imported asset such as a .png.");
		properties["properties"] = _string_list("Only these properties. All stored properties when omitted.");

		NeoServer::Tool tool;
		tool.name = "neo_read_resource";
		tool.title = "Read a resource as the engine has it";
		tool.description = "Load a resource in the engine and return its class and stored property values as the engine sees them, after import and after defaults are applied. "
						   "For a script it also returns the source, whether it compiled, and its constants. Use it to confirm that an edit took effect or to read values a file leaves at their defaults. "
						   "Call neo_sync first if you have just written the file.";
		tool.input_schema = _schema(properties, { "path" });
		tool.method = "resource.read";
		tool.read_only = true;
		server.add_tool(tool);
	}

	{
		Dictionary properties;
		properties["path"] = _property("string", "res:// path of a file.");

		NeoServer::Tool tool;
		tool.name = "neo_stat";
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

		NeoServer::Tool tool;
		tool.name = "neo_class_info";
		tool.title = "API of an engine class";
		tool.description = "The documented API of a class in this exact engine build: base classes, methods with full signatures, properties with types and defaults, signals, constants and enums. "
						   "Use it before you call a method you are unsure of. An unknown name returns the closest class names.";
		tool.input_schema = _schema(properties, { "class" });
		tool.method = "class.info";
		tool.read_only = true;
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

void NeoOwner::_class_info(const NeoServer::Request &p_request) {
	const String name = p_request.params.get("class", "");
	const String member = String(p_request.params.get("member", "")).to_lower();
	const bool inherited = p_request.params.get("inherited", false);
	const bool descriptions = p_request.params.get("descriptions", true);

	if (name.is_empty()) {
		server.reply_error(p_request.client, p_request.id, NeoServer::RPC_INVALID_PARAMS, "Missing \"class\" (a class name such as Node3D).", NeoServer::EXIT_USAGE);
		return;
	}
	DocTools *docs = EditorHelp::get_doc_data();
	if (!docs) {
		server.reply_error(p_request.client, p_request.id, NeoServer::RPC_REFUSED, "The class documentation is not loaded in this process.", NeoServer::EXIT_UNAVAILABLE);
		return;
	}

	const DocData::ClassDoc *found = docs->class_list.getptr(name);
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
			server.reply_error(p_request.client, p_request.id, NeoServer::RPC_NOT_FOUND, vformat("No class named \"%s\". %s", name, hint), NeoServer::EXIT_USAGE);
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
