/**************************************************************************/
/*  tarragon_preview.cpp                                                  */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_preview.h"

#include "core/config/engine.h"
#include "core/config/project_settings.h"
#include "core/io/resource_loader.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "scene/2d/animated_sprite_2d.h"
#include "scene/2d/camera_2d.h"
#include "scene/2d/cpu_particles_2d.h"
#include "scene/2d/gpu_particles_2d.h"
#include "scene/2d/sprite_2d.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/cpu_particles_3d.h"
#include "scene/3d/gpu_particles_3d.h"
#include "scene/3d/light_3d.h"
#include "scene/3d/mesh_instance_3d.h"
#include "scene/3d/skeleton_3d.h"
#include "scene/3d/sprite_3d.h"
#include "scene/3d/world_environment.h"
#include "scene/animation/animation_player.h"
#include "scene/gui/control.h"
#include "scene/main/canvas_layer.h"
#include "scene/main/scene_tree.h"
#include "scene/main/viewport.h"
#include "scene/main/window.h"
#include "scene/resources/3d/primitive_meshes.h"
#include "scene/resources/3d/sky_material.h"
#include "scene/resources/3d/world_3d.h"
#include "scene/resources/animation_library.h"
#include "scene/resources/environment.h"
#include "scene/resources/font.h"
#include "scene/resources/material.h"
#include "scene/resources/packed_scene.h"
#include "scene/resources/shader.h"
#include "scene/resources/shader_include.h"
#include "scene/resources/sky.h"
#include "scene/resources/sprite_frames.h"
#include "scene/theme/theme_db.h"
#include "servers/rendering/rendering_server.h"

static const int SHEET_WIDTH = 2000; // As in tarragon_film.cpp.
static const int FRAMES_ALONE = 12;
static const int FRAMES_IN_ROW = 8;
static const int CELL_ALONE = 320;
static const int CELL_IN_GRID = 250;
static const int CELL_STILL = 1024;
static const double VIDEO_FPS = 30.0;
static const double PARTICLES_AT = 1.0; // Seconds of effects in a still, when none are given.
static const char *PARTICLES_CLIP = "particles"; // Stands for the effect of a scene without animations.
static const double FOV = 30.0;
static const double MARGIN = 1.06;
static const int LOOK_SIZE = 512; // Of the pictures an effect is searched for in.

static const char *GRID_SHADER = R"(shader_type spatial;
render_mode unshaded, cull_disabled, shadows_disabled;
uniform float spacing = 1.0;
uniform float radius = 5.0;
uniform vec3 middle;
varying vec3 world;
void vertex() {
	world = (MODEL_MATRIX * vec4(VERTEX, 1.0)).xyz;
}
void fragment() {
	vec2 at = world.xz / spacing;
	vec2 width = fwidth(at) * 1.5;
	vec2 near = abs(fract(at - 0.5) - 0.5) / max(width, vec2(0.0001));
	float line = 1.0 - min(min(near.x, near.y), 1.0);
	ALBEDO = vec3(0.62);
	ALPHA = line * 0.7 * (1.0 - smoothstep(0.35, 1.0, length(world.xz - middle.xz) / radius));
}
)";

template <typename F>
static void _walk(Node *p_node, const F &p_function) {
	p_function(p_node);
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_walk(p_node->get_child(i), p_function);
	}
}

// Leaves out what is inside of the scene's own viewports.
template <typename F>
static void _walk_shown(Node *p_node, const F &p_function) {
	p_function(p_node);
	for (int i = 0; i < p_node->get_child_count() && !Object::cast_to<Viewport>(p_node); i++) {
		_walk_shown(p_node->get_child(i), p_function);
	}
}

static Array _list(const Vector3 &p_vector) {
	auto rounded = [](double p_value) { return Math::snapped(p_value, 0.001); };
	return Array{ rounded(p_vector.x), rounded(p_vector.y), rounded(p_vector.z) };
}

static Size2i _window_size() {
	return Size2i(MAX(16, int(GLOBAL_GET("display/window/size/viewport_width"))), MAX(16, int(GLOBAL_GET("display/window/size/viewport_height"))));
}

static bool _pixel_art() {
	const int filter = GLOBAL_GET("rendering/textures/canvas_textures/default_texture_filter");
	return filter == Viewport::DEFAULT_CANVAS_ITEM_TEXTURE_FILTER_NEAREST || filter == Viewport::DEFAULT_CANVAS_ITEM_TEXTURE_FILTER_NEAREST_WITH_MIPMAPS;
}

// Where the frames of a sprite's animation start, in seconds. The last entry is its length.
static Vector<double> _sprite_times(const Ref<SpriteFrames> &p_frames, const StringName &p_animation) {
	Vector<double> times;
	double at = 0.0;
	const double speed = MAX(0.001, p_frames->get_animation_speed(p_animation));
	for (int i = 0; i < p_frames->get_frame_count(p_animation); i++) {
		times.push_back(at);
		at += p_frames->get_frame_duration(p_animation, i) / speed;
	}
	times.push_back(at);
	return times;
}

// Whether a shader reads TIME, itself or in a file it includes.
static bool _code_moves(const String &p_code, int p_depth = 0) {
	for (int at = p_code.find("TIME"); at >= 0; at = p_code.find("TIME", at + 4)) {
		const bool starts = at == 0 || !is_ascii_identifier_char(p_code[at - 1]);
		if (starts && (at + 4 >= p_code.length() || !is_ascii_identifier_char(p_code[at + 4]))) {
			return true;
		}
	}
	for (int at = p_code.find("#include"); at >= 0 && p_depth < 8; at = p_code.find("#include", at + 8)) {
		const String path = p_code.substr(at, p_code.find_char('\n', at) - at).get_slicec('"', 1);
		const Ref<ShaderInclude> include = path.begins_with("res://") && ResourceLoader::exists(path) ? Ref<ShaderInclude>(ResourceLoader::load(path)) : Ref<ShaderInclude>();
		if (include.is_valid() && _code_moves(include->get_code(), p_depth + 1)) {
			return true;
		}
	}
	return false;
}

static bool _material_moves(const Ref<Material> &p_material) {
	for (Ref<Material> material = p_material; material.is_valid(); material = material->get_next_pass()) {
		const Ref<ShaderMaterial> custom = material;
		if (custom.is_valid() && custom->get_shader().is_valid() && _code_moves(custom->get_shader()->get_code())) {
			return true;
		}
	}
	return false;
}

static bool _node_moves(Node *p_node) {
	if (CanvasItem *item = Object::cast_to<CanvasItem>(p_node)) {
		return _material_moves(item->get_material());
	}
	GeometryInstance3D *geometry = Object::cast_to<GeometryInstance3D>(p_node);
	if (!geometry) {
		return false;
	}
	bool moves = _material_moves(geometry->get_material_override()) || _material_moves(geometry->get_material_overlay());
	MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(p_node);
	for (int i = 0; instance && instance->get_mesh().is_valid() && !moves && i < instance->get_mesh()->get_surface_count(); i++) {
		moves = _material_moves(instance->get_active_material(i));
	}
	return moves;
}

template <typename T>
static bool _fix_seed(Node *p_node, uint32_t p_seed) {
	T *particles = Object::cast_to<T>(p_node);
	if (particles && !particles->get_use_fixed_seed()) {
		particles->set_use_fixed_seed(true);
		particles->set_seed(p_seed);
	}
	return particles != nullptr;
}

struct Emission {
	int count = 0;
	int emitting = 0;
	bool endless = false;
	double lifetime = 0.0; // The longest.
	double length = 0.0; // Until the last particle of the last burst is gone.
};

template <typename T>
static void _read_emission(Node *p_node, Emission &r_emission) {
	const T *particles = Object::cast_to<T>(p_node);
	if (!particles) {
		return;
	}
	r_emission.count++;
	r_emission.emitting += particles->is_emitting() ? 1 : 0;
	r_emission.endless = r_emission.endless || !particles->get_one_shot();
	const double lifetime = particles->get_lifetime() / MAX(0.01, double(particles->get_speed_scale()));
	r_emission.lifetime = MAX(r_emission.lifetime, lifetime);
	r_emission.length = MAX(r_emission.length, lifetime * (particles->get_one_shot() ? 2.0 - particles->get_explosiveness_ratio() : 1.0));
}

static Emission _emission_of(Node *p_node) {
	Emission emission;
	_walk_shown(p_node, [&](Node *p_each) {
		_read_emission<GPUParticles3D>(p_each, emission);
		_read_emission<CPUParticles3D>(p_each, emission);
		_read_emission<GPUParticles2D>(p_each, emission);
		_read_emission<CPUParticles2D>(p_each, emission);
	});
	return emission;
}

template <typename T>
static void _emit(Node *p_node) {
	if (T *particles = Object::cast_to<T>(p_node)) {
		particles->set_emitting(true);
	}
}

