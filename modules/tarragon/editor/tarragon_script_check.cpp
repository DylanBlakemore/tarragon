/**************************************************************************/
/*  tarragon_script_check.cpp                                             */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_script_check.h"

#include "modules/modules_enabled.gen.h" // For gdscript.

#ifdef MODULE_GDSCRIPT_ENABLED

#include "core/io/resource.h"
#include "core/os/memory.h"
#include "modules/gdscript/gdscript.h"
#include "modules/gdscript/gdscript_analyzer.h"
#include "modules/gdscript/gdscript_cache.h"
#include "modules/gdscript/gdscript_linter.h"
#include "modules/gdscript/gdscript_parser.h"

// Parsed scripts are dropped early when they, and the resources they preload,
// take more than this.
static const uint64_t HELD_MEMORY_MAX = 768ull * 1024 * 1024;

/* The interface hash */

// Covers everything the analyzer of another script can read from this one:
// names, types, constant values, and the flags of functions and variables. It
// leaves out positions, comments, function bodies, parameter names and the order
// of the members.
//
// DataType's own comparison treats every inferred type as equal, so the fields
// are hashed one by one.
class TarragonInterfaceHash {
	typedef GDScriptParser::DataType DataType;
	typedef GDScriptParser::ClassNode ClassNode;

	uint32_t h = HASH_MURMUR3_SEED;

	void _add(uint32_t p_value) { h = hash_murmur3_one_32(p_value, h); }
	void _add(const String &p_value) { _add(p_value.hash()); }
	void _add(const StringName &p_value) { _add(String(p_value).hash()); }

	void _add_property(const PropertyInfo &p_info) {
		_add(uint32_t(p_info.type));
		_add(p_info.class_name);
		_add(uint32_t(p_info.hint));
		_add(p_info.hint_string);
		_add(uint32_t(p_info.usage));
	}

	void _add_method(const MethodInfo &p_info) {
		_add(uint32_t(p_info.arguments.size()));
		for (const PropertyInfo &argument : p_info.arguments) {
			_add_property(argument);
		}
		_add(uint32_t(p_info.default_arguments.size()));
		_add_property(p_info.return_val);
		_add(uint32_t(p_info.flags));
	}

	void _add_type(const DataType &p_type) {
		_add(uint32_t(p_type.kind));
		_add(uint32_t(p_type.type_source));
		_add(uint32_t(p_type.is_constant) | uint32_t(p_type.is_read_only) << 1 | uint32_t(p_type.is_meta_type) << 2 | uint32_t(p_type.is_pseudo_type) << 3 | uint32_t(p_type.is_coroutine) << 4);
		_add(uint32_t(p_type.builtin_type));
		_add(p_type.native_type);
		_add(p_type.enum_type);
		_add(p_type.script_path);
		if (p_type.kind == DataType::CLASS && p_type.class_type) {
			_add(p_type.class_type->fqcn);
		}
		if (p_type.kind == DataType::BUILTIN && (p_type.builtin_type == Variant::CALLABLE || p_type.builtin_type == Variant::SIGNAL)) {
			_add_method(p_type.method_info);
		}
		_add(uint32_t(p_type.enum_values.size()));
		for (const KeyValue<StringName, int64_t> &E : p_type.enum_values) {
			_add(E.key);
			_add(hash_one_uint64(uint64_t(E.value)));
		}
		_add(uint32_t(p_type.container_element_types.size()));
		for (const DataType &element : p_type.container_element_types) {
			_add_type(element);
		}
	}

	void _add_value(const Variant &p_value, int p_depth = 0) {
		_add(uint32_t(p_value.get_type()));
		if (p_depth > 32) {
			return;
		}
		switch (p_value.get_type()) {
			case Variant::OBJECT: {
				const Object *object = p_value.get_validated_object();
				if (!object) {
					return;
				}
				_add(object->get_class_name());
				if (const GDScript *script = Object::cast_to<GDScript>(object)) {
					_add(script->get_fully_qualified_name());
				} else if (const Resource *resource = Object::cast_to<Resource>(object)) {
					_add(resource->get_path());
					// A resource with a script has that script's type.
					Ref<Script> script_of = resource->get_script();
					_add(script_of.is_valid() ? script_of->get_path() : String());
				}
			} break;
			case Variant::ARRAY: {
				const Array array = p_value;
				_add(uint32_t(array.get_typed_builtin()));
				_add(array.get_typed_class_name());
				_add(uint32_t(array.size()));
				for (const Variant &element : array) {
					_add_value(element, p_depth + 1);
				}
			} break;
			case Variant::DICTIONARY: {
				const Dictionary dictionary = p_value;
				_add(uint32_t(dictionary.get_typed_key_builtin()));
				_add(uint32_t(dictionary.get_typed_value_builtin()));
				_add(uint32_t(dictionary.size()));
				for (const KeyValue<Variant, Variant> &E : dictionary) {
					_add_value(E.key, p_depth + 1);
					_add_value(E.value, p_depth + 1);
				}
			} break;
			case Variant::CALLABLE: {
				_add(Callable(p_value).get_method());
			} break;
			case Variant::SIGNAL:
			case Variant::RID: {
			} break;
			default: {
				_add(p_value.hash());
			}
		}
	}

