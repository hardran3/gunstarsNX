GunstarsNX - Nintendo Switch build
==================================

This is a Switch-only fork of gunstars 0.2.2. Online play with a PC running
upstream 0.2.2 works. Netplay between two Switches is not tested yet.

Install
-------
1. Copy the folder switch/gunstarsNX to the root of your SD card:
     sdmc:/switch/gunstarsNX/
2. Put your own ROM in that folder. The expected name is:
     Gunstar Heroes (U) [!].gen
   Or put any ROM file in the folder and choose it from Game ROM in the menu.
3. Launch gunstars.nro from the homebrew menu. Title override is fine.

Do not put a ROM in this zip. Use your own copy.

Files in the app folder
-----------------------
  gunstars.nro      the game
  settings.ini      settings, made on first run
  states/           save states and Autosave
  screenshots/      PNG screenshots
  videos/           GIF replays and recordings
  gunstars.log      startup and error log

If the app does not start or a feature fails, copy gunstars.log to your PC.

Controls (default)
------------------
Handheld Joy-Cons and Pro Controller:
  D-pad or left stick     move
  Switch Y                Mega Drive A
  Switch B                Mega Drive B
  Switch A                Mega Drive C
  Plus                    Start
  Minus                   open the menu
  L (hold)                Rewind
  R (hold)                Fast-forward

Menu:
  D-pad                   move
  Switch A or Plus        OK
  Switch B or Minus       Back

USB keyboard:
  Escape                  open the menu
  F1, F2, F3              mute, volume down, volume up
  F4 (hold)               rewind
  F5                      pause
  F6 (hold)               fast-forward
  F7                      slow motion
  F8                      frame step while paused
  F10                     save the replay
  F11                     start or stop recording
  F12                     screenshot

Test notes
----------
- The default folder is sdmc:/switch/gunstarsNX.
- The window uses the Switch native size: 1280x720 handheld, 1920x1080 docked.
- Text fields on the Online play page open the Switch software keyboard.
  Selecting a field clears it first; the keyboard sends the whole new value.
- Short messages now show over the bottom of the picture (volume, save state,
  errors, and so on).
- Rewind is L by default and fast-forward is R by default. Both can be
  changed on the Controls page.
- If a controller changes type or reconnects, SDL2 on Switch can open the
  system controller-support screen. This is a driver behaviour; test it in
  handheld and docked modes.
- If sound crackles, raise Audio latency on the Sound page. If controls feel
  late, lower it.
- If the game runs slowly, change FM core to ymfm on the Sound page and compare.

SaltyNX overlays
----------------
If SaltyNX 0.7.0 or later is installed, the game publishes its FPS and
resolution to Status Monitor Overlay (and forks) and Horizon OC Monitor.
ReverseNX-RT can also choose a fake handheld or docked mode; the picture
switches between 1280x720 and 1920x1080. No extra plugin is needed. Without
SaltyNX, this does nothing.

GPU clock
---------
While MMPX or xBR is selected, the game asks the Switch for its official
460.8 MHz handheld GPU profile (384 MHz if refused). The memory clock does not
change. This needs application mode (title override). Other scalers and docked
mode keep the normal clocks.

Netplay status
--------------
Online play with a PC running upstream gunstars 0.2.2 works. Netplay between
two Switches is not tested yet. Host addresses, ports and the input delay are
on the Online play page.

Licenses
--------
Gunstars and pulseman are MIT licensed. See LICENSE.gunstars and
LICENSE.pulseman. The build also includes ymfm (BSD-3-Clause) and Nuked-OPN2
(LGPL-2.1); see the license files in the source tree.