static Ref<Environment> _stage_environment() {
	Ref<ProceduralSkyMaterial> sky_material;
	sky_material.instantiate();
	Ref<Sky> sky;
	sky.instantiate();
	sky->set_material(sky_material);
	Ref<Environment> environment;
	environment.instantiate();
	environment->set_background(Environment::BG_COLOR);
	environment->set_bg_color(Color(0.2, 0.21, 0.23));
	environment->set_sky(sky);
	environment->set_ambient_source(Environment::AMBIENT_SOURCE_SKY);
	environment->set_ambient_light_energy(0.7);
	environment->set_reflection_source(Environment::REFLECTION_SOURCE_SKY);
	return environment;
}

static void _add_lights(Node *p_parent, double p_radius) {
	DirectionalLight3D *key = memnew(DirectionalLight3D);
	key->set_shadow(true);
	key->set_param(Light3D::PARAM_SHADOW_MAX_DISTANCE, p_radius * 14.0);
	p_parent->add_child(key);
	key->set_global_transform(Transform3D(Basis::looking_at(Vector3(-0.7, -1, -1))));
	DirectionalLight3D *fill = memnew(DirectionalLight3D);
	fill->set_color(Color(0.4, 0.42, 0.5));
	p_parent->add_child(fill);
	fill->set_global_transform(Transform3D(Basis::looking_at(Vector3(1, -0.4, 0.6))));
}

static Ref<SpriteFrames> _frames_of(Node *p_node) {
	if (AnimatedSprite2D *flat = Object::cast_to<AnimatedSprite2D>(p_node)) {
		return flat->get_sprite_frames();
	}
	if (AnimatedSprite3D *spatial = Object::cast_to<AnimatedSprite3D>(p_node)) {
		return spatial->get_sprite_frames();
	}
	return Ref<SpriteFrames>();
}

/* The plan */

bool TarragonPreview::_parse_views(const Variant &p_value, String &r_error) {
	static const struct {
		const char *name;
		double yaw;
		double pitch;
	} known_views[] = {
		{ "corner", 35, 15 },
		{ "front", 0, 5 },
		{ "back", 180, 5 },
		{ "side", 90, 5 },
		{ "other_side", -90, 5 },
		{ "top", 0, 89.9 },
	};
	views.clear();
	for (const Variant &given : Array(p_value)) {
		const String text = String(given).strip_edges().to_lower().replace("-side", "_side");
		View view;
		view.name = text;
		bool found = false;
		for (const auto &entry : known_views) {
			if (text == entry.name) {
				view.yaw = entry.yaw;
				view.pitch = entry.pitch;
				found = true;
			}
		}
		const PackedStringArray angles = text.split(":");
		if (!found && angles.size() == 2 && angles[0].is_valid_float() && angles[1].is_valid_float()) {
			view.yaw = angles[0].to_float();
			view.pitch = CLAMP(angles[1].to_float(), -89.9, 89.9);
			found = true;
		}
		if (!found) {
			r_error = vformat("\"%s\" is no view. Views: corner, front (the side that faces +Z), back, side (from +X), other_side, top, or two angles in degrees as YAW:PITCH.", text);
			return false;
		}
		views.push_back(view);
	}
	if (views.is_empty()) {
		views.push_back(View{ "corner", 35, 15 });
	}
	if (views.size() > 4) {
		r_error = "At most four views fit in one request.";
		return false;
	}
	return true;
}

void TarragonPreview::_find_clips(Node *p_node, Vector<Clip> &r_clips) const {
	HashSet<String> taken;
	for (const Clip &clip : r_clips) {
		taken.insert(clip.name);
	}
	// An AnimationTree can show the animations of a player a second time.
	for (const bool players : { true, false }) {
		_walk(p_node, [&](Node *p_each) {
			AnimationMixer *mixer = Object::cast_to<AnimationMixer>(p_each);
			if (!mixer || (Object::cast_to<AnimationPlayer>(p_each) != nullptr) != players) {
				return;
			}
			Node *root = mixer->get_node_or_null(mixer->get_root_node());
			LocalVector<StringName> names;
			mixer->get_animation_list(&names);
			for (const StringName &name : names) {
				const Ref<Animation> animation = mixer->get_animation(name);
				if (animation.is_null() || String(name).get_file() == "RESET" || taken.has(name)) {
					continue;
				}
				taken.insert(name);
				Clip clip;
				clip.name = name;
				clip.length = animation->get_length();
				clip.loops = animation->get_loop_mode() != Animation::LOOP_NONE;
				clip.animation = animation;
				clip.mixer = mixer->get_instance_id();
				clip.root = root ? root->get_instance_id() : p_node->get_instance_id();
				r_clips.push_back(clip);
			}
		});
	}
	_walk(p_node, [&](Node *p_each) {
		const Ref<SpriteFrames> frames = _frames_of(p_each);
		if (frames.is_null()) {
			return;
		}
		for (const String &name : frames->get_animation_names()) {
			if (frames->get_frame_count(name) == 0 || taken.has(name)) {
				continue;
			}
			taken.insert(name);
			Clip clip;
			clip.name = name;
			const Vector<double> times = _sprite_times(frames, name);
			clip.length = times[times.size() - 1];
			clip.loops = frames->get_animation_loop(name);
			clip.mixer = p_each->get_instance_id();
			clip.sprite_animation = name;
			r_clips.push_back(clip);
		}
	});
}

// Animations of another file, to be played on the open scene.
bool TarragonPreview::_add_clips(const String &p_path, Vector<Clip> &r_clips, String &r_error) {
	Node *root = nullptr;
	ObjectID mixer_id;
	_walk(content, [&](Node *p_each) {
		AnimationMixer *mixer = Object::cast_to<AnimationMixer>(p_each);
		if (mixer && !root) {
			root = mixer->get_node_or_null(mixer->get_root_node());
			mixer_id = mixer->get_instance_id();
		}
	});
	root = root ? root : content;

	Vector<Clip> added;
	auto add = [&](const StringName &p_name, const Ref<Animation> &p_animation) {
		if (p_animation.is_null() || p_name == SNAME("RESET")) {
			return;
		}
		Clip clip;
		clip.name = p_name;
		clip.length = p_animation->get_length();
		clip.loops = p_animation->get_loop_mode() != Animation::LOOP_NONE;
		clip.animation = p_animation;
		clip.mixer = mixer_id;
		clip.root = root->get_instance_id();
		added.push_back(clip);
	};

	const Ref<Resource> resource = ResourceLoader::load(p_path);
	const Ref<Animation> single = resource;
	const Ref<AnimationLibrary> library = resource;
	const Ref<PackedScene> packed = resource;
	if (single.is_valid()) {
		add(p_path.get_file().get_basename(), single);
	} else if (library.is_valid()) {
		LocalVector<StringName> names;
		library->get_animation_list(&names);
		for (const StringName &name : names) {
			add(name, library->get_animation(name));
		}
	} else if (packed.is_valid()) {
		String error;
		Node *other = _instantiate(p_path, error);
		if (other) {
			Vector<Clip> found;
			_find_clips(other, found);
			for (const Clip &clip : found) {
				add(clip.name, clip.animation);
			}
			memdelete(other);
		}
	} else if (resource.is_valid()) {
		// A resource of the project's own type that has libraries or animations in it.
		List<PropertyInfo> properties;
		resource->get_property_list(&properties);
		for (const PropertyInfo &property : properties) {
			if (property.type != Variant::OBJECT || !(property.usage & PROPERTY_USAGE_STORAGE)) {
				continue;
			}
			const Variant value = resource->get(property.name);
			const Ref<AnimationLibrary> held = value;
			add(property.name, Ref<Animation>(value));
			if (held.is_valid()) {
				LocalVector<StringName> names;
				held->get_animation_list(&names);
				for (const StringName &name : names) {
					add(name, held->get_animation(name));
				}
			}
		}
	} else {
		r_error = vformat("%s did not load.", p_path);
		return false;
	}
	if (added.is_empty()) {
		r_error = vformat("%s holds no animations.", p_path);
		return false;
	}
	// They come first, and hide those of the same name.
	for (const Clip &clip : r_clips) {
		bool hidden = false;
		for (const Clip &other : added) {
			hidden = hidden || other.name == clip.name;
		}
		if (!hidden) {
			added.push_back(clip);
		}
	}
	r_clips = added;
	return true;
}

