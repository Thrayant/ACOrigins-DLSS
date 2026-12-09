#include "paths.h"

#include <string>

#include <Windows.h>

namespace dlssdx11::paths
{
	namespace
	{
		struct Resolved
		{
			std::wstring dir;
			std::wstring exe;
			std::wstring log;
			std::wstring ini;

			Resolved()
			{
				wchar_t   module_path[MAX_PATH] = {};
				const DWORD length = GetModuleFileNameW(nullptr, module_path, MAX_PATH);

				std::wstring full(module_path, length);
				const size_t separator = full.find_last_of(L"\\/");
				if (separator == std::wstring::npos)
				{
					dir = L".";
					exe = full;
				}
				else
				{
					dir = full.substr(0, separator);
					exe = full.substr(separator + 1);
				}

				log = dir + L"\\ACOrigins-DLSS.log";
				ini = dir + L"\\ACOrigins-DLSS.ini";
			}
		};

		// Function-local static: resolved on first use, which is off the loader lock by construction.
		const Resolved &resolved()
		{
			static const Resolved instance;
			return instance;
		}
	}

	const wchar_t *game_dir() { return resolved().dir.c_str(); }
	const wchar_t *log_file() { return resolved().log.c_str(); }
	const wchar_t *ini_file() { return resolved().ini.c_str(); }
	const wchar_t *exe_name() { return resolved().exe.c_str(); }
}
