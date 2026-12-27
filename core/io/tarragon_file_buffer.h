/**************************************************************************/
/*  tarragon_file_buffer.h                                                */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/io/file_access_memory.h"
#include "core/templates/local_vector.h"

// A file for writing that lives in memory and grows. FileAccessMemory has the
// size it was opened with.
class TarragonFileBuffer : public FileAccessMemory {
	GDSOFTCLASS(TarragonFileBuffer, FileAccessMemory);

	LocalVector<uint8_t> *bytes = nullptr;

public:
	virtual bool is_open() const override { return true; }
	virtual void seek(uint64_t p_position) override { ERR_FAIL_MSG("Only written from start to end."); }
	virtual void seek_end(int64_t p_position) override {}
	virtual uint64_t get_position() const override { return bytes->size(); }
	virtual uint64_t get_length() const override { return bytes->size(); }
	virtual bool eof_reached() const override { return false; }
	virtual uint64_t get_buffer(uint8_t *p_dst, uint64_t p_length) const override { return 0; }
	virtual Error get_error() const override { return OK; }
	virtual void flush() override {}
	virtual bool store_buffer(const uint8_t *p_src, uint64_t p_length) override {
		const uint32_t at = bytes->size();
		bytes->resize_uninitialized(at + p_length);
		if (p_length > 0) {
			memcpy(bytes->ptr() + at, p_src, p_length);
		}
		return true;
	}

	TarragonFileBuffer(LocalVector<uint8_t> *p_bytes) :
			bytes(p_bytes) {}
};
