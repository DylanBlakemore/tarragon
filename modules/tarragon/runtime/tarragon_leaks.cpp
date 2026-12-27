/**************************************************************************/
/*  tarragon_leaks.cpp                                                    */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

// Which objects stay when they should have gone, and why.
//
// A leak is rarely one object. A lost scene keeps its nodes, their materials and
// their scripts' data. So the new objects are put in a graph of who keeps whom,
// and only the ones that no other new object keeps are reported, each with the
// number of objects under it. Objects that keep each other are one entry.
//
// A variable keeps a RefCounted alive. It does not keep a node alive, and is then
// only told as a place that still names it.

#include "tarragon_leaks.h"

#include "tarragon_references.h"

#include "modules/modules_enabled.gen.h" // For gdscript.

#include "core/config/engine.h"
#include "core/core_globals.h"
#include "core/error/error_macros.h"
#include "core/io/json.h"
#include "core/io/resource.h"
#include "core/io/tarragon_hooks.h"
#include "core/object/class_db.h"
#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "scene/main/node.h"
#include "scene/resources/mesh.h"
#include "scene/resources/packed_scene.h"

#include <cstdio>

static const int MAX_ENTRIES = 40;
static const int MAX_PLACES = 3; // Holders or names shown for one entry.
static const int MAX_CHAIN = 6;
static const int MAX_DEPTH = 8; // Containers inside containers.

/* Names */

static String _script_name(const Object *p_object) {
	const Ref<Script> script = p_object->get_script();
	if (script.is_null()) {
		return String();
	}
#ifdef MODULE_GDSCRIPT_ENABLED
	return TarragonReferences::script_name(script.ptr());
#else
	return script->get_path();
#endif
}

static String _awaiting(const Object *p_object) {
#ifdef MODULE_GDSCRIPT_ENABLED
	return TarragonReferences::awaiting_call(p_object);
#else
	return String();
#endif
}

static bool _is_ours(const Object *p_object) {
	return String(p_object->get_class_name()).begins_with("Tarragon") && !p_object->get_script_instance();
}

static String _scene_file(const Object *p_object) {
	const Node *node = Object::cast_to<Node>(p_object);
	return node ? node->get_scene_file_path() : String();
}

String TarragonLeaks::describe(Object *p_object) {
	const String script = _script_name(p_object);
	const Node *node = Object::cast_to<Node>(p_object);
	const Resource *resource = Object::cast_to<Resource>(p_object);
	const String awaiting = _awaiting(p_object);
	if (!awaiting.is_empty()) {
		return "a call that waits at " + awaiting;
	}
	String name;
	if (node) {
		name = node->is_inside_tree() ? String(node->get_path()) : "\"" + String(node->get_name()) + "\"";
	} else if (resource && !resource->get_path().is_empty()) {
		name = resource->get_path();
		if (Object::cast_to<Script>(p_object)) {
			return name;
		}
	}
	const String kind = String(p_object->get_class_name()) + (script.is_empty() ? "" : ", " + script);
	return name.is_empty() ? kind : name + " (" + kind + ")";
}

/* What an object refers to */

// Walks the values an object holds. With no text wanted, a step costs a few
// pointers, so a walk over every object of a large game is quick.
class TarragonReferenceWalker : public TarragonReferenceVisitor {
	struct Step {
		const char *kind = "";
		StringName name;
		const Variant *key = nullptr;
		int64_t index = -1;
	};
	LocalVector<Step> steps;
	HashSet<const void *> seen;
	int depth = 0;

	void _value(const Variant &p_value);

	virtual void visit(const char *p_kind, const StringName &p_name, const Variant &p_value) override {
		// Most members are numbers and texts.
		const Variant::Type type = p_value.get_type();
		if (type != Variant::OBJECT && type != Variant::ARRAY && type != Variant::DICTIONARY && type != Variant::CALLABLE) {
			return;
		}
		Step step;
		step.kind = p_kind;
		step.name = p_name;
		steps.push_back(step);
		_value(p_value);
		steps.resize(steps.size() - 1);
	}

public:
	// p_keeps: the reference by itself keeps the object alive.
	virtual void found(Object *p_object, bool p_keeps) = 0;

	void walk(Object *p_object);

