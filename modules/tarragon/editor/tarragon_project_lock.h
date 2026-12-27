/**************************************************************************/
/*  tarragon_project_lock.h                                               */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"

// Exclusive, process-lifetime lock on a project. The operating system drops it
// when the process ends, however it ends, so a crashed owner never leaves the
// project locked.
class TarragonProjectLock {
#ifdef WINDOWS_ENABLED
	void *handle = nullptr;
#else
	int fd = -1;
#endif

public:
	// p_path is an absolute OS path. Returns false when another process holds the lock.
	bool acquire(const String &p_path);
	void release();
	bool is_held() const;

	~TarragonProjectLock();
};
