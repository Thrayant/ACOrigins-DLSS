#include "samplers.h"

#include "config.h"
#include "log.h"

#include <reshade.hpp>

#include <atomic>
#include <cmath>
#include <mutex>
#include <shared_mutex>
#include <vector>
#include <unordered_map>

#include <d3d11.h>

namespace dlssdx11::samplers
{
	namespace
	{
		using namespace reshade::api;

		// NVIDIA's epsilon. Its only job is to break the tie when the computed bias lands exactly on
		// a mip boundary, where the hardware's rounding could go either way and neighbouring
		// materials could pick different mips from the same number. It is not a tuning value.
		constexpr float k_epsilon = 1.0f / 1024.0f;

		// A floor, purely as a guard against a pathological render/display ratio ever producing a
		// bias that shimmers the whole frame. NVIDIA's formula at 33% render scale gives -2.59, so
		// this is far below anything the game can ask for - it exists to bound a bug, not a setting.
		constexpr float k_bias_floor = -4.0f;

		// ---- WHO OWNS A SAMPLER ----------------------------------------------------------------
		//
		// P4-020, and it is a crash fix. Until this build there was one file-static `s_device`,
		// assigned by on_init_sampler from WHATEVER device had most recently created a sampler:
		//
		//     s_device = dev;                      // no filter of any kind
		//     ...
		//     s_device->create_sampler(biased, &clone);
		//     ctx->PSSetSamplers(binding, count, native);
		//
		// Three things were wrong with that, and they compound.
		//
		//  1. NO FILTER. ReShade raises init_sampler from its d3d10, d3d11, d3d12 AND vulkan
		//     device implementations, so `s_device` could be a D3D12 device - whose create_sampler
		//     returns a DESCRIPTOR HANDLE, which then went into PSSetSamplers as if it were an
		//     ID3D11SamplerState*. A fabricated pointer, dereferenced by the D3D11 runtime.
		//  2. NO LIFETIME. addon.cpp's on_destroy_device told dlss, capture and reflex. It never
		//     told this file, and `s_device` was cleared only at add-on unload. A destroyed device
		//     left a dangling pointer that line 159 then made a VIRTUAL CALL through. Run 26's own
		//     log has 31 device inits and 32 destroys in forty seconds, D3D10/11/12 among them,
		//     with addresses recycled within the millisecond.
		//  3. CROSS-DEVICE BINDS. Even with every device alive, a clone built on device A was bound
		//     into device B's context, which is undefined behaviour at the driver level.
		//
		// Reported as three crashes (two on AC Origins, one on AC Odyssey - the same byte-identical
		// file), all ACCESS_VIOLATION READ, at 0xB8, 0x30 and 0xFFFFFFFFFFFFFFFF. Three arbitrary
		// addresses rather than one repeated offset is the signature of dereferencing recycled
		// memory, not of a null pointer. All three reporters ran the Steam build, whose overlay
		// puts an extra D3D11 device in the process; the machine this was developed on
		// has the same hazard armed and simply wins the race.
		//
		// THE FIX: there is no ambient "current device" any more. Every entry records the device
		// that created it, every clone is built on the device of the command list it is about to be
		// bound into, and a device's entries are dropped when it dies. The only device pointer this
		// file ever calls through now comes from the LIVE command list being recorded.
		//
		// ⚠ THIS FILE WAS SHARED, BY COPY, ACROSS FIVE MODS, and this copy has now moved ahead.
		// It was byte-identical (namespace aside) in all five on 2026-09-28:
		//
		//     AC Origins DLSS                                <- P4-028, CANONICAL, and ahead
		//     AC Odyssey DLSS                                   ODY-006
		//     AC Origins DLSS (DXVK)                   S5-008   (namespace acofg::)
		//     AC Odyssey DLSS + FSR FG (DXVK)                   ODYFG-004 (namespace acofg::)
		//     Wildlands DLSS                                    WL-001
		//
		// P4-028 closed three more holes, all of which the four other copies still carry (they were
		// not touched - writes stay inside the project being worked on - so porting this file is an
		// open item, docs/ROADMAP.md):
		//
		//  4. NO API GATE. Ownership was right, but a D3D10 device passes the ownership test with its
		//     own clone, and on_push_descriptors then cast its native object to ID3D11DeviceContext.
		//     ReShade's d3d10 device raises both init_sampler and the pixel-sampler push_descriptors.
		//     Only D3D11 samplers are recorded now, and the bind path checks the API before the cast.
		//  5. D3D11 INTERNS SAMPLERS. CreateSamplerState hands back the EXISTING object for a desc it
		//     has seen, so a clone of sampler A at bias b can BE the game's own sampler B. Clones used
		//     to be recorded in the same table as the game's samplers, flagged is_clone - and that
		//     overwrote B's entry, so B was never biased again, and the next bias change erased it
		//     for good. Clones live only inside their original's entry now; the table holds the
		//     game's samplers and nothing else.
		//  6. A CLONE COULD DIE BETWEEN LOOKUP AND BIND. The handle is resolved under the shared lock
		//     and bound after it is released; a bias change on another recording thread released the
		//     old clone in that window. Replaced clones now wait out k_retire_frames presents first.
		//
		// The device hook this depends on must exist in each host: samplers::on_destroy_device()
		// called from the add-on's own destroy_device handler. Without it the whole fix is inert.
		struct Entry
		{
			sampler_desc desc;        // the GAME's desc, so a clone can be rebuilt at any bias
			sampler      clone = {};  // biased copy, created on `dev`, or zero
			float        clone_bias = 0.0f;
			device      *dev = nullptr;      // who created it. Never dereferenced without a match.
		};

