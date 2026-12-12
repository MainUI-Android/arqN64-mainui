# What the standalone app (Arqulators' app/) is for this core: its names, Android package, look and the
# games it opens. CMake writes them into app-info.h for the C code.
set(APP_ID arq_n64)
set(APP_NAME arqN64)
set(APP_WORDMARK ARQN64)
set(APP_ACCENT Green)
set(APP_JAVA_PACKAGE org.arq_n64.app)
set(APP_JAVA_CLASS Arq_n64)
# Its version, and how it's built: the CMake option that turns it on, its target, and the packages'
# other CMake arguments.
set(APP_VERSION 1.6.1)
set(APP_BUILD_OPTION ARQ_N64_APP)
set(APP_BUILD_TARGET arq_n64-app)
# The packages run on any 64-bit ARM or x86-64 machine, not only the Cortex-A55's kind.
set(APP_BUILD_ARGS -DARQ_N64_TUNE=OFF)
# For the desktop: what it is, and the files it opens.
set(APP_COMMENT "Nintendo 64 emulator")
set(APP_MIME application/x-n64-rom application/zip)
# The console's screen: the window is a multiple of it before a game says its own.
set(APP_WINDOW 320 240)
# The game list's files (archives too), and what's looked for inside an archive.
set(APP_EXTENSIONS z64 n64 v64 ndd zip 7z)
set(APP_ARCHIVED z64 n64 v64 ndd)
# The systems: each one's key (its folder setting is <key>_folder), name, and the folder names it's
# found by in the Games folder (its key and these, any case).
set(APP_SYSTEMS n64)
set(APP_SYSTEM_n64 "Nintendo 64" nintendo64 "nintendo 64" 64dd)
# The keyboard's default keys, as SDL names them (NONE for none), in libretro's order: B, Y, Select,
# Start, Up, Down, Left, Right, A, X, L, R, L2, R2, L3, R3; then, for keys that move the sticks, the
# left stick's up, down, left and right and the right stick's. APP_BUTTON_NAMES names them in the
# menus, - for one the core doesn't use (all 24 with the stick keys), and APP_BUTTON_ORDER lists them
# by libretro's numbers; both have defaults.
# mupen64plus's keys: the stick on the arrows, the C buttons on I, J, K and L, the D-pad on W, A, S and D.
set(APP_KEYS LSHIFT LCTRL NONE RETURN W S A D NONE NONE X C Z NONE NONE NONE UP DOWN LEFT RIGHT I K J L)
set(APP_BUTTON_NAMES A B - Start "D-Pad Up" "D-Pad Down" "D-Pad Left" "D-Pad Right" - - L R Z - - -
	"Stick Up" "Stick Down" "Stick Left" "Stick Right" "C Up" "C Down" "C Left" "C Right")
# A controller's defaults, in the same order (Arqulators' PADB_ names): the C buttons are the right
# stick's directions, C Down and C Left also on the east and north buttons (their alternates), and
# libretro's A and X, which the core reads as C Down and C Left too, on nothing.
set(APP_PAD SOUTH WEST SELECT START UP DOWN LEFT RIGHT NONE NONE L1 R1 L2 R2 L3 R3
	LS_UP LS_DOWN LS_LEFT LS_RIGHT RS_UP RS_DOWN RS_LEFT RS_RIGHT)
set(APP_PAD_ALT NONE NONE NONE NONE NONE NONE NONE NONE NONE NONE NONE NONE NONE NONE NONE NONE
	NONE NONE NONE NONE NONE EAST NORTH NONE)
# The order they're listed in, by libretro's numbers (all 16): A, B, C Down, C Left, Z, L, R, Start,
# the D-pad.
set(APP_BUTTON_ORDER 0 1 8 9 12 10 11 3 4 5 6 7 2 13 14 15)
# Help texts that name the console's buttons and what the app draws over its picture.
set(APP_HELP_SWAP "Off: the bottom button is the N64's A and the left one its B, as in RetroArch. On: A and B swap, and X and Y.")
set(APP_HELP_SHADERS "The filter.")
