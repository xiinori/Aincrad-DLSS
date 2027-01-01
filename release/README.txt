Aincrad DLSS 0.22.4-test1
=================

Replaces Echoes of Aincrad's built-in upscaler (Unreal TSR) with NVIDIA DLSS or AMD FSR, so it works
on NVIDIA RTX, NVIDIA GTX, AMD Radeon and Intel graphics cards. It also adds frame generation with the
HUD kept out of generated frames: DLSS (2x/3x/4x/dynamic) on RTX 40/50 cards, FSR (2x) on others.
Also fixes the game's camera judder above 60 FPS, and adds sharpening, texture mip bias and
motion blur controls.

It is a ReShade add-on plus a small UE4SS script. You set it up from the ReShade menu.


REQUIREMENTS
------------
- A DirectX 12 graphics card. What you get depends on the card:
    NVIDIA RTX                          DLSS (or FSR 3.1 if you prefer)
    AMD Radeon RX 6000, 7000, 9000      FSR 4
    NVIDIA GTX, older AMD, Intel        FSR 3.1
  FSR was developed on an RTX card. AMD, GTX and Intel cards have not been tested yet: please
  report how it runs and attach the log.
  DLSS Frame Generation needs an RTX 40 or 50 series card. FSR Frame Generation is meant for
  Radeon RX 5000 or newer and similar cards, at 60 FPS or more before frame generation.
- Windows 10/11, with "Hardware-accelerated GPU scheduling" turned on for DLSS Frame Generation
  (Settings > System > Display > Graphics > Change default graphics settings).
- A recent graphics driver.
- These downloads, which can't be included in this package (see REQUIRED_DOWNLOADS.txt):
    1. ReShade with full add-on support
    2. UE4SS for Echoes of Aincrad
    3. nvngx_dlss.dll (DLSS Super Resolution) from NVIDIA, only for DLSS on RTX cards
    4. nvngx_dlssg.dll (DLSS Frame Generation) from NVIDIA, only for DLSS Frame Generation


INSTALL
-------
1. Install ReShade with full add-on support into the game (see REQUIRED_DOWNLOADS.txt).
   Pick EchoesofAincrad\Binaries\Win64\EchoesofAincrad-Win64-Shipping.exe and DirectX 10/11/12.
2. Install UE4SS for Echoes of Aincrad (see REQUIRED_DOWNLOADS.txt).
3. Close the game. Open the download's Game folder and copy the EchoesofAincrad folder into your
   "Echoes of Aincrad" game folder, which already has a folder with that name (Steam: right-click
   the game > Manage > Browse local files). Let Windows merge the folders. The mod is in the right
   place if this file exists:
     EchoesofAincrad\Binaries\Win64\AincradDLSS.addon64
4. RTX cards only: put nvngx_dlss.dll in EchoesofAincrad\Binaries\Win64 and, for DLSS Frame
   Generation, nvngx_dlssg.dll in EchoesofAincrad\Binaries\Win64\streamline.

To update, copy the new version the same way and replace the files. Your settings are kept.

In game, set Anti-Aliasing to TSR. The mod needs TSR running, and Anti-Aliasing Level 0 turns TSR off,
so with UE4SS installed the mod sets the level to 3 at every start (changing it in the game's menu
then does nothing). Without UE4SS, set the level to 1, 2 or 3 yourself.


USE
---
Press Home in game to open ReShade and pick the "Aincrad DLSS" tab. It shows which
upscaler is running (green) and has every setting:
- Upscaler: Automatic (DLSS on RTX cards, FSR on everything else), DLSS, FSR, or FSR 3.1
- Render scale (Game setting, DLAA, Quality, Balanced, Performance, Ultra Performance or a custom
  percentage). "Game setting" is the default: the game renders as much as it does with TSR, normally
  73% at 1080p, 61% at 1440p and 50% at 4K. Quality (67%) looks sharper at 1440p and 4K but costs
  frame rate, because the game renders more pixels than it does with TSR.
- DLSS preset (K, the transformer model, is recommended)
- Sharpness and texture mip bias (Auto is recommended)
- Frame generation (Off, 2x, 3x, 4x, Dynamic; FSR does 2x), its type and its frame rate limit
  Dynamic picks the multiplier for your refresh rate and changes it only when needed.