	// rooms[3], static var cache["a"]. Without p_exact, places that differ in an index are the same.
	String text(bool p_exact = true) const {
		String out;
		for (const Step &step : steps) {
			if (step.index >= 0) {
				out += p_exact ? vformat("[%d]", step.index) : String("[]");
			} else if (step.key) {
				String key = step.key->get_type() == Variant::OBJECT ? String("object") : step.key->stringify();
				if (key.length() > 40) {
					key = key.left(37) + "...";
				}
				out += p_exact ? (step.key->get_type() == Variant::STRING || step.key->get_type() == Variant::STRING_NAME ? "[\"" + key + "\"]" : "[" + key + "]") : String("[]");
			} else {
				const String kind = step.kind;
				const String name = !p_exact && kind == "child" ? String() : String(step.name);
				out += (out.is_empty() ? "" : ", ") + kind + (kind.is_empty() || name.is_empty() ? "" : " ") + name;
			}
		}
		return out;
	}
};

void TarragonReferenceWalker::_value(const Variant &p_value) {
	auto may_refer = [](Variant::Type p_type) {
		return p_type == Variant::NIL || p_type == Variant::OBJECT || p_type == Variant::ARRAY || p_type == Variant::DICTIONARY || p_type == Variant::CALLABLE;
	};
	switch (p_value.get_type()) {
		case Variant::OBJECT: {
			Object *object = p_value.get_validated_object();
			if (object) {
				found(object, object->is_ref_counted());
			}
		} break;
		case Variant::ARRAY: {
			const Array array = p_value;
			if (depth >= MAX_DEPTH || array.is_empty() || !may_refer(Variant::Type(array.get_typed_builtin())) || seen.has(array.id())) {
				return;
			}
			seen.insert(array.id());
			depth++;
			for (int i = 0; i < array.size(); i++) {
				if (array[i].get_type() == Variant::NIL || !may_refer(array[i].get_type())) {
					continue;
				}
				Step step;
				step.index = i;
				steps.push_back(step);
				_value(array[i]);
				steps.resize(steps.size() - 1);
			}
			depth--;
		} break;
		case Variant::DICTIONARY: {
			const Dictionary dictionary = p_value;
			if (depth >= MAX_DEPTH || dictionary.is_empty() || seen.has(dictionary.id())) {
				return;
			}
			seen.insert(dictionary.id());
			depth++;
			for (const KeyValue<Variant, Variant> &E : dictionary) {
				Step step;
				step.key = &E.key;
				steps.push_back(step);
				if (E.key.get_type() == Variant::OBJECT) {
					_value(E.key);
				}
				if (E.value.get_type() != Variant::NIL && may_refer(E.value.get_type())) {
					_value(E.value);
				}
				steps.resize(steps.size() - 1);
			}
			depth--;
		} break;
		case Variant::CALLABLE: {
			const Callable callable = p_value;
			if (depth >= MAX_DEPTH || !callable.is_custom()) {
				return; // A plain one keeps the object's id.
			}
			depth++;
			if (callable.get_bound_arguments_count() > 0) {
				Vector<Variant> bound;
				callable.get_bound_arguments_ref(bound);
				for (const Variant &argument : bound) {
					visit("bound", StringName(), argument);
				}
			}
#ifdef MODULE_GDSCRIPT_ENABLED
			const Callable *base = callable.get_base_comparator();
			const Callable &inner = base ? *base : callable;
			if (inner.is_custom()) {
				TarragonReferences::visit_callable(inner.get_custom(), *this);
			}
#endif
			depth--;
		} break;
		default:
			break;
	}
}

// Properties of an engine class that can hold objects. Their getters are read, so
// the ones that build a copy of all their data are left out.
static HashMap<StringName, LocalVector<StringName>> *known_properties = nullptr;

static const LocalVector<StringName> &_object_properties(const StringName &p_class) {
	if (!known_properties) {
		known_properties = memnew((HashMap<StringName, LocalVector<StringName>>));
	}
	HashMap<StringName, LocalVector<StringName>> &known = *known_properties;
	LocalVector<StringName> *cached = known.getptr(p_class);
	if (cached) {
		return *cached;
	}
	LocalVector<StringName> names;
	List<PropertyInfo> properties;
	ClassDB::get_property_list(p_class, &properties);
	for (const PropertyInfo &property : properties) {
		if (!(property.usage & PROPERTY_USAGE_STORAGE) || (property.usage & PROPERTY_USAGE_RESOURCE_NOT_PERSISTENT) || property.name == "script" || property.name == "data" || property.name.begins_with("_")) {
			continue;
		}
		if (property.type == Variant::OBJECT || property.type == Variant::ARRAY || property.type == Variant::DICTIONARY) {
			names.push_back(property.name);
		}
	}
	known.insert(p_class, names);
	return *known.getptr(p_class);
}

