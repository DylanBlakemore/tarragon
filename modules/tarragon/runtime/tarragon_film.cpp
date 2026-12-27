/**************************************************************************/
/*  tarragon_film.cpp                                                     */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_film.h"

#include "core/io/file_access.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "scene/resources/font.h"
#include "servers/display/display_server.h"
#include "servers/rendering/rendering_device.h"
#include "servers/rendering/rendering_server.h"
#include "servers/text/text_server.h"

#include "modules/modules_enabled.gen.h"

#ifdef MODULE_WEBP_ENABLED
#include <webp/encode.h>
#include <webp/mux.h>
#endif

// A sheet is made to be read by an agent, whose image input is scaled down when
// it is larger than about this.
static const int SHEET_WIDTH = 2000;
static const int SHEET_HEIGHT = 1600;

/* TarragonFilm */

void TarragonFilm::_bind_methods() {
	ClassDB::bind_method(D_METHOD("stop"), &TarragonFilm::stop);
	ClassDB::bind_method(D_METHOD("is_stopped"), &TarragonFilm::is_stopped);
	ClassDB::bind_method(D_METHOD("get_frame_count"), &TarragonFilm::get_frame_count);
	ClassDB::bind_method(D_METHOD("get_name"), &TarragonFilm::get_name);
}

static bool _size_from(const Variant &p_value, Size2i &r_size) {
	switch (p_value.get_type()) {
		case Variant::VECTOR2:
		case Variant::VECTOR2I:
			r_size = p_value;
			return true;
		case Variant::INT:
		case Variant::FLOAT:
			r_size = Size2i(int(p_value), 0);
			return true;
		case Variant::ARRAY: {
			const Array array = p_value;
			if (array.size() == 2) {
				r_size = Size2i(int(array[0]), int(array[1]));
				return true;
			}
			return false;
		}
		case Variant::STRING: {
			const PackedStringArray parts = String(p_value).to_lower().split("x");
			if (parts.size() == 2 && parts[0].is_valid_int() && parts[1].is_valid_int()) {
				r_size = Size2i(parts[0].to_int(), parts[1].to_int());
				return true;
			}
			return false;
		}
		default:
			return false;
	}
}

Ref<TarragonFilm> TarragonFilm::from_dictionary(const Dictionary &p_options, String &r_error) {
	static const char *known[] = { "name", "from", "to", "every", "while", "label", "crop", "size", "columns", "sheet", "video" };
	for (const KeyValue<Variant, Variant> &E : p_options) {
		bool found = false;
		for (const char *option : known) {
			found = found || String(E.key) == option;
		}
		if (!found) {
			r_error = vformat("A film has no option \"%s\". It takes name, from, to, every, while, label, crop, size, columns, sheet and video.", String(E.key));
			return Ref<TarragonFilm>();
		}
	}

	Ref<TarragonFilm> film;
	film.instantiate();
	film->name = String(p_options.get("name", "film")).validate_filename();
	if (film->name.is_empty()) {
		film->name = "film";
	}
	film->next_tick = MAX(int64_t(1), int64_t(p_options.get("from", 1)));
	film->last_tick = MAX(int64_t(0), int64_t(p_options.get("to", 0)));
	film->every = MAX(1, int(p_options.get("every", 4)));
	film->while_expression = p_options.get("while", "");
	const Variant label = p_options.get("label", "");
	if (label.get_type() == Variant::CALLABLE) {
		film->label_callable = label;
	} else {
		film->label_expression = label;
	}
	const Variant crop = p_options.get("crop", "");
	if (crop.get_type() == Variant::OBJECT) {
		Object *object = crop.get_validated_object();
		film->crop_id = object ? object->get_instance_id() : ObjectID();
	} else {
		film->crop_path = crop;
	}
	film->cell = Size2i(400, 0);
	if (p_options.has("size") && !_size_from(p_options["size"], film->cell)) {
		r_error = "A film's \"size\" is a width, or \"WIDTHxHEIGHT\".";
		return Ref<TarragonFilm>();
	}
	film->cell = Size2i(CLAMP(film->cell.x, 16, 4096), film->cell.y <= 0 ? 0 : CLAMP(film->cell.y, 16, 4096));
	film->columns = MAX(0, int(p_options.get("columns", 0)));
	film->sheet = p_options.get("sheet", true);
	film->video = p_options.get("video", false);
	if (film->last_tick > 0 && film->last_tick < film->next_tick) {
		r_error = vformat("A film cannot go from tick %d to tick %d.", film->next_tick, film->last_tick);
		return Ref<TarragonFilm>();
	}
	return film;
}

