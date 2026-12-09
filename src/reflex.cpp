#include "reflex.h"

#include "config.h"
#include "log.h"

#include <atomic>
#include <cstdio>
#include <cstring>

#include <d3d11.h>
#include <Windows.h>

namespace dlssdx11::reflex
{
	namespace
	{
		// ---- the minimal NvAPI surface -------------------------------------------------------
		//
		// Declared here rather than vendored from an SDK. These are NVIDIA's published ABI: the
		// interface IDs are the same constants every Reflex implementation uses, and the structs
		// carry a `version` field that is `sizeof | (version << 16)`, which the driver validates -
		// so a layout mistake on our side is rejected with an error rather than acted on.
		//
		// Everything is resolved by ID through nvapi64.dll's own `nvapi_QueryInterface` and
		// null-checked by name. A driver that does not export one of these disables Reflex.
		using NvU32 = unsigned int;
		using NvU64 = unsigned long long;
		using NvU8  = unsigned char;
		using NvS32 = int;

		constexpr NvS32 k_nvapi_ok = 0;

		#define NV_MAKE_VERSION(t, v) static_cast<NvU32>(sizeof(t) | ((v) << 16))

		// NvBool is NvU8, NOT a 32-bit BOOL. P4-007 assumed 32 and the struct came out 52 bytes
		// instead of 44, so every SetSleepMode returned -9 (INCOMPATIBLE_STRUCT_VERSION) - the
		// version field is sizeof|version, so a layout mistake IS a version mistake. The driver
		// rejecting it cleanly rather than reading past our buffer is exactly why that field exists.
		using NvBool = NvU8;

		struct NV_SET_SLEEP_MODE_PARAMS
		{
			NvU32  version;
			NvBool bLowLatencyMode;
			NvBool bLowLatencyBoost;
			NvU32  minimumIntervalUs;
			NvBool bUseMarkersToOptimize;
			NvU8   rsvd[31];
		};

		// The layout is the contract. If this ever fails to compile, the driver would have rejected
		// it at runtime anyway - better here, where it costs nobody a test run.
		static_assert(sizeof(NV_SET_SLEEP_MODE_PARAMS) == 44,
			"NV_SET_SLEEP_MODE_PARAMS must be 44 bytes or NvAPI rejects the version word");

		struct NV_LATENCY_RESULT_PARAMS
		{
			NvU32 version;
			struct FrameReport
			{
				NvU64 frameID;
				NvU64 inputSampleTime;
				NvU64 simStartTime;
				NvU64 simEndTime;
				NvU64 renderSubmitStartTime;
				NvU64 renderSubmitEndTime;
				NvU64 presentStartTime;
				NvU64 presentEndTime;
				NvU64 driverStartTime;
				NvU64 driverEndTime;
				NvU64 osRenderQueueStartTime;
				NvU64 osRenderQueueEndTime;
				NvU64 gpuRenderStartTime;
				NvU64 gpuRenderEndTime;
				NvU32 gpuActiveRenderTimeUs;
				NvU32 gpuFrameTimeUs;
				NvU8  rsvd[120];
			} frameReport[64];
			NvU8 rsvd[32];
		};

		using PFN_QueryInterface   = void *(*)(NvU32);
		using PFN_Initialize       = NvS32 (*)();
		using PFN_Unload           = NvS32 (*)();
		using PFN_SetSleepMode     = NvS32 (*)(IUnknown *, NV_SET_SLEEP_MODE_PARAMS *);
		using PFN_Sleep            = NvS32 (*)(IUnknown *);
		using PFN_GetLatency       = NvS32 (*)(IUnknown *, NV_LATENCY_RESULT_PARAMS *);

		// NVIDIA's published interface IDs, checked line for line against their own
		// `nvapi_interface.h` (github.com/NVIDIA/nvapi) on 2026-08-17. A wrong ID here does not
		// fail loudly - `nvapi_QueryInterface` would hand back some other function - so this is one
		// of the few places where "it works" is not evidence and the table had to be verified.
		constexpr NvU32 k_id_initialize    = 0x0150E828;
		constexpr NvU32 k_id_unload        = 0xD22BDD7E;
		constexpr NvU32 k_id_set_sleep     = 0xAC1CA9E0;
		constexpr NvU32 k_id_sleep         = 0x852CD1D2;
		constexpr NvU32 k_id_get_latency   = 0x1A587F9C;

