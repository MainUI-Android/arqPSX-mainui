# What the standalone app (Arqulators' app/) is for this core: its names, Android package, look and the
# games it opens. CMake writes them into app-info.h for the C code.
set(APP_ID arq_psx)
set(APP_NAME arqPSX)
set(APP_WORDMARK ARQPSX)
set(APP_ACCENT Gray)
set(APP_JAVA_PACKAGE org.arq_psx.app)
set(APP_JAVA_CLASS Arq_psx)
# Its version, and how it's built: the CMake option that turns it on, and its target.
set(APP_VERSION 1.2.1)
set(APP_BUILD_OPTION ARQ_PSX_APP)
set(APP_BUILD_TARGET arq_psx-app)
# For the desktop: what it is, and the files it opens.
set(APP_COMMENT "PlayStation emulator")
set(APP_MIME application/x-cue application/x-chd application/zip application/x-7z-compressed)
# The console's screen: the window is a multiple of it before a game says its own.
set(APP_WINDOW 320 240)
# The game list's files (archives too), and what's looked for inside an archive.
set(APP_EXTENSIONS cue chd ccd pbp ecm mds m3u exe zip 7z)
set(APP_ARCHIVED cue chd ccd pbp ecm mds m3u)
# The systems: each one's key (its folder setting is <key>_folder), name, and the folder names it's
# found by in the Games folder (its key and these, any case).
set(APP_SYSTEMS psx)
set(APP_SYSTEM_psx "PlayStation" ps1 psone playstation "sony playstation")
# The keyboard's default keys, as SDL names them (NONE for none), in libretro's order: B, Y, Select,
# Start, Up, Down, Left, Right, A, X, L, R, L2, R2, L3, R3, then the left stick's up, down, left and
# right and the right stick's. APP_BUTTON_NAMES names them in the menus, and APP_BUTTON_ORDER lists
# the buttons by libretro's numbers.
# RetroArch's keys: Z, A, X and S are Cross, Square, Circle and Triangle, Q and W the shoulders, 1 to 4
# L2 to R3; the sticks have none until they're set.
set(APP_KEYS Z A BACKSPACE RETURN UP DOWN LEFT RIGHT X S Q W 1 2 3 4 NONE NONE NONE NONE NONE NONE NONE NONE)
set(APP_BUTTON_NAMES Cross Square Select Start "D-Pad Up" "D-Pad Down" "D-Pad Left" "D-Pad Right" Circle Triangle L1 R1 L2 R2 L3 R3
	"Left Stick Up" "Left Stick Down" "Left Stick Left" "Left Stick Right" "Right Stick Up" "Right Stick Down" "Right Stick Left" "Right Stick Right")
# Cross, Circle, Square, Triangle, the shoulders, Select, Start, the D-pad, then L3 and R3.
set(APP_BUTTON_ORDER 0 8 1 9 10 11 12 13 2 3 4 5 6 7 14 15)
# Help texts that name the console's buttons and what the app draws over its picture.
set(APP_HELP_SWAP "Off: the bottom button is Cross and the right one Circle, as in RetroArch. On: they swap, and Square and Triangle.")