		// The GAME's samplers, and only those. Our clones are never keys here (hole 5 above): a clone
		// that D3D11 interned into one of the game's own samplers must stay that sampler's entry.
		std::shared_mutex                     s_mutex;
		std::unordered_map<uint64_t, Entry>   s_samplers;

		// Clones replaced by a bias change, waiting out the presents during which another recording
		// thread may still sit between resolve_locked() and its PSSetSamplers (hole 6 above). Once
		// bound, the D3D11 runtime holds its own reference, so a few frames is ample - the window is
		// one handler's length. Guarded by s_mutex; the count lets on_present() skip the lock.
		struct Retired
		{
			device  *dev;
			sampler  handle;
			uint32_t frame;
		};
		constexpr uint32_t    k_retire_frames = 3;
		std::vector<Retired>  s_retired;
		std::atomic<uint32_t> s_retired_count { 0 };
		std::atomic<uint32_t> s_frame         { 0 };

		// The device census. Purely diagnostic, and it exists to answer one question on a machine
		// that cannot reproduce the crash: is more than one device creating samplers here at all?
		// If it is, the hazard above was armed on this machine too and only the timing saved it.
		constexpr size_t      k_max_census = 8;
		std::atomic<void *>   s_census[k_max_census] = {};
		std::atomic<uint32_t> s_devices_seen { 0 };

		// Called under the exclusive lock. Records `dev` in the census and returns the new total.
		uint32_t note_device_locked(device *dev)
		{
			const uint32_t seen = s_devices_seen.load(std::memory_order_relaxed);
			for (uint32_t i = 0; i < seen && i < k_max_census; ++i)
				if (s_census[i].load(std::memory_order_relaxed) == dev)
					return seen;
			if (seen < k_max_census)
				s_census[seen].store(dev, std::memory_order_relaxed);
			return s_devices_seen.fetch_add(1, std::memory_order_relaxed) + 1;
		}

		// The live bias. Read on the bind hot path without the lock; only ever written under it.
		std::atomic<float> s_bias { 0.0f };

		// What NVIDIA's formula would pick for the current ratio, regardless of whether the user has
		// taken manual control. The overlay shows it beside the slider.
		std::atomic<float> s_optimal { 0.0f };

		std::atomic<uint32_t> s_substituted    { 0 };
		std::atomic<uint32_t> s_clone_failures { 0 };

