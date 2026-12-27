/**************************************************************************/
/*  tarragon_read_ahead.cpp                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_read_ahead.h"

#include "core/io/file_access.h"

static const uint64_t CHUNK = 256 * 1024;

void TarragonReadAhead::_read(const String &p_path, Vector<uint8_t> &r_buffer, String *r_text) {
	Ref<FileAccess> file = FileAccess::open(p_path, FileAccess::READ);
	if (file.is_null()) {
		return;
	}
	while (true) {
		const uint64_t read = file->get_buffer(r_buffer.ptrw(), CHUNK);
		if (r_text) {
			*r_text = String::utf8((const char *)r_buffer.ptr(), read);
			return;
		}
		if (read < CHUNK) {
			return;
		}
	}
}

void TarragonReadAhead::_work(void *p_self) {
	TarragonReadAhead *self = static_cast<TarragonReadAhead *>(p_self);
	Vector<uint8_t> buffer;
	buffer.resize(CHUNK);
	while (!self->stopping.is_set()) {
		const uint32_t at = self->next.postincrement();
		if (at >= uint32_t(self->paths.size())) {
			return;
		}
		const String &path = self->paths[at];
		const String sidecar = path + ".import";
		if (path.has_extension("import") || !FileAccess::exists(sidecar)) {
			_read(path, buffer);
			continue;
		}
		String text;
		_read(sidecar, buffer, &text);
		for (const String &line : text.split("\n", false)) {
			if (line.begins_with("path=\"") || (line.begins_with("path.") && line.contains("=\""))) {
				_read(line.get_slicec('"', 1), buffer);
			} else if (line.begins_with("[params]")) {
				break;
			}
		}
	}
}

void TarragonReadAhead::start(const Vector<String> &p_paths) {
	stop();
	if (p_paths.size() < 32) {
		return;
	}
	paths = p_paths;
	next.set(0);
	stopping.clear();
	running = true;
	for (Thread &thread : threads) {
		thread.start(_work, this);
	}
}

void TarragonReadAhead::stop() {
	if (!running) {
		return;
	}
	stopping.set();
	for (Thread &thread : threads) {
		thread.wait_to_finish();
	}
	running = false;
	paths.clear();
}