	void _add_parameter(const GDScriptParser::ParameterNode *p_parameter) {
		_add_type(p_parameter->type_constraint);
		_add(uint32_t(p_parameter->initializer != nullptr));
	}

	static uint32_t _member(const ClassNode::Member &p_member) {
		TarragonInterfaceHash m;
		m._add(uint32_t(p_member.type));
		m._add(p_member.get_name());
		switch (p_member.type) {
			case ClassNode::Member::CLASS: {
				m._add(of_class(p_member.m_class));
			} break;
			case ClassNode::Member::CONSTANT: {
				m._add_type(p_member.constant->type_constraint);
				if (p_member.constant->initializer) {
					m._add_value(p_member.constant->initializer->reduced_value);
				}
			} break;
			case ClassNode::Member::FUNCTION: {
				const GDScriptParser::FunctionNode *function = p_member.function;
				m._add_type(function->return_type_constraint);
				m._add(uint32_t(function->is_abstract) | uint32_t(function->is_static) << 1 | uint32_t(function->is_coroutine) << 2);
				m._add(uint32_t(function->parameters.size()));
				for (const GDScriptParser::ParameterNode *parameter : function->parameters) {
					m._add_parameter(parameter);
				}
				if (function->rest_parameter) {
					m._add_parameter(function->rest_parameter);
				}
			} break;
			case ClassNode::Member::SIGNAL: {
				m._add_type(p_member.signal->signal_type);
				m._add(uint32_t(p_member.signal->parameters.size()));
				for (const GDScriptParser::ParameterNode *parameter : p_member.signal->parameters) {
					m._add_parameter(parameter);
				}
			} break;
			case ClassNode::Member::VARIABLE: {
				m._add_type(p_member.variable->type_constraint);
				m._add(uint32_t(p_member.variable->is_static) | uint32_t(p_member.variable->exported) << 1);
				m._add(uint32_t(p_member.variable->property));
			} break;
			case ClassNode::Member::ENUM: {
				m._add_type(p_member.m_enum->enum_type);
				for (const GDScriptParser::EnumNode::Value &value : p_member.m_enum->values) {
					m._add(value.identifier->name);
					m._add(hash_one_uint64(uint64_t(value.value)));
				}
			} break;
			case ClassNode::Member::ENUM_VALUE: {
				m._add(hash_one_uint64(uint64_t(p_member.enum_value.value)));
			} break;
			default:
				break;
		}
		return hash_fmix32(m.h);
	}

public:
	static uint32_t of_variables(const ClassNode *p_class) {
		TarragonInterfaceHash c;
		for (const ClassNode::Member &member : p_class->members) {
			if (member.type == ClassNode::Member::VARIABLE) {
				c._add(_member(member));
				c._add_property(member.variable->export_info);
			}
		}
		return c.h;
	}

	static uint32_t of_class(const ClassNode *p_class) {
		TarragonInterfaceHash c;
		c._add(p_class->identifier ? String(p_class->identifier->name) : String());
		c._add(p_class->fqcn);
		c._add(uint32_t(p_class->is_abstract));
		c._add_type(p_class->base_type);

		LocalVector<uint32_t> members;
		for (const ClassNode::Member &member : p_class->members) {
			if (member.type != ClassNode::Member::GROUP && member.type != ClassNode::Member::UNDEFINED) {
				members.push_back(_member(member));
			}
		}
		members.sort();
		for (const uint32_t member : members) {
			c._add(member);
		}
		return hash_fmix32(c.h);
	}
};

/* Checking */

bool TarragonScriptCheck::handles(const String &p_path) {
	return p_path.has_extension("gd");
}

// The scripts of a class and of everything it inherits from. A name that is
// missing in one of them was looked up there too.
static void _add_chain(const GDScriptParser::ClassNode *p_class, HashSet<String> &r_used) {
	for (int depth = 0; p_class && depth < 256; depth++) {
		if (!p_class->self_type.script_path.is_empty()) {
			r_used.insert(p_class->self_type.script_path);
		}
		p_class = p_class->base_type.kind == GDScriptParser::DataType::CLASS ? p_class->base_type.class_type : nullptr;
	}
}

