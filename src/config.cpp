#include "config.h"

#include "log.h"
#include "paths.h"

#include <cstdio>
#include <cstdlib>

#include <Windows.h>

namespace dlssdx11::config
{
	std::atomic<bool>  enabled   { true };
	std::atomic<int>   preset    { 11 };   // K - the SDK's own "best image quality" preset
	std::atomic<float> sharpness { 0.0f }; // off by default; DLSS output is not soft enough to
	                                       // need it universally and over-sharpening is the more
	                                       // common complaint
	std::atomic<bool>  mip_bias_auto { true };
	std::atomic<float> mip_bias      { -1.0f };

	namespace
	{
		int  s_log_level           = 0;   // off; see load()
		int  s_log_interval_frames = 600;
		bool s_ini_present         = false;
		bool s_use_motion_vectors  = true;
		bool s_dlss_reset_on_cut   = true;   // [Debug] DlssResetOnCut - see config.h
		int  s_fault_inject        = 0;      // [Debug] FaultInject - see config.h
		bool s_pq_linear           = true;   // [Debug] PqLinear - see config.h
		// Default TRUE here and FALSE in every sibling - see load(). Origins is the project where
		// the composite's draw route has never been measured, so the narrowing waits on a run.
		bool s_subscribe_all_draws = true;
		std::atomic<int> s_reflex_mode { 0 };
		// 2 = after Present, which run 25 measured. At preset L, same spot, same 147 draws and
		// ~1 222 buffer maps a frame: Reflex off 18.87 ms, sleeping BEFORE Present 23.75 ms
		// (-21%), sleeping AFTER Present 19.21 ms (-2.5%, inside NVIDIA's own 4% budget).
		//
		// The mechanism is in the sleep's own duration: 18.47 ms before Present against 13.16 ms
		// after it, for identical work. The 5.31 ms difference is almost exactly the game's CPU
		// work per frame (5.13 ms) - because sleeping immediately before Present puts the wait at
		// the END of the frame, and the driver's pacing model, which assumes the wait marks the
		// START, then idles for one extra work phase every frame.
		std::atomic<int> s_reflex_sleep_placement { 2 };

		// DLAA delivery shape. 0 = what 1.0.x shipped, and the default, so a build that changes
		// nothing else reproduces the reported cutscene flicker on the first run rather than
		// hiding it. See config.h for what 1 and 2 do.
		std::atomic<int> s_dlaa_delivery { 2 };

		// Bare letters, on request. The measured behaviour that used to be in these labels is not
		// lost - it is in ARCHITECTURE.md §11e and worth keeping to hand, because it is not what
		// NVIDIA's own descriptions would lead you to expect:
		//
		//   J, K -> edge smearing while panning        F, L -> none at all
		//
		// That is model GENERATION, not CNN versus transformer: L is a transformer preset and it is
		// clean. And L costs roughly half the frame rate at DLAA, which is why K remains the
		// default despite smearing. Measured run 14, DLAA, DLSS 310.6.0.
		// The RTX 40/50 guidance on L and M is a RECOMMENDATION, and it is now measured on both.
		//
		// Run 14 put L at DLAA on an Ampere-class GPU: it runs, at roughly half the frame rate.
		// P4-013's run answered the open question about M, which NVIDIA describe as giving close to
		// L's quality at close to K's cost - on Ampere it is the SAME loss as L. So the second-
		// generation transformer models are simply expensive on cards with no FP8 path, and the
		// recommendation stands for both. "recommended", not "only": they do run, and a 40/50-series
		// owner is who they are for.
		//
		// What that leaves for a 20/30-series player who dislikes the edge smearing: F. It is the
		// other preset measured clean, it is the cheapest here, and its softness is what the
		// Sharpness slider exists to put back.
		constexpr Preset k_presets[] = {
			{  0, "Default" },
			{ 11, "K - DLSS 4.0 Transformer" },
			{ 12, "L - DLSS 4.5 Transformer (RTX 40 & 50 recommended)" },
			{ 10, "J - DLSS 4.0 Transformer" },
			{ 13, "M - DLSS 4.5 Transformer (RTX 40 & 50 recommended)" },
			{  6, "F - DLSS 3.7 CNN (older, cheaper)" },
			{  5, "E - DLSS 3.7 CNN (older, cheaper)" },
		};

		int read_int(const wchar_t *section, const wchar_t *key, int fallback)
		{
			return static_cast<int>(GetPrivateProfileIntW(section, key, fallback, paths::ini_file()));
		}

