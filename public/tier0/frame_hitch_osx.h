#pragma once

#include "tier0/platform.h"
#include <atomic>

// Shared by the engine, material system, filesystem and renderer. Only the main
// thread writes or clears Main. Render jobs publish their own measurements.
struct FrameHitchTimes
{
	struct Main
	{
		double sleep, frameStart, pump, flush;
		double queueWait, lockWait, saveState, saveWait;
		double opens, reads;
		uint openCount, readCount;
		uint64 bytes;
	} main = {};

	std::atomic<double> jobStart{0}, busy{0}, idle{0};
};

PLATFORM_INTERFACE FrameHitchTimes *Plat_FrameHitchTimes();
PLATFORM_INTERFACE void Plat_RecordHitch( const char *line );
