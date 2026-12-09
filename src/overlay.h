#pragma once

// The mod's entire user interface: one ReShade add-on overlay with the four controls the user
// asked for. Registered as a plain add-on overlay, which means it works identically under our own
// minimal-GUI ReShade build and under a stock ReShade 6.8.0+ (architecture §1a, invariant 3).
namespace dlssdx11::overlay
{
	void register_with_reshade();
	void unregister_from_reshade();

	// The window title ReShade shows for our panel.
	const char *title();
}
