#pragma once

#include <string>
#include <vector>

// Save states of the running title, after the save states of afeimod/Cemu-AZ.
//
// What is saved is all of the emulated memory - which holds every OSThread with
// its registers, since the scheduler keeps them there - and the few host-side
// lists that belong with it: the armed alarms, the AX voice lists and
// callbacks, the GPU's register state and where each open file is read next.
// Loading puts all of that back in place while the title keeps running; it is
// not restarted.
//
// Both run on the frontend's thread, between frames. They stop the title first:
// every emulated thread is suspended and has left its core, file requests and
// the GPU have finished what they were given, and the GPU thread stands still
// while the memory is read or written.
namespace CafeSaveState
{
	// The title's state, compressed, into out. False with the reason in error
	// if the title could not be stopped in time; it is then not changed
	bool Capture(std::vector<uint8>& out, std::string& error);

	// Loads a state made by Capture for the same title. The state is checked
	// before anything is changed
	bool Restore(const uint8* data, size_t size, std::string& error);
}
