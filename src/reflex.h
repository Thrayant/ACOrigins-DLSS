#pragma once

#include <atomic>
#include <cstdint>

struct ID3D11Device;

// NVIDIA Reflex low-latency mode.
//
// **What it does.** Reflex reduces input latency by holding the CPU back at the start of each frame
// so the render queue never builds up ahead of the GPU. The whole benefit is in that pacing; it
// does not make anything faster, it makes the frame you see correspond to input you gave later.
//
// **What it will and will not do in THIS game.** Reflex's gain scales with how GPU-bound you are,
// because a full render queue is what it drains. Run 17 measured ACO as hard CPU-bound wherever the
// frame rate matters, and NGX's D3D11 evaluate already forces a CPU/GPU rendezvous every frame,
// which drains that queue harder than Reflex would. So the honest expectation here is "small", and
// this ships behind a toggle with a latency readout rather than as an always-on claim - the point
// is to be able to MEASURE it rather than to assert it.
//
// **Why no NvAPI SDK.** We resolve everything through `nvapi_QueryInterface` out of the driver's
// own `nvapi64.dll` and declare the handful of structs we need ourselves, rather than vendoring a
// header. Every entry point is null-checked by name at load and Reflex disables itself cleanly if
// any is missing, so a driver that does not export them degrades instead of crashing.
//
// ---------------------------------------------------------------------------------------------
// **THE SLEEP GOES AFTER PRESENT. Run 25 measured why, and it is not what P4-016 predicted.**
//
// Every build up to `P4-015` slept immediately *before* `Present`, and Reflex cost 21% of the
// frame rate at preset L (and ~27-29% as first reported), against NVIDIA's own Streamline
// checklist item *"Reflex does not significantly impact FPS (more than 4%) when Reflex is On"*.
//
// Preset L, DLAA, the same spot each time - held to 147 draws and ~1 222 buffer maps a
// frame in every reading, which is what makes them comparable at all:
//
//     Reflex off                18.87 ms   53 fps
//     On, sleep BEFORE Present  23.75 ms   42 fps    sleep 18.47 ms
//     On, sleep AFTER Present   19.21 ms   52 fps    sleep 13.16 ms
//
// **The cost is the sleep's own duration.** Same work, 5.31 ms more of it before Present than
// after - and the game's CPU work per frame, from the same log, is 5.13 ms. Reflex's model is that
// its wait marks the **start** of a frame. Immediately before `Present` is the **end** of one, so
// the driver's pacing is out by exactly one work phase and it idles through an extra one every
// frame. That is the bug, and it is one call site at the wrong end of the frame.
//
// **The lock theory was wrong, and its own instrument killed it.** ReShade invokes
// `addon_event::present` from `DXGISwapChain::on_present()` while holding
// `unique_direct3d_device_lock` - `ID3D11Multithread::SetMultithreadProtected(TRUE)` then
// `Enter()` on the game's immediate context - so blocking there blocks it holding a device-wide
// D3D11 lock. Plausible, and measured false: `events during it` read **0/frame in every interval
// at both placements**, against ~2 593 draw/map/unmap events a frame outside the sleep. This
// engine does no D3D11 work at all while the render thread is in `Present`, so the lock had
// nobody to block. It stays a real hazard and a bad thing to do; it simply was not this.
//
// Two more facts that shaped the design, from NVIDIA's docs and RTSS's own notes on injecting
// Reflex into games that lack it:
//
//  1. `NvAPI_D3D_Sleep` must be called **strictly once per frame**, and an injector adding a second
//     one degrades performance.
//  2. If nobody calls it, **the driver places the wait inside `Present()` itself** - Reflex still
//     works, with less efficient latency reduction. That is placement 0 here, and RTSS's default,
//     on the grounds that it is the most compatible and least conflict-prone.
//
// Which is why the placement stays a setting rather than becoming a constant: placement 0 is the
// one configuration that cannot collide with another tool driving Reflex, and `RTSSHooks64.dll`
// was loaded in run 25's own session. An escape hatch, not a tuning knob.
namespace dlssdx11::reflex
{
	// Loads nvapi64.dll and resolves the Reflex entry points. Safe to call repeatedly; only the
	// first call on a real device does anything. Returns false when Reflex is unavailable, which is
	// not an error - it is a machine without it.
	bool initialise(ID3D11Device *device);
	void shutdown();

	// Attaches Reflex to a device once the entry points are resolved. initialise() calls it, the
	// first time and again for a replacement presenting device.
	bool bind(ID3D11Device *device);

	// The presenting device is going away. We hold it as a RAW pointer - NvAPI wants the device and
	// AddRef'ing it would keep the game's device alive past its own teardown - so it has to be
	// dropped here or every later Reflex call would run on a dead pointer. Deliberately does NOT
	// unload NvAPI: that is shutdown()'s job, and doing driver teardown on this path would be a
	// change to how the game exits, which is not what closing a dangling pointer should cost.
	void on_device_destroyed();