void TarragonFilm::_set_image(int p_index, const Ref<Image> &p_image) {
	MutexLock lock(frames_mutex);
	if (p_index >= 0 && p_index < frames.size()) {
		frames.write[p_index].image = p_image;
	}
}

// White text on a dark strip in the top left corner of a frame.
static void _draw_label(const Ref<Image> &p_image, const Point2i &p_at, const Size2i &p_cell, int p_font_size, const String &p_text, const TypedArray<RID> &p_fonts) {
	if (p_fonts.is_empty() || p_text.is_empty()) {
		return;
	}
	const RID shaped = TS->create_shaped_text();
	TS->shaped_text_add_string(shaped, p_text, p_fonts, p_font_size);
	const int glyph_count = TS->shaped_text_get_glyph_count(shaped);
	const Glyph *glyphs = TS->shaped_text_get_glyphs(shaped);
	const int ascent = int(Math::ceil(TS->shaped_text_get_ascent(shaped)));
	const int height = ascent + int(Math::ceil(TS->shaped_text_get_descent(shaped)));
	const Rect2i cell_rect(p_at, p_cell);
	const Rect2i strip = Rect2i(p_at, Size2i(int(TS->shaped_text_get_width(shaped)) + 8, height)).intersection(cell_rect);
	for (int y = strip.position.y; y < strip.position.y + strip.size.y; y++) {
		for (int x = strip.position.x; x < strip.position.x + strip.size.x; x++) {
			p_image->set_pixel(x, y, p_image->get_pixel(x, y).darkened(0.75));
		}
	}

	HashMap<String, Ref<Image>> pages; // Glyph textures by font and page.
	Vector2 pen = Vector2(p_at) + Vector2(4, ascent);
	for (int i = 0; i < glyph_count; i++) {
		const Glyph &glyph = glyphs[i];
		if (glyph.font_rid.is_valid() && glyph.index != 0) {
			const Vector2i size(glyph.font_size, 0);
			TS->font_render_glyph(glyph.font_rid, size, glyph.index);
			const int64_t page = TS->font_get_glyph_texture_idx(glyph.font_rid, size, glyph.index);
			if (page >= 0) {
				const String key = itos(glyph.font_rid.get_id()) + ":" + itos(page);
				if (!pages.has(key)) {
					pages[key] = TS->font_get_texture_image(glyph.font_rid, size, page);
				}
				const Ref<Image> &source = pages[key];
				const Rect2i from = TS->font_get_glyph_uv_rect(glyph.font_rid, size, glyph.index);
				const Vector2i to = Vector2i((pen + Vector2(glyph.x_off, glyph.y_off) + TS->font_get_glyph_offset(glyph.font_rid, size, glyph.index)).round());
				if (source.is_valid() && !source->is_empty()) {
					for (int y = 0; y < from.size.y; y++) {
						for (int x = 0; x < from.size.x; x++) {
							const Point2i target = to + Point2i(x, y);
							const Point2i texel = from.position + Point2i(x, y);
							if (!cell_rect.has_point(target) || texel.x >= source->get_width() || texel.y >= source->get_height()) {
								continue;
							}
							const float alpha = source->get_pixelv(texel).a;
							if (alpha > 0.0f) {
								p_image->set_pixelv(target, p_image->get_pixelv(target).lerp(Color(1, 1, 1), alpha));
							}
						}
					}
				}
			}
		}
		pen.x += glyph.advance * MAX(1, int(glyph.repeat));
	}
	TS->free_rid(shaped);
}