		// GetPrivateProfileInt cannot read a float, so sharpness is stored as a whole percent.
		// That is also what the overlay shows, so the ini and the UI agree by construction.
		int clamp_percent(int value)
		{
			if (value < 0)   return 0;
			if (value > 100) return 100;
			return value;
		}

		void write_int(const wchar_t *section, const wchar_t *key, int value)
		{
			wchar_t text[32];
			swprintf_s(text, L"%d", value);
			WritePrivateProfileStringW(section, key, text, paths::ini_file());
		}
	}

	const Preset *presets()    { return k_presets; }
	int           preset_count() { return static_cast<int>(sizeof(k_presets) / sizeof(k_presets[0])); }

	int preset_index_of(int ngx_value)
	{
		for (int i = 0; i < preset_count(); ++i)
			if (k_presets[i].ngx_value == ngx_value)
				return i;
		return -1;
	}

	const char *preset_label_of(int ngx_value)
	{
		const int index = preset_index_of(ngx_value);
		return index >= 0 ? k_presets[index].label : "unknown";
	}

	int  log_level()           { return s_log_level; }
	bool subscribe_all_draw_routes() { return s_subscribe_all_draws; }
	int  log_interval_frames() { return s_log_interval_frames; }
	bool use_motion_vectors()  { return s_use_motion_vectors; }
	bool dlss_reset_on_cut()   { return s_dlss_reset_on_cut; }
	int  fault_inject()        { return s_fault_inject; }
	bool pq_linear()           { return s_pq_linear; }
	int  reflex_mode()         { return s_reflex_mode.load(std::memory_order_relaxed); }
	void set_reflex_mode(int mode) { s_reflex_mode.store(mode < 0 || mode > 2 ? 0 : mode, std::memory_order_relaxed); }

	int  reflex_sleep_placement() { return s_reflex_sleep_placement.load(std::memory_order_relaxed); }
	void set_reflex_sleep_placement(int placement)
	{
		// An out-of-range value falls to 0 - the driver-placed form, which is the one that cannot
		// be wrong. Fail toward the safe configuration, never toward an undefined call site.
		s_reflex_sleep_placement.store(placement < 0 || placement > 2 ? 0 : placement,
			std::memory_order_relaxed);
	}

	int  dlaa_delivery() { return s_dlaa_delivery.load(std::memory_order_relaxed); }
	void set_dlaa_delivery(int mode)
	{
		// Out of range falls to 2 - the measured-clean path, and the default since P4-019. Fail
		// toward the shape with no known defect, never toward an untested number.
		s_dlaa_delivery.store(mode < 0 || mode > 2 ? 2 : mode, std::memory_order_relaxed);
	}

	void load()
	{
		s_ini_present = (GetFileAttributesW(paths::ini_file()) != INVALID_FILE_ATTRIBUTES);

		enabled.store(read_int(L"DLSS", L"Enabled", 1) != 0);

		// An unknown preset value falls back to Default rather than being passed through to NGX.
		// Fail toward vanilla: a typo in the ini must not become an undefined NGX parameter.
		const int ini_preset = read_int(L"DLSS", L"Preset", 11);
		if (preset_index_of(ini_preset) < 0)
		{
			log::warn("config: Preset=%d is not a value we recognise - falling back to Default (0)", ini_preset);
			preset.store(0);
		}
		else
		{
			preset.store(ini_preset);
		}

		sharpness.store(static_cast<float>(clamp_percent(read_int(L"DLSS", L"SharpnessPercent", 0))) / 100.0f);

		// READ AND WRITTEN AGAIN since P4-028. The 2026-09-06 rework turned these two into constants
		// because the ini held their defaults - but the panel still offers both controls and saves
		// on every change, so a player's choice silently reverted at the next launch (review R6).
		// A control the panel shows is a setting, whatever value it happens to hold today.
		mip_bias_auto.store(read_int(L"DLSS", L"MipBiasAuto", 1) != 0);
		// Stored in hundredths so the ini can hold a float through an integer API. -100 = -1.00.
		{
			int hundredths = read_int(L"DLSS", L"MipBiasHundredths", -100);
			if (hundredths >  0)    hundredths = 0;
			if (hundredths < -400)  hundredths = -400;
			mip_bias.store(static_cast<float>(hundredths) / 100.0f);
		}

		s_use_motion_vectors  = (true /* UseMotionVectors, hardcoded 2026-09-06 */ != 0);
		set_reflex_mode(read_int(L"DLSS", L"ReflexMode", 0));
		// ini-only and not in the shipped file, but READ (P4-028): the README and the Nexus page tell
		// anyone whose frame rate drops with Reflex on to set ReflexSleepPlacement=0, which hands the
		// wait to the driver and cannot collide with RTSS or Special K - reflex.h's escape hatch. The
		// 2026-09-06 rework hardcoded it, and that advice stopped doing anything.
		set_reflex_sleep_placement(read_int(L"DLSS", L"ReflexSleepPlacement", 2));
		set_dlaa_delivery(2 /* DlaaDelivery, hardcoded 2026-09-06 */);

		// Default 0 = off, and it must stay in step with log::open(), which reads the same key with
		// the same default before this function runs.
		// 🔴 DEFAULT 1 HERE, AND 0 IN EVERY SIBLING. The key means the same thing in all of
		// them - "subscribe every draw route" - but Origins is the one game where which route the
		// COMPOSITE arrives on has never been measured. See interception.h.
		s_subscribe_all_draws = (true /* SubscribeAllDrawRoutes, hardcoded 2026-09-06 */ != 0);
		s_dlss_reset_on_cut   = (read_int(L"Debug", L"DlssResetOnCut", 1) != 0);
		s_log_level           = read_int(L"Debug", L"LogLevel", 0);
		s_fault_inject        = read_int(L"Debug", L"FaultInject", 0);
		if (s_fault_inject < 0 || s_fault_inject > 2) s_fault_inject = 0;
		s_pq_linear           = (read_int(L"Debug", L"PqLinear", 1) != 0);
		s_log_interval_frames = 600 /* LogIntervalFrames, hardcoded 2026-09-06 */;

		if (s_log_level < 0) s_log_level = 0;
		if (s_log_level > 2) s_log_level = 2;
		if (s_log_interval_frames < 0) s_log_interval_frames = 0;
	}

