#include "overlay.h"

#include "build_info.h"
#include "config.h"
#include "dlss.h"
#include "log.h"
#include "reflex.h"
#include "samplers.h"
#include "status.h"


// ImGui must come before reshade.hpp: reshade_overlay.hpp only compiles its ImGui shim when
// IMGUI_VERSION_NUM is already defined, and register_addon() only wires up the ImGui function
// table pointer in a translation unit where that macro is visible.
#define ImTextureID ImU64
#include <imgui.h>
#include <reshade.hpp>

namespace dlssdx11::overlay
{
	namespace
	{
		constexpr const char *k_overlay_title = "ACOrigins DLSS";

		// Three controls used to live here and all three are gone, each once its question was
		// answered: the reactive-mask dropdown (P3-023), the "skip the DLSS call" measurement rung
		// (P4-002), and the "skip the game's own TAA pass" toggle (P4-002, now unconditional in
		// interception.cpp - Phase 4 makes that skip load-bearing, not an optimisation).
		//
		// What each proved is in ARCHITECTURE.md; that is what lets the levers go.


		// One line that says what DLSS is doing RIGHT NOW, from facts the add-on observed - never
		// from what the settings asked for. With logging off (the shipping default) this is the
		// only place a player can learn that DLSS stood down after a failure, and why.
		void draw_status()
		{
			if (!dlss::available())
			{
				ImGui::TextDisabled("DLSS unavailable: %s", dlss::status_text());
				return;
			}

			char failure[160];
			if (dlss::fault_text(failure, sizeof(failure)))
			{
				ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.25f, 1.0f), "DLSS stopped: %s", failure);
				ImGui::TextDisabled("The game's own anti-aliasing is running. Change the preset or\n"
				                    "the resolution, or untick and tick Enabled, to try again.");
				return;
			}

			if (!config::enabled.load())
			{
				ImGui::TextDisabled("Off - the game's own anti-aliasing is running");
				return;
			}

			// A recency test, not a total: "delivered at least once" stays true forever. Half a
			// second at 60 fps is long enough to ride over a cutscene's skipped resolves (B24).
			const uint32_t last = status::last_delivered_frame.load(std::memory_order_relaxed);
			const uint32_t now  = status::frames.load(std::memory_order_relaxed) + 1;
			if (last != 0 && now - last <= 30)
				ImGui::TextDisabled("Running: %s", dlss::status_text());
			else
				ImGui::TextDisabled("Waiting for the game's anti-aliasing pass - menus and loading\n"
				                    "screens have none, and the game's Anti-Aliasing must be on");

