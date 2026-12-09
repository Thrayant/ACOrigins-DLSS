// Phase 0 — the add-on loads, and does nothing else.
//
// It registers with ReShade, writes a build marker, and reports the device/swapchain lifecycle.
// It makes no D3D11 calls, creates no resources, touches no NGX, and intercepts no draws.
//
// Why this is its own phase: if the game will not start in Phase 3, we need to already know the
// host is not the reason. See docs/ROADMAP.md.
//
// The only events subscribed here are lifecycle events that fire a handful of times per session,
// plus a present counter that is an integer increment. Nothing runs per draw. The per-draw handler
// discipline that Phase 1 must obey is docs/ARCHITECTURE.md §10 rules 2 and 3.

#include "build_info.h"
#include "capture.h"
#include "config.h"
#include "crashguard.h"
#include "dlss.h"
#include "interception.h"
#include "log.h"
#include "overlay.h"
#include "paths.h"
#include "reflex.h"
#include "samplers.h"
#include "status.h"
#include "vignette.h"
#include "transparency.h"

// ImGui before reshade.hpp: register_addon() only fetches ReShade's ImGui function table in a
// translation unit where IMGUI_VERSION_NUM is visible, and without it every overlay call is a
// null dereference the moment the user presses Home.
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

#include <atomic>
#include <cstdio>
#include <cwchar>

#include <d3d11.h>
#include <Windows.h>

extern "C" __declspec(dllexport) const char *NAME        = DLSSDX11_NAME;
extern "C" __declspec(dllexport) const char *DESCRIPTION = DLSSDX11_DESCRIPTION;

namespace
{
	// The device that owns a swapchain is the real one. ReShade creates short-lived probe devices
	// at launch (bug catalog B17) and they never get one; nothing expensive may run on those.
	std::atomic<void *>   s_presenting_device { nullptr };
	uint32_t              s_presenting_device_count = 0;   // init_swapchain's thread only

	const char *api_name(reshade::api::device_api api)
	{
		switch (api)
		{
		case reshade::api::device_api::d3d9:   return "D3D9";
		case reshade::api::device_api::d3d10:  return "D3D10";
		case reshade::api::device_api::d3d11:  return "D3D11";
		case reshade::api::device_api::d3d12:  return "D3D12";
		case reshade::api::device_api::opengl: return "OpenGL";
		case reshade::api::device_api::vulkan: return "Vulkan";
		default:                               return "unknown";
		}
	}

	// Only the formats that decide something for us get a name; everything else prints its number.
	// r16g16b16a16_float on the back buffer is how we will detect HDR in Phase 6.
	const char *format_name(reshade::api::format format)
	{
		switch (format)
		{
		case reshade::api::format::r8g8b8a8_unorm:      return "R8G8B8A8_UNORM";
		case reshade::api::format::r8g8b8a8_unorm_srgb: return "R8G8B8A8_UNORM_SRGB";
		case reshade::api::format::b8g8r8a8_unorm:      return "B8G8R8A8_UNORM";
		case reshade::api::format::b8g8r8a8_unorm_srgb: return "B8G8R8A8_UNORM_SRGB";
		case reshade::api::format::r10g10b10a2_unorm:   return "R10G10B10A2_UNORM";
		case reshade::api::format::r16g16b16a16_float:  return "R16G16B16A16_FLOAT";
		default:                                        return "other";
		}
	}

	void on_init_device(reshade::api::device *device)
	{
		const uint32_t index = dlssdx11::status::device_count.fetch_add(1);

		if (index == 0)
		{
			// First device callback is the earliest point that is safely off the loader lock, so
			// this is where the log opens and the ini is read. Both touch the filesystem and
			// neither may happen in DllMain.
			dlssdx11::log::open();
			dlssdx11::config::load();

			// Builds the crash report's path now, off the loader lock, so a crash between here and
			// the first present - where rearm() otherwise first runs - still gets its report.
			dlssdx11::crashguard::rearm();

			wchar_t banner[512];
			swprintf_s(banner, L"%s in %s", dlssdx11::paths::exe_name(), dlssdx11::paths::game_dir());
			char narrow[512];
			WideCharToMultiByte(CP_UTF8, 0, banner, -1, narrow, sizeof(narrow), nullptr, nullptr);
			dlssdx11::log::write("host: %s", narrow);
			dlssdx11::log::write("host: ReShade add-on API %u", RESHADE_API_VERSION);

			dlssdx11::config::log_effective_values();

			// Needs the ini, so it cannot happen in register_events() - that runs inside DllMain.
			dlssdx11::interception::register_optional_draw_routes();
			dlssdx11::log::write("overlay: \"%s\" registered - press Home in game",
				dlssdx11::overlay::title());
		}

		uint32_t vendor_id = 0, device_id = 0;
		char     description[256] = {};
		device->get_property(reshade::api::device_properties::vendor_id, &vendor_id);
		device->get_property(reshade::api::device_properties::device_id, &device_id);
		device->get_property(reshade::api::device_properties::description, description);

		dlssdx11::log::write("device[%u] init: api=%s vendor=0x%04X device=0x%04X \"%s\" ptr=%p",
			index, api_name(device->get_api()), vendor_id, device_id, description, device);

		// Phase 3 will need this to be true. Saying so now costs nothing and turns a mystifying
		// "DLSS never turns on" into a line the user can read to us over chat.
		if (index == 0)
		{
			dlssdx11::status::adapter_is_nvidia.store(vendor_id == 0x10DE);
			dlssdx11::status::adapter_known.store(vendor_id != 0);

			if (vendor_id != 0x10DE)
				dlssdx11::log::warn("device[0] is not NVIDIA (vendor 0x%04X) - DLSS will not be available", vendor_id);
		}

		if (device->get_api() != reshade::api::device_api::d3d11)
			dlssdx11::log::warn("device[%u] is %s, not D3D11 - this add-on targets native D3D11 only",
				index, api_name(device->get_api()));
	}