void TarragonFilm::_save_sheets(const Vector<Frame> &p_frames) {
	const Size2i size = p_frames[0].image->get_size();
	const int font_size = CLAMP(size.y / 13, 10, 28);
	for (const Frame &frame : p_frames) {
		if (labels_above && !frame.label.is_empty()) {
			label_height = font_size * 3 / 2;
		}
	}
	const int pitch = size.y + label_height;
	const int across = CLAMP(columns > 0 ? columns : SHEET_WIDTH / size.x, 1, p_frames.size());
	const int down = MAX(1, SHEET_HEIGHT / pitch);
	const int per_sheet = across * down;
	for (int first = 0; first < p_frames.size(); first += per_sheet) {
		const int count = MIN(per_sheet, p_frames.size() - first);
		Ref<Image> image = Image::create_empty(across * size.x, Math::division_round_up(count, across) * pitch, false, Image::FORMAT_RGB8);
		for (int i = 0; i < count; i++) {
			const Frame &frame = p_frames[first + i];
			const Point2i at((i % across) * size.x, (i / across) * pitch);
			image->blit_rect(frame.image, Rect2i(Point2i(), size), at + Point2i(0, label_height));
			_draw_label(image, at, label_height > 0 ? Size2i(size.x, label_height) : size, font_size, frame.label, fonts);
		}
		const String path = save_dir.path_join(sheet_paths.is_empty() ? name + ".png" : vformat("%s_%d.png", name, sheet_paths.size() + 1));
		if (image->save_png(path) != OK) {
			save_error = vformat("%s could not be written.", path);
			return;
		}
		sheet_paths.push_back(path);
	}
}

void TarragonFilm::_save_video(const Vector<Frame> &p_frames) {
#ifdef MODULE_WEBP_ENABLED
	const Size2i size = p_frames[0].image->get_size();
	WebPAnimEncoderOptions options;
	WebPConfig config;
	if (!WebPAnimEncoderOptionsInit(&options) || !WebPConfigInit(&config)) {
		save_error = "The WebP encoder could not be set up.";
		return;
	}
	config.quality = 75;
	config.method = 1; // Close to the fastest. These files are looked at once.
	WebPAnimEncoder *encoder = WebPAnimEncoderNew(size.x, size.y, &options);
	if (!encoder) {
		save_error = "The WebP encoder could not be set up.";
		return;
	}

	auto milliseconds = [&](int64_t p_tick) {
		return int(Math::round(double(p_tick - p_frames[0].tick) * 1000.0 / ticks_per_second));
	};
	bool good = true;
	for (const Frame &frame : p_frames) {
		WebPPicture picture;
		good = good && WebPPictureInit(&picture);
		if (!good) {
			break;
		}
		picture.width = size.x;
		picture.height = size.y;
		picture.use_argb = 1;
		const Vector<uint8_t> data = frame.image->get_data();
		good = WebPPictureImportRGB(&picture, data.ptr(), size.x * 3) && WebPAnimEncoderAdd(encoder, &picture, milliseconds(frame.tick), &config);
		WebPPictureFree(&picture);
	}
	WebPData data;
	WebPDataInit(&data);
	good = good && WebPAnimEncoderAdd(encoder, nullptr, milliseconds(p_frames[p_frames.size() - 1].tick + every), nullptr) && WebPAnimEncoderAssemble(encoder, &data);
	if (good) {
		const String path = save_dir.path_join(name + ".webp");
		Ref<FileAccess> file = FileAccess::open(path, FileAccess::WRITE);
		if (file.is_valid() && file->store_buffer(data.bytes, data.size)) {
			video_path = path;
		} else {
			save_error = vformat("%s could not be written.", path);
		}
	} else {
		save_error = vformat("The video could not be encoded: %s", String::utf8(WebPAnimEncoderGetError(encoder)));
	}
	WebPDataClear(&data);
	WebPAnimEncoderDelete(encoder);
#else
	save_error = "This build has no WebP module, so it cannot write a video.";
#endif
}