			// Not a fault of ours, but it looks exactly like one: a slow mod. Shown whatever the state
			// above, as long as DLSS could run at all.
			if (dlss::indicator_state() == dlss::Indicator::on)
			{
				ImGui::TextColored(ImVec4(1.0f, 0.72f, 0.25f, 1.0f), "NVIDIA's DLSS indicator is on - it costs frame rate here");
				ImGui::TextDisabled("On DirectX 11 it makes every DLSS call wait for the graphics card.\n"
				                    "Turn it off with the tool that turned it on, or set ShowDlssIndicator\n"
				                    "to 0 under HKLM\\SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore.");
			}
		}

		void draw_preset_combo()
		{
			const int current = config::preset.load();

			// No tooltip. The labels carry the model and its hardware requirement, which is the
			// only thing a player needs at the point of choosing - anything more is this project's
			// test notes leaking into somebody else's game.
			const bool open = ImGui::BeginCombo("Preset", config::preset_label_of(current));

			if (!open)
				return;

			for (int i = 0; i < config::preset_count(); ++i)
			{
				const config::Preset &option = config::presets()[i];
				const bool selected = (option.ngx_value == current);

				if (ImGui::Selectable(option.label, selected))
				{
					config::preset.store(option.ngx_value);
					config::save();
					log::write("overlay: preset -> %d (%s)", option.ngx_value, option.label);
				}

				if (selected)
					ImGui::SetItemDefaultFocus();
			}

			ImGui::EndCombo();
		}

		// Texture mip LOD bias, in PureDark's shape: a checkbox that holds the optimal value and
		// disables the slider, and a slider for anyone who wants to override it.
		//
		// The checkbox defaults on and should stay that way. The correct bias is a function of the
		// render/display ratio, so any fixed number is wrong at every scale but one - which is why
		// the slider shows what the automatic value would be even while it is being overridden.
		void draw_mip_bias_controls()
		{
			bool automatic = config::mip_bias_auto.load();
			if (ImGui::Checkbox("Optimal LOD bias", &automatic))
			{
				config::mip_bias_auto.store(automatic);
				config::save();
				log::write("overlay: optimal LOD bias -> %d", automatic ? 1 : 0);
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Keeps textures looking sharp when you lower the resolution.\n\n"
				                  "Leave this ticked. It picks the right amount automatically for\n"
				                  "whatever Resolution Modifier you are using, following NVIDIA's\n"
				                  "own recommendation. Untick it only to set the value by hand.");

			const float optimal = samplers::optimal_bias();

			ImGui::BeginDisabled(automatic);
			float bias = automatic ? optimal : config::mip_bias.load();
			if (ImGui::SliderFloat("LOD bias", &bias, -4.0f, 0.0f, "%.2f"))
				config::mip_bias.store(bias);
			if (ImGui::IsItemDeactivatedAfterEdit())
			{
				// On release only. A slider fires every frame while dragged, and writing the ini at
				// frame rate is the file I/O this project forbids on the present thread.
				config::save();
				log::write("overlay: LOD bias -> %+.2f", static_cast<double>(bias));
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Lower values pull in more texture detail. 0 leaves textures\n"
				                  "exactly as the game drew them.\n\n"
				                  "Go too low and surfaces start to sparkle or crawl as you move.");
			ImGui::EndDisabled();

			ImGui::TextDisabled("Recommended for this resolution: %+.2f", static_cast<double>(optimal));
		}

		void draw_reflex_control()
		{
			static const char *const k_modes[] = { "Off", "On", "On + boost" };
			int mode = config::reflex_mode();

			ImGui::BeginDisabled(!reflex::available());
			if (ImGui::Combo("Reflex", &mode, k_modes, 3))
			{
				config::set_reflex_mode(mode);
				config::save();
				log::write("overlay: reflex -> %d (%s)", mode, k_modes[mode]);
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("NVIDIA Reflex. Makes the game respond a little sooner to your\n"
				                  "mouse and controller by stopping frames from queueing up.\n\n"
				                  "\"On + boost\" also keeps the graphics card at higher clocks for\n"
				                  "a touch more consistency, and uses more power.\n\n"
				                  "You will notice this most when your graphics card is what limits\n"
				                  "your frame rate. Where this game is held back by your processor\n"
				                  "instead, it may make little difference.");
			ImGui::EndDisabled();

			if (!reflex::available())
				ImGui::TextDisabled("Reflex unavailable: %s", reflex::status_text());

			// The "Reflex sleep" dropdown that lived here has gone, run 25 having answered it:
			// after Present costs 2.5% of the frame rate, before Present cost 21%. The setting
			// survives as `ReflexSleepPlacement` in the ini because 0 is the one configuration
			// that cannot collide with another tool driving Reflex - an escape hatch, not a
			// choice, and a control that cannot help a player does not belong in front of one.
		}

		// The "DLAA delivery" dropdown that lived here has gone, 2026-09-04 — exactly as the comment
		// that stood in its place said it would. Run 26 answered which shape is right, 2 has been the
		// default since P4-019, gameplay is signed off, and **a control a player cannot act on does
		// not ship.** The same reasoning retired the reactive-mask and sleep-placement dropdowns
		// above it, and the sibling on Wildlands never grew one at all.
		//
		// `DlaaDelivery` survives in the ini, still read from and written to `[DLSS]`. 0 is the 1.0.x
		// behaviour and stays reachable as an escape hatch, exactly as `ReflexSleepPlacement=0` does.
		// See config.h for what each mode means and what run 26 measured.
	}

	void register_with_reshade()
	{
		reshade::register_overlay(k_overlay_title, [](reshade::api::effect_runtime *) {
			// ReShade has already opened the window for us; we only draw its contents.

			bool enabled = config::enabled.load();
			if (ImGui::Checkbox("Enabled", &enabled))
			{
				// Ticking it back on is also the player's "try again": it lifts a latched NGX
				// failure, and it discards DLSS's history, which is of wherever the camera stood
				// when DLSS was switched off - the feature, and its history, survive a disable.
				if (enabled)
				{
					dlss::clear_fault();
					dlss::request_reset();
				}
				config::enabled.store(enabled);
				config::save();
				log::write("overlay: enabled -> %d", enabled ? 1 : 0);
			}

			draw_status();

			ImGui::BeginDisabled(!enabled);

			draw_preset_combo();

			// Percent rather than 0..1 because that is what the ini stores and what the user
			// thinks in. One unit, three places, no conversion to get wrong.
			float percent = config::sharpness.load() * 100.0f;
			if (ImGui::SliderFloat("Sharpness", &percent, 0.0f, 100.0f, "%.0f%%"))
				config::sharpness.store(percent / 100.0f);
			if (ImGui::IsItemDeactivatedAfterEdit())
			{
				// Only on release. A slider fires every frame while dragged, and writing the ini
				// at frame rate is exactly the file I/O this project forbids on the present thread.
				config::save();
				log::write("overlay: sharpness -> %.0f%%", static_cast<double>(percent));
			}
			if (ImGui::IsItemHovered())
				ImGui::SetTooltip("Adds definition to the image. 0%% turns it off entirely.\n\n"
				                  "Only the game world is sharpened - menus and the HUD are left\n"
				                  "alone. 20-30%% suits most scenes; high values can look gritty.");

			draw_mip_bias_controls();
			draw_reflex_control();

			ImGui::EndDisabled();

		});

		// No log line here: this runs from DllMain, before our log file is open. The overlay's
		// presence is reported from the first init_device instead.
	}

	const char *title()
	{
		return k_overlay_title;
	}

	void unregister_from_reshade()
	{
		// ReShade drops every overlay this module registered when the add-on is unregistered, so
		// there is nothing to undo here beyond keeping the symmetry obvious.
	}
}
