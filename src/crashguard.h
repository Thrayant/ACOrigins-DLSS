#pragma once

// Makes a crash name itself instead of leaving us to reason backwards from where the log stopped.
//
// This exists because build P2-005 crashed the game at launch and the only evidence was "the log
// ends here". That is enough to bound the problem to a few seconds of startup and no further, so
// the next step would have been a guess. Guessing costs a build and one of the user's test runs
// every time it is wrong.
//
// Two parts, both close to free:
//
//   - a BREADCRUMB: one thread-local store of a string literal pointer at the top of each event
//     handler. No allocation, no formatting, no lock, no shared cache line. This is affordable on
//     a per-draw handler, and per-THREAD (P4-028, from Wildlands WL-019) because the game records
//     on several threads at once and a global crumb named whichever handler fired last anywhere -
//     the most frequent one - rather than the one on the thread that faulted.
//   - an unhandled-exception filter that writes the breadcrumb, the exception code, the faulting
//     address, and - the question that actually matters - WHICH MODULE that address is in, so we
//     know immediately whether the fault was ours, ReShade's, the driver's or the game's. It also
//     writes the registers, the bytes at rip and a module+offset stack walk (what a Wildlands user
//     had to pull out of a third-party crash log), and then CHAINS to the filter it displaced.
//
// The filter writes to its own file with raw Win32 calls and takes no lock: the crash may well
// have happened while our log's critical section was held, and deadlocking inside a crash handler
// would destroy the very evidence it exists to capture.
namespace dlssdx11::crashguard
{
	void install();
	void remove();

	// Re-claim the unhandled-exception filter.
	//
	// install() runs at DLL_PROCESS_ATTACH - the earliest moment available to us - and
	// SetUnhandledExceptionFilter is last-writer-wins, so ReShade, the engine and the graphics
	// driver all displace us simply by loading later. P3-008 died on its first frame and left NO
	// crash report despite the handler being installed, and Windows logged no Application Error
	// either. Re-claiming the filter on a slow cadence is what gives the breadcrumb a chance to
	// survive to the next failure. Cheap: one Win32 call, never per-draw.
	void rearm();

	// Records where we are. Pass a string LITERAL only - the pointer is stored, not the contents.
	void breadcrumb(const char *where);
}

// Put this at the top of every registered event handler.
#define DLSS_TRACE(name) ::dlssdx11::crashguard::breadcrumb(name)