- Keep the HUD out of generated frames
- Smooth motion fixes and motion blur
- Distant townspeople: two optional settings that make people far away in towns smear less. Both are off,
  because they cost frame rate:
  - "Detailed townspeople further away" keeps the full characters visible for longer, instead of the rough
    stand-ins the game shows from 30-40 m on. The further you set it, the more FPS it costs in towns.
  - "Smoother arms and legs on distant townspeople" stops arms and legs from smearing from about 20 m on.
    It costs less, and needs a recent UE4SS.
  Some faces can still smear. That comes from the game.

Settings are saved to EchoesofAincrad\Binaries\Win64\AincradDLSS.ini, which the mod creates at the
first start. You can also edit that file while the game runs.

Turning Frame Generation on needs a game restart if it was off when the game started. Turning it off and
switching between 2x, 3x, 4x and Dynamic works live. "Frame generation type", "Keep the HUD out of
generated frames" and "Keep frame generation loaded while it's off" (under Advanced) take effect after a
restart. That last one lets you turn Frame Generation on without a restart, but lowers your frame rate
while Frame Generation is off. If you play with Frame Generation on, it makes no difference.


DLSS FRAME GENERATION ON RTX 20 AND 30 CARDS (EXPERIMENTAL)
-----------------------------------------------------------
This needs dlssg_for_sm86, a separate project that isn't included: https://github.com/sdli1995/dlssg_for_sm86
It's off by default. One RTX 30 player has reported that it works; RTX 20 cards are untested with this mod.
1. You need both NVIDIA DLLs, driver 580 or newer, and Hardware-accelerated GPU scheduling turned on.
2. Put version.dll, dlssg_sm86.ini and the dlssg_sm86 folder in Win64, next to the game's exe.
3. In AincradDLSS.ini, change fg_preload=off to fg_preload=version.dll. Add the line if it isn't there.
4. Set the Frame Generation type to Automatic or DLSS and Frame Generation to 2x, then restart the game.
If version.dll doesn't load, use winmm.dll or dbghelp.dll from its alternatives folder instead and put that
name in fg_preload. Don't use its dxgi.dll: that name is ReShade's.


KNOWN CONFLICTS
---------------
- Other upscaler mods that replace TSR (AMDLSS, OptiScaler, DLSS-enabler mods): remove them.
- If you use another frame rate limiter (RTSS, ReLimiter, NVIDIA's limiter), set the mod's
  frame rate limit to Off, or turn the other limiter off. Two limiters fight each other.


UNINSTALL
---------
Delete these from EchoesofAincrad\Binaries\Win64:
  AincradDLSS.addon64, AincradDLSS.ini, AincradDLSS.log, AincradDLSS.runtime.txt,
  AincradDLSS.script.txt (the last two may not be there)
  and the folders AincradDLSS_docs, fsr, streamline and ue4ss\Mods\AincradDLSS
ReShade, UE4SS and nvngx_dlss.dll are separate; remove them too if you no longer need them.


TROUBLESHOOTING
---------------
- The mod logs to EchoesofAincrad\Binaries\Win64\AincradDLSS.log. Frame Generation's own log is
  Win64\streamline\sl.log.
- DLSS or FSR doesn't start and the menu mentions TSR: check that the game's Anti-Aliasing Level isn't 0.
- The "setup" lines at the top of that log list your graphics card, driver, DLSS files and UE4SS. Below
  them, "DLSS can't start" gives the reason, and "UE4SS script is running" confirms the script works.
- The ReShade menu tab says why DLSS, FSR or Frame Generation isn't running.
- "Verbose log" in the menu (or debug_log=1 in the ini) writes more detail. Please include the log
  when you report a problem.
- Untick "Replace the game's TSR" in the menu to compare with the game's own TSR.


CREDITS AND LICENSES
--------------------
Made by iinori, with Claude (Anthropic's AI assistant).
See LICENSE.txt and THIRD_PARTY_NOTICES.txt.
DLSS and NVIDIA are trademarks of NVIDIA Corporation. AMD, Radeon and FSR are trademarks of Advanced
Micro Devices, Inc. This mod is not made, sponsored or endorsed by NVIDIA, AMD, Bandai Namco or the makers of Echoes of Aincrad.