	bool available();

	// Pushes the current config to the driver. Cheap, and only talks to NvAPI when the mode has
	// actually changed, so the overlay can call it freely.
	void apply_mode();

	// ---- the once-per-frame sleep ---------------------------------------------------------------
	//
	// THE CALL THAT DOES THE WORK, and the one thing that must happen exactly once per frame.
	// Everything else in this file is bookkeeping.
	enum class SleepSite
	{
		// Inside ReShade's `present` event, before `IDXGISwapChain::Present`. Holds ReShade's
		// `ID3D11Multithread` lock for the whole wait. This is what every build up to P4-015 did.
		before_present = 1,
		// From `finish_present`, immediately after `Present` returned. No lock held, and it is the
		// true start of the next frame's CPU work - which is where Reflex wants to hold the game.
		after_present  = 2,
	};

	// Sleeps only if the configured placement matches this site. At placement 0 neither site fires
	// and the driver does the waiting inside Present on its own.
	void sleep(SleepSite site);

	// The present-window stopwatch: our present handler's exit to `finish_present`. That interval is
	// ReShade's effect runtime plus the real `Present()` - and it is exactly where a DRIVER-placed
	// Reflex wait lands, so placement 0 is readable in the log rather than inferred.
	//
	// `note_finish_present` returns false for a `finish_present` that has no matching `present` -
	// ReShade skips its `present` event for a DXGI_PRESENT_TEST and still emits the finish. That is
	// not a frame boundary and must not be slept on, or the frame gets two sleeps.
	void note_present_handler_exit();
	bool note_finish_present();

	// ---- "were the game's threads blocked while we slept?" ---------------------------------------
	//
	// True for exactly the interval a thread is blocked inside `NvAPI_D3D_Sleep`. The per-draw and
	// per-map handlers count themselves against it, which turns "is the sleep merely long, or is it
	// holding the engine?" from an inference into a number.
	//
	// **Run 25's answer was 0/frame at every placement** - see the block at the top of this file.
	// It stays anyway, and deliberately: it is the only instrument that separates those two, this
	// bug is what proved the distinction matters, and it is the thing that would catch a future
	// change putting blocking work back into a `present` handler. One relaxed load and a
	// predictable branch, on handlers run 17 already proved free at ~6 250 calls a frame; run 25's
	// frame shape is unchanged from run 24's with it present.
	extern std::atomic<bool>     g_sleeping;
	extern std::atomic<uint32_t> g_events_during_sleep;

	inline void note_event()
	{
		if (g_sleeping.load(std::memory_order_relaxed))
			g_events_during_sleep.fetch_add(1, std::memory_order_relaxed);
	}

	// ---- diagnostics ----------------------------------------------------------------------------

	// Why the driver's latency numbers might be absent. Run 25 printed no latency line at all for a
	// whole session, because `if (frames != 0)` guarded it - which is this project's own recorded
	// failure mode, a probe that is silent when it found nothing and therefore indistinguishable
	// from a probe that never ran. The report now always states which of these happened.
	enum class LatencyQuery
	{
		not_exported,   // the driver has no NvAPI_D3D_GetLatency
		not_ready,      // Reflex is not initialised, or SetSleepMode was rejected
		call_failed,    // it is there and it said no
		no_reports,     // it succeeded and every one of the 64 slots was empty or unusable
		ok,
	};
	const char *latency_note(LatencyQuery state);

	// Everything the periodic report needs. Our own counters are reset by the read; the driver's
	// latency ring is not ours to reset and always covers roughly the last 64 frames, so it lags a
	// live placement change by about a second.
	struct Stats
	{
		bool     active;             // Reflex is on AND the driver accepted the mode
		int      placement;          // 0 driver-placed, 1 before present, 2 after present

		uint32_t sleep_calls;        // must equal the frame count exactly, or we sleep twice
		double   sleep_mean_ms;
		double   sleep_worst_ms;
		uint32_t events_during_sleep;

		uint32_t present_calls;      // present-window samples
		double   present_mean_ms;
		double   present_worst_ms;

		LatencyQuery latency;        // why `frames` is zero, when it is
		uint32_t frames;             // driver reports actually filled in
		uint32_t total_latency_us;   // sim start -> present end, averaged
		uint32_t sim_us;
		uint32_t render_submit_us;
		uint32_t present_us;
		uint32_t driver_us;
		uint32_t os_queue_us;
		uint32_t gpu_render_us;      // GPU busy time, averaged
	};
	Stats stats_snapshot_and_reset();

	const char *status_text();
}