void TarragonFilm::_save(void *p_film) {
	TarragonFilm *film = static_cast<TarragonFilm *>(p_film);
	Vector<Frame> arrived;
	{
		MutexLock lock(film->frames_mutex);
		for (const Frame &frame : film->frames) {
			if (frame.image.is_valid() && (arrived.is_empty() || frame.image->get_size() == arrived[0].image->get_size())) {
				arrived.push_back(frame);
			}
		}
	}
	if (arrived.is_empty()) {
		return;
	}
	if (film->sheet) {
		film->_save_sheets(arrived);
	}
	if (film->video) {
		film->_save_video(arrived);
	}
}

Dictionary TarragonFilm::describe() const {
	Dictionary entry;
	entry["name"] = name;
	entry["frames"] = frames.size();
	entry["every"] = every;
	Array ticks;
	for (const Frame &frame : frames) {
		ticks.push_back(frame.tick);
	}
	entry["ticks"] = ticks;
	entry["sheets"] = sheet_paths;
	if (!video_path.is_empty()) {
		entry["video"] = video_path;
	}
	if (full) {
		entry["note"] = vformat("The film stopped at %d frames, the most one film holds. A larger \"every\" covers more time.", MAX_FRAMES);
	}
	if (!save_error.is_empty()) {
		entry["error"] = save_error;
	}
	return entry;
}

/* TarragonFilmCamera */

static const char *FILM_SHADER = R"(#version 450
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform sampler2D source;
layout(rgba8, set = 0, binding = 1) uniform restrict writeonly image2D target;
layout(push_constant, std430) uniform Params {
	vec2 from;
	vec2 size;
	uint to_srgb;
	uint pad[3];
} params;
void main() {
	ivec2 target_size = imageSize(target);
	ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
	if (any(greaterThanEqual(pixel, target_size))) {
		return;
	}
	vec3 color = vec3(0.0);
	vec2 source_size = vec2(textureSize(source, 0));
	if (all(lessThan(abs(params.size * source_size - vec2(target_size)), vec2(0.01)))) {
		// The same size: the pixels as they are.
		ivec2 at = pixel + ivec2(round(params.from * source_size));
		if (all(greaterThanEqual(at, ivec2(0))) && all(lessThan(at, ivec2(source_size)))) {
			color = texelFetch(source, at, 0).rgb;
		}
	} else {
		// Sixteen filtered reads cover the area of one pixel down to an eighth of the size.
		for (int y = 0; y < 4; y++) {
			for (int x = 0; x < 4; x++) {
				vec2 uv = params.from + params.size * (vec2(pixel) + (vec2(x, y) + 0.5) / 4.0) / vec2(target_size);
				if (all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)))) {
					color += textureLod(source, uv, 0.0).rgb / 16.0;
				}
			}
		}
	}
	if (params.to_srgb != 0u) {
		color = clamp(color, vec3(0.0), vec3(1.0));
		color = mix(1.055 * pow(color, vec3(1.0 / 2.4)) - 0.055, color * 12.92, lessThan(color, vec3(0.0031308)));
	}
	imageStore(target, pixel, vec4(color, 1.0));
}
)";

void TarragonFilmCamera::_set_up() {
	set_up = true;
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		return;
	}
	String error;
	RenderingDevice::ShaderStageSPIRVData stage;
	stage.shader_stage = RenderingDevice::SHADER_STAGE_COMPUTE;
	stage.spirv = rd->shader_compile_spirv_from_source(RenderingDevice::SHADER_STAGE_COMPUTE, FILM_SHADER, RenderingDevice::SHADER_LANGUAGE_GLSL, &error);
	if (stage.spirv.is_empty()) {
		return;
	}
	Vector<RenderingDevice::ShaderStageSPIRVData> stages;
	stages.push_back(stage);
	shader = rd->shader_create_from_spirv(stages, "TarragonFilm");
	if (shader.is_null()) {
		return;
	}
	pipeline = rd->compute_pipeline_create(shader);
	RenderingDevice::SamplerState state;
	state.mag_filter = RenderingDevice::SAMPLER_FILTER_LINEAR;
	state.min_filter = RenderingDevice::SAMPLER_FILTER_LINEAR;
	sampler = rd->sampler_create(state);
	usable = pipeline.is_valid() && sampler.is_valid();
}