void TarragonReferenceWalker::walk(Object *p_object) {
	seen.clear();
	steps.clear();
	depth = 0;

	bool of_gdscript = false;
#ifdef MODULE_GDSCRIPT_ENABLED
	of_gdscript = TarragonReferences::visit_instance(p_object, *this);
	TarragonReferences::visit_object(p_object, *this);
#endif
	ScriptInstance *instance = p_object->get_script_instance();
	if (instance && !of_gdscript) {
		List<PropertyInfo> properties;
		instance->get_property_list(&properties);
		for (const PropertyInfo &property : properties) {
			Variant value;
			if (property.type != Variant::STRING && instance->get(property.name, value)) {
				visit("", property.name, value);
			}
		}
	}

	for (const StringName &name : _object_properties(p_object->get_class_name())) {
		// Past the script, whose _get() must not run for this.
		Variant value;
		if (ClassDB::get_property(p_object, name, value)) {
			visit("", name, value);
		}
	}
	List<StringName> metas;
	p_object->get_meta_list(&metas);
	for (const StringName &name : metas) {
		visit("metadata", name, p_object->get_meta(name));
	}

	List<Object::Connection> connections;
	p_object->get_all_signal_connections(&connections);
	for (const Object::Connection &connection : connections) {
		if (connection.callable.is_custom()) {
			visit("connection of", connection.signal.get_name(), connection.callable);
		}
	}

	const Node *node = Object::cast_to<Node>(p_object);
	if (node) {
		for (int i = 0; i < node->get_child_count(); i++) {
			Step step;
			step.kind = "child";
			step.name = node->get_child(i)->get_name();
			steps.push_back(step);
			found(node->get_child(i), true);
			steps.resize(steps.size() - 1);
		}
	}

	// Resources that keep others where no property of their class shows them.
	const Mesh *mesh = Object::cast_to<Mesh>(p_object);
	if (mesh) {
		for (int i = 0; i < mesh->get_surface_count(); i++) {
			visit("material", StringName(), mesh->surface_get_material(i));
		}
		return;
	}
	const PackedScene *packed = Object::cast_to<PackedScene>(p_object);
	if (packed) {
		const Ref<SceneState> state = packed->get_state();
		for (int i = 0; state.is_valid() && i < state->get_node_count(); i++) {
			visit("node", StringName(), state->get_node_instance(i));
			for (int j = 0; j < state->get_node_property_count(i); j++) {
				visit("value", StringName(), state->get_node_property_value(i, j));
			}
		}
		return;
	}
	// Classes that make up properties of their own as they are filled.
	static const char *DYNAMIC[] = { "ShaderMaterial", "AnimationLibrary", "AnimationMixer", "AnimationNode", "Theme", "MeshInstance3D", "Control", "Window" };
	bool dynamic = false;
	for (const char *name : DYNAMIC) {
		dynamic = dynamic || p_object->is_class(name);
	}
	if (dynamic && !p_object->get_script_instance()) {
		List<PropertyInfo> properties;
		p_object->get_property_list(&properties);
		for (const PropertyInfo &property : properties) {
			if ((property.usage & PROPERTY_USAGE_STORAGE) && property.name != "script" && (property.type == Variant::OBJECT || property.type == Variant::ARRAY || property.type == Variant::DICTIONARY)) {
				visit("", property.name, p_object->get(property.name));
			}
		}
	}
}

/* The graph */

// The groups of objects that no object outside the group keeps, as indices, and
// for every object the group it is under. A group has more than one member when
// they keep each other.
struct TarragonKept {
	LocalVector<LocalVector<int>> keeps; // For each object, the ones it keeps.
	LocalVector<LocalVector<int>> tops;
	LocalVector<int> top_of;
	LocalVector<int> under; // Objects under each top, itself included.

