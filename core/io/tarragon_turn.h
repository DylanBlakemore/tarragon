/**************************************************************************/
/*  tarragon_turn.h                                                       */
/**************************************************************************/
/*  Tarragon: agent-first fork of Godot Engine.                           */
/**************************************************************************/

#pragma once

#include "core/typedefs.h"

// Which processes of this engine are starting on the machine, across projects.
//
// Several that start at once each see the same free memory and take it together,
// and graphics drivers crash when they get none. So a process that starts one
// with graphics takes a place first, and can see how many others are taken: an
// owner takes one for each run it starts, an editor window one for itself. The
// system frees the places of a process that dies.
//
// To be used from the main thread. TARRAGON_START_QUEUE=0 turns it off.
class TarragonStartPlaces {
public:
	static const int COUNT = 4;

	// Between open and close no other process takes a place, so that what taken()
	// says stays true until take(). False when another process is in between.
	static bool open();
	static int taken();
	static int take(); // Returns the place, or -1 when all are taken.
	static void close();

	static void leave(int p_place);

	// Takes a place, and waits up to a minute for one.
	static int wait_and_take();
};