void TarragonFilmCamera::_grab_on_render_thread(Ref<TarragonFilm> p_film, int p_index, RID p_viewport, Rect2 p_region, Size2i p_size) {
	if (!set_up) {
		_set_up();
	}
	RenderingServer *rs = RenderingServer::get_singleton();
	RenderingDevice *rd = RenderingDevice::get_singleton();
	const RID source = usable ? rs->texture_get_rd_texture(rs->viewport_get_texture(p_viewport)) : RID();
	if (source.is_null()) {
		_grab_slowly(p_film, p_index, p_viewport, p_region, p_size);
		return;
	}

	const RenderingDevice::TextureFormat source_format = rd->texture_get_format(source);
	const Vector2 full(source_format.width, source_format.height);
	const Rect2 region = p_region.has_area() ? p_region : Rect2(Vector2(), full);

	// The copy of one frame is recorded before the next one is drawn into the
	// texture, so one is enough.
	Target &target = targets[p_size];
	if (target.texture.is_null()) {
		RenderingDevice::TextureFormat format;
		format.format = RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM;
		format.width = p_size.x;
		format.height = p_size.y;
		format.usage_bits = RenderingDevice::TEXTURE_USAGE_STORAGE_BIT | RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
		target.texture = rd->texture_create(format, RenderingDevice::TextureView());
	}
	if (target.source != source || !rd->uniform_set_is_valid(target.uniform_set)) {
		if (target.uniform_set.is_valid() && rd->uniform_set_is_valid(target.uniform_set)) {
			rd->free_rid(target.uniform_set);
		}
		Vector<RenderingDevice::Uniform> uniforms;
		RenderingDevice::Uniform reads;
		reads.uniform_type = RenderingDevice::UNIFORM_TYPE_SAMPLER_WITH_TEXTURE;
		reads.binding = 0;
		reads.append_id(sampler);
		reads.append_id(source);
		uniforms.push_back(reads);
		RenderingDevice::Uniform writes;
		writes.uniform_type = RenderingDevice::UNIFORM_TYPE_IMAGE;
		writes.binding = 1;
		writes.append_id(target.texture);
		uniforms.push_back(writes);
		target.source = source;
		target.uniform_set = rd->uniform_set_create(uniforms, shader, 0);
	}

	struct Params {
		float from[2];
		float size[2];
		uint32_t to_srgb;
		uint32_t pad[3];
	} params = {};
	params.from[0] = region.position.x / full.x;
	params.from[1] = region.position.y / full.y;
	params.size[0] = region.size.x / full.x;
	params.size[1] = region.size.y / full.y;
	params.to_srgb = rs->viewport_is_using_hdr_2d(p_viewport) ? 1 : 0;

	const RenderingDevice::ComputeListID list = rd->compute_list_begin();
	rd->compute_list_bind_compute_pipeline(list, pipeline);
	rd->compute_list_bind_uniform_set(list, target.uniform_set, 0);
	rd->compute_list_set_push_constant(list, &params, sizeof(params));
	rd->compute_list_dispatch_threads(list, p_size.x, p_size.y, 1);
	rd->compute_list_end();

	if (rd->texture_get_data_async(target.texture, 0, callable_mp(this, &TarragonFilmCamera::_arrived).bind(p_film, p_index, p_size)) != OK) {
		p_film->pending.decrement();
	}
}

void TarragonFilmCamera::_arrived(const PackedByteArray &p_bytes, Ref<TarragonFilm> p_film, int p_index, Size2i p_size) {
	if (p_bytes.size() == p_size.x * p_size.y * 4) {
		Ref<Image> image = Image::create_from_data(p_size.x, p_size.y, false, Image::FORMAT_RGBA8, p_bytes);
		image->convert(Image::FORMAT_RGB8);
		p_film->_set_image(p_index, image);
	}
	p_film->pending.decrement();
}

