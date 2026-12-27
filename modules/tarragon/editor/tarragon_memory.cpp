/**************************************************************************/
/*  tarragon_memory.cpp                                                   */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#include "tarragon_memory.h"

#include "tarragon_system.h"

#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "core/variant/dictionary.h"

#include <cstring>

static const int SLOTS = 64;
static const int PEAKS_KEPT = 5; // The figure is the highest of a target's last runs.
static const int TARGETS_KEPT = 200;

// Shared between processes that may come from different builds, so a change to it
// needs another name.
static const char *SHARED_NAME = "memory-1";
struct SharedSlot {
	int64_t owner; // 0 when the slot is free.
	int64_t owner_started;
	int64_t pid;
	int64_t pid_started;
	int64_t reserved_mb;
	int32_t starting;
	int32_t host;
	char target[192];
	char project[192];
};

static SharedSlot *_slots() {
	static SharedSlot *slots = static_cast<SharedSlot *>(TarragonSystem::shared_memory(SHARED_NAME, sizeof(SharedSlot) * SLOTS));
	return slots;
}

// The end of a text says more than its start: these are paths.
static void _put(char *r_to, int p_size, const String &p_text) {
	CharString text = p_text.utf8();
	const char *from = text.get_data();
	int length = text.length();
	if (length >= p_size) {
		from += length - p_size + 1;
		length = p_size - 1;
		while (length > 0 && (*from & 0xC0) == 0x80) { // Not in the middle of a character.
			from++;
			length--;
		}
	}
	memcpy(r_to, from, length);
	r_to[length] = 0;
}

static bool _is_live(const SharedSlot &p_slot) {
	if (p_slot.owner == 0) {
		return false;
	}
	const int64_t pid = p_slot.pid != 0 ? p_slot.pid : p_slot.owner;
	const int64_t started = p_slot.pid != 0 ? p_slot.pid_started : p_slot.owner_started;
	return started != 0 && TarragonSystem::process_started(pid) == started;
}

int TarragonMemory::reserve(int64_t p_reserved_mb, bool p_host, const String &p_target, const String &p_project) {
	SharedSlot *slots = _slots();
	for (int i = 0; slots && i < SLOTS; i++) {
		SharedSlot &slot = slots[i];
		if (_is_live(slot)) {
			continue;
		}
		slot.owner = 0;
		slot.pid = 0;
		slot.pid_started = 0;
		slot.reserved_mb = p_reserved_mb;
		slot.starting = 1;
		slot.host = p_host ? 1 : 0;
		_put(slot.target, sizeof(slot.target), p_target);
		_put(slot.project, sizeof(slot.project), p_project);
		const int64_t self = OS::get_singleton()->get_process_id();
		slot.owner_started = TarragonSystem::process_started(self);
		slot.owner = self;
		return i;
	}
	return -1;
}

void TarragonMemory::started(int p_slot, int64_t p_pid) {
	SharedSlot *slots = _slots();
	if (slots && p_slot >= 0) {
		slots[p_slot].pid_started = TarragonSystem::process_started(p_pid);
		slots[p_slot].pid = p_pid;
	}
}

void TarragonMemory::began(int p_slot) {
	SharedSlot *slots = _slots();
	if (slots && p_slot >= 0) {
		slots[p_slot].starting = 0;
	}
}

void TarragonMemory::release(int p_slot) {
	SharedSlot *slots = _slots();
	if (slots && p_slot >= 0 && slots[p_slot].owner == OS::get_singleton()->get_process_id()) {
		slots[p_slot].owner = 0;
	}
}

Vector<TarragonMemory::Entry> TarragonMemory::get_entries() {
	Vector<Entry> out;
	SharedSlot *slots = _slots();
	for (int i = 0; slots && i < SLOTS; i++) {
		const SharedSlot slot = slots[i]; // Another owner may free it meanwhile.
		if (!_is_live(slot)) {
			continue;
		}
		Entry entry;
		entry.slot = i;
		entry.pid = slot.pid;
		entry.owner = slot.owner;
		entry.reserved_mb = slot.reserved_mb;
		entry.starting = slot.starting != 0;
		entry.host = slot.host != 0;
		entry.target = String::utf8(slot.target, strnlen(slot.target, sizeof(slot.target)));
		entry.project = String::utf8(slot.project, strnlen(slot.project, sizeof(slot.project)));
		int64_t peak = 0;
		if (slot.pid != 0) {
			TarragonSystem::process_memory(slot.pid, entry.used_mb, peak);
		}
		out.push_back(entry);
	}
	return out;
}

/* What each target used */

static String _record_path(const String &p_data_dir) {
	return p_data_dir.path_join("memory.json");
}

static Dictionary _read_record(const String &p_data_dir) {
	const String path = _record_path(p_data_dir);
	if (!FileAccess::exists(path)) {
		return Dictionary();
	}
	const Variant parsed = JSON::parse_string(FileAccess::get_file_as_string(path));
	return parsed.get_type() == Variant::DICTIONARY ? Dictionary(parsed) : Dictionary();
}

static Dictionary _record_of(const Dictionary &p_records, const String &p_target) {
	const Variant record = p_records.get(p_target, Dictionary());
	return record.get_type() == Variant::DICTIONARY ? Dictionary(record) : Dictionary();
}

static Array _peaks_of(const Dictionary &p_record) {
	const Variant peaks = p_record.get("peaks_mb", Array());
	return peaks.get_type() == Variant::ARRAY ? Array(peaks) : Array();
}

int64_t TarragonMemory::known_mb(const String &p_data_dir, const String &p_target) {
	int64_t highest = 0;
	for (const Variant &peak : _peaks_of(_record_of(_read_record(p_data_dir), p_target))) {
		highest = MAX(highest, int64_t(peak));
	}
	return highest;
}

void TarragonMemory::note(const String &p_data_dir, const String &p_target, int64_t p_peak_mb) {
	if (p_peak_mb <= 0) {
		return;
	}
	Dictionary records = _read_record(p_data_dir);
	Array peaks = _peaks_of(_record_of(records, p_target)).duplicate();
	peaks.push_back(p_peak_mb);
	while (peaks.size() > PEAKS_KEPT) {
		peaks.pop_front();
	}
	Dictionary record;
	record["peaks_mb"] = peaks;
	record["at"] = int64_t(Time::get_singleton()->get_unix_time_from_system());
	records[p_target] = record;
	while (records.size() > TARGETS_KEPT) {
		Variant oldest;
		double oldest_at = 0;
		for (const KeyValue<Variant, Variant> &E : records) {
			const double at = _record_of(records, E.key).get("at", 0);
			if (oldest.get_type() == Variant::NIL || at < oldest_at) {
				oldest = E.key;
				oldest_at = at;
			}
		}
		records.erase(oldest);
	}
	Ref<FileAccess> file = FileAccess::open(_record_path(p_data_dir), FileAccess::WRITE);
	if (file.is_valid()) {
		file->store_string(JSON::stringify(records, "\t") + "\n");
	}
}