	void solve() {
		// Tarjan's algorithm without recursion: a chain can be as long as there are objects.
		const int count = keeps.size();
		LocalVector<int> order;
		LocalVector<int> low;
		LocalVector<int> component;
		order.resize_initialized(count);
		low.resize_initialized(count);
		component.resize_initialized(count);
		for (int i = 0; i < count; i++) {
			order[i] = -1;
			component[i] = -1;
		}
		LocalVector<int> stack;
		LocalVector<Pair<int, uint32_t>> calls;
		LocalVector<LocalVector<int>> components;
		int next = 0;
		for (int root = 0; root < count; root++) {
			if (order[root] >= 0) {
				continue;
			}
			calls.push_back(Pair<int, uint32_t>(root, 0));
			while (!calls.is_empty()) {
				const int at = calls[calls.size() - 1].first;
				uint32_t &edge = calls[calls.size() - 1].second;
				if (edge == 0) {
					order[at] = low[at] = next++;
					stack.push_back(at);
				}
				if (edge < keeps[at].size()) {
					const int to = keeps[at][edge++];
					if (order[to] < 0) {
						calls.push_back(Pair<int, uint32_t>(to, 0));
					} else if (component[to] < 0) {
						low[at] = MIN(low[at], order[to]);
					}
					continue;
				}
				if (low[at] == order[at]) {
					LocalVector<int> members;
					while (true) {
						const int member = stack[stack.size() - 1];
						stack.resize(stack.size() - 1);
						component[member] = components.size();
						members.push_back(member);
						if (member == at) {
							break;
						}
					}
					members.sort();
					components.push_back(members);
				}
				calls.resize(calls.size() - 1);
				if (!calls.is_empty()) {
					const int above = calls[calls.size() - 1].first;
					low[above] = MIN(low[above], low[at]);
				}
			}
		}

		LocalVector<bool> kept;
		kept.resize_initialized(components.size());
		for (int i = 0; i < count; i++) {
			for (const int to : keeps[i]) {
				if (component[to] != component[i]) {
					kept[component[to]] = true;
				}
			}
		}
		top_of.resize_initialized(count);
		for (int i = 0; i < count; i++) {
			top_of[i] = -1;
		}
		for (uint32_t c = 0; c < components.size(); c++) {
			if (kept[c]) {
				continue;
			}
			const int top = tops.size();
			int members = 0;
			LocalVector<int> open(components[c]);
			for (const int member : open) {
				top_of[member] = top;
			}
			while (!open.is_empty()) {
				const int at = open[open.size() - 1];
				open.resize(open.size() - 1);
				members++;
				for (const int to : keeps[at]) {
					if (top_of[to] < 0) {
						top_of[to] = top;
						open.push_back(to);
					}
				}
			}
			tops.push_back(components[c]);
			under.push_back(members);
		}
	}
};

/* Moments */

static void _alive(LocalVector<ObjectID> &r_ids) {
	r_ids.reserve(ObjectDB::get_object_count());
	ObjectDB::debug_objects(
			[](Object *p_object, void *p_ids) {
				((LocalVector<ObjectID> *)p_ids)->push_back(p_object->get_instance_id());
			},
			&r_ids);
}

void TarragonLeaks::clear() {
	groups.clear();
	moments.clear();
	born.clear();
	last.clear();
}

void TarragonLeaks::take(const String &p_label) {
	LocalVector<ObjectID> ids;
	_alive(ids);
	Moment moment;
	moment.label = p_label;
	last.clear();
	for (const ObjectID &id : ids) {
		Object *object = ObjectDB::get_instance(id);
		if (!object || _is_ours(object)) {
			continue;
		}
		const String key = String(object->get_class_name()) + "\n" + _script_name(object) + "\n" + _scene_file(object);
		int *group = groups.getptr(key);
		if (!group) {
			group = &groups.insert(key, groups.size())->value;
		}
		last.push_back(Pair<ObjectID, int>(id, *group));
		moment.counts[*group]++;
		moment.objects++;
		if (!born.has(id)) {
			born.insert(id, moments.size());
		}
	}
	moments.push_back(moment);
}

// Finds the references from one object to objects of interest.
class TarragonReferenceFinder : public TarragonReferenceWalker {
public:
	const HashMap<Object *, int> *wanted = nullptr;
	HashMap<Object *, Object *> *holder_of = nullptr;
	Object *from = nullptr;
	LocalVector<Pair<int, bool>> hits;