		HMODULE          s_nvapi = nullptr;
		PFN_Initialize   s_initialize = nullptr;
		PFN_Unload       s_unload     = nullptr;
		PFN_SetSleepMode s_set_sleep  = nullptr;
		PFN_Sleep        s_sleep      = nullptr;
		PFN_GetLatency   s_get_latency = nullptr;

		ID3D11Device *s_device = nullptr;
		bool          s_ready  = false;
		bool          s_tried  = false;   // nvapi64.dll resolution attempted (once per session)
		bool          s_resolved = false; // ...and it succeeded: a new device only needs binding
		bool          s_failed = false;   // SetSleepMode was rejected; do not keep asking
		int           s_applied_mode = -1;
		int           s_logged_placement = -1;
		char          s_status[160] = "not initialised";

		// ---- instrumentation ------------------------------------------------------------------
		//
		// Wall clock only, one QPC pair per call, drained by the periodic report. All of it is
		// accumulated whether Reflex is on or off, because a treatment number with no baseline
		// beside it is the failure mode P4-008 already shipped once.
		std::atomic<uint64_t> s_sleep_ticks   { 0 };
		std::atomic<uint64_t> s_sleep_worst   { 0 };
		std::atomic<uint32_t> s_sleep_calls   { 0 };
		std::atomic<uint64_t> s_present_ticks { 0 };
		std::atomic<uint64_t> s_present_worst { 0 };
		std::atomic<uint32_t> s_present_calls { 0 };

		// Written by the present thread, read by the same thread one event later. Not shared.
		int64_t s_present_exit_qpc = 0;

		int64_t qpc_frequency()
		{
			static const int64_t frequency = [] {
				LARGE_INTEGER f = {};
				QueryPerformanceFrequency(&f);
				return f.QuadPart != 0 ? f.QuadPart : 1;
			}();
			return frequency;
		}

		int64_t qpc_now()
		{
			LARGE_INTEGER now = {};
			QueryPerformanceCounter(&now);
			return now.QuadPart;
		}

		void raise_worst(std::atomic<uint64_t> &slot, uint64_t value)
		{
			uint64_t worst = slot.load(std::memory_order_relaxed);
			while (value > worst && !slot.compare_exchange_weak(worst, value, std::memory_order_relaxed))
				; // another thread raised it first; re-read and retry
		}

		// ---- who else is in this process? -------------------------------------------------------
		//
		// "NvAPI_D3D_Sleep must be called strictly once per frame, and injecting it in a game that
		// already calls it degrades performance." We cannot see another module's calls, but we can
		// see the two things that make them likely: a detour on the entry point itself, and a known
		// injector loaded beside us. Both are read once, at init, and cost nothing afterwards.
		//
		// This exists because the first report of this bug came from someone else's machine, and
		// "which overlays were running" is the question a log has to answer without a conversation.
		void log_environment()
		{
			// A detour is a jump written over the function's first bytes. These four forms cover
			// every hooking library in common use; anything else still prints its prologue, which is
			// enough to compare against a clean machine.
			const auto describe = [](const void *fn, const char *name) {
				if (fn == nullptr)
					return;
				const auto *bytes = static_cast<const unsigned char *>(fn);
				const bool detoured =
					bytes[0] == 0xE9 ||                          // jmp rel32
					bytes[0] == 0xE8 ||                          // call rel32
					(bytes[0] == 0xFF && bytes[1] == 0x25) ||    // jmp [rip+disp32]
					(bytes[0] == 0x48 && bytes[1] == 0xB8) ||    // mov rax, imm64 (+ jmp rax)
					bytes[0] == 0x68;                            // push imm32; ret

				// The module the pointer actually lives in. A shim that replaced nvapi64.dll
				// entirely - fakenvapi and friends - shows up here as a different name.
				HMODULE owner = nullptr;
				wchar_t path[MAX_PATH] = {};
				char    narrow[MAX_PATH] = "?";
				if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
					GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(fn), &owner) && owner != nullptr)
				{
					GetModuleFileNameW(owner, path, MAX_PATH);
					const wchar_t *leaf = wcsrchr(path, L'\\');
					WideCharToMultiByte(CP_UTF8, 0, leaf != nullptr ? leaf + 1 : path, -1,
						narrow, sizeof(narrow), nullptr, nullptr);
				}

