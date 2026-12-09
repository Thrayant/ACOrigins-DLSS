#pragma once

#include <cstdarg>
#include <cstdint>

// Our own log file, next to the game exe: <game dir>\ACOrigins-DLSS.log
//
// Why not just use ReShade's log: this one is ours to format, ours to rate-limit, and it survives
// the user changing ReShade's log level. Both get written — ReShade's is where the user looks,
// ours is where we look.
//
// Nothing here may be called from DllMain. Opening a file inside the loader lock is exactly the
// class of mistake that has deadlocked a game in this family of mod.
namespace dlssdx11::log
{
	// Opens the file (truncating any previous run's log) and writes the build-marker banner.
	// Idempotent: the first call wins, later calls are no-ops.
	void open();
	void close();

	// One line, printf-style. Thread-safe. Also mirrored into ReShade's own log.
	void write(const char *fmt, ...);

	// Mirrors into ReShade's log at warning level so it is visible even in a stock ReShade log.
	void warn(const char *fmt, ...);

	// Writes only when the formatted text CHANGES for this site. For per-frame status that must
	// be in the log but must not flood it - and whose transitions are the informative part.
	void on_change(const char *site, const char *fmt, ...);

	// Writes at most once for the given site. Pass a distinct literal per call site.
	// Use for "the first time we saw X" facts that would otherwise spam the hot path.
	void once(const char *site, const char *fmt, ...);

	// True once open() has succeeded, so callers can skip building a message they cannot write.
	bool is_open();

	// For DLL_PROCESS_DETACH at process exit only: our file alone, never ReShade's log, and only if
	// the lock can be taken without waiting - its owner may be a thread the OS has already killed.
	void write_at_exit(const char *fmt, ...);
}