	virtual void found(Object *p_object, bool p_keeps) override {
		if (p_keeps && p_object != from && !holder_of->has(p_object)) {
			holder_of->insert(p_object, from);
		}
		const int *index = wanted->getptr(p_object);
		if (index) {
			hits.push_back(Pair<int, bool>(*index, p_keeps));
		}
	}
};

// Says where one object refers to another.
class TarragonReferenceTeller : public TarragonReferenceWalker {
public:
	Object *wanted = nullptr;
	String exact;
	String place;

	virtual void found(Object *p_object, bool p_keeps) override {
		if (p_object == wanted && exact.is_empty()) {
			exact = text(true);
			place = text(false);
		}
	}
};

Dictionary TarragonLeaks::compare(bool p_every_time) const {
	Dictionary result;
	Array alive;
	for (const Moment &moment : moments) {
		Dictionary entry;
		entry["at"] = moment.label;
		entry["objects"] = moment.objects;
		alive.push_back(entry);
	}
	result["moments"] = alive;
	Array entries;
	result["grew"] = entries;
	result["objects"] = 0;
	if (moments.size() < 2) {
		return result;
	}

	HashSet<int> grown;
	for (const KeyValue<int, int> &E : moments[moments.size() - 1].counts) {
		auto count_at = [&](uint32_t p_moment) {
			const int *count = moments[p_moment].counts.getptr(E.key);
			return count ? *count : 0;
		};
		bool every_time = true;
		for (uint32_t i = 1; i < moments.size(); i++) {
			every_time = every_time && count_at(i) > count_at(i - 1);
		}
		if (E.value > count_at(0) && (every_time || !p_every_time)) {
			grown.insert(E.key);
		}
	}

	LocalVector<Object *> objects;
	HashMap<Object *, int> index_of;
	for (const Pair<ObjectID, int> &item : last) {
		Object *object = grown.has(item.second) && *born.getptr(item.first) > 0 ? ObjectDB::get_instance(item.first) : nullptr;
		if (object) {
			index_of[object] = objects.size();
			objects.push_back(object);
		}
	}
	if (objects.is_empty()) {
		return result;
	}

	// Who refers to them, among everything that is alive.
	TarragonKept kept;
	kept.keeps.resize(objects.size());
	struct Reference {
		Object *from = nullptr;
		bool keeps = false;
	};
	LocalVector<LocalVector<Reference>> outside; // From objects that are no part of the growth.
	LocalVector<LocalVector<Object *>> named; // Weak ones, from anywhere.
	outside.resize(objects.size());
	named.resize(objects.size());
	HashMap<Object *, Object *> holder_of; // One that keeps it, for every object that is kept.
	{
		LocalVector<ObjectID> ids;
		_alive(ids);
		TarragonReferenceFinder finder;
		finder.wanted = &index_of;
		finder.holder_of = &holder_of;
		for (const ObjectID &id : ids) {
			Object *object = ObjectDB::get_instance(id);
			if (!object || _is_ours(object)) {
				continue;
			}
			finder.hits.clear();
			finder.from = object;
			finder.walk(object);
			const int *from = index_of.getptr(object);
			for (const Pair<int, bool> &hit : finder.hits) {
				if (!hit.second) {
					if (object != objects[hit.first] && named[hit.first].size() < MAX_PLACES) {
						named[hit.first].push_back(object);
					}
				} else if (from) {
					kept.keeps[*from].push_back(hit.first);
				} else {
					outside[hit.first].push_back({ object, true });
				}
			}
		}
	}
	kept.solve();

	// Between which moments the objects under each top came. What a scene replaces
	// each time is as new as the last moment, and what it leaks came every time.
	LocalVector<uint64_t> came;
	came.resize_initialized(kept.tops.size());
	for (uint32_t i = 0; i < objects.size(); i++) {
		if (kept.top_of[i] >= 0) {
			came[kept.top_of[i]] |= uint64_t(1) << MIN(63, *born.getptr(objects[i]->get_instance_id()));
		}
	}
	uint64_t came_always = 0;
	for (uint32_t i = 1; i < moments.size(); i++) {
		came_always |= uint64_t(1) << MIN(uint32_t(63), i);
	}

	auto place = [&](Object *p_from, Object *p_to, bool p_exact) {
		TarragonReferenceTeller teller;
		teller.wanted = p_to;
		teller.walk(p_from);
		return p_exact ? teller.exact : teller.place;
	};
	// A holder that is itself kept by something else is followed up to what stays:
	// a node, a script's static variable, an object of the engine.
	auto way_up = [&](Object *p_holder) {
		Array way;
		Object *at = p_holder;
		HashSet<Object *> passed;
		while (at && way.size() < MAX_CHAIN && at->is_ref_counted() && !Object::cast_to<Script>(at) && !passed.has(at)) {
			passed.insert(at);
			Object **above = holder_of.getptr(at);
			if (above) {
				way.push_back(describe(*above) + ": " + place(*above, at, true));
			}
			at = above ? *above : nullptr;
		}
		return way;
	};

	struct Entry {
		Dictionary told;
		int count = 0;
		int under = 0;
		uint64_t came = 0;
	};
	HashMap<String, int> entry_of;
	LocalVector<Entry> list;
	for (uint32_t t = 0; t < kept.tops.size(); t++) {
		const LocalVector<int> &members = kept.tops[t];
		// Of a circle, the member that an outside object keeps or that has a script says most.
		int chosen = members[0];
		for (const int member : members) {
			const bool better = !_script_name(objects[member]).is_empty() && _script_name(objects[chosen]).is_empty();
			if (better || (!outside[member].is_empty() && outside[chosen].is_empty())) {
				chosen = member;
			}
		}
		Object *object = objects[chosen];
		Node *node = Object::cast_to<Node>(object);
		const bool self_kept = members.size() == 1 && kept.keeps[chosen].has(chosen);

		String what;
		if (!outside[chosen].is_empty()) {
			what = node ? "node in the tree" : "kept by";
		} else if (node) {
			what = "node that was never freed";
		} else if (!object->is_ref_counted()) {
			what = "object that was never freed";
		} else if (members.size() > 1 || self_kept) {
			what = "circle of references";
		} else {
			what = "kept by something the engine cannot name";
		}

		String signature = what + "\n" + String(object->get_class_name()) + "\n" + _script_name(object) + "\n" + _scene_file(object) + "\n" + _awaiting(object);
		for (const Reference &reference : outside[chosen]) {
			signature += "\n" + _script_name(reference.from) + String(reference.from->get_class_name()) + place(reference.from, object, false);
			break;
		}
		const int *known = entry_of.getptr(signature);
		if (known) {
			list[*known].count++;
			list[*known].under += kept.under[t];
			list[*known].came |= came[t];
			continue;
		}
		entry_of.insert(signature, list.size());

		Entry entry;
		entry.count = 1;
		entry.under = kept.under[t];
		entry.came = came[t];
		Dictionary &told = entry.told;
		told["what"] = what;
		told["class"] = object->get_class_name();
		const String script = _script_name(object);
		if (!script.is_empty()) {
			told["script"] = script;
		}
		if (!_scene_file(object).is_empty()) {
			told["scene"] = _scene_file(object);
		}
		if (node) {
			told["name"] = node->is_inside_tree() ? String(node->get_path()) : String(node->get_name());
		}
		const Resource *resource = Object::cast_to<Resource>(object);
		if (resource && !resource->get_path().is_empty()) {
			told["path"] = resource->get_path();
		}
		if (!_awaiting(object).is_empty()) {
			told["waits_at"] = _awaiting(object);
		}
		if (script.is_empty()) {
			// The scripts under it say where it comes from.
			PackedStringArray inside;
			for (uint32_t i = 0; i < objects.size() && inside.size() < MAX_PLACES; i++) {
				if (kept.top_of[i] == int(t) && !Object::cast_to<Script>(objects[i])) {
					const String name = _script_name(objects[i]);
					if (!name.is_empty() && !inside.has(name)) {
						inside.push_back(name);
					}
				}
			}
			if (!inside.is_empty()) {
				told["scripts_under_it"] = inside;
			}
		}
		if (members.size() > 1 || self_kept) {
			Array circle;
			for (uint32_t i = 0; i < members.size() && i < 8; i++) {
				for (const int to : kept.keeps[members[i]]) {
					if (members.has(to)) {
						circle.push_back(describe(objects[members[i]]) + ": " + place(objects[members[i]], objects[to], true));
						break;
					}
				}
			}
			told["circle"] = circle;
		}
		if (!outside[chosen].is_empty()) {
			Array places;
			HashSet<Object *> told_from;
			for (const Reference &reference : outside[chosen]) {
				if (places.size() < MAX_PLACES && !told_from.has(reference.from)) {
					told_from.insert(reference.from);
					places.push_back(describe(reference.from) + ": " + place(reference.from, object, true));
				}
			}
			told["kept_by"] = places;
			const Array way = way_up(outside[chosen][0].from);
			if (!way.is_empty()) {
				told["which_is_kept_by"] = way;
			}
		} else if (node || !object->is_ref_counted()) {
			Array places;
			for (Object *from : named[chosen]) {
				places.push_back(describe(from) + ": " + place(from, object, true));
			}
			if (!places.is_empty()) {
				told["still_named_in"] = places;
			}
		} else if (members.size() == 1 && !self_kept) {
			told["references"] = Object::cast_to<RefCounted>(object)->get_reference_count();
		}
		list.push_back(entry);
	}

	struct MoreUnder {
		bool operator()(const Entry &p_a, const Entry &p_b) const { return p_a.under > p_b.under; }
	};
	list.sort_custom<MoreUnder>();
	int told_objects = 0;
	int more_kinds = 0;
	for (const Entry &entry : list) {
		if (p_every_time && entry.came != came_always) {
			continue;
		}
		told_objects += entry.under;
		if (entries.size() >= MAX_ENTRIES) {
			more_kinds++;
			continue;
		}
		Dictionary told = entry.told;
		told["count"] = entry.count;
		told["objects"] = entry.under;
		entries.push_back(told);
	}
	result["objects"] = told_objects;
	if (more_kinds > 0) {
		result["more_kinds"] = more_kinds;
	}
	return result;
}