bool TarragonPreview::_plan(String &r_error) {
	const Array targets = params.get("targets", Array());
	if (targets.is_empty()) {
		r_error = "There is nothing to draw.";
		return false;
	}

	if (!animations) {
		if (targets.size() * views.size() > TarragonFilm::MAX_FRAMES) {
			r_error = vformat("%d pictures are more than the %d one request may draw.", targets.size() * views.size(), TarragonFilm::MAX_FRAMES);
			return false;
		}
		for (const Variant &target : targets) {
			Item item;
			item.target = target;
			Moment moment;
			moment.time = params.has("at") ? MAX(0.0, double(params["at"])) : -1.0; // Known once the scene is open.
			item.moments.push_back(moment);
			items.push_back(item);
		}
		return true;
	}

	Item probe;
	probe.target = targets[0];
	if (!_open(probe, r_error)) {
		return false;
	}
	Vector<Clip> clips;
	_find_clips(content, clips);
	const String clips_path = params.get("clips", "");
	if (!clips_path.is_empty() && !_add_clips(clips_path, clips, r_error)) {
		return false;
	}
	const Emission emission = _emission_of(shown);
	if (clips.is_empty() && emission.count > 0) {
		Clip clip;
		clip.name = PARTICLES_CLIP;
		clip.length = MIN(emission.length, 10.0);
		clip.loops = emission.endless;
		clips.push_back(clip);
	}
	PackedStringArray names;
	for (const Clip &clip : clips) {
		Dictionary entry;
		entry["name"] = clip.name;
		entry["length"] = Math::snapped(clip.length, 0.001);
		entry["loops"] = clip.loops;
		known.push_back(entry);
		names.push_back(clip.name);
	}
	if (clips.is_empty()) {
		r_error = vformat("%s has no animations: no AnimationPlayer, AnimationTree or AnimatedSprite in it has any, and it has no particles. \"clips\" plays those of another file on it.", probe.target);
		return false;
	}

	Vector<int> wanted;
	const Array given = params.get("animations", Array());
	for (const Variant &each : given) {
		const String name = each;
		int found = names.find(name);
		// "Walk" also finds "library/walk".
		for (int i = 0; found < 0 && i < names.size(); i++) {
			if (names[i].nocasecmp_to(name) == 0 || names[i].get_file().nocasecmp_to(name) == 0) {
				found = i;
			}
		}
		if (found < 0) {
			r_error = vformat("%s has no animation \"%s\". It has: %s.", probe.target, name, String(", ").join(names));
			return false;
		}
		wanted.push_back(found);
	}
	for (int i = 0; given.is_empty() && i < clips.size(); i++) {
		wanted.push_back(i);
	}

	const bool single = wanted.size() == 1;
	int frames = int(params.get("frames", 0));
	const bool frames_given = frames > 0;
	frames = CLAMP(frames_given ? frames : (single ? FRAMES_ALONE : FRAMES_IN_ROW), 1, TarragonFilm::MAX_FRAMES / views.size());
	const int most = TarragonFilm::MAX_FRAMES / (frames * views.size());
	if (wanted.size() > most) {
		notes.push_back(vformat("%d of %d animations are drawn, the most that fit with %d frames each. \"animations\" in this answer lists them all.", most, wanted.size(), frames));
		wanted.resize(most);
	}

	for (const int index : wanted) {
		const Clip &clip = clips[index];
		Item item;
		item.target = probe.target;
		item.animation = clip.name;
		const double from = CLAMP(double(params.get("from", 0.0)), 0.0, clip.length);
		const double to = params.has("to") ? CLAMP(double(params["to"]), from, clip.length) : clip.length;
		// The end of a loop is its beginning.
		const bool open_end = clip.loops && to >= clip.length;

		Vector<double> sprite_times;
		if (clip.sprite_animation != StringName()) {
			sprite_times = _sprite_times(_frames_of(ObjectDB::get_instance<Node>(clip.mixer)), clip.sprite_animation);
		}
		if (!sprite_times.is_empty()) {
			// The frames themselves, all of them when there is room.
			Vector<int> inside;
			for (int i = 0; i + 1 < sprite_times.size(); i++) {
				if (sprite_times[i] >= from - CMP_EPSILON && sprite_times[i] <= to) {
					inside.push_back(i);
				}
			}
			const int count = MIN(inside.size(), single && !frames_given ? 60 / int(views.size()) : frames);
			for (int i = 0; i < count; i++) {
				Moment moment;
				moment.sprite_frame = inside[i * inside.size() / count];
				moment.time = sprite_times[moment.sprite_frame];
				item.moments.push_back(moment);
			}
		} else {
			const int count = to - from < CMP_EPSILON ? 1 : frames;
			const int steps = MAX(1, open_end ? count : count - 1);
			for (int i = 0; i < count; i++) {
				Moment moment;
				moment.time = from + (to - from) * i / steps;
				item.moments.push_back(moment);
			}
		}
		if (item.moments.is_empty()) {
			r_error = vformat("The animation \"%s\" has nothing between %s and %s seconds.", clip.name, rtos(from), rtos(to));
			return false;
		}
		items.push_back(item);
	}
	_close();
	return true;
}

// Gives each picture its place in the sheet.
void TarragonPreview::_plan_films() {
	const String base = String(items[0].target).get_file().get_basename();
	const bool rows = animations && (items.size() > 1 || views.size() > 1);

	Ref<TarragonFilm> sheet;
	sheet.instantiate();
	sheet->labels_above = true;
	sheet->name = items.size() == 1 ? base : (animations ? base + "_animations" : String("scenes"));
	if (items.size() == 1 && animations) {
		sheet->name += "_" + items[0].animation;
	}
	sheet->name = sheet->name.replace("/", "_").validate_filename();
	int longest = 0;
	for (const Item &item : items) {
		longest = MAX(longest, int(item.moments.size()));
	}
	frame_columns = rows ? longest : (animations ? 0 : int(views.size() > 1 ? views.size() : 0));

	int next = 0;
	for (Item &item : items) {
		const int stride = rows ? longest : item.moments.size();
		for (int m = 0; m < item.moments.size(); m++) {
			item.moments.write[m].shots.push_back(Shot{ 0, next + m, stride });
		}
		for (int v = 0; v < views.size(); v++) {
			for (int m = 0; m < stride; m++) {
				TarragonFilm::Frame frame;
				if (m < item.moments.size()) {
					const Moment &moment = item.moments[m];
					PackedStringArray label;
					if (items.size() > 1) {
						label.push_back(animations ? item.animation : item.target.get_file());
					}
					if (views.size() > 1) {
						label.push_back(views[v].name);
					}
					if (moment.sprite_frame >= 0) {
						label.push_back("#" + itos(moment.sprite_frame));
					}
					if (animations) {
						label.push_back(String::num(moment.time, 2).pad_decimals(2) + "s");
					}
					frame.label = String(" ").join(label);
				}
				sheet->frames.push_back(frame);
			}
		}
		next += stride * views.size();
	}
	films.push_back(sheet);

	if (!animations || !bool(params.get("video", false))) {
		return;
	}
	if (items.size() > 1) {
		notes.push_back("No video: it shows one animation, and this request draws several.");
		return;
	}
	Item &item = items.write[0];
	double length = 0.0;
	for (const Variant &entry : known) {
		if (Dictionary(entry)["name"] == item.animation) {
			length = Dictionary(entry)["length"];
		}
	}
	const double from = item.moments[0].time;
	const double to = params.has("to") ? CLAMP(double(params["to"]), from, length) : length;
	const double fps = MIN(VIDEO_FPS, TarragonFilm::MAX_FRAMES / MAX(0.001, to - from));
	Ref<TarragonFilm> video;
	video.instantiate();
	video->name = sheet->name;
	video->sheet = false;
	video->video = true;
	video->every = 1;
	video->ticks_per_second = fps;
	for (int i = 0; i < TarragonFilm::MAX_FRAMES && (i == 0 || from + i / fps < to - CMP_EPSILON); i++) {
		TarragonFilm::Frame frame;
		frame.tick = i;
		video->frames.push_back(frame);
		Moment moment;
		moment.time = from + i / fps;
		moment.shots.push_back(Shot{ 1, i, 0 });
		item.moments.push_back(moment);
	}
	films.push_back(video);
	struct Earlier {
		bool operator()(const Moment &p_a, const Moment &p_b) const { return p_a.time < p_b.time; }
	};
	item.moments.sort_custom<Earlier>();
}

/* Opening a scene */