		void on_init_sampler(device *dev, const sampler_desc &desc, sampler handle)
		{
			if (dev == nullptr || handle == 0)
				return;

			uint32_t seen = 0;
			{
				std::unique_lock lock(s_mutex);
				// The census counts every device that makes a sampler, whatever its API - that is the
				// question it exists to answer.
				seen = note_device_locked(dev);

				// ...but only D3D11 samplers are ever substituted, because the bind path ends in an
				// ID3D11DeviceContext call. A D3D10 or D3D12 sampler recorded here would be one bind away
				// from a call through the wrong vtable (hole 4).
				if (dev->get_api() == device_api::d3d11)
				{
					auto [it, inserted] = s_samplers.try_emplace(handle.handle);

					// D3D11 interns identical descs, so the game can be handed an object it - or our
					// clone of another sampler - already owns. Same owner: nothing has changed, and
					// resetting the entry would orphan its live clone.
					if (inserted || it->second.dev != dev)
					{
						// New, or an address recycled from a device that died without its entries
						// being dropped. The old owner's clone cannot be released through this device;
						// the bookkeeping goes and the object dies with its own device.
						Entry entry;
						entry.desc = desc;
						entry.dev  = dev;
						it->second = entry;
					}
				}
			}

			// Outside the lock. One line, once, the first time a second device turns up.
			if (seen == 2)
				log::write("samplers: more than one device is creating samplers in this process - "
				           "clones are built per-device (see the ownership note in samplers.cpp)");
		}

		void on_destroy_sampler(device *dev, sampler handle)
		{
			if (handle == 0)
				return;

			// A freed sampler's address comes straight back to the next allocation - the same
			// physics that made the pipeline table and the CB5 watch table need tombstones. Without
			// this, a fresh sampler would inherit a stale clone and silently sample at the wrong
			// mip. Destroy the clone with it.
			//
			// The destroy happens OUTSIDE the lock, because it re-enters this very handler and
			// std::shared_mutex is not recursive.
			sampler dead = {};
			{
				std::unique_lock lock(s_mutex);
				auto it = s_samplers.find(handle.handle);
				if (it == s_samplers.end())
					return;

				// Only reclaim the clone if this is the device that made it. A mismatch means the
				// entry is a stale one whose handle has been recycled by another device: drop the
				// bookkeeping, but never hand a foreign device's object to this one.
				if (it->second.clone != 0 && it->second.dev == dev)
					dead = it->second.clone;
				s_samplers.erase(it);
			}

			if (dead != 0 && dev != nullptr)
				dev->destroy_sampler(dead);
		}

		// Returns the sampler to actually bind: the biased clone, or the original if there is
		// nothing to do. Caller holds at least a shared lock.
		//
		// `bind_dev` is the device of the command list this sampler is about to be bound into. An
		// entry created by any OTHER device is left strictly alone: its clone belongs to a
		// different device and binding it here is undefined behaviour. Returning the original
		// means that sampler keeps the game's own bias - softer textures, never a crash.
		sampler resolve_locked(sampler original, float bias, device *bind_dev)
		{
			auto it = s_samplers.find(original.handle);
			if (it == s_samplers.end() || it->second.dev != bind_dev)
				return original;
			if (it->second.clone != 0 && it->second.clone_bias == bias)
				return it->second.clone;
			return { 0 }; // needs building, which requires the exclusive lock
		}