	void on_destroy_device(reshade::api::device *device)
	{
		if (s_presenting_device.load() == device)
		{
			s_presenting_device.store(nullptr);
			dlssdx11::dlss::shutdown();
			dlssdx11::vignette::release();
			dlssdx11::transparency::release();   // P4-031
			dlssdx11::capture::on_destroy_device();
			// Reflex holds the same device as a raw pointer. Everything else that did has been told
			// the device is gone; this was the one that had not, so a present arriving after the
			// device died would have handed NvAPI a dead pointer.
			dlssdx11::reflex::on_device_destroyed();
		}

		// EVERY device, not just the presenting one - that is the entire point. samplers keyed its
		// clones on whichever device last created a sampler, so a throwaway device dying left it
		// calling through a freed pointer. This game creates and destroys dozens of devices during
		// startup alone (run 26: 31 inits, 32 destroys in forty seconds), so the ones that are NOT
		// ours are exactly the ones that had to be cleaned up. See samplers.cpp's ownership note.
		dlssdx11::samplers::on_destroy_device(device);

		dlssdx11::log::write("device destroy: ptr=%p", device);
	}

	void on_init_swapchain(reshade::api::swapchain *swapchain, bool resize)
	{
		reshade::api::device *device = swapchain->get_device();
		if (device == nullptr)
			return;

		// The game is D3D11. A swapchain on any other API - an overlay, a capture tool, a probe -
		// is not the game's, and until P4-028 it still took over the presenting-device pointer
		// and the display size and HDR state every capture decision reads, and left
		// on_destroy_device unable to recognise the real device when it died (review R4). Such a
		// swapchain is now logged and left alone.
		if (device->get_api() != reshade::api::device_api::d3d11)
		{
			dlssdx11::log::write("swapchain %s on a %s device %p - not the game's, ignored",
				resize ? "resize" : "init", api_name(device->get_api()), device);
			return;
		}

		const bool first_time = (s_presenting_device.exchange(device) != device);
		if (first_time && s_presenting_device_count++ != 0)
			dlssdx11::log::warn("swapchain: a second D3D11 device (%p) now owns presentation - "
			                    "DLSS follows it, and runs only if NGX was set up on it", device);

		const reshade::api::resource      back_buffer = swapchain->get_back_buffer(0);
		const reshade::api::resource_desc desc        = device->get_resource_desc(back_buffer);

		dlssdx11::log::write(
			"swapchain %s: %ux%u %s (%u) buffers=%u colorspace=%u hwnd=%p device=%p",
			resize ? "resize" : "init",
			desc.texture.width, desc.texture.height,
			format_name(desc.texture.format), static_cast<uint32_t>(desc.texture.format),
			swapchain->get_back_buffer_count(),
			static_cast<uint32_t>(swapchain->get_color_space()),
			swapchain->get_hwnd(), device);

		dlssdx11::status::display_width.store(desc.texture.width);
		dlssdx11::status::display_height.store(desc.texture.height);

		// Phase 6 reads HDR off this line and nothing else. "The game is in HDR mode" is not
		// evidence; the back buffer's actual format is.
		const bool hdr = (desc.texture.format == reshade::api::format::r16g16b16a16_float);
		dlssdx11::status::hdr_backbuffer.store(hdr);
		if (hdr)
			dlssdx11::log::write("swapchain: FP16 back buffer -> the presentation chain is HDR");

		// NGX initialises HERE, not at init_device. Only the device that receives a swapchain is
		// real - this session sees 31 devices and 30 are throwaway probes (B17). Running NGX init
		// on one of those wastes seconds of startup at best and destabilises it at worst.
		if (first_time && device->get_api() == reshade::api::device_api::d3d11)
		{
			auto *native = reinterpret_cast<ID3D11Device *>(device->get_native());
			dlssdx11::capture::on_init_device(native);
			if (dlssdx11::dlss::initialise(native))
				dlssdx11::log::write("dlss: %s", dlssdx11::dlss::status_text());

			// After NGX, and on the same device. NGX may already have initialised NvAPI; ours is
			// refcounted and correct either way, and we must not assume somebody else did it.
			dlssdx11::reflex::initialise(native);
		}
	}