Node *TarragonPreview::_instantiate(const String &p_path, String &r_error) {
	const Ref<Resource> resource = ResourceLoader::load(p_path);
	if (resource.is_null()) {
		r_error = vformat("%s did not load.", p_path);
		return nullptr;
	}
	const Ref<PackedScene> packed = resource;
	if (packed.is_valid()) {
		Node *node = packed->instantiate();
		if (!node) {
			r_error = vformat("%s could not be instantiated.", p_path);
		}
		return node;
	}
	const Ref<Mesh> mesh = resource;
	const Ref<Material> material = resource;
	if (mesh.is_valid() || material.is_valid()) {
		MeshInstance3D *instance = memnew(MeshInstance3D);
		if (mesh.is_valid()) {
			instance->set_mesh(mesh);
		} else {
			Ref<SphereMesh> sphere;
			sphere.instantiate();
			instance->set_mesh(sphere);
			instance->set_material_override(material);
		}
		return instance;
	}
	const Ref<Texture2D> texture = resource;
	if (texture.is_valid()) {
		Sprite2D *flat = memnew(Sprite2D);
		flat->set_texture(texture);
		return flat;
	}
	const Ref<SpriteFrames> frames = resource;
	if (frames.is_valid()) {
		AnimatedSprite2D *flat = memnew(AnimatedSprite2D);
		flat->set_sprite_frames(frames);
		const Vector<String> names = frames->get_animation_names();
		if (!names.is_empty() && !frames->has_animation(flat->get_animation())) {
			flat->set_animation(names[0]);
		}
		return flat;
	}
	const bool clips = Ref<Animation>(resource).is_valid() || Ref<AnimationLibrary>(resource).is_valid();
	r_error = clips ? vformat("%s holds animations and no model. Give the model as the target and this file as \"clips\".", p_path) : vformat("%s is a %s. A scene, mesh, material, texture or SpriteFrames can be drawn.", p_path, resource->get_class());
	return nullptr;
}

// Hides everything but p_node, what is under it and what it stands on.
void TarragonPreview::_show_only(Node *p_node) {
	for (Node *at = p_node; at != content && at->get_parent(); at = at->get_parent()) {
		Node *parent = at->get_parent();
		for (int i = 0; i < parent->get_child_count(); i++) {
			Node *other = parent->get_child(i);
			if (other != at) {
				_walk(other, [](Node *p_each) {
					if (Node3D *spatial = Object::cast_to<Node3D>(p_each)) {
						spatial->hide();
					} else if (CanvasItem *item = Object::cast_to<CanvasItem>(p_each)) {
						item->hide();
					} else if (CanvasLayer *layer = Object::cast_to<CanvasLayer>(p_each)) {
						layer->hide();
					}
				});
			}
		}
	}
}

// The method tracks of an animation call the project's code, and can free nodes.
static Ref<Animation> _without_methods(const Ref<Animation> &p_animation) {
	Ref<Animation> copy;
	for (int i = 0; i < p_animation->get_track_count(); i++) {
		if (p_animation->track_get_type(i) == Animation::TYPE_METHOD) {
			if (copy.is_null()) {
				copy = p_animation->duplicate();
			}
			copy->track_set_enabled(i, false);
		}
	}
	return copy.is_valid() ? copy : p_animation;
}

void TarragonPreview::_mute(AnimationMixer *p_mixer) const {
	LocalVector<StringName> libraries;
	p_mixer->get_animation_library_list(&libraries);
	for (const StringName &library_name : libraries) {
		const Ref<AnimationLibrary> library = p_mixer->get_animation_library(library_name);
		LocalVector<StringName> names;
		library->get_animation_list(&names);
		Ref<AnimationLibrary> quiet;
		quiet.instantiate();
		bool changed = false;
		for (const StringName &name : names) {
			const Ref<Animation> animation = library->get_animation(name);
			const Ref<Animation> muted = _without_methods(animation);
			changed = changed || muted != animation;
			quiet->add_animation(name, muted);
		}
		if (changed) {
			p_mixer->remove_animation_library(library_name);
			p_mixer->add_animation_library(library_name, quiet);
		}
	}
}

bool TarragonPreview::_open(const Item &p_item, String &r_error) {
	holder = memnew(Node);
	holder->set_name("TarragonPreview");
	holder->set_process_mode(Node::PROCESS_MODE_ALWAYS); // An autoload may pause the tree.
	tree->get_root()->add_child(holder);

	const Window *root = tree->get_root();
	for (int i = 0; i < views.size(); i++) {
		SubViewport *viewport = memnew(SubViewport);
		viewport->set_size(Size2i(64, 64));
		viewport->set_update_mode(SubViewport::UPDATE_ALWAYS);
		viewport->set_disable_input(true);
		viewport->set_default_canvas_item_texture_filter(root->get_default_canvas_item_texture_filter());
		viewport->set_default_canvas_item_texture_repeat(root->get_default_canvas_item_texture_repeat());
		if (i == 0) {
			viewport->set_use_own_world_3d(true);
		}
		holder->add_child(viewport);
		if (i > 0) {
			viewport->set_world_3d(viewports[0]->find_world_3d());
		}
		viewports.push_back(viewport);
	}

	// With the editor's hint on, tool scripts do what they do in the editor, other
	// scripts get a placeholder that holds the exported properties, bodies do not
	// fall and nothing plays by itself. It is off again before a frame is drawn,
	// or collision shapes and paths would be in the picture.
	const bool hint = Engine::get_singleton()->is_editor_hint();
	const bool scripting = ScriptServer::is_scripting_enabled();
	const Ref<Resource> loaded = ResourceLoader::load(p_item.target); // With scripting on, so that scripts compile.
	if (!scripts) {
		ScriptServer::set_scripting_enabled(false);
		Engine::get_singleton()->set_editor_hint(true);
	}
	content = _instantiate(p_item.target, r_error);
	if (content) {
		if (!scripts) {
			// The same particles each time, so that the camera fits what is drawn.
			uint32_t seed = 1;
			_walk(content, [&](Node *p_each) {
				seed += _fix_seed<GPUParticles3D>(p_each, seed) || _fix_seed<CPUParticles3D>(p_each, seed) || _fix_seed<GPUParticles2D>(p_each, seed) || _fix_seed<CPUParticles2D>(p_each, seed) ? 1 : 0;
			});
		}
		viewports[0]->add_child(content);
	}
	if (!scripts) {
		Engine::get_singleton()->set_editor_hint(hint);
		ScriptServer::set_scripting_enabled(scripting);
	}
	if (!content) {
		return false;
	}

	shown = content;
	const String node_path = params.get("node", "");
	if (!node_path.is_empty()) {
		shown = content->get_node_or_null(NodePath(node_path));
		if (!shown) {
			r_error = vformat("%s has no node \"%s\".", p_item.target, node_path);
			return false;
		}
		_show_only(shown);
	}

	bool geometry = false;
	bool canvas = false;
	bool camera_2d = false;
	Camera3D *camera_3d = nullptr;
	timed = scripts;
	bool particles_3d = false;
	bool moving_shader = false;
	_walk_shown(shown, [&](Node *p_each) {
		particles_3d = particles_3d || Object::cast_to<GPUParticles3D>(p_each) || Object::cast_to<CPUParticles3D>(p_each);
		moving_shader = moving_shader || _node_moves(p_each);
		geometry = geometry || Object::cast_to<GeometryInstance3D>(p_each);
		canvas = canvas || Object::cast_to<CanvasItem>(p_each);
		timed = timed || Object::cast_to<GPUParticles3D>(p_each) || Object::cast_to<CPUParticles3D>(p_each) || Object::cast_to<GPUParticles2D>(p_each) || Object::cast_to<CPUParticles2D>(p_each) || p_each->is_class("SpringBoneSimulator3D");
	});
	_walk_shown(content, [&](Node *p_each) {
		Camera2D *flat = Object::cast_to<Camera2D>(p_each);
		camera_2d = camera_2d || (flat && flat->is_enabled());
		Camera3D *spatial = Object::cast_to<Camera3D>(p_each);
		if (spatial && (!camera_3d || (spatial->is_current() && !camera_3d->is_current()))) {
			camera_3d = spatial;
		}
	});
	if (moving_shader && !timed) {
		// The time of shaders cannot be set, so it has to pass.
		if (animations ? items.size() == 1 : p_item.moments[0].time > 0.0) {
			timed = true;
		} else if (animations && items.size() > 1) {
			const String text = "Some shaders of this scene move with time. They hardly move in a sheet of several animations. Name one animation to see it played.";
			if (!notes.has(text)) {
				notes.push_back(text);
			}
		}
	}
	const bool own_wanted = !animations && node_path.is_empty() && !params.has("views");
	if (geometry || (!canvas && Object::cast_to<Node3D>(shown))) {
		kind = KIND_3D;
	} else if (Object::cast_to<Control>(content) || Object::cast_to<CanvasLayer>(content) || (camera_2d && own_wanted)) {
		kind = KIND_UI;
	} else {
		kind = KIND_2D;
	}
	own_camera = kind == KIND_3D && own_wanted && camera_3d;

	looking = particles_3d && kind == KIND_3D && !own_camera && !_is_lit();

	if (kind != KIND_3D && views.size() > 1) {
		r_error = vformat("%s is a 2D scene, which has one view.", p_item.target);
		return false;
	}
	if (kind == KIND_UI) {
		viewports[0]->set_size(_window_size());
	} else if (kind == KIND_2D) {
		_walk(content, [](Node *p_each) {
			if (Camera2D *flat = Object::cast_to<Camera2D>(p_each)) {
				flat->set_enabled(false);
			}
		});
	}
	if (own_camera) {
		viewports[0]->set_size(_window_size());
		camera_3d->make_current();
	} else if (kind == KIND_3D) {
		_walk(content, [](Node *p_each) {
			if (CanvasLayer *layer = Object::cast_to<CanvasLayer>(p_each)) {
				layer->hide();
			} else if (CanvasItem *item = Object::cast_to<CanvasItem>(p_each)) {
				item->hide();
			}
		});
		for (SubViewport *viewport : viewports) {
			Camera3D *camera = memnew(Camera3D);
			viewport->add_child(camera);
			camera->make_current();
			cameras.push_back(camera);
		}
	}

	bool plays = false;
	_walk(content, [&](Node *p_each) {
		AnimationMixer *mixer = Object::cast_to<AnimationMixer>(p_each);
		if (!scripts) {
			if (Variant(p_each->get_script()).get_type() == Variant::OBJECT) {
				p_each->set_process(false);
				p_each->set_physics_process(false);
			}
			if (mixer) {
				_mute(mixer);
			}
		}
		if (animations) {
			if (mixer) {
				mixer->set_active(false); // The animation is played by a player of the preview's own.
			}
			return;
		}
		// What starts by itself in the game starts here too.
		AnimationPlayer *autoplayer = Object::cast_to<AnimationPlayer>(p_each);
		if (autoplayer && !scripts && !String(autoplayer->get_autoplay()).is_empty()) {
			autoplayer->play(autoplayer->get_autoplay());
			timed = timed || p_item.moments[0].time > 0.0;
			plays = true;
		}
	});

	// Many effects wait for a script to start them.
	const Emission emission = _emission_of(shown);
	started = emission.count > 0 && emission.emitting == 0 && !plays && !scripts && (!animations || p_item.animation == PARTICLES_CLIP);
	if (started) {
		_walk_shown(shown, [](Node *p_each) {
			_emit<GPUParticles3D>(p_each);
			_emit<CPUParticles3D>(p_each);
			_emit<GPUParticles2D>(p_each);
			_emit<CPUParticles2D>(p_each);
		});
	}
	// A burst shows best while it is young.
	show_at = emission.count == 0 || emission.endless ? PARTICLES_AT : MIN(PARTICLES_AT, emission.lifetime * 0.4);
	return true;
}