		sampler build_clone(sampler original, float bias, device *bind_dev)
		{
			std::unique_lock lock(s_mutex);

			auto it = s_samplers.find(original.handle);
			if (it == s_samplers.end() || bind_dev == nullptr || it->second.dev != bind_dev)
				return original;
			if (it->second.clone != 0 && it->second.clone_bias == bias)
				return it->second.clone; // another thread built it while we waited for the lock

			if (it->second.clone != 0)
			{
				// A bias change. The old clone may be in another thread's hands right now, resolved
				// and not yet bound, so it is parked rather than released (hole 6). Releasing it
				// under this lock would also re-enter on_destroy_sampler whenever D3D11 had interned
				// it into one of the game's samplers - std::shared_mutex is not recursive.
				s_retired.push_back({ bind_dev, it->second.clone, s_frame.load(std::memory_order_relaxed) });
				s_retired_count.store(static_cast<uint32_t>(s_retired.size()), std::memory_order_relaxed);
				it->second.clone = { 0 };
			}

			sampler_desc biased = it->second.desc;
			// NativeBias + our offset. The game's own bias is preserved, which is the whole
			// reason this is an offset rather than an assignment.
			biased.mip_lod_bias = it->second.desc.mip_lod_bias + bias;

			// On bind_dev, never on an ambient "current device": the only device pointer called
			// through belongs to the live command list. ReShade's device_impl::create_sampler goes
			// straight to the driver and raises no event, so nothing re-enters under this lock, and
			// `it` stays valid across the call.
			sampler clone = {};
			if (!bind_dev->create_sampler(biased, &clone) || clone == 0)
			{
				s_clone_failures.fetch_add(1, std::memory_order_relaxed);
				log::once("sampler-clone-fail",
					"samplers: clone creation failed - that sampler keeps its original bias");
				return original;
			}

			// Deliberately NOT recorded as a key of its own. If D3D11 interned it into one of the
			// game's samplers, that sampler's entry is the game's and stays so.
			it->second.clone      = clone;
			it->second.clone_bias = bias;
			return clone;
		}