				log::write("reflex: %s at %p in %s | prologue %02X %02X %02X %02X %02X %02X %02X %02X%s",
					name, fn, narrow,
					bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5], bytes[6], bytes[7],
					detoured ? "  <== DETOURED, something else is injecting Reflex" : "");
			};

			describe(reinterpret_cast<void *>(s_sleep), "NvAPI_D3D_Sleep");
			describe(reinterpret_cast<void *>(s_set_sleep), "NvAPI_D3D_SetSleepMode");

			// Named rather than enumerated: the whole module list is noise, and these are the ones
			// that are known to touch Reflex, cap frame rate, or hook Present.
			static const wchar_t *const k_watch[] = {
				L"RTSSHooks64.dll",            // RivaTuner Statistics Server - has its own Reflex injection
				L"SpecialK64.dll",             // Special K - likewise
				L"OptiScaler.asi",             // OptiScaler - hooks NvAPI's QueryInterface
				L"fakenvapi.dll",              // replaces nvapi64.dll wholesale
				L"nvngx.dll",                  // NVIDIA's own NGX loader
				L"NvCamera64.dll",             // NVIDIA App / GeForce Experience overlay
				L"GameOverlayRenderer64.dll",  // Steam overlay
				L"DiscordHook64.dll",
				L"AMDXCLibrary.dll",           // AMD Anti-Lag
			};

			char present[512] = {};
			int  length = 0;
			for (const wchar_t *name : k_watch)
			{
				if (GetModuleHandleW(name) == nullptr)
					continue;
				char narrow[64] = {};
				WideCharToMultiByte(CP_UTF8, 0, name, -1, narrow, sizeof(narrow), nullptr, nullptr);
				length += std::snprintf(present + length, sizeof(present) - static_cast<size_t>(length),
					"%s%s", length != 0 ? ", " : "", narrow);
			}

			// Says so even when the answer is "nobody". A probe that prints nothing when it found
			// nothing is indistinguishable from a probe that never ran.
			log::write("reflex: other Present/Reflex-aware modules loaded: %s",
				length != 0 ? present : "none of the ones we watch for");
		}

		const char *placement_name(int placement)
		{
			switch (placement)
			{
			case 1:  return "before present (inside ReShade's D3D11 lock)";
			case 2:  return "after present (no lock held)";
			default: return "driver-placed (we never call Sleep)";
			}
		}
	}

	std::atomic<bool>     g_sleeping            { false };
	std::atomic<uint32_t> g_events_during_sleep { 0 };

	const char *latency_note(LatencyQuery state)
	{
		switch (state)
		{
		case LatencyQuery::not_exported: return "this driver does not export NvAPI_D3D_GetLatency";
		case LatencyQuery::not_ready:    return "Reflex is not initialised on a device";
		case LatencyQuery::call_failed:  return "NvAPI_D3D_GetLatency returned an error";
		case LatencyQuery::no_reports:   return "the driver filled none of its 64 frame reports";
		default:                         return "ok";
		}
	}

	bool available() { return s_ready; }
	const char *status_text() { return s_status; }

	bool initialise(ID3D11Device *device)
	{
		if (s_ready)  return true;
		if (device == nullptr) return false;

		// A replacement device after the first one died. The entry points are the driver's, not the
		// device's, so only the binding is redone. Until P4-028 `s_tried` turned this case away too,
		// and Reflex stayed off for the rest of the session (review R14).
		if (s_resolved)
			return bind(device);

		if (s_tried)  return false;   // one resolution attempt per session; a miss is permanent
		s_tried = true;

		// The driver's own copy, deliberately, rather than any nvapi64.dll sitting next to the game
		// exe: an app-local one could be an older or reimplemented build, and the driver's is the
		// one whose Reflex entry points match the driver we are talking to. A bare LoadLibraryW
		// searched the game folder FIRST, which is the opposite of what this comment always said;
		// System32 only now. If the process already holds a module of that name, the loader returns
		// it whatever its folder - log_environment() prints the module each entry point came from.
		s_nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if (s_nvapi == nullptr)
		{
			std::snprintf(s_status, sizeof(s_status), "nvapi64.dll not present - Reflex unavailable");
			log::write("reflex: %s", s_status);
			return false;
		}

		auto query = reinterpret_cast<PFN_QueryInterface>(
			reinterpret_cast<void *>(GetProcAddress(s_nvapi, "nvapi_QueryInterface")));
		if (query == nullptr)
		{
			std::snprintf(s_status, sizeof(s_status), "nvapi_QueryInterface missing - Reflex unavailable");
			log::warn("reflex: %s", s_status);
			return false;
		}

		s_initialize  = reinterpret_cast<PFN_Initialize>(query(k_id_initialize));
		s_unload      = reinterpret_cast<PFN_Unload>(query(k_id_unload));
		s_set_sleep   = reinterpret_cast<PFN_SetSleepMode>(query(k_id_set_sleep));
		s_sleep       = reinterpret_cast<PFN_Sleep>(query(k_id_sleep));
		s_get_latency = reinterpret_cast<PFN_GetLatency>(query(k_id_get_latency));

		// Name every miss. "Reflex did not work" is useless; "SetSleepMode did not resolve" is a
		// driver-version question with an answer.
		if (s_initialize == nullptr || s_set_sleep == nullptr || s_sleep == nullptr)
		{
			std::snprintf(s_status, sizeof(s_status),
				"entry points missing (init=%d setSleepMode=%d sleep=%d) - Reflex disabled",
				s_initialize != nullptr, s_set_sleep != nullptr, s_sleep != nullptr);
			log::warn("reflex: %s", s_status);
			return false;
		}

		// Refcounted inside NvAPI, and NGX may already have called it. Calling it again is correct
		// and required - we cannot assume somebody else did it.
		const NvS32 rc = s_initialize();
		if (rc != k_nvapi_ok)
		{
			std::snprintf(s_status, sizeof(s_status), "NvAPI_Initialize failed (%d) - Reflex disabled", rc);
			log::warn("reflex: %s", s_status);
			return false;
		}

		s_resolved = true;
		log::write("reflex: entry points resolved from the driver's nvapi64.dll");
		log_environment();
		return bind(device);
	}

	bool bind(ID3D11Device *device)
	{
		s_device = device;
		s_ready  = true;
		s_failed = false;
		std::snprintf(s_status, sizeof(s_status), "available%s", s_get_latency ? " (with latency stats)" : "");
		log::write("reflex: %s on device %p", s_status, static_cast<void *>(device));

		// OFF IS PASSIVE. A new device starts with the driver's low-latency mode off, so a mode of 0
		// has nothing to say to the driver. Until P4-028 the first apply_mode() pushed "off" anyway,
		// at every startup - overwriting whatever RTSS or Special K, both of which inject Reflex
		// themselves, had set on this device. Only a mode the player actually chose is pushed now,
		// and switching back to Off from the panel still pushes Off.
		s_applied_mode = 0;
		apply_mode();
		return true;
	}

	void on_device_destroyed()
	{
		if (s_device == nullptr)
			return;

		// Drop the device and stop claiming to be available. `s_tried` stays set: a session that has
		// already resolved its entry points does not need to probe nvapi64.dll again, and this path
		// only ever runs when the presenting device is being destroyed.
		s_device = nullptr;
		s_ready  = false;
		s_applied_mode = -1;
		std::snprintf(s_status, sizeof(s_status), "device gone");
		log::write("reflex: presenting device destroyed - low latency stopped");
	}

	void apply_mode()
	{
		if (!s_ready || s_device == nullptr)
			return;

		// The placement never reaches the driver - it only decides which of our two call sites
		// fires - so it is logged on change here rather than pushed anywhere. Logged at all because
		// a log that does not say which placement produced its numbers cannot be read afterwards.
		const int placement = config::reflex_sleep_placement();
		if (placement != s_logged_placement)
		{
			s_logged_placement = placement;
			log::write("reflex: sleep placement %d = %s", placement, placement_name(placement));
		}

		const int mode = config::reflex_mode();
		if (mode == s_applied_mode)
			return;

		NV_SET_SLEEP_MODE_PARAMS params = {};
		params.version           = NV_MAKE_VERSION(NV_SET_SLEEP_MODE_PARAMS, 1);
		params.bLowLatencyMode   = (mode >= 1) ? 1u : 0u;
		params.bLowLatencyBoost  = (mode >= 2) ? 1u : 0u;
		params.minimumIntervalUs = 0;   // no frame cap: that is the game's business, not ours

		// FALSE, deliberately. This asks the driver to tune its pacing against our latency markers,
		// and from an add-on we cannot place those honestly - we can see `present`, but not the
		// moment the game samples input or starts simulating, which is what SIMULATION_START and
		// INPUT_SAMPLE are supposed to mean. Feeding the optimiser markers that are really "some
		// point near the frame boundary" could make latency worse while looking like a feature.
		// Reflex's core sleep works without them; only the optimiser and the analyser overlay need
		// them, and neither is worth guessing for.
		params.bUseMarkersToOptimize = 0;

		// Record the attempt BEFORE checking the result. A failure that leaves `s_applied_mode`
		// unchanged is retried on the very next frame, and P4-007 logged the same warning several
		// hundred times a session because of it. A call that cannot succeed should be made once.
		s_applied_mode = mode;

		const NvS32 rc = s_set_sleep(reinterpret_cast<IUnknown *>(s_device), &params);
		if (rc != k_nvapi_ok)
		{
			s_failed = true;
			std::snprintf(s_status, sizeof(s_status), "SetSleepMode failed (%d)", rc);
			log::warn("reflex: %s%s - low latency is OFF for this session", s_status,
				rc == -9 ? " = INCOMPATIBLE_STRUCT_VERSION, our struct layout does not match the driver's"
				         : "");
			return;
		}
		s_failed = false;

		s_applied_mode = mode;
		static const char *const k_names[] = { "off", "on", "on + boost" };
		std::snprintf(s_status, sizeof(s_status), "%s", k_names[mode < 0 || mode > 2 ? 0 : mode]);
		log::write("reflex: low latency %s", s_status);
	}

	void sleep(SleepSite site)
	{
		if (!s_ready || s_device == nullptr || s_failed || config::reflex_mode() == 0)
			return;

		// Placement 0 matches neither site, so nothing here runs and the driver does the waiting
		// inside Present by itself. That is not a fallback - it is a supported configuration, and
		// the one every other injector defaults to.
		if (config::reflex_sleep_placement() != static_cast<int>(site))
			return;

		// This blocks, on purpose, and that is the entire mechanism: it holds the CPU at the frame
		// boundary until the driver judges the render queue short enough that starting now will not
		// build a backlog. It must be the same point every frame or the pacing is noise.
		const int64_t started = qpc_now();
		g_sleeping.store(true, std::memory_order_relaxed);
		s_sleep(reinterpret_cast<IUnknown *>(s_device));
		g_sleeping.store(false, std::memory_order_relaxed);
		const uint64_t elapsed = static_cast<uint64_t>(qpc_now() - started);

		s_sleep_ticks.fetch_add(elapsed, std::memory_order_relaxed);
		s_sleep_calls.fetch_add(1, std::memory_order_relaxed);
		raise_worst(s_sleep_worst, elapsed);
	}

	void note_present_handler_exit()
	{
		s_present_exit_qpc = qpc_now();
	}

	bool note_finish_present()
	{
		// The stamp IS the pairing. ReShade skips its `present` event for a DXGI_PRESENT_TEST and
		// still emits `finish_present` afterwards, so an unpaired finish is a present that was
		// never a frame boundary. Sleeping on one of those would be a second sleep in the same
		// frame - the documented way to make Reflex cost frame rate instead of latency.
		if (s_present_exit_qpc == 0)
			return false;

		const uint64_t elapsed = static_cast<uint64_t>(qpc_now() - s_present_exit_qpc);
		s_present_exit_qpc = 0;   // one sample per present, even if finish_present fires twice

		s_present_ticks.fetch_add(elapsed, std::memory_order_relaxed);
		s_present_calls.fetch_add(1, std::memory_order_relaxed);
		raise_worst(s_present_worst, elapsed);
		return true;
	}

	Stats stats_snapshot_and_reset()
	{
		Stats out = {};
		// Queried whether or not Reflex is ON. Gating the query on "active" is what P4-008 did, and
		// it made the measurement unable to answer its own question: with no line logged in the Off
		// state there is no baseline, so "latency 8492 us" was a number with nothing to compare to.
		// The driver fills these reports regardless of sleep mode - that is what makes an A/B
		// possible at all.
		out.active    = s_ready && !s_failed && config::reflex_mode() != 0;
		out.placement = config::reflex_sleep_placement();

		const double to_ms = 1000.0 / static_cast<double>(qpc_frequency());

		out.sleep_calls         = s_sleep_calls.exchange(0, std::memory_order_relaxed);
		out.sleep_worst_ms      = static_cast<double>(s_sleep_worst.exchange(0, std::memory_order_relaxed)) * to_ms;
		out.events_during_sleep = g_events_during_sleep.exchange(0, std::memory_order_relaxed);
		{
			const uint64_t ticks = s_sleep_ticks.exchange(0, std::memory_order_relaxed);
			// Guard the denominator. A mean printed from zero calls is exactly the class of
			// diagnostic that reports a value it never measured.
			out.sleep_mean_ms = out.sleep_calls != 0
				? (static_cast<double>(ticks) * to_ms) / out.sleep_calls : 0.0;
		}

		out.present_calls    = s_present_calls.exchange(0, std::memory_order_relaxed);
		out.present_worst_ms = static_cast<double>(s_present_worst.exchange(0, std::memory_order_relaxed)) * to_ms;
		{
			const uint64_t ticks = s_present_ticks.exchange(0, std::memory_order_relaxed);
			out.present_mean_ms = out.present_calls != 0
				? (static_cast<double>(ticks) * to_ms) / out.present_calls : 0.0;
		}

		if (s_get_latency == nullptr)
		{
			out.latency = LatencyQuery::not_exported;
			return out;
		}
		if (!s_ready || s_failed || s_device == nullptr)
		{
			out.latency = LatencyQuery::not_ready;
			return out;
		}

		NV_LATENCY_RESULT_PARAMS results = {};
		results.version = NV_MAKE_VERSION(NV_LATENCY_RESULT_PARAMS, 1);
		if (s_get_latency(reinterpret_cast<IUnknown *>(s_device), &results) != k_nvapi_ok)
		{
			out.latency = LatencyQuery::call_failed;
			return out;
		}
		out.latency = LatencyQuery::no_reports;

		uint64_t total = 0, sim = 0, submit = 0, present = 0, driver = 0, os_queue = 0, gpu = 0;
		for (const auto &report : results.frameReport)
		{
			// A report the driver never filled in is all zeroes. Counting those would average the
			// real numbers toward nothing and report a latency nobody measured.
			if (report.presentEndTime == 0 || report.simStartTime == 0 ||
				report.presentEndTime <= report.simStartTime)
				continue;

			// Each stage is clamped at zero rather than trusted: without latency markers the driver
			// synthesises some of these, and a stage that reads backwards must not be subtracted
			// out of the ones that are real.
			const auto span = [](NvU64 begin, NvU64 end) -> uint64_t {
				return (begin != 0 && end > begin) ? (end - begin) : 0;
			};

			total    += report.presentEndTime - report.simStartTime;
			sim      += span(report.simStartTime, report.simEndTime);
			submit   += span(report.renderSubmitStartTime, report.renderSubmitEndTime);
			present  += span(report.presentStartTime, report.presentEndTime);
			driver   += span(report.driverStartTime, report.driverEndTime);
			os_queue += span(report.osRenderQueueStartTime, report.osRenderQueueEndTime);
			gpu      += report.gpuActiveRenderTimeUs;
			++out.frames;
		}

		if (out.frames != 0)
		{
			out.latency = LatencyQuery::ok;
			const auto mean = [count = out.frames](uint64_t sum) {
				return static_cast<uint32_t>(sum / count);
			};
			out.total_latency_us  = mean(total);
			out.sim_us            = mean(sim);
			out.render_submit_us  = mean(submit);
			out.present_us        = mean(present);
			out.driver_us         = mean(driver);
			out.os_queue_us       = mean(os_queue);
			out.gpu_render_us     = mean(gpu);
		}
		return out;
	}

	void shutdown()
	{
		if (s_ready && s_unload != nullptr)
			s_unload();
		if (s_nvapi != nullptr)
			FreeLibrary(s_nvapi);

		s_nvapi = nullptr;
		s_initialize = nullptr; s_unload = nullptr;
		s_set_sleep = nullptr;  s_sleep = nullptr; s_get_latency = nullptr;
		s_device = nullptr;
		s_ready = false;
		s_tried = false;
		s_resolved = false;
		s_failed = false;
		s_applied_mode = -1;
		s_logged_placement = -1;
		g_sleeping.store(false, std::memory_order_relaxed);
		std::snprintf(s_status, sizeof(s_status), "shut down");
	}
}