	void on_present(reshade::api::command_queue *, reshade::api::swapchain *, const reshade::api::rect *,
		const reshade::api::rect *, uint32_t, const reshade::api::rect *)
	{
		dlssdx11::status::frames.fetch_add(1);

		// ⚠ THIS HANDLER RUNS INSIDE A D3D11 DEVICE LOCK.
		//
		// ReShade invokes `present` from `DXGISwapChain::on_present()`, which holds
		// `unique_direct3d_device_lock` - `ID3D11Multithread::SetMultithreadProtected(TRUE)` and
		// then `Enter()` on the game's immediate context. Cheap work here is free (run 17 measured
		// R2 == R0 across ~6 250 event intercepts a frame); anything that BLOCKS is not, because
		// every game thread that touches the device blocks with it.
		//
		// Reflex's sleep blocks for milliseconds by design, which is why its placement is now a
		// setting and why `on_finish_present` below exists. At placement 1 this call site fires and
		// we wait under the lock - the behaviour every build up to P4-015 shipped, kept so the run
		// has its baseline. Either way nothing that measures frame pacing may run before it, or the
		// wait would be attributed to the game.
		dlssdx11::reflex::apply_mode();
		dlssdx11::reflex::sleep(dlssdx11::reflex::SleepSite::before_present);

		dlssdx11::interception::note_present();

		// Last, so the stopwatch this starts covers ReShade's effect runtime and the real Present -
		// and nothing of ours.
		dlssdx11::reflex::note_present_handler_exit();
	}

	// After `IDXGISwapChain::Present` returned, with no lock held. This is the true start of the
	// next frame's CPU work - where Reflex is supposed to hold the game - and the only point an
	// add-on can reach that is both outside ReShade's device lock and exactly once per frame.
	void on_finish_present(reshade::api::command_queue *, reshade::api::swapchain *)
	{
		// Stop the present-window stopwatch BEFORE sleeping, so our own wait can never be counted
		// as the driver's - and skip the sleep entirely for a finish with no matching present,
		// which is not a frame boundary.
		if (!dlssdx11::reflex::note_finish_present())
			return;

		dlssdx11::reflex::sleep(dlssdx11::reflex::SleepSite::after_present);
	}
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved)
{
	switch (reason)
	{
	case DLL_PROCESS_ATTACH:
		// Nothing here may touch the filesystem or create a thread: this runs under the loader
		// lock. register_addon only walks the already-loaded module list to find ReShade.
		if (!reshade::register_addon(module))
			return FALSE;

		DisableThreadLibraryCalls(module);

		// Installed before any event is registered, so the very first handler entry is covered.
		dlssdx11::crashguard::install();

		reshade::register_event<reshade::addon_event::init_device>(on_init_device);
		reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
		reshade::register_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::register_event<reshade::addon_event::present>(on_present);
		reshade::register_event<reshade::addon_event::finish_present>(on_finish_present);

		dlssdx11::overlay::register_with_reshade();
		dlssdx11::interception::register_events();
		dlssdx11::samplers::register_events();
		break;

	case DLL_PROCESS_DETACH:
		// PROCESS EXIT (reserved != null): every other thread is already gone, and any of them
		// may have died holding one of our locks, ReShade's, or the heap's. Microsoft's rule for
		// this case is to do nothing - the OS reclaims every handle and every byte - and until
		// P4-028 this path instead took the samplers lock, released D3D11 objects and entered the
		// log's critical section, all under the loader lock (review R16).
		//
		// Two things survive. The "shutdown after N frames" line, written only if the log's lock
		// is free, because it is how a run report tells a clean exit from a crash. And the
		// callback unregistration: our static destructors run right after this returns, while
		// d3d11.dll and ReShade are still loaded, and a callback fired after that would run on
		// destroyed statics. ReShade's unregister is a lock-free vector erase; its only lock is
		// its own log line, which is what the old path took too.
		if (reserved != nullptr)
		{
			dlssdx11::log::write_at_exit("shutdown after %u frames (process exit)",
				dlssdx11::status::frames.load());
			reshade::unregister_addon(module);
			break;
		}

		// FreeLibrary - the add-on is being unloaded from a live process, which can use a full
		// teardown.
		reshade::unregister_event<reshade::addon_event::init_device>(on_init_device);
		reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
		reshade::unregister_event<reshade::addon_event::init_swapchain>(on_init_swapchain);
		reshade::unregister_event<reshade::addon_event::present>(on_present);
		reshade::unregister_event<reshade::addon_event::finish_present>(on_finish_present);

		dlssdx11::interception::unregister_events();
		dlssdx11::samplers::unregister_events();
		dlssdx11::overlay::unregister_from_reshade();

		dlssdx11::log::write("shutdown after %u frames", dlssdx11::status::frames.load());
		dlssdx11::log::close();

		dlssdx11::crashguard::remove();
		reshade::unregister_addon(module);
		break;
	}

	return TRUE;
}