		void on_push_descriptors(command_list *cmd_list, shader_stage stages, pipeline_layout,
			uint32_t, const descriptor_table_update &update)
		{
			if (update.type != descriptor_type::sampler || update.count == 0 || cmd_list == nullptr)
				return;

			// Pixel stage only. That is where texture detail is sampled, and restricting it keeps
			// this off every other stage's hot path as well as out of anything whose sampling we
			// have no reason to touch.
			if ((stages & shader_stage::pixel) != shader_stage::pixel)
				return;

			const float bias = s_bias.load(std::memory_order_relaxed);
			if (bias == 0.0f)
				return; // nothing applied - the game's own samplers stand

			const auto *incoming = static_cast<const sampler *>(update.descriptors);
			if (incoming == nullptr)
				return;

			// The authority on which device this bind belongs to, taken from the LIVE command list
			// rather than from anything we cached earlier. Everything below is keyed on it.
			device *const bind_dev = cmd_list->get_device();
			if (bind_dev == nullptr)
				return;

			// The re-bind below is an ID3D11DeviceContext call on the list's native object. Matching
			// ownership does not make that object a D3D11 context (hole 4); the API does.
			if (bind_dev->get_api() != device_api::d3d11)
				return;

			// D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT. The whole range, not just the count: a bind at
			// slot 15 with a count of 4 is not ours to forward.
			constexpr uint32_t k_max_slots = 16;
			if (update.count > k_max_slots || update.binding >= k_max_slots ||
				update.binding + update.count > k_max_slots)
				return;

			sampler resolved[k_max_slots] = {};
			bool    any_changed = false;
			bool    need_build  = false;
			{
				std::shared_lock lock(s_mutex);
				for (uint32_t i = 0; i < update.count; ++i)
				{
					// A NULL bind - the game clearing a sampler slot, which every engine does
					// constantly. It has to be separated here, because resolve_locked's "this one
					// needs building" sentinel is ALSO zero: without this, every unbind fell through
					// to build_clone and took the EXCLUSIVE lock only to find nothing to build,
					// serialising every recording thread against each other on a no-op.
					if (incoming[i] == 0)
					{
						resolved[i] = incoming[i];
						continue;
					}

					resolved[i] = resolve_locked(incoming[i], bias, bind_dev);
					if (resolved[i] == 0)
						need_build = true;
					else if (resolved[i] != incoming[i])
						any_changed = true;
				}
			}

			if (need_build)
			{
				for (uint32_t i = 0; i < update.count; ++i)
				{
					// `incoming[i] == 0` is the null bind handled above, not a build request.
					if (resolved[i] != 0 || incoming[i] == 0)
						continue;
					resolved[i] = build_clone(incoming[i], bias, bind_dev);
					if (resolved[i] != incoming[i])
						any_changed = true;
				}
			}

			if (!any_changed)
				return;

			// Re-bind. ReShade's D3D11 wrapper already made the game's own call before raising this
			// event, so this is a correction, not an interception - which is fine, because no draw
			// has been recorded in between.
			auto *ctx = reinterpret_cast<ID3D11DeviceContext *>(cmd_list->get_native());
			if (ctx == nullptr)
				return;

			ID3D11SamplerState *native[k_max_slots] = {};
			for (uint32_t i = 0; i < update.count; ++i)
				native[i] = reinterpret_cast<ID3D11SamplerState *>(resolved[i].handle);

			ctx->PSSetSamplers(update.binding, update.count, native);
			s_substituted.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void update_for(uint32_t render_width, uint32_t display_width)
	{
		float bias = 0.0f;

		if (render_width != 0 && display_width != 0 && render_width < display_width)
		{
			// NVIDIA, DLSS Programming Guide §3.5:
			//   DlssMipLevelBias = NativeBias + log2(RenderX / DisplayX) - 1.0 + epsilon
			// NativeBias is added per sampler in build_clone; this is the offset alone.
			const float scale = static_cast<float>(render_width) / static_cast<float>(display_width);
			bias = std::log2(scale) - 1.0f + k_epsilon;
			if (bias < k_bias_floor)
				bias = k_bias_floor;
		}
		else if (render_width != 0 && display_width != 0)
		{
			// Render == display. NVIDIA's formula still asks for -1.0 here, and that is deliberate:
			// DLAA's jitter resolves detail a native-res sampler never fetches. It is also the one
			// place this differs visibly from the reference implementation, which used 0.0.
			bias = -1.0f + k_epsilon;
		}

		// What the formula would pick. Always computed, even when the user has taken manual
		// control, because the slider shows it as its reference point - a manual number means
		// nothing without the optimal one beside it.
		const float optimal = bias;
		s_optimal.store(optimal, std::memory_order_relaxed);

		const char *source = "optimal";
		if (bias != 0.0f && !config::mip_bias_auto.load(std::memory_order_relaxed))
		{
			// Manual. The correct value is a function of the render/display ratio, so any fixed
			// number is wrong at every scale but one - which is exactly why the checkbox defaults
			// to on. Clamped to the same bounds the automatic path uses.
			bias = config::mip_bias.load(std::memory_order_relaxed);
			if (bias > 0.0f)         bias = 0.0f;
			if (bias < k_bias_floor) bias = k_bias_floor;
			source = "MANUAL";
		}

		if (s_bias.load(std::memory_order_relaxed) == bias)
			return;

		s_bias.store(bias, std::memory_order_relaxed);
		log::write("samplers: mip LOD bias -> %+.3f (%s) | render %u / display %u, optimal %+.3f",
			static_cast<double>(bias), source, render_width, display_width,
			static_cast<double>(optimal));
	}

	float optimal_bias() { return s_optimal.load(std::memory_order_relaxed); }

	void on_present()
	{
		const uint32_t now = s_frame.fetch_add(1, std::memory_order_relaxed) + 1;

		// The common case - nothing parked - is one relaxed load and no lock.
		if (s_retired_count.load(std::memory_order_relaxed) == 0)
			return;

		std::vector<Retired> due;
		{
			std::unique_lock lock(s_mutex);
			for (auto it = s_retired.begin(); it != s_retired.end(); )
			{
				if (now - it->frame >= k_retire_frames)
				{
					due.push_back(*it);
					it = s_retired.erase(it);
				}
				else
				{
					++it;
				}
			}
			s_retired_count.store(static_cast<uint32_t>(s_retired.size()), std::memory_order_relaxed);
		}

		// Outside the lock: a release can re-enter on_destroy_sampler (an interned clone is one of
		// the game's samplers too, and ReShade raises its destroy event on the final release).
		//
		// Released through the object itself, not through r.dev: three presents is long enough for
		// that ReShade device object to have been destroyed on another thread, and only D3D11
		// clones are ever parked, for which destroy_sampler() is exactly this Release.
		for (const Retired &r : due)
			reinterpret_cast<IUnknown *>(r.handle.handle)->Release();
	}

	void disable()
	{
		if (s_bias.load(std::memory_order_relaxed) == 0.0f)
			return;
		s_bias.store(0.0f, std::memory_order_relaxed);
		log::write("samplers: mip LOD bias -> 0 (DLSS not running; originals restored)");
	}

	Stats stats_snapshot_and_reset()
	{
		Stats out = {};
		out.bias           = s_bias.load(std::memory_order_relaxed);
		out.substituted    = s_substituted.exchange(0, std::memory_order_relaxed);
		out.clone_failures = s_clone_failures.load(std::memory_order_relaxed);
		out.devices_seen   = s_devices_seen.load(std::memory_order_relaxed);
		{
			std::shared_lock lock(s_mutex);
			out.known   = static_cast<uint32_t>(s_samplers.size());
			out.retired = static_cast<uint32_t>(s_retired.size());
			for (const auto &pair : s_samplers)
				if (pair.second.clone != 0)
					++out.clones;
		}
		return out;
	}

	void register_events()
	{
		reshade::register_event<reshade::addon_event::init_sampler>(on_init_sampler);
		reshade::register_event<reshade::addon_event::destroy_sampler>(on_destroy_sampler);
		reshade::register_event<reshade::addon_event::push_descriptors>(on_push_descriptors);
	}

	void unregister_events()
	{
		reshade::unregister_event<reshade::addon_event::init_sampler>(on_init_sampler);
		reshade::unregister_event<reshade::addon_event::destroy_sampler>(on_destroy_sampler);
		reshade::unregister_event<reshade::addon_event::push_descriptors>(on_push_descriptors);

		// Each clone goes back to the device that made it. Pairs, not a single device pointer -
		// that pointer is what P4-020 removed, and reusing one here would reintroduce the bug in
		// the one place it would be hardest to see.
		std::vector<std::pair<device *, sampler>> retired;
		{
			std::unique_lock lock(s_mutex);
			for (auto &pair : s_samplers)
				if (pair.second.clone != 0 && pair.second.dev != nullptr)
					retired.emplace_back(pair.second.dev, pair.second.clone);
			for (const Retired &r : s_retired)
				if (r.dev != nullptr)
					retired.emplace_back(r.dev, r.handle);
			s_samplers.clear();
			s_retired.clear();
			s_retired_count.store(0, std::memory_order_relaxed);
			s_devices_seen.store(0, std::memory_order_relaxed);
			for (auto &slot : s_census)
				slot.store(nullptr, std::memory_order_relaxed);
		}
		// Outside the lock, for the same reason as build_clone: destroying re-enters our handler.
		for (auto &dead : retired)
			dead.first->destroy_sampler(dead.second);
	}

	// A device is going away. Drop everything it owns.
	//
	// This is the hook that did not exist: addon.cpp's on_destroy_device told dlss, capture and
	// reflex, and this file found out at add-on unload - which is to say, never, in a running game.
	//
	// Deliberately does NOT call destroy_sampler. D3D11 releases a device's children with the
	// device, and reaching back through an object that is mid-teardown to tidy up is exactly the
	// class of call this whole change exists to remove. Dropping the bookkeeping is enough: what
	// matters is that no entry survives pointing at a device that is gone.
	void on_destroy_device(reshade::api::device *dev)
	{
		if (dev == nullptr)
			return;

		std::unique_lock lock(s_mutex);
		for (auto it = s_samplers.begin(); it != s_samplers.end(); )
			it = (it->second.dev == dev) ? s_samplers.erase(it) : std::next(it);

		// Parked clones of this device follow the same rule: forgotten, not released.
		std::erase_if(s_retired, [dev](const Retired &r) { return r.dev == dev; });
		s_retired_count.store(static_cast<uint32_t>(s_retired.size()), std::memory_order_relaxed);

		for (auto &slot : s_census)
			if (slot.load(std::memory_order_relaxed) == dev)
				slot.store(nullptr, std::memory_order_relaxed);
	}
}