void TarragonPreview::_close() {
	if (holder) {
		holder->get_parent()->remove_child(holder);
		memdelete(holder);
	}
	holder = nullptr;
	content = nullptr;
	shown = nullptr;
	player = nullptr;
	sprite = nullptr;
	viewports.clear();
	cameras.clear();
}

bool TarragonPreview::_start_clip(const Clip &p_clip) {
	if (p_clip.animation.is_null() && p_clip.sprite_animation == StringName()) {
		return true; // The particles were started with the scene.
	}
	if (p_clip.animation.is_null()) {
		sprite = ObjectDB::get_instance<Node>(p_clip.mixer);
		sprite_animation = p_clip.sprite_animation;
		return sprite != nullptr;
	}
	Node *root = ObjectDB::get_instance<Node>(p_clip.root);
	const AnimationMixer *source = ObjectDB::get_instance<AnimationMixer>(p_clip.mixer);
	if (!root) {
		return false;
	}
	player = memnew(AnimationPlayer);
	player->set_callback_mode_process(AnimationMixer::ANIMATION_CALLBACK_MODE_PROCESS_MANUAL);
	viewports[0]->add_child(player);
	player->set_root_node(player->get_path_to(root));
	if (source) {
		// With a root motion track the model stays in place, as in the game.
		player->set_root_motion_track(source->get_root_motion_track());
		player->set_callback_mode_discrete(source->get_callback_mode_discrete());
	}
	Ref<AnimationLibrary> library;
	library.instantiate();
	const Ref<Animation> animation = p_clip.animation;
	library->add_animation(SNAME("shown"), scripts ? animation : _without_methods(animation));
	player->add_animation_library(StringName(), library);
	player->play(SNAME("shown"));
	player->seek(0.0, true, true);
	return true;
}

// Tracks that move nothing, because what they name is not in the scene.
Array TarragonPreview::_missing_tracks(const Clip &p_clip, int &r_count) const {
	Array missing;
	r_count = 0;
	const Ref<Animation> animation = p_clip.animation;
	Node *root = ObjectDB::get_instance<Node>(p_clip.root);
	if (animation.is_null() || !root) {
		return missing;
	}
	HashSet<String> listed;
	for (int i = 0; i < animation->get_track_count(); i++) {
		const NodePath path = animation->track_get_path(i);
		const Animation::TrackType type = animation->track_get_type(i);
		Node *node = root->get_node_or_null(NodePath(path.get_names(), path.is_absolute()));
		bool good = node != nullptr;
		if (node && path.get_subname_count() > 0) {
			Skeleton3D *skeleton = Object::cast_to<Skeleton3D>(node);
			MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(node);
			if (type == Animation::TYPE_POSITION_3D || type == Animation::TYPE_ROTATION_3D || type == Animation::TYPE_SCALE_3D) {
				good = skeleton && skeleton->find_bone(path.get_subname(0)) >= 0;
			} else if (type == Animation::TYPE_BLEND_SHAPE) {
				good = instance && instance->find_blend_shape_by_name(path.get_subname(0)) >= 0;
			} else if (type == Animation::TYPE_VALUE || type == Animation::TYPE_BEZIER) {
				node->get_indexed(path.get_subnames(), &good);
			}
		}
		if (!good) {
			r_count++;
			if (!listed.has(String(path)) && missing.size() < 8) {
				listed.insert(String(path));
				missing.push_back(String(path));
			}
		}
	}
	return missing;
}

/* Measuring */

void TarragonPreview::_add_box(const Transform3D &p_transform, const AABB &p_box) {
	// Particles that have not been emitted have bounds from here to infinity.
	if (!p_transform.is_finite() || !p_box.is_finite() || p_box.get_longest_axis_size() > 1e6) {
		return;
	}
	for (int i = 0; i < 8; i++) {
		points.push_back(p_transform.xform(p_box.get_endpoint(i)));
	}
}

// The bounds of the vertices each bone moves. A bone that moves none has a negative size.
const Vector<AABB> &TarragonPreview::_bone_bounds(const RID &p_mesh) {
	if (!bone_bounds.has(p_mesh)) {
		Vector<AABB> boxes;
		RenderingServer *rs = RenderingServer::get_singleton();
		for (int s = 0; s < rs->mesh_get_surface_count(p_mesh); s++) {
			const RenderingServerTypes::SurfaceData surface = rs->mesh_get_surface(p_mesh, s);
			for (int b = 0; b < surface.bone_aabbs.size(); b++) {
				if (b >= boxes.size()) {
					boxes.push_back(AABB(Vector3(), Vector3(-1, -1, -1)));
				}
				if (surface.bone_aabbs[b].size.x < 0) {
					continue;
				}
				const AABB box = surface.mesh_to_skeleton_xform.xform(surface.bone_aabbs[b]);
				boxes.write[b] = boxes[b].size.x < 0 ? box : boxes[b].merge(box);
			}
		}
		bone_bounds[p_mesh] = boxes;
	}
	return bone_bounds[p_mesh];
}

void TarragonPreview::_add_skinned(MeshInstance3D *p_instance) {
	const Ref<SkinReference> skin = p_instance->get_skin_reference();
	const Vector<AABB> &boxes = _bone_bounds(p_instance->get_mesh()->get_rid());
	RenderingServer *rs = RenderingServer::get_singleton();
	const Transform3D transform = p_instance->get_global_transform();
	const int count = MIN(boxes.size(), rs->skeleton_get_bone_count(skin->get_skeleton()));
	bool any = false;
	for (int i = 0; i < count; i++) {
		if (boxes[i].size.x >= 0) {
			_add_box(transform * rs->skeleton_bone_get_transform(skin->get_skeleton(), i), boxes[i]);
			any = true;
		}
	}
	if (!any) {
		_add_box(transform, p_instance->get_aabb());
	}
}

void TarragonPreview::_measure_3d(Node *p_node) {
	_walk_shown(p_node, [&](Node *p_each) {
		GeometryInstance3D *geometry = Object::cast_to<GeometryInstance3D>(p_each);
		if (!geometry || !geometry->is_visible_in_tree() || geometry->get_cast_shadows_setting() == GeometryInstance3D::SHADOW_CASTING_SETTING_SHADOWS_ONLY) {
			return;
		}
		MeshInstance3D *instance = Object::cast_to<MeshInstance3D>(p_each);
		if (instance && instance->get_mesh().is_valid() && instance->get_skin_reference().is_valid()) {
			_add_skinned(instance);
			return;
		}
		AABB box = geometry->get_aabb();
		if (GPUParticles3D *particles = Object::cast_to<GPUParticles3D>(p_each)) {
			box = particles->capture_aabb();
		} else if (CPUParticles3D *cpu_particles = Object::cast_to<CPUParticles3D>(p_each)) {
			box = cpu_particles->capture_aabb();
		}
		if (box.has_volume() || box.has_surface()) {
			_add_box(geometry->get_global_transform(), box);
		}
	});
}

