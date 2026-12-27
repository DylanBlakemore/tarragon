/**************************************************************************/
/*  tarragon_film.h                                                       */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/io/image.h"
#include "core/object/object.h"
#include "core/object/ref_counted.h"
#include "core/object/worker_thread_pool.h"
#include "core/os/mutex.h"
#include "core/templates/safe_refcount.h"
#include "core/variant/callable.h"
#include "core/variant/typed_array.h"

// A stretch of a run as pictures: every n-th tick, scaled down, with a label on
// each. It is saved as contact sheets (one PNG holds many frames) and, when asked
// for, as an animated WebP.
class TarragonFilm : public RefCounted {
	GDCLASS(TarragonFilm, RefCounted);

	friend class TarragonRunDriver;
	friend class TarragonFilmCamera;
	friend class TarragonPreview;

	struct Frame {
		int64_t tick = 0;
		String label;
		Ref<Image> image; // RGB8, null until the graphics card has answered.
	};

	String name = "film";
	int64_t next_tick = 1;
	int64_t last_tick = 0; // 0: until it is stopped or the run ends.
	int every = 1;
	String while_expression;
	String label_expression;
	Callable label_callable;
	String crop_path;
	ObjectID crop_id;
	Size2i cell; // Size of one frame. A zero is filled in from the shape of the window.
	int columns = 0;
	bool labels_above = false; // In a strip above each frame, where they hide nothing.
	bool sheet = true;
	bool video = false;

	bool due = false; // The frame about to be drawn is part of the film.
	bool stopped = false;
	bool saving = false;
	bool reported = false;
	bool full = false;
	WorkerThreadPool::TaskID save_task = WorkerThreadPool::INVALID_TASK_ID;
	SafeNumeric<int> pending; // Frames the graphics card has not answered for.
	Mutex frames_mutex;
	Vector<Frame> frames;

	// Set before the save starts.
	String save_dir;
	double ticks_per_second = 60.0;
	TypedArray<RID> fonts;
	// Set by the save.
	PackedStringArray sheet_paths;
	int label_height = 0; // Of the strip above each frame.
	String video_path;
	String save_error;

	void _set_image(int p_index, const Ref<Image> &p_image);
	void _save_sheets(const Vector<Frame> &p_frames);
	void _save_video(const Vector<Frame> &p_frames);
	static void _save(void *p_film);

protected:
	static void _bind_methods();

public:
	static constexpr int MAX_FRAMES = 300;

	// Reads name, from, to, every, while, label, crop, size, columns, sheet and video.
	static Ref<TarragonFilm> from_dictionary(const Dictionary &p_options, String &r_error);

	void stop() { stopped = true; }
	bool is_stopped() const { return stopped; }
	int get_frame_count() const { return frames.size(); }
	String get_name() const { return name; }

	Dictionary describe() const;
};

// Reads the window's picture for films. The frame is scaled down on the graphics
// card and copied back without waiting for it.
class TarragonFilmCamera : public Object {
	GDCLASS(TarragonFilmCamera, Object);

	bool set_up = false;
	bool usable = false; // There is a RenderingDevice and the shader compiled.
	RID shader;
	RID pipeline;
	RID sampler;

	// One for each size of frame. Freeing them after each frame would make the
	// device ask for more frames to clean up in.
	struct Target {
		RID texture;
		RID source; // What uniform_set reads.
		RID uniform_set;
	};
	HashMap<Size2i, Target> targets;

	void _set_up();
	void _grab_on_render_thread(Ref<TarragonFilm> p_film, int p_index, RID p_viewport, Rect2 p_region, Size2i p_size);
	void _arrived(const PackedByteArray &p_bytes, Ref<TarragonFilm> p_film, int p_index, Size2i p_size);
	void _grab_slowly(const Ref<TarragonFilm> &p_film, int p_index, RID p_viewport, const Rect2 &p_region, const Size2i &p_size);
	void _flush_on_render_thread();
	void _free_on_render_thread();

protected:
	static void _bind_methods() {}

public:
	// p_region is in pixels of the window. An empty one is the whole window.
	bool grab(const Ref<TarragonFilm> &p_film, int p_index, const Rect2 &p_region, const Size2i &p_size);
	void grab_viewport(const Ref<TarragonFilm> &p_film, int p_index, const RID &p_viewport, const Rect2 &p_region, const Size2i &p_size);
	// Returns once every frame asked for has arrived.
	void flush();

	~TarragonFilmCamera();
};
