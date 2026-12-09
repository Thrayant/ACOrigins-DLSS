DLSS for Assassin's Creed Origins
=================================

Replaces the game's own anti-aliasing with NVIDIA DLSS. You get a sharper, steadier image at your
native resolution, and the option to render below it and have DLSS reconstruct the difference.

Requires an NVIDIA RTX graphics card.


WHAT YOU NEED
-------------

An NVIDIA RTX graphics card, and the game. Everything else is in this archive, including
NVIDIA's DLSS runtime.


INSTALLING
----------

Copy all of these next to ACOrigins.exe:

    dxgi.dll
    ACOrigins-DLSS.addon64
    ACOrigins-DLSS.ini
    ReShade.ini
    ReShadePreset.ini
    nvngx_dlss.dll

If you already have a newer nvngx_dlss.dll you prefer, keep yours - the mod uses whichever copy
is next to the game.

Then start the game and press HOME to open the settings panel.

To uninstall, delete those files. Nothing else is changed and nothing is written to your game's
own settings.

The mod writes no log files. The only file it creates is ACOrigins-DLSS.ini, which remembers your
panel settings. (If it ever crashes it will leave one ACOrigins-DLSS.crash.log naming what
faulted — that is the one thing worth having when something goes wrong.)


REPORTING A PROBLEM
-------------------

Logging is off, so there is nothing to send until you turn it on. Open ACOrigins-DLSS.ini in
Notepad, change

    LogLevel=0     to     LogLevel=2

then play until whatever you are reporting happens, quit the game, and attach
ACOrigins-DLSS.log. Set it back to 0 afterwards. It costs nothing to leave on, it just writes a
file you do not need.

If you are reporting a CRASH, do exactly the same and just let it crash - do not quit first. The
log is written line by line as the game runs, so the last thing in it is the last thing that
happened; a crash loses nothing. Attach ACOrigins-DLSS.crash.log too if one appeared next to it.

Two things to watch. The log is emptied every time the game starts, so send the one from the run
that went wrong rather than launching again first. And it records your settings and what the mod
found on your hardware - nothing personal, and you are welcome to read it before sending it.


SETTING IT UP
-------------

In the GAME'S OWN video options:

  * Anti-aliasing — leave it ON. The mod takes that pass over; if you turn it off there is
    nothing for DLSS to replace.

  * Resolution Modifier — 100% renders at your full resolution and uses DLSS purely to clean up
    the image. Lower values render smaller and let DLSS reconstruct back up, which is where the
    performance comes from. 67% and 50% are good places to start.

In the MOD'S panel (HOME):

  * Preset — which DLSS model to use. K is the default and a good place to stay.

    L and M are newer models, but both cost around half the frame rate on an RTX 20 or 30
    series card. They are recommended for RTX 40 and 50 series cards, which have the hardware
    to run them cheaply.

    E and F are older, cheaper models with a slightly softer picture — which the Sharpness
    slider puts back.

  * Sharpness — off by default. 20-30% suits most scenes.

  * Optimal LOD bias — leave this ticked. It keeps textures sharp automatically at whatever
    Resolution Modifier you are using.

  * Reflex — see the note below.

Your settings are saved automatically and remembered between sessions.


YOUR ANTIVIRUS MAY FLAG dxgi.dll
---------------------------------

Windows Defender and some other scanners flag it, usually as "Trojan:Win32/Wacatac" or similar.
It is a false positive and you can check that for yourself:

  * The detection name ends in "!ml", which means it came from Defender's machine-learning guess
    rather than from a signature matching known malware.

  * dxgi.dll is a build of ReShade, an open-source tool used by millions of people. It works by
    loading itself into the game and intercepting graphics calls - which is also what a lot of
    malware does, and heuristic scanners cannot tell the difference from behaviour alone.

  * Every ReShade build hits this, including official ones. So does almost every graphics mod
    that injects a DLL.

If you would rather not take that on faith, upload the file to VirusTotal and look at how many
engines flag it and which. If you are not comfortable, do not install the mod - that is a
perfectly reasonable call and no explanation here should talk you out of it.

To use it, add an exclusion for your Assassin's Creed Origins folder in Windows Security, or
restore the file from Protection History after Defender quarantines it.


THINGS WORTH KNOWING
--------------------

HDR works. Turn it on in the game as usual; the mod follows it, and sharpening works in HDR too.
Switching it on or off while the game is running is handled too - the mod rebuilds itself around
the new format.

The panel (Home) has a status line under Enabled that says what DLSS is doing right now. If it
ever reads "DLSS stopped", DLSS hit an error and handed the picture back to the game's own
anti-aliasing rather than freezing it; changing the preset or the resolution, or unticking and
re-ticking Enabled, tries again.

If the panel shows an amber line saying NVIDIA's DLSS indicator is on, turn the indicator off.
That is the small DLSS label some tools put in the corner of the screen, and on DirectX 11 it
makes every DLSS call wait for the graphics card - a large frame-rate loss that looks exactly
like a slow mod. The panel line says where to switch it off.

Reflex does very little in this game, and that is expected. Reflex reduces input lag by stopping
frames queueing up ahead of your graphics card — but DLSS's DirectX 11 path already keeps that
queue empty every frame, so there is usually nothing left for Reflex to do. It is included
because it costs nothing and will help on some systems. If you turn it on and notice no
difference, that is the normal result here, not a fault.

What it must NOT do is cost you frame rate. If it does, add ReflexSleepPlacement=0 to the [DLSS]
section of ACOrigins-DLSS.ini — that hands the timing entirely to the driver and cannot conflict
with anything else you have running. It is worth trying if you also use RivaTuner or Special K.

Frame rate in crowded areas is limited by your processor, not your graphics card. Lowering the
Resolution Modifier will help much less in cities than out in the open world, because a smaller
picture does not reduce the work your CPU is doing.

DLSS itself takes some of your graphics card's time every frame. At 100% Resolution Modifier
that comes on top of rendering at full resolution, so expect to lose some frame rate there and
to gain it back by lowering that setting.

Fire, smoke and other transparent effects can still trail slightly in fast motion. The game
provides no motion information for them, so no upscaler can track them perfectly. Since 1.1.0
they are no longer blocky or soft below 100%.


OTHER MODS
----------

This mod is a ReShade add-on and coexists with other add-ons, including RenoDX. The included
dxgi.dll is a ReShade 6.8.0 build with its interface reduced to this mod's panel; add-on support
is fully intact.

If you already have ReShade installed, replace its dxgi.dll with this one, or use your existing
ReShade and copy only ACOrigins-DLSS.addon64 and ACOrigins-DLSS.ini.


CREDITS AND LICENCES
--------------------

This mod is original work. It includes and links against software belonging to others — ReShade,
AMD's FidelityFX sharpening, Dear ImGui and NVIDIA's DLSS and Reflex — each of which is credited
with its licence in THIRD-PARTY-LICENCES.txt. Please read it.

Not affiliated with or endorsed by NVIDIA, AMD, Ubisoft or the ReShade project. Please report
problems with this mod here, not to them.