void TarragonPreview::_measure_2d(Node *p_node) {
	_walk_shown(p_node, [&](Node *p_each) {
		CanvasItem *item = Object::cast_to<CanvasItem>(p_each);
		if (!item || !item->is_visible_in_tree() || (kind == KIND_2D && item->get_canvas_layer_node())) {
			return;
		}
		Rect2 box;
#ifdef DEBUG_ENABLED
		box = item->_edit_get_rect();
#endif
		if (GPUParticles2D *particles = Object::cast_to<GPUParticles2D>(p_each)) {
			box = particles->capture_rect();
		}
		if (!box.has_area()) {
			return;
		}
		box = (kind == KIND_UI ? item->get_global_transform_with_canvas() : item->get_global_transform()).xform(box);
		rect = rect_set ? rect.merge(box) : box;
		rect_set = true;
	});
}

void TarragonPreview::_measure() {
	if (kind == KIND_3D) {
		if (!own_camera) {
			_measure_3d(shown);
			if (looking) {
				_look();
			}
		}
	} else {
		_measure_2d(shown);
	}
}

// Finds what differs from the background in the picture of each view.
void TarragonPreview::_look() {
	const Color back = _stage_environment()->get_bg_color();
	for (int v = 0; v < seen.size(); v++) {
		const Ref<Image> image = viewports[v]->get_texture()->get_image();
		if (image.is_null() || image->is_empty()) {
			continue;
		}
		image->convert(Image::FORMAT_RGB8);
		const Vector<uint8_t> data = image->get_data();
		const uint8_t *pixel = data.ptr();
		const Size2i size = image->get_size();
		Rect2i found;
		for (int y = 0; y < size.y; y++) {
			for (int x = 0; x < size.x; x++, pixel += 3) {
				if (Math::abs(pixel[0] - back.r * 255) + Math::abs(pixel[1] - back.g * 255) + Math::abs(pixel[2] - back.b * 255) > 12) {
					const Rect2i one(x, y, 1, 1);
					found = found.has_area() ? found.merge(one) : one;
				}
			}
		}
		if (found.has_area()) {
			const Rect2 part(Vector2(found.position) / size, Vector2(found.size) / size);
			seen.write[v] = seen[v].has_area() ? seen[v].merge(part) : part;
		}
	}
}

// False when nothing was seen, or when some of it was outside of the picture.
bool TarragonPreview::_is_seen() const {
	for (const Rect2 &part : seen) {
		if (!part.has_area() || part.position.x <= 0.0 || part.position.y <= 0.0 || part.get_end().x >= 1.0 || part.get_end().y >= 1.0) {
			return false;
		}
	}
	return looking && !seen.is_empty();
}

bool TarragonPreview::_is_lit() const {
	bool lit = false;
	_walk(content, [&](Node *p_each) {
		const DirectionalLight3D *light = Object::cast_to<DirectionalLight3D>(p_each);
		lit = lit || (light && light->is_visible_in_tree()) || Object::cast_to<WorldEnvironment>(p_each);
	});
	return lit;
}

// Returns half of the height the picture has at a distance of one.
double TarragonPreview::_zoom_camera(Camera3D *p_camera, int p_view) {
	const double slope = Math::tan(Math::deg_to_rad(FOV) * 0.5);
	const Rect2 part = seen[p_view].grow(2.0 / LOOK_SIZE);
	const Vector2 middle = (part.get_center() * 2.0 - Vector2(1, 1)) * Vector2(slope, -slope);
	const double half = MAX(part.size.y, part.size.x * cell.y / cell.x) * slope * 1.1;
	p_camera->set_global_transform(seen_from[p_view]);
	p_camera->set_frustum(half * 2.0 * seen_depth.x, middle * seen_depth.x, seen_depth.x, seen_depth.y);
	return half;
}

/* Framing */

static Basis _view_basis(double p_yaw, double p_pitch) {
	return Basis(Vector3(0, 1, 0), Math::deg_to_rad(p_yaw)) * Basis(Vector3(1, 0, 0), Math::deg_to_rad(-p_pitch));
}

// The closest camera from which every point is inside the picture. In the axes of
// the camera, a point is right of the left edge when x + z * slope is no more than
// middle + distance * slope, and so on for the other edges.
void TarragonPreview::_place_camera(Camera3D *p_camera, const View &p_view, const Size2 &p_size) {
	const Basis basis = _view_basis(p_view.yaw, p_view.pitch);
	const Basis inverse = basis.transposed();
	const double slope_y = Math::tan(Math::deg_to_rad(FOV) * 0.5) / MARGIN;
	const double slope_x = slope_y * p_size.x / p_size.y;
	double right = -INFINITY;
	double left = -INFINITY;
	double up = -INFINITY;
	double down = -INFINITY;
	double nearest = -INFINITY;
	double farthest = INFINITY;
	for (const Vector3 &point : points) {
		const Vector3 at = inverse.xform(point);
		right = MAX(right, at.x + at.z * slope_x);
		left = MAX(left, -at.x + at.z * slope_x);
		up = MAX(up, at.y + at.z * slope_y);
		down = MAX(down, -at.y + at.z * slope_y);
		nearest = MAX(nearest, double(at.z));
		farthest = MIN(farthest, double(at.z));
	}
	const double depth = MAX(nearest - farthest, 0.001);
	double distance = MAX((right + left) * 0.5 / slope_x, (up + down) * 0.5 / slope_y);
	distance = MAX(distance, nearest + depth * 0.05);
	p_camera->set_global_transform(Transform3D(basis, basis.xform(Vector3((right - left) * 0.5, (up - down) * 0.5, distance))));
	const double near_plane = MAX((distance - nearest) * 0.5, (distance - farthest) * 0.0005);
	p_camera->set_perspective(FOV, near_plane, (distance - farthest) * 4.0 + depth);
}

// Light, a background and a floor for a model that brings none.
void TarragonPreview::_light_stage() {
	if (_is_lit() || own_camera) {
		return;
	}

	AABB box(points[0], Vector3());
	for (const Vector3 &point : points) {
		box.expand_to(point);
	}
	const double radius = seen_radius > 0.0 ? seen_radius : MAX(box.size.length() * 0.5, 0.001);

	const Ref<Environment> environment = _stage_environment();
	for (Camera3D *camera : cameras) {
		camera->set_environment(environment);
	}

	_add_lights(viewports[0], radius);

	// Most models stand on the origin.
	double level = Math::abs(box.position.y) < box.size.y * 0.25 ? 0.0 : double(box.position.y);
	if (seen_radius > 0.0) {
		level = box.position.y <= 0.0 && box.get_end().y >= 0.0 ? 0.0 : double(box.get_center().y) - seen_radius;
	}
	// A round number of 1, 2 or 5, with two to five lines from the middle to the edge.
	const double decade = Math::pow(10.0, Math::floor(Math::log(radius / 5.0) / Math::log(10.0)));
	grid_step = decade * 10.0;
	for (const double factor : { 5.0, 2.0, 1.0 }) {
		if (decade * factor >= radius / 5.0) {
			grid_step = decade * factor;
		}
	}
	grid_step = Math::snapped(grid_step, decade);
	Ref<Shader> shader;
	shader.instantiate();
	shader->set_code(GRID_SHADER);
	Ref<ShaderMaterial> material;
	material.instantiate();
	material->set_shader(shader);
	material->set_render_priority(Material::RENDER_PRIORITY_MIN); // Under all else that is transparent.
	material->set_shader_parameter("spacing", grid_step);
	material->set_shader_parameter("radius", radius * 5.0);
	material->set_shader_parameter("middle", box.get_center());
	Ref<PlaneMesh> plane;
	plane.instantiate();
	plane->set_size(Size2(radius * 10.0, radius * 10.0));
	plane->set_material(material);
	MeshInstance3D *ground = memnew(MeshInstance3D);
	ground->set_mesh(plane);
	viewports[0]->add_child(ground);
	const Vector3 middle = box.get_center();
	ground->set_global_position(Vector3(middle.x, level - radius * 0.002, middle.z));
}