/* What is left when the process ends */

// The scripts and the classes are gone by the time the engine counts what is left,
// so everything alive is described while they are there. By then the scene tree is
// freed, and few objects are.
struct TarragonLeftObject {
	String text;
	bool node = false;
	bool counted = false;
	LocalVector<Pair<uint64_t, String>> keeps; // Ids, and where.
	LocalVector<Pair<uint64_t, String>> names; // The same for references that keep nothing.
};

static HashMap<uint64_t, TarragonLeftObject> *left_objects = nullptr;
static String *left_file = nullptr;

class TarragonReferenceRecorder : public TarragonReferenceWalker {
public:
	TarragonLeftObject *into = nullptr;

	virtual void found(Object *p_object, bool p_keeps) override {
		LocalVector<Pair<uint64_t, String>> &list = p_keeps ? into->keeps : into->names;
		list.push_back(Pair<uint64_t, String>(uint64_t(p_object->get_instance_id()), text()));
	}
};

static void _leaving() {
	if (Engine::get_singleton()->is_editor_hint() || Engine::get_singleton()->is_project_manager_hint()) {
		return;
	}
	LocalVector<ObjectID> ids;
	_alive(ids);
	left_objects = memnew((HashMap<uint64_t, TarragonLeftObject>));
	left_file = memnew(String);
	if (!TarragonHooks::run_spec.is_empty()) {
		*left_file = TarragonHooks::run_spec.get_base_dir().path_join("left_at_exit.json");
	}
	TarragonReferenceRecorder recorder;
	for (const ObjectID &id : ids) {
		Object *object = ObjectDB::get_instance(id);
		if (!object || _is_ours(object)) {
			continue;
		}
		TarragonLeftObject &left = left_objects->insert(uint64_t(id), TarragonLeftObject())->value;
		left.text = TarragonLeaks::describe(object);
		left.node = Object::cast_to<Node>(object) != nullptr;
		left.counted = object->is_ref_counted();
		recorder.into = &left;
		recorder.walk(object);
	}
	if (known_properties) {
		memdelete(known_properties);
		known_properties = nullptr;
	}
}