// For the Compatibility renderer: the whole picture is read and scaled here.
void TarragonFilmCamera::_grab_slowly(const Ref<TarragonFilm> &p_film, int p_index, RID p_viewport, const Rect2 &p_region, const Size2i &p_size) {
	RenderingServer *rs = RenderingServer::get_singleton();
	Ref<Image> image = rs->texture_2d_get(rs->viewport_get_texture(p_viewport));
	if (image.is_valid() && !image->is_empty()) {
		image->convert(Image::FORMAT_RGB8);
		if (p_region.has_area()) {
			Ref<Image> part = Image::create_empty(int(p_region.size.x), int(p_region.size.y), false, Image::FORMAT_RGB8);
			const Rect2i wanted(p_region);
			const Rect2i inside = wanted.intersection(Rect2i(Point2i(), image->get_size()));
			if (inside.has_area()) {
				part->blit_rect(image, inside, inside.position - wanted.position);
			}
			image = part;
		}
		image->resize(p_size.x, p_size.y, Image::INTERPOLATE_TRILINEAR);
		p_film->_set_image(p_index, image);
	}
	p_film->pending.decrement();
}

bool TarragonFilmCamera::grab(const Ref<TarragonFilm> &p_film, int p_index, const Rect2 &p_region, const Size2i &p_size) {
	RenderingServer *rs = RenderingServer::get_singleton();
	const RID viewport = rs->viewport_find_from_screen_attachment(DisplayServerEnums::MAIN_WINDOW_ID);
	if (!viewport.is_valid()) {
		return false;
	}
	grab_viewport(p_film, p_index, viewport, p_region, p_size);
	return true;
}

void TarragonFilmCamera::grab_viewport(const Ref<TarragonFilm> &p_film, int p_index, const RID &p_viewport, const Rect2 &p_region, const Size2i &p_size) {
	p_film->pending.increment();
	RenderingServer::get_singleton()->call_on_render_thread(callable_mp(this, &TarragonFilmCamera::_grab_on_render_thread).bind(p_film, p_index, p_viewport, p_region, p_size));
}

void TarragonFilmCamera::_flush_on_render_thread() {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (!rd) {
		return;
	}
	// Reading a texture the blocking way makes the device finish every frame it
	// has, and with them the reads that were asked for before.
	RenderingDevice::TextureFormat format;
	format.format = RenderingDevice::DATA_FORMAT_R8G8B8A8_UNORM;
	format.width = 1;
	format.height = 1;
	format.usage_bits = RenderingDevice::TEXTURE_USAGE_STORAGE_BIT | RenderingDevice::TEXTURE_USAGE_CAN_COPY_FROM_BIT;
	const RID probe = rd->texture_create(format, RenderingDevice::TextureView());
	rd->texture_get_data(probe, 0);
	rd->free_rid(probe);
}

void TarragonFilmCamera::flush() {
	RenderingServer *rs = RenderingServer::get_singleton();
	rs->call_on_render_thread(callable_mp(this, &TarragonFilmCamera::_flush_on_render_thread));
	rs->sync();
}

void TarragonFilmCamera::_free_on_render_thread() {
	RenderingDevice *rd = RenderingDevice::get_singleton();
	if (rd && shader.is_valid()) {
		for (const KeyValue<Size2i, Target> &E : targets) {
			rd->free_rid(E.value.texture); // Takes its uniform set with it.
		}
		targets.clear();
		rd->free_rid(shader); // Takes the pipeline with it.
		if (sampler.is_valid()) {
			rd->free_rid(sampler);
		}
	}
	shader = RID();
	usable = false;
}

TarragonFilmCamera::~TarragonFilmCamera() {
	if (shader.is_valid() && RenderingServer::get_singleton()) {
		_free_on_render_thread();
	}
}
