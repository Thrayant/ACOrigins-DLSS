#pragma once

// Every file we touch lives next to the game exe, never next to this DLL and never in the working
// directory — ReShade add-ons can be loaded from an add-on search path that is somewhere else
// entirely, and the game is free to change its working directory at any time.
namespace dlssdx11::paths
{
	// "<game dir>" with no trailing separator, e.g. L"X:\\Games\\Assassin's Creed - Origins".
	const wchar_t *game_dir();

	// "<game dir>\ACOrigins-DLSS.log"
	const wchar_t *log_file();

	// "<game dir>\ACOrigins-DLSS.ini"
	const wchar_t *ini_file();

	// The game's exe file name, for the log banner.
	const wchar_t *exe_name();
}