// Sets the size of the pictures and the cameras, from what was measured.
void TarragonPreview::_frame_content() {
	if (kind == KIND_3D && !own_camera && points.is_empty()) {
		notes.push_back(vformat("Nothing visible was found in %s.", items[item_index].target));
		_add_box(Transform3D(), AABB(Vector3(-1, -1, -1), Vector3(2, 2, 2)));
	}
	if (kind == KIND_2D && !rect_set) {
		notes.push_back(vformat("Nothing with a size was found in %s. What a script draws has none.", items[item_index].target));
		rect = Rect2(Vector2(), _window_size());
		rect_set = true;
	}
	const bool whole_window = (kind == KIND_UI && (shown == content || !rect_set)) || own_camera;

	if (cell == Size2i()) {
		double aspect = 1.0;
		if (whole_window) {
			aspect = Size2(_window_size()).aspect();
		} else if (kind != KIND_3D) {
			aspect = rect.size.aspect();
		} else {
			const Basis inverse = _view_basis(views[0].yaw, views[0].pitch).transposed();
			Rect2 flat;
			for (int i = 0; i < points.size(); i++) {
				const Vector3 at = inverse.xform(points[i]);
				flat = i == 0 ? Rect2(at.x, at.y, 0, 0) : flat.expand(Vector2(at.x, at.y));
			}
			aspect = MAX(flat.size.x, real_t(0.0001)) / MAX(flat.size.y, real_t(0.0001));
			if (_is_seen()) {
				aspect = seen[0].size.aspect();
			}
		}
		if (items.size() > 1) {
			aspect = 1.0;
		}
		const bool alone = items.size() == 1 && views.size() == 1;
		int side = !alone ? CELL_IN_GRID : (animations ? CELL_ALONE : CELL_STILL);
		const Variant given = params.get("size", Variant());
		if (given.get_type() == Variant::ARRAY && Array(given).size() == 2) {
			cell = Size2i(int(Array(given)[0]), int(Array(given)[1]));
		} else {
			if (given.get_type() == Variant::INT || given.get_type() == Variant::FLOAT) {
				side = int(given);
			} else if (frame_columns > 0) {
				side = MIN(side, SHEET_WIDTH / frame_columns);
			}
			aspect = CLAMP(aspect, whole_window ? 0.2 : 0.4, whole_window ? 5.0 : 2.5);
			cell = aspect >= 1.0 ? Size2i(side, Math::round(side / aspect)) : Size2i(Math::round(side * aspect), side);
		}
		cell = cell.clampi(16, 4096);
		for (Ref<TarragonFilm> &film : films) {
			film->cell = cell;
			film->columns = frame_columns;
			if (frame_columns == 0) {
				// Rows of the same length, as few as fit the width of a sheet.
				const int most = MAX(1, SHEET_WIDTH / cell.x);
				const int rows = Math::division_round_up(int(film->frames.size()), most);
				film->columns = Math::division_round_up(int(film->frames.size()), rows);
			}
		}
	}

	if (kind == KIND_3D) {
		if (own_camera) {
			viewports[0]->set_size(cell * 2);
		} else {
			for (int i = 0; i < views.size(); i++) {
				viewports[i]->set_size((cell * 2).mini(4096));
				if (!_is_seen()) {
					_place_camera(cameras[i], views[i], cell);
					continue;
				}
				AABB box(points[0], Vector3());
				for (const Vector3 &point : points) {
					box.expand_to(point);
				}
				seen_radius = MAX(seen_radius, _zoom_camera(cameras[i], i) * seen_from[i].origin.distance_to(box.get_center()));
			}
			_light_stage();
		}
	} else if (kind == KIND_2D) {
		SubViewport *viewport = viewports[0];
		viewport->set_size(cell);
		viewport->set_msaa_2d(_pixel_art() ? Viewport::MSAA_DISABLED : Viewport::MSAA_4X);
		double scale = MIN(cell.x / MAX(rect.size.x, real_t(0.001)), cell.y / MAX(rect.size.y, real_t(0.001)));
		if (_pixel_art() && scale >= 1.0) {
			scale = Math::floor(scale);
		}
		Transform2D transform;
		transform.scale(Size2(scale, scale));
		transform.set_origin((Vector2(cell) * 0.5 - rect.get_center() * scale).round());
		viewport->set_canvas_transform(transform);
	}
}

/* Playing */

void TarragonPreview::_begin_pass(Phase p_phase) {
	String error;
	Item &item = items.write[item_index];
	const bool reopen = p_phase == PHASE_MEASURE || timed;
	if (reopen) {
		_close();
		if (!_open(item, error)) {
			_fail(error);
			return;
		}
		if (item.moments[0].time < 0.0) {
			item.moments.write[0].time = timed ? show_at : 0.0;
		}
		if (animations) {
			Vector<Clip> clips;
			_find_clips(content, clips);
			const String clips_path = params.get("clips", "");
			if (!clips_path.is_empty() && !_add_clips(clips_path, clips, error)) {
				_fail(error);
				return;
			}
			if (clips.is_empty()) {
				Clip clip;
				clip.name = PARTICLES_CLIP;
				clip.length = known.is_empty() ? 0.0 : double(Dictionary(known[0])["length"]);
				clip.loops = !known.is_empty() && bool(Dictionary(known[0])["loops"]);
				clips.push_back(clip);
			}
			for (const Clip &clip : clips) {
				if (clip.name != item.animation) {
					continue;
				}
				if (p_phase == PHASE_MEASURE) {
					Dictionary entry;
					entry["animation"] = clip.name;
					entry["length"] = Math::snapped(clip.length, 0.001);
					entry["loops"] = clip.loops;
					const Ref<Animation> animation = clip.animation;
					if (animation.is_valid()) {
						int count = 0;
						const Array missing = _missing_tracks(clip, count);
						entry["tracks"] = animation->get_track_count();
						if (count > 0) {
							entry["missing_tracks"] = count;
							entry["missing"] = missing;
							const bool all = count == animation->get_track_count();
							String text = vformat("%s of the %d tracks of \"%s\" move nothing, because the scene has no node, bone or property of that name, for example \"%s\".", all ? String("All") : itos(count), animation->get_track_count(), clip.name, String(missing[0]));
							Node *root = ObjectDB::get_instance<Node>(clip.root);
							PackedStringArray skeletons;
							_walk(content, [&](Node *p_each) {
								if (Object::cast_to<Skeleton3D>(p_each) && root) {
									skeletons.push_back("\"" + String(root->get_path_to(p_each)) + "\"");
								}
							});
							if (!skeletons.is_empty()) {
								text += " The scene's skeletons, as tracks name them: " + String(", ").join(skeletons) + ".";
							}
							// Shared clips often move bones that a model does without.
							if (all) {
								problems.push_back(text);
							} else if (!missing_noted) {
								missing_noted = true;
								notes.push_back(text + (items.size() > 1 ? " \"missing\" lists them for each animation." : ""));
							}
						}
					}
					described.push_back(entry);
				}
				_start_clip(clip);
				break;
			}
		} else if (p_phase == PHASE_MEASURE) {
			Dictionary entry;
			entry["target"] = item.target;
			described.push_back(entry);
		}
	}

	phase = p_phase;
	moment_index = 0;
	moment_ready = false;
	clock = -1.0;
	warm_frames = 0;
	if (p_phase == PHASE_MEASURE) {
		points.clear();
		rect = Rect2();
		rect_set = false;
		grid_step = 0.0;
		seen.clear();
		seen_from.clear();
		seen_radius = 0.0;
		if (timed && kind == KIND_3D && !own_camera) {
			// Particles are simulated while a camera sees them.
			_walk(shown, [&](Node *p_each) {
				if (GPUParticles3D *particles = Object::cast_to<GPUParticles3D>(p_each)) {
					_add_box(particles->get_global_transform(), particles->get_visibility_aabb());
				} else if (GeometryInstance3D *geometry = Object::cast_to<GeometryInstance3D>(p_each)) {
					_add_box(geometry->get_global_transform(), geometry->get_aabb());
				}
			});
			for (int v = 0; v < views.size() && !points.is_empty(); v++) {
				_place_camera(cameras[v], views[v], Size2(1, 1));
				if (looking) {
					viewports[v]->set_size(Size2i(LOOK_SIZE, LOOK_SIZE));
					cameras[v]->set_environment(_stage_environment());
					if (v == 0) {
						_add_lights(viewports[0], cameras[0]->get_far());
					}
					seen.push_back(Rect2());
					seen_from.push_back(cameras[v]->get_global_transform());
					const Vector2 depth(cameras[v]->get_near(), cameras[v]->get_far());
					seen_depth = v == 0 ? depth : Vector2(MIN(depth.x, seen_depth.x), MAX(depth.y, seen_depth.y));
				}
			}
			points.clear();
		}
		return;
	}
	_frame_content();
	if (!timed) {
		// Lights that build up over frames need some before the first picture.
		warm_frames = 3;
		_walk(content, [&](Node *p_each) {
			const WorldEnvironment *world = Object::cast_to<WorldEnvironment>(p_each);
			if (world && world->get_environment().is_valid() && world->get_environment()->is_sdfgi_enabled()) {
				warm_frames = 40;
			} else if (p_each->is_class("ReflectionProbe")) {
				warm_frames = MAX(warm_frames, 12);
			}
		});
	}
}

