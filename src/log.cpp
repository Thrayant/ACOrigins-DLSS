#include "log.h"

#include "build_info.h"
#include "paths.h"

#include <reshade.hpp>

#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include <Windows.h>

namespace dlssdx11::log
{
	namespace
	{
		// 0 = OFF, and off means nothing is created and nothing is written anywhere - not our file
		// and not ReShade's. That is the shipping default: a mod should not leave files in someone's
		// game folder to say that it worked.
		//
		// Starts at 0 rather than at the normal level so that nothing can leak out before open()
		// has read the ini and decided.
		int              s_level      = 0;
		CRITICAL_SECTION s_lock;
		bool             s_lock_ready = false;
		HANDLE           s_file       = INVALID_HANDLE_VALUE;
		std::unordered_set<std::string> s_seen_sites;
		// Last line emitted per site, for on_change(): a status that repeats every frame is noise,
		// but the moment it flips is the only thing a later reader cares about.
		std::unordered_map<std::string, std::string> s_site_values;

		// Deliberately raw Win32 rather than the CRT: no lazy CRT state to initialise, nothing that
		// can pull in another DLL, and no buffering to lose if the game crashes mid-frame.
		void write_raw(const char *line, int length)
		{
			if (s_file == INVALID_HANDLE_VALUE)
				return;

			DWORD written = 0;
			WriteFile(s_file, line, static_cast<DWORD>(length), &written, nullptr);
		}

		// "[12:34:56.789] " — wall clock, because the useful correlation is against what the user
		// says they were doing, not against an internal tick count.
		int format_prefix(char *buffer, int capacity)
		{
			SYSTEMTIME now = {};
			GetLocalTime(&now);
			return std::snprintf(buffer, static_cast<size_t>(capacity), "[%02u:%02u:%02u.%03u] ",
				now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
		}

		void emit(reshade::log::level level, const char *fmt, va_list args)
		{
			// The whole logging system, off in one compare. Note this also skips
			// reshade::log::message: mirroring into ReShade's log would keep writing ReShade.log
			// even with ours disabled, which is exactly the file the player did not ask for.
			if (s_level <= 0)
				return;

			char body[1024];
			const int body_length = std::vsnprintf(body, sizeof(body), fmt, args);
			if (body_length < 0)
				return;

			// ReShade's log gets the bare message; it adds its own timestamp and module tag.
			reshade::log::message(level, body);

			if (!s_lock_ready)
				return;

			char line[1152];
			int  length = format_prefix(line, sizeof(line));
			length += std::snprintf(line + length, sizeof(line) - static_cast<size_t>(length), "%s\r\n", body);

			EnterCriticalSection(&s_lock);
			write_raw(line, length);
			LeaveCriticalSection(&s_lock);
		}
	}

	void open()
	{
		// Read the level HERE rather than from config::, because open() runs before config::load()
		// - it has to, or config's own warnings would have nowhere to go. One
		// GetPrivateProfileInt, once per session, and config::load() reads the same key with the
		// same default so the two can never disagree.
		//
		// Default 0: no key, no ini, no file. A player who never edits anything gets a game folder
		// with exactly the files they installed.
		s_level = static_cast<int>(GetPrivateProfileIntW(L"Debug", L"LogLevel", 0, paths::ini_file()));
		if (s_level <= 0)
			return;

		if (!s_lock_ready)
		{
			InitializeCriticalSection(&s_lock);
			s_lock_ready = true;
		}

		EnterCriticalSection(&s_lock);
		const bool already_open = (s_file != INVALID_HANDLE_VALUE);
		if (!already_open)
		{
			// CREATE_ALWAYS: one log per run. A log that spans runs makes "is this line from the
			// build I just deployed?" unanswerable, which defeats the point of the build marker.
			s_file = CreateFileW(paths::log_file(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE,
				nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		}
		LeaveCriticalSection(&s_lock);

		if (already_open)
			return;

		write("=== " DLSSDX11_NAME " build " DLSSDX11_BUILD " (" __DATE__ " " __TIME__ ") ===");
	}

	void close()
	{
		if (!s_lock_ready)
			return;

		EnterCriticalSection(&s_lock);
		if (s_file != INVALID_HANDLE_VALUE)
		{
			CloseHandle(s_file);
			s_file = INVALID_HANDLE_VALUE;
		}
		s_seen_sites.clear();
		s_site_values.clear();
		LeaveCriticalSection(&s_lock);
	}

	bool is_open()
	{
		return s_file != INVALID_HANDLE_VALUE;
	}

	void write_at_exit(const char *fmt, ...)
	{
		if (s_level <= 0 || !s_lock_ready || s_file == INVALID_HANDLE_VALUE)
			return;

		char body[256];
		va_list args;
		va_start(args, fmt);
		const int body_length = std::vsnprintf(body, sizeof(body), fmt, args);
		va_end(args);
		if (body_length < 0)
			return;

		char line[320];
		int  length = format_prefix(line, sizeof(line));
		length += std::snprintf(line + length, sizeof(line) - static_cast<size_t>(length), "%s\r\n", body);

		if (!TryEnterCriticalSection(&s_lock))
			return;
		write_raw(line, length);
		LeaveCriticalSection(&s_lock);
	}

	void write(const char *fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		emit(reshade::log::level::info, fmt, args);
		va_end(args);
	}

	void warn(const char *fmt, ...)
	{
		va_list args;
		va_start(args, fmt);
		emit(reshade::log::level::warning, fmt, args);
		va_end(args);
	}

	void once(const char *site, const char *fmt, ...)
	{
		if (!s_lock_ready)
			return;

		EnterCriticalSection(&s_lock);
		const bool first = s_seen_sites.insert(site).second;
		LeaveCriticalSection(&s_lock);

		if (!first)
			return;

		va_list args;
		va_start(args, fmt);
		emit(reshade::log::level::info, fmt, args);
		va_end(args);
	}

	void on_change(const char *site, const char *fmt, ...)
	{
		if (!s_lock_ready)
			return;

		char line[512];
		va_list args;
		va_start(args, fmt);
		std::vsnprintf(line, sizeof(line), fmt, args);
		va_end(args);

		bool changed = false;
		EnterCriticalSection(&s_lock);
		std::string &previous = s_site_values[site];
		if (previous != line)
		{
			previous = line;
			changed  = true;
		}
		LeaveCriticalSection(&s_lock);

		if (changed)
			write("%s", line);
	}
}