// The engine's own files need settings that are gone by now.
static void _write_left(uint32_t p_count, const Array &p_kinds) {
	if (left_file->is_empty()) {
		return;
	}
	Dictionary report;
	report["objects"] = p_count;
	report["kinds"] = p_kinds;
	const CharString text = JSON::stringify(report).utf8();
#ifdef WINDOWS_ENABLED
	FILE *file = _wfopen((const wchar_t *)left_file->utf16().get_data(), L"wb");
#else
	FILE *file = fopen(left_file->utf8().get_data(), "wb");
#endif
	if (file) {
		fwrite(text.get_data(), 1, text.length(), file);
		fclose(file);
	}
}

// Called with the ids of what is left, when next to nothing of the engine is.
static bool _objects_left(const uint64_t *p_ids, uint32_t p_count) {
	if (!left_objects) {
		return false;
	}
	HashMap<uint64_t, int> index_of;
	LocalVector<const TarragonLeftObject *> objects;
	int unknown = 0;
	for (uint32_t i = 0; i < p_count; i++) {
		const TarragonLeftObject *left = left_objects->getptr(p_ids[i]);
		if (left) {
			index_of[p_ids[i]] = objects.size();
			objects.push_back(left);
		} else {
			unknown++; // Made while the engine was closing.
		}
	}
	TarragonKept kept;
	kept.keeps.resize(objects.size());
	LocalVector<String> named;
	named.resize(objects.size());
	for (uint32_t i = 0; i < objects.size(); i++) {
		for (const Pair<uint64_t, String> &to : objects[i]->keeps) {
			const int *index = index_of.getptr(to.first);
			if (index) {
				kept.keeps[i].push_back(*index);
			}
		}
		for (const Pair<uint64_t, String> &to : objects[i]->names) {
			const int *index = index_of.getptr(to.first);
			if (index && *index != int(i) && named[*index].is_empty()) {
				named[*index] = objects[i]->text + ": " + to.second;
			}
		}
	}
	kept.solve();

	struct Entry {
		String text;
		int count = 0;
		int under = 0;
		bool operator<(const Entry &p_other) const { return under > p_other.under; }
	};
	HashMap<String, int> entry_of;
	LocalVector<Entry> entries;
	for (uint32_t t = 0; t < kept.tops.size(); t++) {
		const LocalVector<int> &members = kept.tops[t];
		const TarragonLeftObject *object = objects[members[0]];
		String text;
		if (members.size() > 1) {
			PackedStringArray circle;
			for (uint32_t i = 0; i < members.size() && i < 6; i++) {
				for (const Pair<uint64_t, String> &to : objects[members[i]]->keeps) {
					const int *index = index_of.getptr(to.first);
					if (index && members.has(*index)) {
						circle.push_back(objects[members[i]]->text + ": " + to.second);
						break;
					}
				}
			}
			text = "circle of references: " + String("; ").join(circle);
		} else if (object->node || !object->counted) {
			text = object->text + (object->node ? ", a node that was never freed" : ", never freed");
			if (!named[members[0]].is_empty()) {
				text += ", still named in " + named[members[0]];
			}
		} else {
			text = object->text;
		}
		const int *known = entry_of.getptr(text);
		if (known) {
			entries[*known].count++;
			entries[*known].under += kept.under[t];
		} else {
			entry_of.insert(text, entries.size());
			entries.push_back({ text, 1, kept.under[t] });
		}
	}
	entries.sort();
	if (unknown > 0) {
		entries.push_back({ "made while the engine was closing", unknown, unknown });
	}

	String message = vformat("%d ObjectDB %s leaked at exit:", p_count, p_count == 1 ? "instance was" : "instances were");
	Array list;
	for (const Entry &entry : entries) {
		if (list.size() >= MAX_ENTRIES) {
			message += vformat("\n  and %d more kinds", int(entries.size()) - MAX_ENTRIES);
			break;
		}
		message += "\n  " + (entry.count > 1 ? itos(entry.count) + " x " : String()) + entry.text + (entry.under > entry.count ? vformat(" (%d objects with what it keeps)", entry.under) : String());
		Dictionary told;
		told["what"] = entry.text;
		told["count"] = entry.count;
		told["objects"] = entry.under;
		list.push_back(told);
	}
	WARN_PRINT(message);

	_write_left(p_count, list);
	return true;
}

static void _left_told() {
	if (left_objects) {
		memdelete(left_objects);
		left_objects = nullptr;
		memdelete(left_file);
		left_file = nullptr;
	}
}

void TarragonLeaks::install() {
	TarragonHooks::leaving = &_leaving;
	TarragonHooks::objects_left = [](const uint64_t *p_ids, uint32_t p_count) {
		bool told = false;
		if (left_objects && p_count == 0) {
			_write_left(0, Array());
		} else {
			told = _objects_left(p_ids, p_count);
		}
		_left_told();
		return told;
	};
}