// Follows GDScriptEditorLanguage::validate() and GDScriptAnalyzer::analyze().
bool TarragonScriptCheck::check(const String &p_source, const String &p_path, List<EditorLanguage::ScriptError> *r_errors, List<EditorLanguage::Warning> *r_warnings, Facts &r_facts) {
	if (held.is_empty()) {
		memory_before = Memory::get_mem_usage();
	}

	// Another script's check may have parsed this file before its latest change.
	bool outdated = false;
	{
		MutexLock lock(GDScriptCache::singleton->mutex);
		GDScriptParserRef **known = GDScriptCache::singleton->parser_map.getptr(p_path);
		outdated = known && (*known)->get_status() != GDScriptParserRef::EMPTY && (*known)->get_source_hash() != p_source.hash();
	}
	if (outdated) {
		forget(p_path);
	}
	r_facts.was_outdated = outdated;

	Error err = OK;
	{
		GDScriptParser parser;
		GDScriptAnalyzer analyzer(&parser);

		err = parser.parse(p_source, p_path, false);
		if (err == OK) {
			parser.errors.clear();
			err = analyzer.resolve_inheritance();
			const bool inherits = err == OK;
			if (inherits) {
				analyzer.resolve_interface();
			}

			// Taken before the bodies are resolved, because assignments in them
			// can loosen the type of a member.
			uint32_t hash = hash_murmur3_one_32(uint32_t(inherits), TarragonInterfaceHash::of_class(parser.head));
			for (const GDScriptParser::ParserError &error : parser.errors) {
				// A member that does not resolve is an error in its users too.
				hash = hash_murmur3_one_32(error.message.hash(), hash);
			}
			r_facts.interface_hash = inherits ? MAX(hash_fmix32(hash), 1u) : 0;

			if (inherits) {
				err = analyzer.resolve_body();
				if (err == OK) {
					err = analyzer.resolve_dependencies();
				}
			}
		} else {
			r_facts.interface_hash = 0;
		}

#ifdef DEBUG_ENABLED
		if (err == OK) {
			GDScriptLinter linter(parser);
			err = linter.lint();
		}
		if (r_warnings) {
			for (const GDScriptWarning &warning : parser.get_warnings()) {
				EditorLanguage::Warning w;
				w.start_line = warning.start_line;
				w.start_column = warning.start_column;
				w.end_line = warning.end_line;
				w.end_column = warning.end_column;
				w.string_code = warning.get_name();
				w.message = warning.get_message();
				r_warnings->push_back(w);
			}
		}
#endif

		if (err != OK && r_errors) {
			for (const GDScriptParser::ParserError &error : parser.errors) {
				EditorLanguage::ScriptError e;
				e.path = p_path;
				e.start_line = error.start_line;
				e.start_column = error.start_column;
				e.end_line = error.end_line;
				e.end_column = error.end_column;
				e.message = error.message;
				r_errors->push_back(e);
			}
			for (const KeyValue<String, Ref<GDScriptParserRef>> &E : parser.depended_parsers) {
				if (E.value.is_null() || GDScript::is_canonically_equal_paths(E.key, p_path)) {
					continue;
				}
				for (const GDScriptParser::ParserError &error : E.value->get_parser()->errors) {
					EditorLanguage::ScriptError e;
					e.path = E.key;
					e.start_line = error.start_line;
					e.start_column = error.start_column;
					e.end_line = error.end_line;
					e.end_column = error.end_column;
					e.message = error.message;
					r_errors->push_back(e);
				}
			}
		}

		for (const KeyValue<String, Ref<GDScriptParserRef>> &E : parser.depended_parsers) {
			r_facts.used.insert(E.key);
			if (E.value.is_valid() && E.value->parser) {
				_add_chain(E.value->parser->head, r_facts.used);
			}
		}
		// Classes met through the members of other scripts.
		for (const KeyValue<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>> &E : analyzer.external_class_parser_cache) {
			if (E.value.is_valid() && E.value->parser) {
				r_facts.used.insert(E.value->get_path());
				if (E.value->parser->has_class(E.key)) {
					_add_chain(E.key, r_facts.used);
				}
			}
		}
		if (err == OK || parser.head) {
			_add_chain(parser.head, r_facts.bases);
			for (const String &path : r_facts.bases) {
				r_facts.used.insert(path);
			}
			r_facts.bases.erase(p_path);
		}
		r_facts.is_tool = parser.is_tool();
		if (r_facts.is_tool || r_facts.interface_hash == 0) {
			r_facts.scene_hash = p_source.hash();
		} else {
			r_facts.scene_hash = hash_murmur3_one_32(uint32_t(err == OK), TarragonInterfaceHash::of_variables(parser.head));
		}
		r_facts.used.erase(p_path);

		_hold(); // Before the parser goes and lets go of its dependencies.
	}

	if (Memory::get_mem_usage() > memory_before + HELD_MEMORY_MAX) {
		release();
	}
	return err == OK;
}