void TarragonPreview::step() {
	if (phase == PHASE_SAVE) {
		_save();
		return;
	}
	if (phase != PHASE_MEASURE && phase != PHASE_DRAW) {
		return;
	}
	const Vector<Moment> &moments = items[item_index].moments;
	if (timed) {
		if (clock < 0.0) {
			clock = 0.0;
		} else {
			const double delta = tree->get_process_time() > 0.0 ? tree->get_process_time() : 1.0 / 60.0;
			clock += delta;
			if (player) {
				player->advance(delta);
			}
		}
		moment_ready = clock + 0.0005 >= moments[moment_index].time;
	} else {
		const double time = moments[moment_index].time;
		if (player) {
			player->seek(time, true, true);
		}
		moment_ready = warm_frames <= 0;
		warm_frames--;
	}
	if (sprite) {
		int frame = moments[moment_index].sprite_frame;
		if (frame < 0) {
			const Vector<double> times = _sprite_times(_frames_of(sprite), sprite_animation);
			frame = 0;
			while (frame + 2 < times.size() && times[frame + 1] <= moments[moment_index].time + CMP_EPSILON) {
				frame++;
			}
		}
		if (AnimatedSprite2D *flat = Object::cast_to<AnimatedSprite2D>(sprite)) {
			flat->set_animation(sprite_animation);
			flat->set_frame_and_progress(frame, 0.0);
		} else if (AnimatedSprite3D *spatial = Object::cast_to<AnimatedSprite3D>(sprite)) {
			spatial->set_animation(sprite_animation);
			spatial->set_frame_and_progress(frame, 0.0);
		}
	}
}

void TarragonPreview::drawn() {
	if (!moment_ready || (phase != PHASE_MEASURE && phase != PHASE_DRAW)) {
		return;
	}
	moment_ready = false;
	if (phase == PHASE_MEASURE) {
		_measure();
	}
	const Vector<Moment> &moments = items[item_index].moments;
	do {
		if (phase == PHASE_DRAW) {
			_draw();
		}
		moment_index++;
		// In a scene that is played, two moments can fall on one frame.
	} while (moment_index < moments.size() && timed && clock + 0.0005 >= moments[moment_index].time);
	if (moment_index < moments.size()) {
		return;
	}
	if (phase == PHASE_MEASURE) {
		_begin_pass(PHASE_DRAW);
	} else {
		_describe_item();
		_next_item();
	}
}

void TarragonPreview::_draw() {
	if (!film_camera) {
		film_camera = memnew(TarragonFilmCamera);
	}
	const Rect2 region = kind == KIND_UI && shown != content && rect_set ? rect : Rect2();
	for (const Shot &shot : items[item_index].moments[moment_index].shots) {
		for (int v = 0; v < (shot.view_stride > 0 ? views.size() : 1); v++) {
			film_camera->grab_viewport(films[shot.film], shot.frame + v * shot.view_stride, viewports[v]->get_viewport_rid(), region, cell);
		}
	}
}

void TarragonPreview::_describe_item() {
	Dictionary entry = described[described.size() - 1];
	if (kind == KIND_3D && !points.is_empty()) {
		AABB box(points[0], Vector3());
		for (const Vector3 &point : points) {
			box.expand_to(point);
		}
		entry["size"] = _list(box.size);
		entry["center"] = _list(box.get_center());
	} else if (rect_set) {
		entry["size"] = Array{ Math::snapped(rect.size.x, 0.01), Math::snapped(rect.size.y, 0.01) };
	}
	if (grid_step > 0.0) {
		entry["grid_step"] = grid_step;
	}
	if (own_camera) {
		entry["camera"] = "scene";
	}
	const Vector<Moment> &moments = items[item_index].moments;
	if (animations) {
		int pictures = 0;
		for (const Moment &moment : moments) {
			pictures += moment.shots[0].film == 0 ? 1 : 0;
		}
		entry["frames"] = pictures;
	} else {
		entry["at"] = moments[0].time;
	}
	if (timed) {
		entry["played"] = true;
	}
	if (started) {
		entry["emission_started"] = true;
	}
}

void TarragonPreview::_next_item() {
	item_index++;
	bone_bounds.clear();
	if (item_index < items.size()) {
		_begin_pass(PHASE_MEASURE);
		return;
	}
	_close();
	if (film_camera) {
		film_camera->flush();
	}
	phase = PHASE_SAVE;
}

/* Saving */

void TarragonPreview::_save() {
	for (Ref<TarragonFilm> &film : films) {
		if (film->pending.get() > 0) {
			return;
		}
	}
	bool open = false;
	for (Ref<TarragonFilm> &film : films) {
		if (!film->saving) {
			film->saving = true;
			film->save_dir = dir;
			const Ref<Font> font = ThemeDB::get_singleton()->get_fallback_font();
			if (font.is_valid()) {
				film->fonts = font->get_rids();
			}
			if (film->sheet) {
				// A row that is shorter than the others keeps its place.
				Ref<Image> blank = Image::create_empty(cell.x, cell.y, false, Image::FORMAT_RGB8);
				for (TarragonFilm::Frame &frame : film->frames) {
					if (frame.image.is_null()) {
						if (!frame.label.is_empty()) {
							problems.push_back(vformat("The picture \"%s\" did not arrive.", frame.label));
						}
						frame.image = blank;
					}
				}
			}
			film->save_task = WorkerThreadPool::get_singleton()->add_native_task(&TarragonFilm::_save, film.ptr(), false, "TarragonPreview");
		}
		if (film->save_task != WorkerThreadPool::INVALID_TASK_ID) {
			if (!WorkerThreadPool::get_singleton()->is_task_completed(film->save_task)) {
				open = true;
				continue;
			}
			WorkerThreadPool::get_singleton()->wait_for_task_completion(film->save_task);
			film->save_task = WorkerThreadPool::INVALID_TASK_ID;
		}
	}
	if (open) {
		return;
	}

	result.clear();
	PackedStringArray sheets;
	for (const Ref<TarragonFilm> &film : films) {
		sheets.append_array(film->sheet_paths);
		if (!film->video_path.is_empty()) {
			result["video"] = film->video_path;
		}
		if (!film->save_error.is_empty()) {
			problems.push_back(film->save_error);
		}
	}
	result["ok"] = problems.is_empty() && !sheets.is_empty();
	result["sheets"] = sheets;
	// What one picture takes up in the sheet: its label, and the picture below it.
	result["cell"] = Array{ cell.x, cell.y + films[0]->label_height };
	result["label_height"] = films[0]->label_height;
	result[animations ? "drawn" : "scenes"] = described;
	if (animations) {
		result["target"] = items[0].target;
		result["animations"] = known;
	}
	if (!notes.is_empty()) {
		result["notes"] = notes;
	}
	if (!problems.is_empty()) {
		result["problems"] = problems;
	}
	result["seconds"] = double(OS::get_singleton()->get_ticks_msec() - started_msec) / 1000.0;
	films.clear();
	phase = PHASE_IDLE;
}

void TarragonPreview::_fail(const String &p_message) {
	_close();
	if (film_camera) {
		film_camera->flush();
	}
	films.clear();
	result.clear();
	result["ok"] = false;
	result["error"] = p_message;
	if (!known.is_empty()) {
		result["animations"] = known;
	}
	phase = PHASE_IDLE;
}

/* From the driver */

bool TarragonPreview::begin(SceneTree *p_tree, const Dictionary &p_params) {
	if (is_busy()) {
		return false;
	}
	tree = p_tree;
	params = p_params;
	animations = String(params.get("what", "")) == "anim";
	scripts = params.get("scripts", false);
	dir = params.get("dir", "");
	items.clear();
	item_index = 0;
	cell = Size2i();
	films.clear();
	described = Array();
	known = Array();
	problems = Array();
	notes = Array();
	missing_noted = false;
	bone_bounds.clear();
	started_msec = OS::get_singleton()->get_ticks_msec();

	String error;
	if (!_parse_views(params.get("views", Array()), error) || !_plan(error)) {
		_fail(error);
		return true;
	}
	_plan_films();
	_begin_pass(PHASE_MEASURE);
	return true;
}

bool TarragonPreview::take_result(Dictionary &r_result) {
	if (phase != PHASE_IDLE || result.is_empty()) {
		return false;
	}
	r_result = result;
	result = Dictionary();
	return true;
}

TarragonPreview::~TarragonPreview() {
	for (const Ref<TarragonFilm> &film : films) {
		if (film->save_task != WorkerThreadPool::INVALID_TASK_ID) {
			WorkerThreadPool::get_singleton()->wait_for_task_completion(film->save_task);
		}
	}
	if (film_camera) {
		memdelete(film_camera);
	}
}