	void save()
	{
		write_int(L"DLSS", L"Enabled", enabled.load() ? 1 : 0);
		write_int(L"DLSS", L"Preset", preset.load());
		write_int(L"DLSS", L"SharpnessPercent", static_cast<int>(sharpness.load() * 100.0f + 0.5f));
		write_int(L"DLSS", L"MipBiasAuto", mip_bias_auto.load() ? 1 : 0);
		{
			// Round half away from zero: -0.995 is -100 hundredths, not -99.
			const float h = mip_bias.load() * 100.0f;
			write_int(L"DLSS", L"MipBiasHundredths", static_cast<int>(h < 0.0f ? h - 0.5f : h + 0.5f));
		}
		// DlaaDelivery and the other 2026-09-06 constants are not ini keys, and ReflexSleepPlacement
		// is read but deliberately never written: save() must not add keys the player never set, or
		// every control moved would grow the file with escape hatches nobody asked for.
		write_int(L"DLSS", L"ReflexMode", reflex_mode());
	}

	void log_effective_values()
	{
		if (!s_ini_present)
			log::warn("config: no ACOrigins-DLSS.ini found - running on built-in defaults");

		// Echo the values back unconditionally. A setting that silently failed to apply looks
		// exactly like a feature that does not work.
		log::write("config: Enabled=%d Preset=%d (%s) Sharpness=%d%% MipBias=%s%+.2f MotionVectors=%d"
			" Reflex=%d ReflexSleepPlacement=%d DlaaDelivery=%d LogLevel=%d LogIntervalFrames=%d"
			" SubscribeAllDrawRoutes=%d (ini %s)",
			enabled.load() ? 1 : 0,
			preset.load(), preset_label_of(preset.load()),
			static_cast<int>(sharpness.load() * 100.0f + 0.5f),
			mip_bias_auto.load() ? "auto, manual would be " : "MANUAL ",
			static_cast<double>(mip_bias.load()),
			s_use_motion_vectors ? 1 : 0,
			reflex_mode(),
			reflex_sleep_placement(),
			dlaa_delivery(),
			s_log_level, s_log_interval_frames,
			s_subscribe_all_draws ? 1 : 0,
			s_ini_present ? "present" : "MISSING");

		// A test switch left on by accident would read as DLSS breaking by itself ten seconds into
		// every session. Say so at the top of every log it is in.
		if (!s_pq_linear)
			log::write("config: [Debug] PqLinear=0 - the HDR scene's PQ values go to DLSS as if linear (P4-031 behaviour)");

		if (s_fault_inject != 0)
			log::warn("config: [Debug] FaultInject=%d - DLSS WILL FAIL ON PURPOSE ~10 s in (%s). "
			          "Remove the key for normal play.", s_fault_inject,
				s_fault_inject == 1 ? "one evaluate" : "the next feature creation - change the preset");
	}
}