void TarragonScriptCheck::_hold() {
	MutexLock lock(GDScriptCache::singleton->mutex);

	Vector<String> broken;
	for (const KeyValue<String, GDScriptParserRef *> &E : GDScriptCache::singleton->parser_map) {
		// An error is raised once, by the first script that resolves the broken
		// member. The next script has to run into it itself.
		if (E.value->result != OK || (E.value->parser && !E.value->parser->errors.is_empty())) {
			broken.push_back(E.key);
		}
		if (!held.has(E.value)) {
			Ref<GDScriptParserRef> ref(E.value);
			if (ref.is_valid()) {
				held.insert(E.value, ref);
			}
		}
	}
	for (const String &path : broken) {
		GDScriptCache::remove_parser(path); // And everything that was parsed with it.
	}
}

void TarragonScriptCheck::forget(const String &p_path) {
	if (!GDScriptCache::singleton) {
		return;
	}
	MutexLock lock(GDScriptCache::singleton->mutex);
	GDScriptCache::remove_parser(p_path);
	// A script that is only known by name to others is not reloaded by anybody.
	if (!GDScriptCache::singleton->full_gdscript_cache.has(p_path)) {
		GDScriptCache::singleton->shallow_gdscript_cache.erase(p_path);
	}
}

// Parsed scripts that use each other hold references in a circle and are never
// freed by dropping ours. Those that nobody outside the circle uses are cleared.
void TarragonScriptCheck::release() {
	if (held.is_empty() || !GDScriptCache::singleton) {
		held.clear();
		return;
	}
	MutexLock lock(GDScriptCache::singleton->mutex);

	const auto for_each_link = [](GDScriptParserRef *p_ref, auto p_function) {
		if (p_ref->parser) {
			for (const KeyValue<String, Ref<GDScriptParserRef>> &E : p_ref->parser->depended_parsers) {
				p_function(E.value.ptr());
			}
		}
		if (p_ref->analyzer) {
			for (const KeyValue<const GDScriptParser::ClassNode *, Ref<GDScriptParserRef>> &E : p_ref->analyzer->external_class_parser_cache) {
				p_function(E.value.ptr());
			}
		}
	};

	HashMap<GDScriptParserRef *, int> links;
	for (const KeyValue<GDScriptParserRef *, Ref<GDScriptParserRef>> &E : held) {
		for_each_link(E.key, [&](GDScriptParserRef *p_to) {
			if (p_to) {
				links[p_to]++;
			}
		});
	}

	HashSet<GDScriptParserRef *> in_use;
	LocalVector<GDScriptParserRef *> open;
	for (const KeyValue<GDScriptParserRef *, Ref<GDScriptParserRef>> &E : held) {
		const int *found = links.getptr(E.key);
		if (E.key->get_reference_count() > (found ? *found : 0) + 1) {
			in_use.insert(E.key);
			open.push_back(E.key);
		}
	}
	while (!open.is_empty()) {
		GDScriptParserRef *ref = open[open.size() - 1];
		open.resize(open.size() - 1);
		for_each_link(ref, [&](GDScriptParserRef *p_to) {
			if (p_to && !in_use.has(p_to)) {
				in_use.insert(p_to);
				open.push_back(p_to);
			}
		});
	}

	for (const KeyValue<GDScriptParserRef *, Ref<GDScriptParserRef>> &E : held) {
		if (!in_use.has(E.key)) {
			E.key->clear();
		}
	}
	held.clear();
}

#else

bool TarragonScriptCheck::handles(const String &p_path) {
	return false;
}

bool TarragonScriptCheck::check(const String &p_source, const String &p_path, List<EditorLanguage::ScriptError> *r_errors, List<EditorLanguage::Warning> *r_warnings, Facts &r_facts) {
	return false;
}

void TarragonScriptCheck::forget(const String &p_path) {
}

void TarragonScriptCheck::release() {
}

#endif // MODULE_GDSCRIPT_ENABLED
