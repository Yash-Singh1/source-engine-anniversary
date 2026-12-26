//===== Mac only: the material system's frame times for the hitch lines =====//
//
// The engine (main thread, host_hitch_ms) and tometal (render thread, mtl_hitch_ms) log a frame that took too long
// together with where its time went. Neither can see the other thread: the material system, which hands each
// frame from the main thread to the render thread (mat_queue_mode 2), keeps these times. The engine and tometal
// find them with dlsym( RTLD_DEFAULT, "MatQueueFrameTimes_OSX" ) (no interface changes; Linux never builds this).
//
//=============================================================================================================//

#ifndef MATQUEUETIMES_OSX_H
#define MATQUEUETIMES_OSX_H

struct MatQueueFrameTimes_t
{
	// Written by the render thread (CMaterialSystem::ThreadExecuteQueuedContext). Plat_FloatTime() seconds.
	double			jobStart;		// it began executing the frame it executes now (or did last)
	double			jobPrevEnd;		// it finished the frame before that one; jobStart - jobPrevEnd = waiting for work
	double			lastJobBusyMs;	// the last finished frame: executing it
	double			lastJobIdleMs;	// the last finished frame: waiting for it, after the one before it
	unsigned int	jobs;			// frames executed
	// Written by the main thread; the engine reads and clears them once per frame.
	double			mainWaitMs;		// EndFrame waiting for the render thread to finish the frame before
	double			lockWaitMs;		// CMaterialSystem::Lock waiting for the render thread and the material system mutex
	unsigned int	locks;			// Lock calls that waited
};

typedef MatQueueFrameTimes_t *( *MatQueueFrameTimesFn_t )();

#endif // MATQUEUETIMES_OSX_H
