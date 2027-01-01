/* Copyright (c) 2026 Magnominus and sunshineinabox
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */
// arqN64 as a libretro core: a video field each run, the VI's picture, the AI's samples at
// 44.1 kHz, controller 1, and the cartridge's save memory. The GPU renderer draws in a GL context the
// frontend shares with its own when it draws with GL (the picture is then put in its framebuffer),
// else in one of the core's own, made current only while the core runs.
#include "gles.h"
#include "n64.h"
#include "rdp.h"
#include "gfx-gl.h"
#include "gfx-vulkan.h"

#include "libretro.h"
#include "files.h"
#include "options.h"
#include "games.h"
#include "paks.h"
#include "stick.h"

#include <dirent.h>
#ifndef __ANDROID__
#include <glob.h>
#include <limits.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
	OUT_RATE = 44100,
	// The save file as mupen64plus-next lays it out, so saves go between the two: the EEPROM, the four
	// Controller Paks, the SRAM, then the flash (these two in little-endian words).
	FILE_PAKS = 0x800,
	FILE_SRAM = FILE_PAKS + 4 * 0x8000,
	FILE_FLASH = FILE_SRAM + 0x8000,
	SAVE_SIZE = FILE_FLASH + 0x20000,
	// A second of the fastest AI rate, left and right, and room for it from rates down to 22 kHz.
	CAPTURE_SAMPLES = 2 * 49152,
	OUT_FRAMES = 2 * 49152,
};

static retro_environment_t environment;
static retro_video_refresh_t videoRefresh;
static retro_audio_sample_batch_t audioBatch;
static retro_input_poll_t inputPoll;
static retro_input_state_t inputState;
static retro_log_printf_t logPrintf;
static retro_set_rumble_state_t setRumble;

static struct N64* machine;
// GameShark codes from the frontend (retro_cheat_set).
static struct Cheats cheats;
// The game as it was loaded (and the 64DD's IPL for a disk), to start again on a reset.
static uint8_t* game;
static size_t gameSize;
static uint8_t* ipl;
static size_t iplSize;
static bool disk;
static bool pal;
static uint32_t picture[640 * 480];
static int pictureWidth = 320, pictureHeight = 240;
static float pictureAspect = 4.0f / 3.0f;
static unsigned maxScale = 1;
static int16_t captured[CAPTURE_SAMPLES];
static int16_t played[OUT_FRAMES * 2];
static uint8_t saveMemory[SAVE_SIZE];
// A cheat cartridge loaded (a GameShark or Action Replay, by its file's name): its ROM; its flash, which
// the frontend keeps as the cartridge's save; the games beside it for Game on Top; and the game on top's
// own save, kept by the core under the game's name as when it runs by itself, with what was last written.
enum { CHEAT_FLASH_SIZE = 0x40000, CHEAT_GAMES = RETRO_NUM_CORE_OPTION_VALUES_MAX - 2 };
static bool cheatCart;
static uint8_t* cheatRom;
static size_t cheatRomSize;
static uint8_t cheatFlash[CHEAT_FLASH_SIZE];
static bool cheatFlashReady;
static struct ListedGame cheatGames[CHEAT_GAMES];
static size_t cheatGameCount;
static char topSavePath[2 * GAME_PATH + 8];
static uint8_t topSaveWritten[SAVE_SIZE];
static unsigned topSaveFrames;
// The frontend's GL context for the GPU renderer, and what puts the picture in its framebuffer.
static struct retro_hw_render_callback hw;
static bool hwWanted, hwReady, viInContext;
// Whether the frontend gave its GL context, and without it whether the core may make its own.
static bool contextGiven, ownContext;
// A Vulkan frontend taking the pictures of the core's own GL context, which stands in for a frontend's
// (current while the core runs).
// With Renderer Vulkan, the GPU renderer's device: gfx's Vulkan on the frontend's device. The core owns
// it and lends it to the renderer, and the pictures go to the frontend through it.
static GfxDevice* vulkanDevice;

static struct {
	void (*GenTextures)(int, unsigned*);
	void (*DeleteTextures)(int, const unsigned*);
	void (*BindTexture)(unsigned, unsigned);
	void (*TexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
	void (*TexSubImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*);
	void (*GenFramebuffers)(int, unsigned*);
	void (*DeleteFramebuffers)(int, const unsigned*);
	void (*BindFramebuffer)(unsigned, unsigned);
	void (*FramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int);
	void (*BlitFramebuffer)(int, int, int, int, int, int, int, int, unsigned, unsigned);
	void (*Disable)(unsigned);
	void (*BindBuffer)(unsigned, unsigned);
	void (*MemoryBarrier)(unsigned);
} gl;
static unsigned presentTexture, presentFramebuffer;
// A framebuffer in the frontend's context for reading the GPU renderer's picture (its gfx texture).
static unsigned pictureFramebuffer;
// The texture's size: 640 by 480, larger only for a picture that needs it (the GPU RDP's at its scale).
static int presentWidth, presentHeight;
static uint32_t presentRgba[640 * 480];
// RetroArch fills saveMemory from the save file after the game loads: it goes to the machine on the
// first run.
static bool saveGiven;
// RDRAM as achievements read it: in little-endian words, as mupen64plus-next keeps it (the sets are
// made on that). Once the frontend has asked for it, the pages written are brought up to date after
// each run.
static uint8_t* ramView;
// What the frontend has in each port (RETRO_DEVICE_*), and the rumble each was last given.
static unsigned devices[4] = { RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD };
static bool rumbling[4];

// The sections and their order are Arqulators' (docs/OPTIONS.md), the same in every arq emulator. A
// section's groups (section_name) follow it: the standalone frontend shows them on the section's page,
// under their names, and RetroArch as entries of their own.
static struct retro_core_option_v2_category optionCategories[] = {
	{ "system", "System", "How exactly the console is emulated, how fast it runs, and its memory." },
	{ "system_performance", "System: Performance", "Frame skipping, and threads for the RSP and the CPU renderer." },
	{ "video", "Video", "The renderer, and the picture's size, shape and edges." },
	{ "video_gl", "Video: GL Renderer", "How the GL renderer filters, smooths and builds its shaders." },
	{ "input", "Input", "The stick, button layouts, two-controller play and rumble." },
	{ "media", "Media and Saves", "What is in each controller's slot, the Controller Pak Manager, and the cheat cartridge." },
	{ "advanced", "Advanced", "How the graphics code runs, for particular games and devices." },
	{ NULL, NULL, NULL },
};

// Keys and values match saved configurations; labels are what the menu shows. showOptions hides
// the options that do nothing with the others' values.
static struct retro_core_option_v2_definition optionDefinitions[] = {
	{ "arq_n64_accuracy", "Accuracy", NULL,
	  "Fast is the default. Turbo adds shortcuts for slow devices that may glitch some games. Balanced runs each game's own audio code; Accurate is cycle-exact.",
	  NULL, "system", { { "fle", "Turbo (FLE)" }, { "hle", "Fast (HLE)" }, { "mle", "Balanced (MLE)" }, { "lle", "Accurate (LLE)" }, { NULL, NULL } }, "hle" },
	{ "arq_n64_overclock", "Overclock", NULL,
	  "A faster CPU, RSP and RDP for less slowdown and shorter loading.",
	  NULL, "system", { { "1", "Off" }, { "1.5", "1.5x" }, { "2", "2x" }, { "2.5", "2.5x" }, { "3", "3x" }, { "4", "4x" }, { NULL, NULL } }, "1" },
	{ "arq_n64_expansion", "Expansion Pak", NULL,
	  "The 4 MB memory add-on some games need or use for extras. Auto: on, except for retail games known not to use it (with a cheat that needs it on as the game starts, on). Off: as without one, for games and hacks that need that. Takes effect when the game restarts.",
	  NULL, "system", { { "auto", "Auto" }, { "enabled", "On" }, { "disabled", "Off" }, { NULL, NULL } }, "auto" },
	{ "arq_n64_frameskip", "Frame Skip", NULL,
	  "Skips drawing frames for full speed on slow devices. Auto: only when it falls behind.",
	  NULL, "system_performance", { { "disabled", "Off" }, { "auto", "Auto" }, { "enabled", "Every Other Frame" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_rsp_thread", "Threaded RSP", NULL,
	  "With Fast. Runs the RSP on a core of its own: faster for some games.",
	  NULL, "system_performance", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_rdp_threads", "Renderer Threads", NULL,
	  "With the CPU renderer. Cores drawing beside the emulation; Auto takes up to 3.",
	  NULL, "system_performance", { { "auto", "Auto" }, { "0", "None" }, { "1", "1" }, { "2", "2" }, { "3", "3" }, { NULL, NULL } }, "auto" },
#ifdef ARQ_N64_STANDALONE
	// The app's Video Driver decides what the fast and GPU renderers draw with, so there's one fast choice.
	{ "arq_n64_renderer", "Renderer", NULL,
	  "Fast: HD, not exact. GPU: exact, for desktop graphics cards, also HD. CPU: exact, the choice on handhelds. Fast and GPU draw with the Video Driver, Vulkan or OpenGL.",
	  NULL, "video", { { "gl", "Fast (HD)" }, { "gpu", "GPU (Exact, HD)" }, { "cpu", "CPU (Exact, Native)" }, { NULL, NULL } }, "gl" },
#else
	{ "arq_n64_renderer", "Renderer", NULL,
	  "GL: fastest, HD, not exact. Vulkan: GL's drawing done with Vulkan (RetroArch switches to its Vulkan video driver). CPU: exact, the choice on handhelds. GPU: exact, for desktop graphics cards, also HD. Switching to or from Vulkan takes effect when the game is opened again.",
	  NULL, "video", { { "gl", "GL (Fast, HD)" }, { "vulkan", "Vulkan (Fast, HD)" }, { "gpu", "GPU (Exact, HD)" }, { "cpu", "CPU (Exact, Native)" }, { NULL, NULL } }, "gl" },
#endif
	{ "arq_n64_resolution", "Resolution", NULL,
	  "GL and GPU drawing resolution. Auto fits the display with GL and is Native with GPU (exact only at Native). GL draws high-resolution games at half (Resolution Scaling).",
	  NULL, "video", { { "auto", "Auto" }, { "1", "Native" }, { "2", "2x" }, { "3", "3x" }, { "4", "4x" }, { "5", "5x" }, { "6", "6x" }, { "7", "7x" }, { "8", "8x" }, { NULL, NULL } }, "1" },
	{ "arq_n64_widescreen", "Widescreen", NULL,
	  "16:9 and 16:10 draw more at the sides (Library graphics); things just off the 4:3 edges may be missing. Picture Only: for games' own wide modes.",
	  NULL, "video", { { "disabled", "Off" }, { "16:9", "16:9" }, { "16:10", "16:10" }, { "16:9-picture", "16:9 Picture Only" }, { "16:10-picture", "16:10 Picture Only" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_aspect", "Aspect Ratio", NULL,
	  "Fill 4:3 stretches the picture; TV 4:3 keeps a TV's borders; Square Pixels shows each pixel square.",
	  NULL, "video", { { "fill", "Fill 4:3" }, { "tv", "TV 4:3" }, { "square", "Square Pixels" }, { NULL, NULL } }, "fill" },
	{ "arq_n64_crop_overscan", "Crop Overscan", NULL,
	  "Hides the picture's edges, as a TV's frame did. Custom: each side's own amount.",
	  NULL, "video", { { "enabled", "On" }, { "disabled", "Off" }, { "custom", "Custom" }, { NULL, NULL } }, "enabled" },
	{ "arq_n64_crop_top", "Crop Top", NULL, "With Crop Overscan Custom: the console's pixels hidden at the top.",
	  NULL, "video", { { "0", "0" }, { "2", "2" }, { "4", "4" }, { "6", "6" }, { "8", "8" }, { "10", "10" }, { "12", "12" }, { "16", "16" }, { "20", "20" }, { "24", "24" }, { NULL, NULL } }, "8" },
	{ "arq_n64_crop_bottom", "Crop Bottom", NULL, "With Crop Overscan Custom: the console's pixels hidden at the bottom.",
	  NULL, "video", { { "0", "0" }, { "2", "2" }, { "4", "4" }, { "6", "6" }, { "8", "8" }, { "10", "10" }, { "12", "12" }, { "16", "16" }, { "20", "20" }, { "24", "24" }, { NULL, NULL } }, "8" },
	{ "arq_n64_crop_left", "Crop Left", NULL, "With Crop Overscan Custom: the console's pixels hidden at the left.",
	  NULL, "video", { { "0", "0" }, { "2", "2" }, { "4", "4" }, { "6", "6" }, { "8", "8" }, { "10", "10" }, { "12", "12" }, { "16", "16" }, { "20", "20" }, { "24", "24" }, { NULL, NULL } }, "10" },
	{ "arq_n64_crop_right", "Crop Right", NULL, "With Crop Overscan Custom: the console's pixels hidden at the right.",
	  NULL, "video", { { "0", "0" }, { "2", "2" }, { "4", "4" }, { "6", "6" }, { "8", "8" }, { "10", "10" }, { "12", "12" }, { "16", "16" }, { "20", "20" }, { "24", "24" }, { NULL, NULL } }, "10" },
	{ "arq_n64_vi_filters", "TV Filters", NULL,
	  "The console's antialiasing and dither filters, as a TV showed them. Auto: on with Balanced and Accurate.",
	  NULL, "video", { { "auto", "Auto" }, { "on", "On" }, { "off", "Off" }, { NULL, NULL } }, "auto" },
	{ "arq_n64_gl_scaling", "Resolution Scaling", NULL,
	  "Fixed: Resolution counts from 320x240, so high-resolution games draw at half and every game comes out about as large. Internal: each game at the full Resolution of its own size, sharper in high-resolution games for up to four times the GPU work there. Auto stays Fixed.",
	  NULL, "video_gl", { { "fixed", "Fixed (320x240)" }, { "internal", "Internal" }, { NULL, NULL } }, "fixed" },
	{ "arq_n64_gl_filter", "Texture Filtering", NULL,
	  "Console: the N64's own three-texel filter. Smooth: four texels, softer. Sharp: unfiltered, square texels.",
	  NULL, "video_gl", { { "console", "Console" }, { "smooth", "Smooth" }, { "sharp", "Sharp" }, { NULL, NULL } }, "console" },
	{ "arq_n64_gl_msaa", "Anti-Aliasing", NULL,
	  "Smooths edges and closes hairline gaps between triangles. Costs GPU time.",
	  NULL, "video_gl", { { "off", "Off" }, { "2", "2x" }, { "4", "4x" }, { "8", "8x" }, { NULL, NULL } }, "off" },
	{ "arq_n64_gl_seal", "Seal Edges", NULL,
	  "Opaque triangles reach half a pixel further, closing cracks the background shows through.",
	  NULL, "video_gl", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_gl_coverage", "Edge Coverage", NULL,
	  "The console's own edge antialiasing, worked out as the N64 does (with framebuffer fetch). Auto: at Native only, where it's exact, and off in Turbo; on an Adreno 610 it costs a demanding game about 12% of its speed on OpenGL and 4% on Vulkan, and much more at higher resolutions.",
	  NULL, "video_gl", { { "auto", "Auto (Native Only)" }, { "enabled", "On" }, { "disabled", "Off" }, { NULL, NULL } }, "auto" },
	{ "arq_n64_gl_shaders", "Shader Accuracy", NULL,
	  "Fast: simpler shaders for weak GPUs; colors and textures can differ slightly from the console.",
	  NULL, "video_gl", { { "accurate", "Accurate" }, { "fast", "Fast" }, { NULL, NULL } }, "accurate" },
	{ "arq_n64_gl_fb_effects", "Framebuffer Effects", NULL,
	  "Fast: effects drawn from the picture (blurs, screen copies) use the last one in memory. Faster on some devices; may lag or glitch.",
	  NULL, "video_gl", { { "exact", "Exact" }, { "fast", "Fast" }, { NULL, NULL } }, "exact" },
	{ "arq_n64_gl_decal_depth", "Decal Depth", NULL,
	  "How the effects a game draws into small images of its own, such as some games' character shadows, meet the ground. Fast skips the depth test, which can spill a shadow past an edge; Exact copies the GPU's depth back, up to a fifth slower in those scenes; Off leaves those shadows missing.",
	  NULL, "video_gl", { { "fast", "Fast" }, { "exact", "Exact" }, { "disabled", "Off" }, { NULL, NULL } }, "fast" },
	{ "arq_n64_gl_precompile", "Shader Precompile", NULL,
	  "Builds the shaders a game used before as it starts, with a progress bar, for fewer stutters while playing.",
	  NULL, "video_gl", { { "enabled", "On" }, { "disabled", "Off" }, { NULL, NULL } }, "enabled" },
	{ "arq_n64_stick_gate", "Octagonal Stick Gate", NULL,
	  "Shapes the stick's range like the N64 controller's octagonal gate instead of a circle.",
	  NULL, "input", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_stick_deadzone", "Stick Deadzone", NULL,
	  "Ignores the stick this close to its middle, for sticks that drift; past it the full range still reaches the full tilt.",
	  NULL, "input", { { "0", "Off" }, { "5", "5%" }, { "10", "10%" }, { "15", "15%" }, { "20", "20%" }, { "25", "25%" }, { "30", "30%" }, { NULL, NULL } }, "0" },
	{ "arq_n64_stick_sensitivity", "Stick Sensitivity", NULL,
	  "Scales the stick, for sticks that reach further or less far than the N64's. Above 1x reaches the full tilt sooner.",
	  NULL, "input", { { "50", "0.5x" }, { "60", "0.6x" }, { "70", "0.7x" }, { "80", "0.8x" }, { "90", "0.9x" }, { "100", "1.0x" }, { "110", "1.1x" }, { "120", "1.2x" }, { "130", "1.3x" }, { "140", "1.4x" }, { "150", "1.5x" }, { "160", "1.6x" }, { "170", "1.7x" }, { "180", "1.8x" }, { "190", "1.9x" }, { "200", "2.0x" }, { NULL, NULL } }, "100" },
	{ "arq_n64_stick_calibration", "Stick Calibration", NULL,
	  "Learns how far each controller's stick really reaches all the way round and evens it out to a full circle, under the Octagonal Stick Gate when that's on. Roll the stick slowly around its edge once.",
	  NULL, "input", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_stick_calibration_reset", "Reset Stick Calibration", NULL,
	  "Forgets what Stick Calibration learned, for another controller, and goes back to Off.",
	  NULL, "input", { { "no", "Off" }, { "reset", "Reset" }, { NULL, NULL } }, "no" },
	{ "arq_n64_face_c", "C Buttons on Face Buttons", NULL,
	  "Holding R2, the face buttons press the C buttons in their places. Not with the stick swaps that use R2 or with Dual Controllers.",
	  NULL, "input", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "enabled" },
	{ "arq_n64_control_swap", "Control Swap", NULL,
	  "D-Pad / Left Stick: swaps the two (L1 is Z). Both Sticks: either stick moves the stick. Left / Right Stick: swaps the sticks (R2 is Z).",
	  NULL, "input", { { "disabled", "Off" }, { "dpad", "D-Pad / Left Stick" }, { "both", "Both Sticks" }, { "sticks", "Left / Right Stick" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_swap_hotkeys", "Control Swap Hotkeys", NULL,
	  "Player 1: Start or Select + D-pad switches D-Pad / Left Stick, + R3 Left / Right Stick; L3 + R3 switches Both Sticks.",
	  NULL, "input", { { "start", "Start + D-Pad / R3, L3 + R3" }, { "select", "Select + D-Pad / R3, L3 + R3" }, { "disabled", "Off" }, { NULL, NULL } }, "start" },
	{ "arq_n64_dual_controller", "Dual Controllers", NULL,
	  "Player 1's controller as two N64 controllers, one per hand, for two-controller game modes. Players 2 and 3 become 3 and 4.",
	  NULL, "input", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_rumble", "Controller Rumble", NULL, "Shakes your controller when a player's Rumble Pak would (set the Pak under Media and Saves).",
	  NULL, "input", { { "disabled", "Off" }, { "enabled", "On" }, { NULL, NULL } }, "disabled" },
	{ "arq_n64_pak1", "Player 1 Pak", NULL,
	  "What is in controller 1's slot. Transfer Pak (on Restart): the Game Boy ROM in system/arqN64/TransferPak1.",
	  NULL, "media", { { "memory", "Controller Pak" }, { "rumble", "Rumble Pak" }, { "transfer", "Transfer Pak" }, { "none", "None" }, { NULL, NULL } }, "memory" },
	{ "arq_n64_pak1_card", "Player 1 Controller Pak", NULL,
	  "This Game's saves notes with the game; a Shared Pak is the same in every game, like a real one.",
	  NULL, "media", { { "game", "This Game's" }, { "1", "Shared Pak 1" }, { "2", "Shared Pak 2" }, { "3", "Shared Pak 3" }, { "4", "Shared Pak 4" },
	                  { "5", "Shared Pak 5" }, { "6", "Shared Pak 6" }, { "7", "Shared Pak 7" }, { "8", "Shared Pak 8" }, { NULL, NULL } }, "game" },
	{ "arq_n64_pak2", "Player 2 Pak", NULL,
	  "What is in controller 2's slot. Transfer Pak (on Restart): the Game Boy ROM in system/arqN64/TransferPak2.",
	  NULL, "media", { { "memory", "Controller Pak" }, { "rumble", "Rumble Pak" }, { "transfer", "Transfer Pak" }, { "none", "None" }, { NULL, NULL } }, "memory" },
	{ "arq_n64_pak2_card", "Player 2 Controller Pak", NULL,
	  "This Game's saves notes with the game; a Shared Pak is the same in every game, like a real one.",
	  NULL, "media", { { "game", "This Game's" }, { "1", "Shared Pak 1" }, { "2", "Shared Pak 2" }, { "3", "Shared Pak 3" }, { "4", "Shared Pak 4" },
	                  { "5", "Shared Pak 5" }, { "6", "Shared Pak 6" }, { "7", "Shared Pak 7" }, { "8", "Shared Pak 8" }, { NULL, NULL } }, "game" },
	{ "arq_n64_pak3", "Player 3 Pak", NULL,
	  "What is in controller 3's slot. Transfer Pak (on Restart): the Game Boy ROM in system/arqN64/TransferPak3.",
	  NULL, "media", { { "memory", "Controller Pak" }, { "rumble", "Rumble Pak" }, { "transfer", "Transfer Pak" }, { "none", "None" }, { NULL, NULL } }, "memory" },
	{ "arq_n64_pak3_card", "Player 3 Controller Pak", NULL,
	  "This Game's saves notes with the game; a Shared Pak is the same in every game, like a real one.",
	  NULL, "media", { { "game", "This Game's" }, { "1", "Shared Pak 1" }, { "2", "Shared Pak 2" }, { "3", "Shared Pak 3" }, { "4", "Shared Pak 4" },
	                  { "5", "Shared Pak 5" }, { "6", "Shared Pak 6" }, { "7", "Shared Pak 7" }, { "8", "Shared Pak 8" }, { NULL, NULL } }, "game" },
	{ "arq_n64_pak4", "Player 4 Pak", NULL,
	  "What is in controller 4's slot. Transfer Pak (on Restart): the Game Boy ROM in system/arqN64/TransferPak4.",
	  NULL, "media", { { "memory", "Controller Pak" }, { "rumble", "Rumble Pak" }, { "transfer", "Transfer Pak" }, { "none", "None" }, { NULL, NULL } }, "memory" },
	{ "arq_n64_pak4_card", "Player 4 Controller Pak", NULL,
	  "This Game's saves notes with the game; a Shared Pak is the same in every game, like a real one.",
	  NULL, "media", { { "game", "This Game's" }, { "1", "Shared Pak 1" }, { "2", "Shared Pak 2" }, { "3", "Shared Pak 3" }, { "4", "Shared Pak 4" },
	                  { "5", "Shared Pak 5" }, { "6", "Shared Pak 6" }, { "7", "Shared Pak 7" }, { "8", "Shared Pak 8" }, { NULL, NULL } }, "game" },
	{ "arq_n64_pak_manager", "Controller Pak Manager", NULL,
	  "Open pauses the game to copy, delete, export, import and format the paks' notes. B closes it.",
	  NULL, "media", { { "closed", "Closed" }, { "open", "Open" }, { NULL, NULL } }, "closed" },
	{ "arq_n64_cheat_game", "Game on Top", NULL,
	  "The game plugged in on top of the cheat cartridge (a GameShark or Action Replay), from the games beside it, those played last first. Takes effect when the game restarts.",
	  NULL, "media", { { "none", "None" }, { NULL, NULL } }, "none" },
	{ "arq_n64_cheat_button", "Cheat Cartridge Button", NULL,
	  "The controller button that presses the cheat cartridge's own button.",
	  NULL, "media", { { "r3", "R3" }, { "l3", "L3" }, { "disabled", "Off" }, { NULL, NULL } }, "r3" },
	{ "arq_n64_gfx_rsp", "Graphics Microcode", NULL,
	  "Library: the core's own copy of the graphics code, fast. Game's Own: the game's code on the RSP, exact but slower.",
	  NULL, "advanced", { { "library", "Library" }, { "rsp", "Game's Own" }, { NULL, NULL } }, "library" },
	{ "arq_n64_hle_timing", "Graphics Task Timing", NULL,
	  "With Library graphics. Short: graphics tasks finish sooner; some games then draw more frames than on a console.",
	  NULL, "advanced", { { "console", "Console" }, { "short", "Short" }, { NULL, NULL } }, "console" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};

static struct retro_core_options_v2 coreOptions = { optionCategories, optionDefinitions };

static void logMessage(enum retro_log_level level, const char* message) {
	if (logPrintf) {
		logPrintf(level, "[arqN64] %s\n", message);
	}
}

static const char* accuracy(void) {
	const char* value = optionValue(environment, "arq_n64_accuracy");
	return value && (!strcmp(value, "fle") || !strcmp(value, "mle") || !strcmp(value, "lle")) ? value : "hle";
}

// HLE, or FLE built on it.
static bool highLevel(void) {
	return !strcmp(accuracy(), "hle") || !strcmp(accuracy(), "fle");
}

// Whether the GPU renderer draws with Vulkan, on the frontend's Vulkan device.
static bool vulkanContext;
// Whether Renderer was Vulkan as the game loaded, and the notice that a switch waits for the game to be
// opened again given.
static bool loadedVulkan, rendererTold;

// The renderer the option picks. It's GL for a value saved before Auto was removed, and for Vulkan,
// which runs the same GPU renderer on the frontend's Vulkan device.
static const char* renderer(void) {
	const char* value = optionValue(environment, "arq_n64_renderer");
	// The fast renderer where the driver draws the GPU one's pictures wrong.
	if (value && !strcmp(value, "gpu") && rdpGpuWrong()) {
		return "gl";
	}
	if (value && (!strcmp(value, "gpu") || !strcmp(value, "cpu"))) {
		return value;
	}
	return "gl";
}

// Whether Renderer asks for Vulkan. In the app the Video Driver decides that, and a Vulkan choice saved
// before is put back as the fast renderer it always was there.
static bool vulkanChosen(void) {
#ifdef ARQ_N64_STANDALONE
	if (optionIs(environment, "arq_n64_renderer", "vulkan")) {
		struct retro_variable fast = { "arq_n64_renderer", "gl" };
		environment(RETRO_ENVIRONMENT_SET_VARIABLE, &fast);
		optionsForget();
	}
	return false;
#else
	return optionIs(environment, "arq_n64_renderer", "vulkan");
#endif
}

// The GPU renderers by the option, in the frontend's GL context if it has one, else in the core's own
// (beside a Vulkan frontend, say). With the renderer threads, the VI's filters use the GL context.
static void chooseRenderer(void) {
	hwWanted = strcmp(renderer(), "cpu") != 0 && (contextGiven || ownContext);
	viInContext = contextGiven && !vulkanContext && strcmp(renderer(), "cpu") == 0;
}

static const char* overclock(void) {
	const char* value = optionValue(environment, "arq_n64_overclock");
	return value ? value : "1";
}

// Hides the options that do nothing with the others' values. The frontend calls it when an option
// changes; returns whether that changed which are shown.
static bool showOptions(void) {
	static bool shownSet, shown[32];
	// The values as the menu has them now, not as read at the last frame (the game doesn't run while
	// the menu is open).
	optionsForget();
	bool const hle = highLevel(), gl = !strcmp(renderer(), "gl"), gpu = !strcmp(renderer(), "gpu");
	bool const custom = optionIs(environment, "arq_n64_crop_overscan", "custom");
	struct {
		const char* key;
		bool shown;
	} const options[] = {
		{ "arq_n64_resolution", gl || gpu },
		{ "arq_n64_gl_scaling", gl },
		{ "arq_n64_crop_top", custom },
		{ "arq_n64_crop_bottom", custom },
		{ "arq_n64_crop_left", custom },
		{ "arq_n64_crop_right", custom },
		{ "arq_n64_gl_fb_effects", gl },
		{ "arq_n64_gl_decal_depth", gl },
		{ "arq_n64_gl_filter", gl },
		{ "arq_n64_gl_precompile", gl },
		{ "arq_n64_gl_shaders", gl },
		{ "arq_n64_gl_msaa", gl },
		{ "arq_n64_gl_seal", gl },
		{ "arq_n64_gl_coverage", gl },
		{ "arq_n64_vi_filters", !gl },
		{ "arq_n64_gfx_rsp", true },
		{ "arq_n64_hle_timing", !optionIs(environment, "arq_n64_gfx_rsp", "rsp") },
		{ "arq_n64_rsp_thread", hle },
		{ "arq_n64_rdp_threads", !strcmp(renderer(), "cpu") },
		{ "arq_n64_pak1_card", optionIs(environment, "arq_n64_pak1", "memory") || !optionValue(environment, "arq_n64_pak1") },
		{ "arq_n64_pak2_card", optionIs(environment, "arq_n64_pak2", "memory") || !optionValue(environment, "arq_n64_pak2") },
		{ "arq_n64_pak3_card", optionIs(environment, "arq_n64_pak3", "memory") || !optionValue(environment, "arq_n64_pak3") },
		{ "arq_n64_pak4_card", optionIs(environment, "arq_n64_pak4", "memory") || !optionValue(environment, "arq_n64_pak4") },
		{ "arq_n64_cheat_game", cheatCart },
		{ "arq_n64_cheat_button", cheatCart },
	};
	bool changed = false;
	for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); ++i) {
		if (!shownSet || shown[i] != options[i].shown) {
			shown[i] = options[i].shown;
			struct retro_core_option_display display = { options[i].key, options[i].shown };
			environment(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_DISPLAY, &display);
			changed = true;
		}
	}
	shownSet = true;
	return changed;
}

// The GL renderer's scale: the option's, or with Auto the most times a 320x240 picture fits the
// connected display (from DRM's modes), up to 8.
static int glScale(void) {
	const char* value = optionValue(environment, "arq_n64_resolution");
	if (value && *value >= '1' && *value <= '8') {
		return *value - '0';
	}
	static int display;
	if (!display) {
		display = 1;
#ifndef __ANDROID__
		// Android's apps can't read DRM's state (and its glob comes only with API 28).
		glob_t found;
		if (glob("/sys/class/drm/card*-*/status", 0, NULL, &found) == 0) {
			for (size_t i = 0; i < found.gl_pathc; ++i) {
				char path[512], line[64] = "";
				FILE* f = fopen(found.gl_pathv[i], "r");
				bool connected = f && fgets(line, sizeof(line), f) && !strncmp(line, "connected", 9);
				if (f) {
					fclose(f);
				}
				snprintf(path, sizeof(path), "%.*smodes", (int) (strlen(found.gl_pathv[i]) - 6), found.gl_pathv[i]);
				f = connected ? fopen(path, "r") : NULL;
				int w = 0, h = 0;
				if (f && fscanf(f, "%dx%d", &w, &h) == 2) {
					int k = w / 320 < h / 240 ? w / 320 : h / 240;
					display = k > display ? k : display;
				}
				if (f) {
					fclose(f);
				}
			}
			globfree(&found);
		}
#endif
		display = display > 8 ? 8 : display;
	}
	return display;
}

// The Expansion Pak's setting the game booted with, and whether the machine is being made again for
// other options (applyOptions), when it keeps it.
static char madeExpansion[16];
static bool expansionTold, rebuilding;
// Auto fits the Expansion Pak for a cheat that uses its memory, on as the game starts. started: the game
// has run or a state was loaded, so it would take a restart.
static bool cheatPak, cheatPakTold, started;
// The state's size, the largest this session has had: a Restart with the Expansion Pak changed
// makes it larger or smaller, and smaller states fit.
static size_t stateSize;

// N64_EXPANSION by the option: 0 off, 1 on, auto by the cartridge (pifBoot).
static const char* expansionSetting(void) {
	return optionIs(environment, "arq_n64_expansion", "disabled") ? "0" : optionIs(environment, "arq_n64_expansion", "enabled") ? "1" : "auto";
}

// The emulator's settings, from the core's options; the recompilers are always on.
static const char* settings(const char* name) {
	static char threads[4], scale[2];
	if (!strcmp(name, "N64_ACCURACY")) {
		return accuracy();
	}
	if (!strcmp(name, "N64_EXPANSION")) {
		// A machine made again for other options keeps the memory the game booted with.
		const char* const expansion = rebuilding ? madeExpansion : expansionSetting();
		return cheatPak && !strcmp(expansion, "auto") ? "1" : expansion;
	}
	if (!strcmp(name, "N64_OVERCLOCK")) {
		return overclock();
	}
	if (!strcmp(name, "N64_GPU_SCALE")) {
		// GPU: Native unless a resolution is chosen (Auto keeps it exact).
		const char* value = optionValue(environment, "arq_n64_resolution");
		scale[0] = !strcmp(renderer(), "gpu") && value && *value >= '1' && *value <= '8' ? *value : '1';
		return scale;
	}
	if (!strcmp(name, "N64_GL_SCALE")) {
		scale[0] = (char) ('0' + glScale());
		return scale;
	}
	if (!strcmp(name, "N64_GL_SCALING")) {
		// Auto's scale fits the display counting from 320x240.
		return optionIs(environment, "arq_n64_gl_scaling", "internal") && !optionIs(environment, "arq_n64_resolution", "auto") ? "internal" : "fixed";
	}
	// Compiled GPU programs: in the arq app's cache folder, elsewhere system/arqN64/cache.
	if (!strcmp(name, "N64_SHADER_CACHE")) {
		return arqCacheDirectory(environment, "arqN64");
	}
	if (!strcmp(name, "N64_SLICE")) {
		// How far the CPU runs ahead of the RSP: the further, the faster and the looser.
		return highLevel() ? "8192" : !strcmp(accuracy(), "mle") ? "4096" : "1024";
	}
	if (!strcmp(name, "N64_JIT") || !strcmp(name, "N64_RSPJIT")) {
		return "1";
	}
	// On the frontend's Vulkan device, run the GPU renderer or the GPU RDP, whichever the option picks.
	if ((!strcmp(name, "N64_RDP_GL") || !strcmp(name, "N64_RDP_GPU")) && vulkanContext) {
		return hwWanted && !strcmp(renderer(), strcmp(name, "N64_RDP_GL") ? "gpu" : "gl") ? "vk" : "0";
	}
	if (!strcmp(name, "N64_RDP_GL") || !strcmp(name, "N64_RDP_GPU")) {
		return hwWanted && !strcmp(renderer(), strcmp(name, "N64_RDP_GL") ? "gpu" : "gl") ? "1" : "0";
	}
	// The GPU RDP's pictures stay on the GPU (the VI in its context); beside the renderer threads the
	// VI runs in the frontend's context.
	if (!strcmp(name, "N64_VI_GPU")) {
		return (hwWanted && !strcmp(renderer(), "gpu")) || viInContext ? "1" : "0";
	}
	if (!strcmp(name, "N64_GFX_RSP")) {
		return optionIs(environment, "arq_n64_gfx_rsp", "rsp") ? "1" : "0";
	}
	if (!strcmp(name, "N64_HLE_TIMING")) {
		return optionIs(environment, "arq_n64_hle_timing", "short") ? "short" : "console";
	}
	if (!strcmp(name, "N64_RSP_THREAD")) {
		return optionIs(environment, "arq_n64_rsp_thread", "enabled") ? "1" : "0";
	}
	if (!strcmp(name, "N64_GL_FB_EFFECTS")) {
		return optionIs(environment, "arq_n64_gl_fb_effects", "fast") ? "fast" : "exact";
	}
	if (!strcmp(name, "N64_GL_DEPTH_BACK")) {
		return optionIs(environment, "arq_n64_gl_decal_depth", "disabled") ? "0" : optionIs(environment, "arq_n64_gl_decal_depth", "exact") ? "1" : "fast";
	}
	if (!strcmp(name, "N64_GL_MSAA")) {
		const char* v = optionValue(environment, "arq_n64_gl_msaa");
		return v && strcmp(v, "off") ? v : "0";
	}
	if (!strcmp(name, "N64_WIDESCREEN")) {
		const char* v = optionValue(environment, "arq_n64_widescreen");
		return v && strcmp(v, "disabled") ? v : "0";
	}
	if (!strcmp(name, "N64_GL_FILTER")) {
		const char* v = optionValue(environment, "arq_n64_gl_filter");
		return v ? v : "console";
	}
	// Empty for Auto, which leaves it to the renderer (its choice at Native).
	if (!strcmp(name, "N64_GL_COVERAGE")) {
		return optionIs(environment, "arq_n64_gl_coverage", "enabled") ? "1" : optionIs(environment, "arq_n64_gl_coverage", "disabled") ? "0" : "";
	}
	if (!strcmp(name, "N64_GL_SEAL")) {
		return optionIs(environment, "arq_n64_gl_seal", "enabled") ? "1" : "0";
	}
	if (!strcmp(name, "N64_GL_SHADERS")) {
		return optionIs(environment, "arq_n64_gl_shaders", "fast") ? "fast" : "accurate";
	}
	if (!strcmp(name, "N64_GL_PRECOMPILE")) {
		return optionIs(environment, "arq_n64_gl_precompile", "enabled") ? "2" : "0";
	}
	if (!strcmp(name, "N64_FRAMESKIP")) {
		return optionIs(environment, "arq_n64_frameskip", "auto") ? "2" : optionIs(environment, "arq_n64_frameskip", "enabled") ? "1" : "0";
	}
	if (!strcmp(name, "N64_RDP_THREADS")) {
		const char* value = optionValue(environment, "arq_n64_rdp_threads");
		if (value && strcmp(value, "auto")) {
			return value;
		}
		long cores = sysconf(_SC_NPROCESSORS_ONLN);
		snprintf(threads, sizeof(threads), "%ld", cores > 4 ? 3 : cores > 1 ? cores - 1 : 0);
		return threads;
	}
	return NULL;
}

void retro_set_environment(retro_environment_t callback) {
	environment = callback;
	struct retro_log_callback logging;
	if (callback(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &logging)) {
		logPrintf = logging.log;
	}
	if (optionsGive(callback, &coreOptions)) {
		struct retro_core_options_update_display_callback display = { showOptions };
		callback(RETRO_ENVIRONMENT_SET_CORE_OPTIONS_UPDATE_DISPLAY_CALLBACK, &display);
		showOptions();
	}
}

void retro_set_video_refresh(retro_video_refresh_t callback) {
	videoRefresh = callback;
}

void retro_set_audio_sample(retro_audio_sample_t callback) {
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t callback) {
	audioBatch = callback;
}

void retro_set_input_poll(retro_input_poll_t callback) {
	inputPoll = callback;
}

void retro_set_input_state(retro_input_state_t callback) {
	inputState = callback;
}

unsigned retro_api_version(void) {
	return RETRO_API_VERSION;
}

void retro_get_system_info(struct retro_system_info* info) {
	*info = (struct retro_system_info) { "arqN64", "1.13", "n64|z64|v64|ndd", false, false };
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	// The GL renderer's pictures are up to its scale times the largest.
	maxScale = (unsigned) glScale();
	info->geometry = (struct retro_game_geometry) { (unsigned) pictureWidth, (unsigned) pictureHeight, 640 * maxScale, 480 * maxScale, pictureAspect };
	info->timing = (struct retro_system_timing) { pal ? 50.0 : 60.0, OUT_RATE };
}

void retro_init(void) {
}

void retro_deinit(void) {
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	if (port < 4) {
		devices[port] = device;
	}
}

// Bytes in 32-bit words of the other byte order (the save file's SRAM and flash, achievement memory).
static void swapWords(uint8_t* to, const uint8_t* from, size_t size) {
	for (size_t i = 0; i < size; i += 4) {
		uint32_t w;
		memcpy(&w, from + i, 4);
		w = __builtin_bswap32(w);
		memcpy(to + i, &w, 4);
	}
}

static void saveExport(void) {
	memcpy(saveMemory, machine->eeprom, sizeof(machine->eeprom));
	paksExport(machine, saveMemory + FILE_PAKS);
	swapWords(saveMemory + FILE_SRAM, machine->sram, sizeof(machine->sram));
	swapWords(saveMemory + FILE_FLASH, machine->flash, sizeof(machine->flash));
}

static void saveImport(void) {
	memcpy(machine->eeprom, saveMemory, sizeof(machine->eeprom));
	paksImport(machine, saveMemory + FILE_PAKS);
	swapWords(machine->sram, saveMemory + FILE_SRAM, sizeof(machine->sram));
	swapWords(machine->flash, saveMemory + FILE_FLASH, sizeof(machine->flash));
}

static uint8_t* readFile(const char* path, size_t* size) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long length = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t* data = length > 0 ? malloc((size_t) length) : NULL;
	if (data && fread(data, 1, (size_t) length, f) != (size_t) length) {
		free(data);
		data = NULL;
	}
	fclose(f);
	*size = data ? (size_t) length : 0;
	return data;
}

// A machine running the game loaded, from power-on.
// Each controller's options. optionValue keeps the names it's given and tells them apart by where they are, so
// they aren't put together in a buffer.
static const char* const pakKeys[4] = { "arq_n64_pak1", "arq_n64_pak2", "arq_n64_pak3", "arq_n64_pak4" };
static const char* const cardKeys[4] = { "arq_n64_pak1_card", "arq_n64_pak2_card", "arq_n64_pak3_card", "arq_n64_pak4_card" };

// The Game Boy cartridges in Transfer Paks: the first .gb or .gbc in system/arqN64/TransferPak<port>,
// and its save RAM as the .sav of the same name there.
static char gbSavePath[4][4096];

static void transferPaksLoad(struct N64* n) {
	const char* system = NULL;
	if (!environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system) || !system) {
		return;
	}
	for (int port = 0; port < 4; ++port) {
		char dir[4096];
		gbSavePath[port][0] = 0;
		if (!optionIs(environment, pakKeys[port], "transfer")) {
			continue;
		}
		snprintf(dir, sizeof(dir), "%s/arqN64/TransferPak%d", system, port + 1);
		DIR* d = opendir(dir);
		struct dirent* e;
		while (d && (e = readdir(d))) {
			size_t len = strlen(e->d_name);
			if ((len > 3 && !strcasecmp(e->d_name + len - 3, ".gb")) || (len > 4 && !strcasecmp(e->d_name + len - 4, ".gbc"))) {
				char path[4096];
				int const stem = (int) (strrchr(e->d_name, '.') - e->d_name);
				if (snprintf(path, sizeof(path), "%s/%s", dir, e->d_name) >= (int) sizeof(path) ||
				    snprintf(gbSavePath[port], sizeof(gbSavePath[port]), "%s/%.*s.sav", dir, stem, e->d_name) >= (int) sizeof(gbSavePath[port])) {
					gbSavePath[port][0] = 0;
					break;
				}
				size_t size;
				uint8_t* rom = readFile(path, &size);
				if (!rom || !gbCartLoad(&n->tpak[port].cart, rom, size)) {
					gbSavePath[port][0] = 0;
				} else {
					uint8_t* sav = readFile(gbSavePath[port], &size);
					if (sav) {
						memcpy(n->tpak[port].cart.ram, sav, size < n->tpak[port].cart.ramSize ? size : n->tpak[port].cart.ramSize);
					}
					free(sav);
				}
				free(rom);
				break;
			}
		}
		if (d) {
			closedir(d);
		}
	}
}

static void transferPaksSave(void) {
	for (int port = 0; machine && port < 4; ++port) {
		struct GbCart* c = &machine->tpak[port].cart;
		if (!c->ramDirty || !gbSavePath[port][0]) {
			continue;
		}
		FILE* f = fopen(gbSavePath[port], "wb");
		if (f && fwrite(c->ram, 1, c->ramSize, f) == c->ramSize) {
			c->ramDirty = false;
		}
		if (f) {
			fclose(f);
		}
	}
}

// A 64DD disk's changes, beside the save files as <disk name>.ndd.sav.
static char diskSavePath[4096];

static void diskSave(void) {
	size_t size;
	uint8_t* changes = disk && machine && !machine->dd.diskSaved ? ddChanges(machine, &size) : NULL;
	if (!changes) {
		return;
	}
	FILE* f = fopen(diskSavePath, "wb");
	if (f && fwrite(changes, 1, size, f) == size) {
		machine->dd.diskSaved = true;
	}
	if (f) {
		fclose(f);
	}
	free(changes);
}

// Sends gfx's messages to the frontend's log.
static void gfxLogged(void* user, const char* message) {
	(void) user;
	logMessage(RETRO_LOG_INFO, message);
}

// The GPU renderer's device (gfx-host.h). With Renderer Vulkan it's the core's device on the frontend's,
// lent to the renderer. Otherwise it's gfx's GL on the context gles gives. That context is the
// frontend's, the core's own standing in for a Vulkan frontend's, or the core's own beside a frontend
// that gave none, made current while the core runs.
static struct Gles* rendererGles;

static void* rendererProc(const char* name) {
	return glesProc(rendererGles, name);
}

static GfxDevice* rendererMake(void* user, char* error, size_t errorSize) {
	(void) user;
	if (vulkanContext) {
		if (!vulkanDevice) {
			snprintf(error, errorSize, "no Vulkan device from the frontend");
		}
		return vulkanDevice;
	}
	if (!(rendererGles = glesCreateContext(error, errorSize))) {
		return NULL;
	}
	glesUse(rendererGles);
	GfxDevice* d = gfxGlCreate(&(struct GfxGlOptions) { .getProcAddress = rendererProc, .log = gfxLogged, .cacheDirectory = glesCacheDirectory() }, error,
	                           errorSize);
	if (!d) {
		glesDestroy(rendererGles);
		rendererGles = NULL;
	}
	return d;
}

static void rendererDrop(void* user, GfxDevice* device) {
	(void) user;
	if (device == vulkanDevice) {
		return;
	}
	gfxDestroy(device);
	glesDestroy(rendererGles);
	rendererGles = NULL;
}

static void rendererUse(void* user, GfxDevice* device) {
	(void) user, (void) device;
	if (rendererGles) {
		glesUse(rendererGles);
	}
}

static struct N64* startMachine(void) {
	struct N64* n = n64Create();
	if (!n) {
		return NULL;
	}
	n->settings = settings;
	n->glrHost = (struct GfxHost) { rendererMake, rendererDrop, rendererUse, NULL, NULL };
	// A cheat cartridge goes in first, with its flash as last kept, the game on top of it (none: an
	// empty cartridge).
	static uint8_t empty[0x1000];
	if (cheatCart && cheatRom && cheatCartLoad(n, cheatRom, cheatRomSize)) {
		if (cheatFlashReady) {
			memcpy(n->cheat.flash, cheatFlash, CHEAT_FLASH_SIZE);
		} else {
			memcpy(cheatFlash, n->cheat.flash, CHEAT_FLASH_SIZE);
			cheatFlashReady = true;
		}
	}
	const uint8_t* const rom = cheatCart && !game ? empty : game;
	size_t const romSize = cheatCart && !game ? sizeof(empty) : gameSize;
	if (disk ? !n64LoadDisk(n, ipl, iplSize, game, gameSize) : !n64LoadRom(n, rom, romSize)) {
		n64Destroy(n);
		return NULL;
	}
	n->audio = captured;
	n->audioCapacity = CAPTURE_SAMPLES;
	size_t size;
	uint8_t* changes = disk && diskSavePath[0] ? readFile(diskSavePath, &size) : NULL;
	if (changes && !ddApplyChanges(n, changes, size)) {
		logMessage(RETRO_LOG_WARN, "the disk's saved changes don't fit this disk");
	}
	free(changes);
	transferPaksLoad(n);
	return n;
}

enum {
	GL_TEXTURE_2D = 0x0DE1, GL_RGBA = 0x1908, GL_RGBA8 = 0x8058, GL_UNSIGNED_BYTE = 0x1401, GL_READ_FRAMEBUFFER = 0x8CA8,
	GL_DRAW_FRAMEBUFFER = 0x8CA9, GL_COLOR_ATTACHMENT0 = 0x8CE0, GL_COLOR_BUFFER_BIT = 0x4000, GL_NEAREST = 0x2600,
	GL_SCISSOR_TEST = 0x0C11, GL_PIXEL_UNPACK_BUFFER = 0x88EC, GL_PIXEL_BUFFER_BARRIER_BIT = 0x80,
};

static void* hwProc(const char* name) {
	return (void*) hw.get_proc_address(name);
}

// The picture's texture, and the functions that put it in the frontend's framebuffer.
static void glReady(void* (*getProc)(const char* name)) {
	void** fns = (void**) &gl;
	static const char* const names[] = { "glGenTextures", "glDeleteTextures", "glBindTexture", "glTexImage2D", "glTexSubImage2D", "glGenFramebuffers",
		                                   "glDeleteFramebuffers", "glBindFramebuffer", "glFramebufferTexture2D", "glBlitFramebuffer", "glDisable",
		                                   "glBindBuffer", "glMemoryBarrier" };
	hwReady = true;
	for (size_t i = 0; i < sizeof(names) / sizeof(*names); ++i) {
		fns[i] = getProc(names[i]);
		hwReady &= fns[i] != NULL;
	}
	if (!hwReady) {
		logMessage(RETRO_LOG_ERROR, "the frontend's GL context lacks functions the core needs");
		return;
	}
	gl.GenTextures(1, &presentTexture);
	gl.BindTexture(GL_TEXTURE_2D, presentTexture);
	gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 640, 480, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	presentWidth = 640, presentHeight = 480;
	gl.GenFramebuffers(1, &presentFramebuffer);
	gl.BindFramebuffer(GL_READ_FRAMEBUFFER, presentFramebuffer);
	gl.FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, presentTexture, 0);
	gl.GenFramebuffers(1, &pictureFramebuffer);
}

// The frontend made the context (again): the renderer starts in it, and the picture's texture.
static void hwReset(void) {
	glesFrontend(hwProc);
	glReady(hwProc);
	// Start compiling the renderer's programs while the game boots, not at its first picture.
	if (machine && hwReady) {
		n64GpuBack(machine);
		rdpStartRenderers(machine);
	}
}

static void hwDestroy(void) {
	if (hwReady) {
		gl.DeleteFramebuffers(1, &presentFramebuffer);
		gl.DeleteFramebuffers(1, &pictureFramebuffer);
		gl.DeleteTextures(1, &presentTexture);
	}
	hwReady = false;
}

// The frontend's Vulkan device, for Renderer Vulkan. gfx's Vulkan runs on it as the GPU renderer's
// device (vulkanDevice), and pictures are handed over with set_image (gfxVkShow).
static const struct retro_hw_render_interface_vulkan* vulkan;
// The CPU's picture on the GPU, on its way to the frontend's image.
static GfxTexture* cpuPicture;
static int cpuPictureWidth, cpuPictureHeight;

static void vulkanReset(void) {
	hwReady = false;
	if (!environment(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE, (void*) &vulkan) || !vulkan ||
	    vulkan->interface_type != RETRO_HW_RENDER_INTERFACE_VULKAN || vulkan->interface_version != RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION) {
		logMessage(RETRO_LOG_ERROR, "the frontend's Vulkan interface is missing or of another version");
		vulkan = NULL;
		return;
	}
	char error[256] = "";
	vulkanDevice = gfxVkCreateLibretro(vulkan, &(struct GfxVkOptions) { .cacheDirectory = glesCacheDirectory(), .log = gfxLogged }, error, sizeof(error));
	if (!vulkanDevice) {
		logMessage(RETRO_LOG_ERROR, error);
		return;
	}
	hwReady = true;
	if (machine) {
		n64GpuBack(machine);
		rdpStartRenderers(machine);
	}
}

// The device goes: the renderer's pictures back to RDRAM, the renderer gone (made again on the next
// device, from RDRAM).
static void vulkanDestroy(void) {
	if (machine && machine->glr) {
		glrSync(machine);
		glrDestroy(machine->glr);
		machine->glr = NULL;
	}
	// Bring back the GPU RDP's and the VI's work too.
	if (machine) {
		n64GpuRelease(machine);
	}
	hwReady = false;
	if (vulkanDevice) {
		gfxDestroyTexture(vulkanDevice, cpuPicture);
		cpuPicture = NULL, cpuPictureWidth = cpuPictureHeight = 0;
		gfxDestroy(vulkanDevice);
		vulkanDevice = NULL;
	}
	vulkan = NULL;
}

// Asks for a Vulkan context for the GPU renderer or the GPU RDP, when the option asks for it or the
// frontend draws with Vulkan. If the frontend lets the core say, its device is made with what gfx draws
// better with.
static bool askVulkanContext(void) {
	unsigned preferred = RETRO_HW_CONTEXT_NONE;
	environment(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
	if (!strcmp(renderer(), "cpu") || (!vulkanChosen() && preferred != RETRO_HW_CONTEXT_VULKAN)) {
		return false;
	}
	hw = (struct retro_hw_render_callback) { 0 };
	hw.context_type = RETRO_HW_CONTEXT_VULKAN;
	hw.version_major = VK_API_VERSION_1_0;
	hw.context_reset = vulkanReset;
	hw.context_destroy = vulkanDestroy;
	if (!environment(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		hw.context_type = RETRO_HW_CONTEXT_NONE;
		return false;
	}
	struct retro_hw_render_context_negotiation_interface support = { RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN, 0 };
	if (environment(RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT, &support) && support.interface_version >= 2) {
		static const VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "arqN64", 1, "arqN64", 1, VK_API_VERSION_1_1 };
		environment(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE, (void*) gfxVkNegotiation(&app));
	}
	return true;
}

// Sends a rectangle (x, y, width, height) of a texture on vulkanDevice to the frontend at w by h. It's
// copied into the frontend's image, which is then handed over. Without an image, the frontend shows the
// last frame again.
static void showVulkan(GfxTexture* from, const int rect[4], int w, int h) {
	GfxTexture* image = vulkanDevice ? gfxVkPicture(vulkanDevice, w, h, GFX_FORMAT_RGBA8) : NULL;
	if (image) {
		gfxBlitTexture(vulkanDevice, image, (const int[4]) { 0, 0, w, h }, from, rect, GFX_NEAREST);
		gfxVkShow(vulkanDevice, image);
		// That ended the renderer's pass, since it's on the same device.
		glrForget(machine);
	}
	videoRefresh(image ? RETRO_HW_FRAME_BUFFER_VALID : NULL, (unsigned) w, (unsigned) h, 0);
}

// The GPU renderer in the frontend's context when it draws with GL: a context of the same kind,
// version 3.1 for GLES and 4.3 for a core profile (both run the renderer's GLSL ES shaders); a
// compatibility profile is asked for without a version.
static bool askHardwareContext(void) {
	unsigned preferred = RETRO_HW_CONTEXT_NONE;
	if (!environment(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred)) {
		return false;
	}
	bool es = preferred == RETRO_HW_CONTEXT_OPENGLES2 || preferred == RETRO_HW_CONTEXT_OPENGLES3 || preferred == RETRO_HW_CONTEXT_OPENGLES_VERSION;
	if (!es && preferred != RETRO_HW_CONTEXT_OPENGL && preferred != RETRO_HW_CONTEXT_OPENGL_CORE) {
		return false;
	}
	hw = (struct retro_hw_render_callback) { 0 };
	hw.context_type = es ? RETRO_HW_CONTEXT_OPENGLES_VERSION : preferred;
	hw.version_major = es ? 3 : preferred == RETRO_HW_CONTEXT_OPENGL_CORE ? 4 : 0;
	hw.version_minor = es ? 1 : preferred == RETRO_HW_CONTEXT_OPENGL_CORE ? 3 : 0;
	hw.context_reset = hwReset;
	hw.context_destroy = hwDestroy;
	hw.bottom_left_origin = true;
	if (!environment(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
		// A frontend built for GLES can still say it prefers OpenGL (RetroArch's gl driver on ROCKNIX).
		if (es) {
			return false;
		}
		hw.context_type = RETRO_HW_CONTEXT_OPENGLES_VERSION;
		hw.version_major = 3;
		hw.version_minor = 1;
		if (!environment(RETRO_ENVIRONMENT_SET_HW_RENDER, &hw)) {
			return false;
		}
	}
	environment(RETRO_ENVIRONMENT_SET_HW_SHARED_CONTEXT, NULL);
	return true;
}

static void setGeometry(int width, int height);

// The columns and rows hidden at each edge of a picture made at k times its size (Crop Overscan).
struct Crop {
	int left, top, right, bottom;
};

// The pixels hidden at each side of a picture made at k times its size (Crop Overscan): a thirtieth
// of the picture each side, or each side's own amount with Custom.
static struct Crop overscan(int width, int height, int k) {
	if (optionIs(environment, "arq_n64_crop_overscan", "disabled")) {
		return (struct Crop) { 0, 0, 0, 0 };
	}
	if (!optionIs(environment, "arq_n64_crop_overscan", "custom")) {
		int const x = width / k / 30 * k, y = height / k / 30 * k;
		return (struct Crop) { x, y, x, y };
	}
	static const char* const keys[4] = { "arq_n64_crop_left", "arq_n64_crop_top", "arq_n64_crop_right", "arq_n64_crop_bottom" };
	int side[4];
	for (int i = 0; i < 4; ++i) {
		const char* v = optionValue(environment, keys[i]);
		side[i] = (v ? atoi(v) : 8) * k;
	}
	// At least a pixel of the picture stays.
	side[2] = side[0] + side[2] >= width ? 0 : side[2], side[0] = side[0] >= width ? 0 : side[0];
	side[3] = side[1] + side[3] >= height ? 0 : side[3], side[1] = side[1] >= height ? 0 : side[1];
	return (struct Crop) { side[0], side[1], side[2], side[3] };
}

// Returns the frontend's GL framebuffer for a picture of width by height. Its rows run bottom first, so
// the picture goes in upside down.
static unsigned frontendFramebuffer(int width, int height, bool* flip) {
	(void) width, (void) height;
	*flip = true;
	return (unsigned) hw.get_current_framebuffer();
}

// Sends out the picture drawn in the frontend's framebuffer.
static void frontendShow(unsigned width, unsigned height) {
	videoRefresh(RETRO_HW_FRAME_BUFFER_VALID, width, height, 0);
}

// The VI's picture into the frontend's framebuffer, upside down for GL: from the GL buffer the GPU
// made it in, else from picture.
static void present(int width, int height) {
	int const k = n64PictureScale(machine);
	struct Crop const c = overscan(width, height, k);
	int const w = width - c.left - c.right, h = height - c.top - c.bottom;
	// With the GL renderer, a picture from RDRAM goes out at its scale too: the frontend's picture
	// keeps its size when a game shows one and then the other.
	int const up = machine->glr && machine->glrScale > k ? machine->glrScale / k : 1;
	setGeometry(w * up, h * up);
	if (vulkanContext) {
		// The GPU RDP doesn't run on Vulkan, so only the CPU's picture gets here.
		if (width > cpuPictureWidth || height > cpuPictureHeight) {
			gfxDestroyTexture(vulkanDevice, cpuPicture);
			cpuPictureWidth = width > cpuPictureWidth ? width : cpuPictureWidth, cpuPictureHeight = height > cpuPictureHeight ? height : cpuPictureHeight;
			cpuPicture = gfxCreateTexture(vulkanDevice, &(struct GfxTextureInfo) { cpuPictureWidth, cpuPictureHeight, GFX_FORMAT_RGBA8, GFX_TEXTURE_SAMPLED, 1 });
		}
		if (!cpuPicture) {
			cpuPictureWidth = cpuPictureHeight = 0;
			videoRefresh(NULL, (unsigned) (w * up), (unsigned) (h * up), 0);
			return;
		}
		for (int i = 0; i < width * height; ++i) {
			uint32_t p = picture[i];
			presentRgba[i] = (p >> 16 & 0xFF) | (p & 0xFF00) | (p & 0xFF) << 16 | 0xFF000000u;
		}
		gfxUploadTexture(vulkanDevice, cpuPicture, 0, 0, width, height, presentRgba, 0);
		showVulkan(cpuPicture, (const int[4]) { c.left, c.top, w, h }, w * up, h * up);
		return;
	}
	bool flip;
	unsigned const target = frontendFramebuffer(w * up, h * up, &flip);
	gl.Disable(GL_SCISSOR_TEST);
	gl.BindTexture(GL_TEXTURE_2D, presentTexture);
	if (width > presentWidth || height > presentHeight) {
		presentWidth = width > presentWidth ? width : presentWidth, presentHeight = height > presentHeight ? height : presentHeight;
		gl.TexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, presentWidth, presentHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	}
	for (int i = 0; i < width * height; ++i) {
		uint32_t p = picture[i];
		presentRgba[i] = (p >> 16 & 0xFF) | (p & 0xFF00) | (p & 0xFF) << 16 | 0xFF000000u;
	}
	gl.TexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, presentRgba);
	gl.BindFramebuffer(GL_READ_FRAMEBUFFER, presentFramebuffer);
	gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, target);
	gl.BlitFramebuffer(c.left, c.top, c.left + w, c.top + h, 0, flip ? h * up : 0, w * up, flip ? 0 : h * up, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glrForget(machine);
	frontendShow((unsigned) (w * up), (unsigned) (h * up));
}

// Copies the GPU VI's picture (width by height at n64PictureScale, from its texture's top left) into the
// frontend's framebuffer (upside down for GL) or image, cropped the way present crops, without the CPU.
static void presentPicture(GfxTexture* picture, int width, int height) {
	int const k = n64PictureScale(machine);
	struct Crop const c = overscan(width, height, k);
	int const w = width - c.left - c.right, h = height - c.top - c.bottom;
	setGeometry(w, h);
	if (vulkanContext) {
		showVulkan(picture, (const int[4]) { c.left, c.top, w, h }, w, h);
		return;
	}
	bool flip;
	unsigned const target = frontendFramebuffer(w, h, &flip);
	gl.Disable(GL_SCISSOR_TEST);
	gl.BindFramebuffer(GL_READ_FRAMEBUFFER, pictureFramebuffer);
	gl.FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gfxGlTexture(picture), 0);
	gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, target);
	gl.BlitFramebuffer(c.left, c.top, c.left + w, c.top + h, 0, flip ? h : 0, w, flip ? 0 : h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	gfxGlForget(n64GpuDevice(machine));
	frontendShow((unsigned) w, (unsigned) h);
}

// Copies the GPU renderer's picture from its texture into the frontend's framebuffer (upside down for
// GL) or image, at the renderer's scale. width and height are already scaled.
static void presentGl(GfxTexture* picture, int x, int y, int width, int height) {
	int const k = machine->glrScale;
	struct Crop c = overscan(width, height, k);
	// Columns left of the framebuffer (a picture starting at the end of the row before) are cropped too
	if (x * k + c.left < 0) {
		c.left = -x * k;
	}
	int const w = width - c.left - c.right, h = height - c.top - c.bottom;
	setGeometry(w, h);
	if (vulkanContext) {
		showVulkan(picture, (const int[4]) { x * k + c.left, y * k + c.top, w, h }, w, h);
		return;
	}
	bool flip;
	unsigned const target = frontendFramebuffer(w, h, &flip);
	gl.Disable(GL_SCISSOR_TEST);
	gl.BindFramebuffer(GL_READ_FRAMEBUFFER, pictureFramebuffer);
	gl.FramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, gfxGlTexture(picture), 0);
	gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, target);
	gl.BlitFramebuffer(x * k + c.left, y * k + c.top, x * k + c.left + w, y * k + c.top + h, 0, flip ? h : 0, w, flip ? 0 : h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	glrForget(machine);
	frontendShow((unsigned) w, (unsigned) h);
}

// A notice on screen for a few seconds.
static void notify(const char* text) {
	struct retro_message_ext ext = { text, 5000, 1, RETRO_LOG_WARN, RETRO_MESSAGE_TARGET_ALL, RETRO_MESSAGE_TYPE_NOTIFICATION, -1 };
	if (!environment(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &ext)) {
		struct retro_message message = { text, 300 };
		environment(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	}
	logMessage(RETRO_LOG_WARN, text);
}

// Frame Skip Auto: whether the frontend's audio buffer is running low (a third full or less), and
// whether a longer buffer has been asked for.
static bool audioBehind, latencySet;

static void audioBufferStatus(bool active, unsigned occupancy, bool underrunLikely) {
	audioBehind = active && (underrunLikely || occupancy <= 33);
}

// Shader Precompile's progress, as a bar where the frontend draws one.
static void showProgress(int done, int total) {
	char text[64];
	int percent = total ? done * 100 / total : 100;
	snprintf(text, sizeof(text), "Compiling shaders: %d%%", percent);
	struct retro_message_ext ext = { text, 1000, 2, RETRO_LOG_INFO, RETRO_MESSAGE_TARGET_OSD, RETRO_MESSAGE_TYPE_PROGRESS, (int8_t) percent };
	if (!environment(RETRO_ENVIRONMENT_SET_MESSAGE_EXT, &ext)) {
		struct retro_message message = { text, 60 };
		environment(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	}
}

// What HLE gave up for this game, said once: a graphics microcode it doesn't know (run on the RSP). Not
// when Graphics Microcode is Game's Own, which runs every one there.
static bool toldRsp, toldGpu;

static void tellFallbacks(void) {
	char text[160];
	if (!toldGpu && rdpGpuWrong() && optionIs(environment, "arq_n64_renderer", "gpu")) {
		notify("This graphics driver draws the GPU renderer's pictures wrong: using the fast one. CPU is exact.");
		toldGpu = true;
	}
	if (!toldRsp && machine->accuracy == ACCURACY_HLE && !machine->gfxRsp && machine->stats.gfxRsp) {
		snprintf(text, sizeof(text), "HLE doesn't know this graphics microcode (%s): it runs on the RSP, slower.", machine->stats.gfxRspUcode);
		notify(text);
		toldRsp = true;
	}
}

// Each port's controls, and what can be plugged in.
static void describeInput(void) {
	static const struct {
		unsigned device, index, id;
		const char* name;
	} controls[] = {
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "A" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "B" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "C-Down" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "C-Left" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Z" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "L" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "R" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "D-Pad Up" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "D-Pad Down" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "D-Pad Left" },
		{ RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "D-Pad Right" },
		{ RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Control Stick X" },
		{ RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Control Stick Y" },
		{ RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X, "C Buttons X" },
		{ RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, "C Buttons Y" },
	};
	// Player 1's buttons that aren't an N64 controller's but that the core reads, named so RetroArch's
	// Controls menu can remap them too: Control Swap Hotkeys, the Pak Manager and the Cheat Cartridge Button.
	static const struct retro_input_descriptor hotkeys[] = {
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Control Swap Hotkey / Pak Import" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Control Swap Hotkey / Cheat Button" },
		{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Control Swap Hotkey / Cheat Button" },
	};
	enum { CONTROLS = sizeof(controls) / sizeof(*controls), HOTKEYS = sizeof(hotkeys) / sizeof(*hotkeys) };
	static struct retro_input_descriptor descriptors[4 * CONTROLS + HOTKEYS + 1];
	for (unsigned port = 0; port < 4; ++port) {
		for (unsigned i = 0; i < CONTROLS; ++i) {
			descriptors[port * CONTROLS + i] = (struct retro_input_descriptor) { port, controls[i].device, controls[i].index, controls[i].id, controls[i].name };
		}
	}
	for (unsigned i = 0; i < HOTKEYS; ++i) {
		descriptors[4 * CONTROLS + i] = hotkeys[i];
	}
	environment(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, descriptors);
	static const struct retro_controller_description types[] = {
		{ "Controller", RETRO_DEVICE_JOYPAD },
		{ "N64 Mouse", RETRO_DEVICE_MOUSE },
		{ "None", RETRO_DEVICE_NONE },
	};
	static const struct retro_controller_info ports[] = {
		{ types, 3 }, { types, 3 }, { types, 3 }, { types, 3 }, { NULL, 0 },
	};
	environment(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, (void*) ports);
}

static void rememberSettings(bool booted);

// Game on Top's choices: None, then the games beside the cheat cartridge by file name.
static void cheatGamesOffer(const char* cartPath) {
	const char* saveDirectory = NULL;
	environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saveDirectory);
	gamesFree(cheatGames, cheatGameCount);
	cheatGameCount = gamesBeside(cartPath, saveDirectory, cheatGames, CHEAT_GAMES);
	for (size_t i = 0; optionDefinitions[i].key; ++i) {
		if (strcmp(optionDefinitions[i].key, "arq_n64_cheat_game")) {
			continue;
		}
		struct retro_core_option_value* values = optionDefinitions[i].values;
		size_t k = 0;
		values[k++] = (struct retro_core_option_value) { "none", "None" };
		for (size_t g = 0; g < cheatGameCount; ++g) {
			const char* slash = strrchr(cheatGames[g].path, '/');
			values[k++] = (struct retro_core_option_value) { slash ? slash + 1 : cheatGames[g].path, cheatGames[g].label };
		}
		values[k] = (struct retro_core_option_value) { NULL, NULL };
	}
	optionsGive(environment, &coreOptions);
	optionsForget();
}

// The game Game on Top names, into game (NULL with none), and its own save, read into saveMemory.
static void cheatTopLoad(void) {
	free(game);
	game = NULL;
	gameSize = 0;
	topSavePath[0] = '\0';
	const char* const chosen = optionValue(environment, "arq_n64_cheat_game");
	for (size_t g = 0; chosen && g < cheatGameCount; ++g) {
		const char* slash = strrchr(cheatGames[g].path, '/');
		if (strcmp(chosen, slash ? slash + 1 : cheatGames[g].path)) {
			continue;
		}
		game = gameRead(cheatGames[g].path, &gameSize);
		if (game && gameSize < 0x1000) {
			free(game);
			game = NULL;
		}
		const char* saveDirectory = NULL;
		environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saveDirectory);
		char folder[GAME_PATH];
		gameFile(cheatGames[g].path, folder, sizeof(folder));
		char* cut = strrchr(folder, '/');
		if (cut) {
			*cut = '\0';
		}
		snprintf(topSavePath, sizeof(topSavePath), "%s/%s.srm", saveDirectory && *saveDirectory ? saveDirectory : folder, cheatGames[g].label);
		break;
	}
	memset(saveMemory, 0, sizeof(saveMemory));
	size_t size;
	uint8_t* save = game ? readFile(topSavePath, &size) : NULL;
	if (save && size == SAVE_SIZE) {
		memcpy(saveMemory, save, SAVE_SIZE);
	}
	free(save);
	memcpy(topSaveWritten, saveMemory, SAVE_SIZE);
	topSaveFrames = 0;
	if (!game) {
		notify(chosen && strcmp(chosen, "none") ? "Game on Top can't be read: pick another, then Restart"
		                                         : "No game on top of the cheat cartridge: pick one in Core Options > System > Game on Top, then Restart");
	}
}

// The game on top's save written beside it when it changed.
static void topSaveFlush(void) {
	if (!cheatCart || !topSavePath[0] || !machine) {
		return;
	}
	saveExport();
	if (memcmp(saveMemory, topSaveWritten, SAVE_SIZE)) {
		FILE* f = fopen(topSavePath, "wb");
		if (f && fwrite(saveMemory, 1, SAVE_SIZE, f) == SAVE_SIZE) {
			memcpy(topSaveWritten, saveMemory, SAVE_SIZE);
		}
		if (f) {
			fclose(f);
		}
	}
}

bool retro_load_game(const struct retro_game_info* info) {
	if (!info || !info->data || !info->size) {
		return false;
	}
	enum retro_pixel_format format = RETRO_PIXEL_FORMAT_XRGB8888;
	if (!environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
		return false;
	}
	game = malloc(info->size);
	if (!game) {
		return false;
	}
	showOptions();
	// The Vulkan renderer when it's the option; a GL frontend's context; with a Vulkan frontend, a GL
	// context of the core's own for its pictures, else the Vulkan renderer.
	loadedVulkan = vulkanChosen();
	rendererTold = false;
	vulkanContext = loadedVulkan && askVulkanContext();
	contextGiven = vulkanContext || askHardwareContext();
	if (!contextGiven) {
		unsigned preferred = RETRO_HW_CONTEXT_NONE;
		environment(RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER, &preferred);
		ownContext = preferred == RETRO_HW_CONTEXT_VULKAN || preferred == RETRO_HW_CONTEXT_NONE;
		hw.context_type = RETRO_HW_CONTEXT_NONE;
		if (preferred == RETRO_HW_CONTEXT_VULKAN) {
			contextGiven = vulkanContext = askVulkanContext();
		}
	}
	// Vulkan picked where the frontend can't give it: the same GPU renderer runs in its GL context instead.
	if (loadedVulkan && !vulkanContext && contextGiven) {
		notify("Renderer: Vulkan isn't available, so it draws with GL");
	}
	chooseRenderer();
	memcpy(game, info->data, info->size);
	gameSize = info->size;
	size_t length = info->path ? strlen(info->path) : 0;
	disk = length > 4 && !strcasecmp(info->path + length - 4, ".ndd");
	if (disk) {
		// A 64DD disk boots from the drive's IPL, 64DD_IPL.bin in the system folder.
		const char* system = NULL;
		char path[4096];
		if (environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system) && system) {
			snprintf(path, sizeof(path), "%s/64DD_IPL.bin", system);
			ipl = readFile(path, &iplSize);
		}
		if (!ipl) {
			logMessage(RETRO_LOG_ERROR, "a 64DD disk needs 64DD_IPL.bin in the system folder");
			return false;
		}
		const char* saves = NULL;
		const char* name = strrchr(info->path, '/') ? strrchr(info->path, '/') + 1 : info->path;
		if (!environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saves) || !saves) {
			saves = ".";
		}
		snprintf(diskSavePath, sizeof(diskSavePath), "%s/%s.sav", saves, name);
	}
	// A cheat cartridge: the file loaded is its ROM, the game on top picked from the games beside it.
	cheatCart = !disk && info->path && gameIsCheatCart(info->path);
	if (cheatCart) {
		cheatRom = game, cheatRomSize = gameSize;
		game = NULL, gameSize = 0;
		cheatFlashReady = false;
		cheatGamesOffer(info->path);
		cheatTopLoad();
		showOptions();
	}
	const char* saveDir = NULL;
	paksInit(environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saveDir) ? saveDir : NULL);
	cheatPak = false;
	machine = startMachine();
	if (!machine) {
		logMessage(RETRO_LOG_ERROR, "this game can't be loaded");
		return false;
	}
	pal = machine->fieldCycles == hwCycles(machine, CPU_HZ / 50);
	rememberSettings(true);
	saveExport();
	saveGiven = false;
	started = cheatPakTold = false;
	toldRsp = toldGpu = false;
	struct retro_rumble_interface rumble;
	setRumble = environment(RETRO_ENVIRONMENT_GET_RUMBLE_INTERFACE, &rumble) ? rumble.set_rumble_state : NULL;
	memset(rumbling, 0, sizeof(rumbling));
	machine->audioPhase = 0;
	memset(machine->audioLast, 0, sizeof(machine->audioLast));
	describeInput();
	struct retro_audio_buffer_status_callback bufferStatus = { audioBufferStatus };
	audioBehind = latencySet = false;
	environment(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, machine->skip.automatic ? &bufferStatus : NULL);
	bool achievements = true;
	environment(RETRO_ENVIRONMENT_SET_SUPPORT_ACHIEVEMENTS, &achievements);
	// What Stick Calibration learned, in system/arqN64/sticks.txt.
	const char* system = NULL;
	char sticks[4096];
	if (environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &system) && system) {
		snprintf(sticks, sizeof(sticks), "%s/arqN64", system);
		mkdir(sticks, 0755);
		snprintf(sticks, sizeof(sticks), "%s/arqN64/sticks.txt", system);
		stickCalibrationLoad(sticks);
	}
	return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t count) {
	return false;
}

void retro_unload_game(void) {
	stickCalibrationSave(true);
	stateSize = 0;
	if (machine) {
		paksSync(machine);
	}
	topSaveFlush();
	free(cheatRom);
	cheatRom = NULL;
	gamesFree(cheatGames, cheatGameCount);
	cheatGameCount = 0;
	cheatCart = cheatFlashReady = false;
	diskSave();
	transferPaksSave();
	n64Destroy(machine);
	glesYield();
	machine = NULL;
	free(game);
	free(ipl);
	free(ramView);
	game = ipl = NULL;
	ramView = NULL;
}

void retro_reset(void) {
	if (!machine) {
		return;
	}
	diskSave();
	transferPaksSave();
	topSaveFlush();
	n64Destroy(machine);
	glesYield();
	chooseRenderer();
	// Game on Top takes effect: the game picked now, with its own save.
	if (cheatCart) {
		cheatTopLoad();
	}
	cheatPak = cheatsNeedPak(&cheats);
	machine = startMachine();
	if (machine) {
		saveImport();
		rememberSettings(true);
	}
}

// A cheat that needs the Expansion Pak and a machine without it: Auto starts the game again with it if
// it hasn't run yet; otherwise the player is told once.
static void cheatPakCheck(void) {
	bool const missing = machine->ramSize < RDRAM_SIZE && cheatsNeedPak(&cheats);
	bool const automatic = !strcmp(expansionSetting(), "auto");
	if (missing && automatic && !started) {
		retro_reset();
	} else if (missing && !cheatPakTold) {
		notify(automatic ? "A cheat needs the Expansion Pak: restart the game to use it"
		                 : "A cheat needs the Expansion Pak: turn it on and restart the game to use it");
	}
	cheatPakTold = missing;
	started = true;
}

// The stick as the controller reports it from ix, iy (-32768 to 32767) times the sensitivity: about 80
// each way; or with the octagonal gate, the input's circle stretched to the gate's octagon (85
// across, corners at 69, 69) and kept inside it.
static void stick(int ix, int iy, bool gate, int* x, int* y) {
	const char* sensitivity = optionValue(environment, "arq_n64_stick_sensitivity");
	double const k = sensitivity ? atoi(sensitivity) / 100.0 : 1;
	double dx = ix / 32768.0, dy = iy / 32768.0;
	// The deadzone, round, and the rest of the range stretched to the full tilt.
	const char* deadzone = optionValue(environment, "arq_n64_stick_deadzone");
	double const dz = deadzone ? atoi(deadzone) / 100.0 : 0, length = sqrt(dx * dx + dy * dy);
	if (dz > 0) {
		double const scale = length <= dz ? 0 : (length - dz) / (1 - dz) / length;
		dx *= scale, dy *= scale;
	}
	dx *= k > 0 ? k : 1, dy *= k > 0 ? k : 1;
	if (!gate) {
		dx = dx < -1 ? -1 : dx > 1 ? 1 : dx;
		dy = dy < -1 ? -1 : dy > 1 ? 1 : dy;
		*x = (int) (dx * 80), *y = (int) (dy * 80);
		return;
	}
	double r = sqrt(dx * dx + dy * dy);
	if (r < 1e-6) {
		*x = *y = 0;
		return;
	}
	dx /= r, dy /= r;
	r = r > 1 ? 1 : r;
	// How far the octagon's edge is in this direction: the edge from (85, 0) to (69, 69) is
	// x + y * 16 / 69 = 85.
	double const ax = fabs(dx), ay = fabs(dy);
	double const edge = 85 / (ax >= ay ? ax + ay * 16 / 69 : ay + ax * 16 / 69);
	*x = (int) lround(dx * r * edge), *y = (int) lround(dy * r * edge);
}

// Run-ahead's states, taken every field, leave the GL renderer's pictures on the GPU. Netplay's don't: it goes
// back several fields, where the GPU has drawn over them since, and compares its two sides' RDRAM.
static bool quickState(void) {
	int context = RETRO_SAVESTATE_CONTEXT_NORMAL;
	return environment(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context) && context == RETRO_SAVESTATE_CONTEXT_RUNAHEAD_SAME_INSTANCE;
}

// Netplay's states: another machine's too, which may have the Expansion Pak where this one doesn't.
static bool netplayState(void) {
	int context = RETRO_SAVESTATE_CONTEXT_NORMAL;
	return environment(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context) && context == RETRO_SAVESTATE_CONTEXT_ROLLBACK_NETPLAY;
}

// Control Swap's hotkeys on player 1's controller. With Start or Select + D-pad, the D-pad is held back
// from the game while that is held, and Start too: a short press alone reaches it as it's let go (for
// two fields), a long one once it's held that long.
enum { START_LONG = 20, START_PULSE = 2 };
static bool startCombo, selectCombo, selectHeld;
static int startFields, startPulse;
static bool startUsed;
static struct {
	int startFields, startPulse;
	bool startUsed;
} startAtState; // as it was at the last run-ahead state
// Netplay with rollback saves a state before every field, and only then does the frontend say it's netplay:
// so it is for the next second's fields.
enum { NETPLAY_FIELDS = 60 };
static int netplay;

static void swapHotkeys(void) {
	// Not in netplay: fields run again after a rollback would count twice here, and each side its own way.
	if (netplay) {
		startCombo = selectCombo = selectHeld = false;
		startFields = startPulse = 0;
		startUsed = false;
		return;
	}
	startCombo = optionIs(environment, "arq_n64_swap_hotkeys", "start") || !optionValue(environment, "arq_n64_swap_hotkeys");
	selectCombo = optionIs(environment, "arq_n64_swap_hotkeys", "select");
	bool const start = startCombo && inputState(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START);
	selectHeld = selectCombo && inputState(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT);
	startPulse -= startPulse > 0;
	if (start) {
		++startFields;
	} else {
		if (startFields && startFields <= START_LONG && !startUsed) {
			startPulse = START_PULSE;
		}
		startFields = 0;
		startUsed = false;
	}
	bool dpad = false;
	for (unsigned id = RETRO_DEVICE_ID_JOYPAD_UP; id <= RETRO_DEVICE_ID_JOYPAD_RIGHT; ++id) {
		dpad |= inputState(0, RETRO_DEVICE_JOYPAD, 0, id) != 0;
	}
	bool const on = startCombo || selectCombo;
	static const struct {
		const char* value, * message;
	} swaps[3] = {
		{ "dpad", "Control Swap: D-Pad / Left Stick" },
		{ "both", "Control Swap: Both Sticks" },
		{ "sticks", "Control Swap: Left / Right Stick" },
	};
	bool const l3 = inputState(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3), r3 = inputState(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3);
	bool const down[3] = {
		(start || selectHeld) && dpad,
		on && l3 && r3,
		(start || selectHeld) && r3 && !l3,
	};
	static bool held[3];
	for (int i = 0; i < 3; ++i) {
		if (down[i] && !held[i]) {
			bool const now = !optionIs(environment, "arq_n64_control_swap", swaps[i].value);
			struct retro_variable set = { "arq_n64_control_swap", now ? swaps[i].value : "disabled" };
			environment(RETRO_ENVIRONMENT_SET_VARIABLE, &set);
			optionsForget();
			notify(now ? swaps[i].message : "Control Swap: Off");
		}
		held[i] = down[i];
	}
	startUsed |= (down[0] || down[2]) && start;
}

// A button as the game sees it: player 1's Start and D-pad held back while Start or Select + D-pad is
// the hotkey.
static bool pressed(unsigned port, unsigned id) {
	if (port == 0 && selectHeld && id >= RETRO_DEVICE_ID_JOYPAD_UP && id <= RETRO_DEVICE_ID_JOYPAD_RIGHT) {
		return false;
	}
	if (port == 0 && startCombo) {
		bool const start = startFields > 0;
		if (id == RETRO_DEVICE_ID_JOYPAD_START) {
			return startPulse > 0 || (start && startFields > START_LONG && !startUsed);
		}
		if (start && id >= RETRO_DEVICE_ID_JOYPAD_UP && id <= RETRO_DEVICE_ID_JOYPAD_RIGHT) {
			return false;
		}
	}
	return inputState(port, RETRO_DEVICE_JOYPAD, 0, id) != 0;
}

enum { HAND_BOTH, HAND_LEFT, HAND_RIGHT };

// A stick from the frontend, evened out by Stick Calibration when it's on.
static void readStick(unsigned port, unsigned index, int* x, int* y) {
	*x = inputState(port, RETRO_DEVICE_ANALOG, index, RETRO_DEVICE_ID_ANALOG_X);
	*y = inputState(port, RETRO_DEVICE_ANALOG, index, RETRO_DEVICE_ID_ANALOG_Y);
	// What it has learned differs from one side of a netplay game to the other.
	if (!netplay && optionIs(environment, "arq_n64_stick_calibration", "enabled")) {
		stickCalibrate(port, index, x, y);
	}
}

// A controller as the PIF reads it from a frontend port: the buttons in the top half, then the
// stick's X and Y. With Dual Controllers, the left or right hand's half of player 1's.
static uint32_t readController(unsigned port, int hand) {
	bool const swapDpad = optionIs(environment, "arq_n64_control_swap", "dpad"), swapShoulders = swapDpad;
	// Left / Right Stick (not with Dual Controllers, where each hand has its own): the right stick as
	// the control stick, the left as the C buttons, and Z on R2, beside it.
	bool const swapSticks = hand == HAND_BOTH && optionIs(environment, "arq_n64_control_swap", "sticks");
	unsigned const mainStick = swapSticks ? RETRO_DEVICE_INDEX_ANALOG_RIGHT : RETRO_DEVICE_INDEX_ANALOG_LEFT;
	unsigned const cStick = swapSticks ? RETRO_DEVICE_INDEX_ANALOG_LEFT : RETRO_DEVICE_INDEX_ANALOG_RIGHT;
	// Both Sticks: the two added together as the control stick, and no C buttons from either.
	bool const bothSticks = hand == HAND_BOTH && optionIs(environment, "arq_n64_control_swap", "both");
	bool const gate = optionIs(environment, "arq_n64_stick_gate", "enabled");
	int const z = swapShoulders ? RETRO_DEVICE_ID_JOYPAD_L : swapSticks ? RETRO_DEVICE_ID_JOYPAD_R2 : RETRO_DEVICE_ID_JOYPAD_L2;
	int const l = swapShoulders ? RETRO_DEVICE_ID_JOYPAD_L2 : RETRO_DEVICE_ID_JOYPAD_L;
	#define PRESSED(id) pressed(port, (id))
	#define AXIS(index, id) inputState(port, RETRO_DEVICE_ANALOG, (index), (id))
	uint32_t state = 0;
	int x, y;
	if (hand == HAND_RIGHT) {
		// The right hand's controller: the right stick, R2 as Z, R1, and A and X as A and B.
		state |= (PRESSED(RETRO_DEVICE_ID_JOYPAD_A) ? 1u << 31 : 0) | (PRESSED(RETRO_DEVICE_ID_JOYPAD_X) ? 1u << 30 : 0) |
		         (PRESSED(RETRO_DEVICE_ID_JOYPAD_R2) ? 1u << 29 : 0) | (PRESSED(RETRO_DEVICE_ID_JOYPAD_R) ? 1u << 20 : 0);
		int rx, ry;
		readStick(port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, &rx, &ry);
		stick(rx, ry, gate, &x, &y);
		return state | (uint32_t) (uint8_t) x << 8 | (uint8_t) -y;
	}
	state |= (PRESSED(RETRO_DEVICE_ID_JOYPAD_B) ? 1u << 31 : 0) | (PRESSED(RETRO_DEVICE_ID_JOYPAD_Y) ? 1u << 30 : 0) | (PRESSED(z) ? 1u << 29 : 0) |
	         (PRESSED(RETRO_DEVICE_ID_JOYPAD_START) ? 1u << 28 : 0) | (PRESSED(l) ? 1u << 21 : 0);
	if (hand == HAND_BOTH) {
		state |= PRESSED(RETRO_DEVICE_ID_JOYPAD_R) ? 1u << 20 : 0;
	}
	if (bothSticks && PRESSED(RETRO_DEVICE_ID_JOYPAD_R2)) {
		state |= 1u << 29;
	}
	if (hand == HAND_BOTH && !bothSticks) {
		// The C buttons from the other stick, pushed past halfway.
		int const cx = AXIS(cStick, RETRO_DEVICE_ID_ANALOG_X), cy = AXIS(cStick, RETRO_DEVICE_ID_ANALOG_Y);
		state |= (cy < -16384 ? 1u << 19 : 0) | (cy > 16384 ? 1u << 18 : 0) | (cx < -16384 ? 1u << 17 : 0) | (cx > 16384 ? 1u << 16 : 0);
	}
	// C Buttons on Face Buttons: with R2 held, the face buttons as the C buttons in their places, and
	// not A and B. Otherwise east and north are C-Down and C-Left.
	if (hand == HAND_BOTH && !swapSticks && !bothSticks && optionIs(environment, "arq_n64_face_c", "enabled") && PRESSED(RETRO_DEVICE_ID_JOYPAD_R2)) {
		state &= ~(3u << 30);
		state |= (PRESSED(RETRO_DEVICE_ID_JOYPAD_X) ? 1u << 19 : 0) | (PRESSED(RETRO_DEVICE_ID_JOYPAD_B) ? 1u << 18 : 0) |
		         (PRESSED(RETRO_DEVICE_ID_JOYPAD_Y) ? 1u << 17 : 0) | (PRESSED(RETRO_DEVICE_ID_JOYPAD_A) ? 1u << 16 : 0);
	} else if (hand == HAND_BOTH) {
		state |= (PRESSED(RETRO_DEVICE_ID_JOYPAD_A) ? 1u << 18 : 0) | (PRESSED(RETRO_DEVICE_ID_JOYPAD_X) ? 1u << 17 : 0);
	}
	// The D-pad and the stick, one as the other when swapped: the D-pad as the stick pushed all the
	// way, the stick as the D-pad pushed past halfway.
	bool const up = PRESSED(RETRO_DEVICE_ID_JOYPAD_UP), down = PRESSED(RETRO_DEVICE_ID_JOYPAD_DOWN);
	bool const left = PRESSED(RETRO_DEVICE_ID_JOYPAD_LEFT), right = PRESSED(RETRO_DEVICE_ID_JOYPAD_RIGHT);
	int lx, ly;
	readStick(port, mainStick, &lx, &ly);
	if (bothSticks) {
		int rx, ry;
		readStick(port, RETRO_DEVICE_INDEX_ANALOG_RIGHT, &rx, &ry);
		lx += rx, ly += ry;
		lx = lx < -32768 ? -32768 : lx > 32767 ? 32767 : lx;
		ly = ly < -32768 ? -32768 : ly > 32767 ? 32767 : ly;
	}
	if (swapDpad) {
		state |= (ly < -16384 ? 1u << 27 : 0) | (ly > 16384 ? 1u << 26 : 0) | (lx < -16384 ? 1u << 25 : 0) | (lx > 16384 ? 1u << 24 : 0);
		stick((right - left) * 32767, (down - up) * 32767, gate, &x, &y);
	} else {
		state |= (up ? 1u << 27 : 0) | (down ? 1u << 26 : 0) | (left ? 1u << 25 : 0) | (right ? 1u << 24 : 0);
		stick(lx, ly, gate, &x, &y);
	}
	#undef PRESSED
	#undef AXIS
	return state | (uint32_t) (uint8_t) x << 8 | (uint8_t) -y;
}

// An N64 Mouse: its buttons where A and B are, and how far it moved since the last field.
static uint32_t readMouse(unsigned port) {
	int x = inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
	int y = -inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
	x = x < -128 ? -128 : x > 127 ? 127 : x;
	y = y < -128 ? -128 : y > 127 ? 127 : y;
	return (inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT) ? 1u << 31 : 0) |
	       (inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_RIGHT) ? 1u << 30 : 0) | (uint32_t) (uint8_t) x << 8 | (uint8_t) y;
}

// The ports as the frontend has them, with the paks the options put in, and the Rumble Paks' motors
// to the frontend.
static void readPorts(void) {
	swapHotkeys();
	// With Dual Controllers, player 1 holds controllers 1 and 2, and the other players move up one.
	bool const dual = optionIs(environment, "arq_n64_dual_controller", "enabled");
	bool shake[4] = { false };
	for (unsigned port = 0; port < 4; ++port) {
		unsigned const from = !dual ? port : port < 2 ? 0 : port - 1;
		unsigned const device = devices[from] & RETRO_DEVICE_MASK;
		machine->plugged[port] = device == RETRO_DEVICE_MOUSE ? PLUG_MOUSE : device == RETRO_DEVICE_NONE ? PLUG_NONE : PLUG_CONTROLLER;
		const char* const key = pakKeys[port];
		machine->pak[port] = optionIs(environment, key, "rumble") ? PAK_RUMBLE : optionIs(environment, key, "transfer") ? PAK_TRANSFER :
		                     optionIs(environment, key, "none") ? PAK_NONE : PAK_MEMORY;
		int const hand = !dual || port > 1 ? HAND_BOTH : port ? HAND_RIGHT : HAND_LEFT;
		machine->pad[port] = machine->plugged[port] == PLUG_MOUSE ? readMouse(from) : machine->plugged[port] ? readController(from, hand) : 0;
		shake[from] |= machine->pak[port] == PAK_RUMBLE && machine->rumble[port] && optionIs(environment, "arq_n64_rumble", "enabled");
	}
	for (unsigned port = 0; port < 4; ++port) {
		if (setRumble && shake[port] != rumbling[port]) {
			setRumble(port, RETRO_RUMBLE_STRONG, shake[port] ? 0xFFFF : 0);
			rumbling[port] = shake[port];
		}
	}
}

// The field's samples, from the AI's rate to 44.1 kHz by straight lines between them.
static void playAudio(void) {
	size_t frames = machine->audioCount / 2;
	machine->audioCount = 0;
	if (!frames && !machine->ai.queued) {
		// The AI is idle: a field of silence.
		size_t silence = OUT_RATE / (pal ? 50 : 60);
		memset(played, 0, silence * 4);
		for (size_t done = 0; done < silence;) {
			done += audioBatch(played + done * 2, silence - done);
		}
		return;
	}
	if (!frames || !machine->audioRate) {
		return;
	}
	double step = (double) machine->audioRate / OUT_RATE;
	size_t out = 0;
	// Frame -1 is the last one before this field's.
	while (machine->audioPhase < (double) frames - 1 && out < OUT_FRAMES) {
		long i = (long) (machine->audioPhase + 1) - 1;
		double f = machine->audioPhase - (double) i;
		const int16_t* a = i < 0 ? machine->audioLast : &captured[i * 2];
		const int16_t* b = &captured[(i + 1) * 2];
		played[out * 2] = (int16_t) (a[0] + (b[0] - a[0]) * f);
		played[out * 2 + 1] = (int16_t) (a[1] + (b[1] - a[1]) * f);
		++out;
		machine->audioPhase += step;
	}
	machine->audioPhase -= (double) frames;
	memcpy(machine->audioLast, &captured[(frames - 1) * 2], sizeof(machine->audioLast));
	for (size_t done = 0; done < out;) {
		done += audioBatch(played + done * 2, out - done);
	}
}

// The picture's size and shape to the frontend when either changes.
static void setGeometry(int width, int height) {
	float aspect = optionIs(environment, "arq_n64_aspect", "tv")       ? n64TvAspect(machine)
	               : optionIs(environment, "arq_n64_aspect", "square") ? (float) width / (float) height
	                                                                  : 4.0f / 3.0f;
	// Widescreen: the picture drawn that much wider (with the built-in graphics), or a game's own
	// code drawing it so (Picture Only).
	bool const library = machine && !machine->gfxRsp;
	if (optionIs(environment, "arq_n64_widescreen", "16:9-picture") || (library && optionIs(environment, "arq_n64_widescreen", "16:9"))) {
		aspect *= 4.0f / 3;
	} else if (optionIs(environment, "arq_n64_widescreen", "16:10-picture") || (library && optionIs(environment, "arq_n64_widescreen", "16:10"))) {
		aspect *= 1.2f;
	}
	if (width != pictureWidth || height != pictureHeight || aspect != pictureAspect) {
		pictureWidth = width, pictureHeight = height, pictureAspect = aspect;
		struct retro_game_geometry geometry = { (unsigned) width, (unsigned) height, 640 * maxScale, 480 * maxScale, aspect };
		environment(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
	}
}

// A picture made on the CPU (0x00RRGGBB) to the frontend.
static void showPicture(int width, int height, bool shared) {
	if (!shared) {
		struct Crop const c = overscan(width, height, 1);
		int const w = width - c.left - c.right, h = height - c.top - c.bottom;
		setGeometry(w, h);
		videoRefresh(picture + (size_t) c.top * width + c.left, (unsigned) w, (unsigned) h, (size_t) width * 4);
	} else if (hwReady) {
		present(width, height);
	}
}

// Each port's Controller Pak card from the options; the manager while it is open (the game paused),
// and the option back to Closed once it is.
static bool pakManagerAsked;

static bool pakManager(bool shared) {
	int cards[4];
	for (int port = 0; port < 4; ++port) {
		const char* value = optionValue(environment, cardKeys[port]);
		cards[port] = value && value[0] >= '1' && value[0] <= '8' ? value[0] - '0' : 0;
	}
	paksPlug(machine, cards);
	bool const asked = optionIs(environment, "arq_n64_pak_manager", "open");
	if (asked && !pakManagerAsked) {
		paksManagerOpen();
	}
	pakManagerAsked = asked;
	uint32_t buttons = 0;
	for (unsigned id = 0; id <= RETRO_DEVICE_ID_JOYPAD_R; ++id) {
		buttons |= inputState(0, RETRO_DEVICE_JOYPAD, 0, id) ? 1u << id : 0;
	}
	int width, height;
	if (!paksManager(machine, buttons, picture, &width, &height)) {
		if (asked) {
			struct retro_variable closed = { "arq_n64_pak_manager", "closed" };
			environment(RETRO_ENVIRONMENT_SET_VARIABLE, &closed);
			optionsForget();
		}
		return false;
	}
	showPicture(width, height, shared);
	size_t const silence = OUT_RATE / (pal ? 50 : 60);
	memset(played, 0, silence * 4);
	for (size_t done = 0; done < silence;) {
		done += audioBatch(played + done * 2, silence - done);
	}
	return true;
}

// The settings the machine was made with that the game can take while it runs; and the Expansion
// Pak's, which the game sizes its memory by as it boots.
static const char* const madeWith[] = { "N64_ACCURACY", "N64_OVERCLOCK", "N64_GPU_SCALE", "N64_GL_SCALE", "N64_GL_SCALING", "N64_SLICE", "N64_RDP_GL",
	                                    "N64_RDP_GPU", "N64_VI_GPU", "N64_GFX_RSP", "N64_HLE_TIMING", "N64_RSP_THREAD", "N64_GL_FB_EFFECTS",
	                                    "N64_GL_MSAA", "N64_WIDESCREEN", "N64_GL_FILTER", "N64_GL_SEAL", "N64_GL_SHADERS", "N64_FRAMESKIP",
	                                    "N64_RDP_THREADS", "N64_GL_COVERAGE", "N64_GL_DEPTH_BACK" };
static char madeValues[sizeof(madeWith) / sizeof(*madeWith)][16];

// booted: the Expansion Pak's too, for a machine that boots.
static void rememberSettings(bool booted) {
	for (size_t i = 0; i < sizeof(madeWith) / sizeof(*madeWith); ++i) {
		const char* value = settings(madeWith[i]);
		snprintf(madeValues[i], sizeof(madeValues[i]), "%s", value ? value : "");
	}
	if (booted) {
		const char* value = expansionSetting();
		snprintf(madeExpansion, sizeof(madeExpansion), "%s", value ? value : "");
		expansionTold = false;
	}
}

static bool settingsChanged(void) {
	for (size_t i = 0; i < sizeof(madeWith) / sizeof(*madeWith); ++i) {
		const char* value = settings(madeWith[i]);
		if (strcmp(madeValues[i], value ? value : "")) {
			return true;
		}
	}
	return false;
}

// Options changed while the game runs: the machine made again with them, from a state of the one
// that ran (states load across accuracies and renderers), so the game goes on where it was. The
// Expansion Pak waits for a Restart.
static void applyOptions(void) {
	// Reset Stick Calibration acts as it's set, then goes back to Off (or, where the frontend can't do
	// that, acts again only after being set to Off).
	static bool resetSet;
	bool const reset = optionIs(environment, "arq_n64_stick_calibration_reset", "reset");
	if (reset && !resetSet) {
		struct retro_variable no = { "arq_n64_stick_calibration_reset", "no" };
		environment(RETRO_ENVIRONMENT_SET_VARIABLE, &no);
		optionsForget();
		stickCalibrationReset();
		notify("Stick calibration reset: roll the stick slowly around its edge once");
	}
	resetSet = reset;
	const char* expansion = expansionSetting();
	if (!expansionTold && strcmp(madeExpansion, expansion)) {
		notify("Expansion Pak: takes effect when the game restarts");
		expansionTold = true;
	}
	// The graphics context is the frontend's from when the game loaded, so Vulkan comes or goes only then.
	bool const wantVulkan = vulkanChosen();
	if (wantVulkan == loadedVulkan) {
		rendererTold = false;
	} else if ((wantVulkan || !strcmp(renderer(), "gl")) && !rendererTold) {
		notify(wantVulkan ? "Renderer: Vulkan takes effect when the game is opened again" : "Renderer: leaving Vulkan takes effect when the game is opened again");
		rendererTold = true;
	}
	// The renderer's settings by the option as it is now.
	chooseRenderer();
	if (!settingsChanged()) {
		return;
	}
	bool const own = hw.context_type == RETRO_HW_CONTEXT_NONE;
	size_t const size = n64StateSize(machine);
	void* state = malloc(size);
	if (own) {
		glesResume();
	}
	bool const saved = state && n64StateSave(machine, state, size, false);
	if (own) {
		glesYield();
	}
	if (!saved) {
		free(state);
		notify("These options take effect when the game restarts");
		rememberSettings(false);
		return;
	}
	paksSync(machine);
	diskSave();
	transferPaksSave();
	n64Destroy(machine);
	glesYield();
	rebuilding = true;
	machine = startMachine();
	rebuilding = false;
	if (!machine) {
		free(state);
		logMessage(RETRO_LOG_ERROR, "the game couldn't be started again with the new options");
		return;
	}
	if (own) {
		glesResume();
	}
	bool const loaded = n64StateLoad(machine, state, size, false);
	if (own) {
		glesYield();
	}
	free(state);
	if (!loaded) {
		logMessage(RETRO_LOG_WARN, "the game started again with the new options, from the beginning");
		saveImport();
	}
	struct retro_audio_buffer_status_callback bufferStatus = { audioBufferStatus };
	audioBehind = latencySet = false;
	environment(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, machine->skip.automatic ? &bufferStatus : NULL);
	rememberSettings(false);
}

void retro_run(void) {
	if (!machine) {
		return;
	}
	optionsRefresh(environment);
	cheatPakCheck();
	if (!machine) {
		return;
	}
	applyOptions();
	if (!saveGiven) {
		saveImport();
		// The cartridge's flash as the frontend kept it, given after the game loaded.
		if (cheatCart && machine->cheat.flash) {
			memcpy(machine->cheat.flash, cheatFlash, CHEAT_FLASH_SIZE);
		}
		saveGiven = true;
	}
	if (cheatCart && machine->cheat.flash) {
		if (machine->cheat.dirty) {
			memcpy(cheatFlash, machine->cheat.flash, CHEAT_FLASH_SIZE);
			machine->cheat.dirty = false;
		}
		if (++topSaveFrames >= 600) {
			topSaveFlush();
			topSaveFrames = 0;
		}
	}
	bool shared = hw.context_type != RETRO_HW_CONTEXT_NONE;
	// The core's own context is current for the run.
	bool const own = !shared;
	if (!shared) {
		glesResume();
	} else if (hwReady) {
		// The frontend drew in this context since the last frame.
		glrForget(machine);
	}
	inputPoll();
	netplay -= netplay > 0;
	if (pakManager(shared)) {
		if (own) {
			glesYield();
		}
		return;
	}
	// The game waits while the shaders it used before are made, a few a frame.
	int done, total;
	if (shared && hwReady && n64GlPrecompile(machine, 12.0, &done, &total)) {
		showProgress(done, total);
		if (done < total) {
			videoRefresh(NULL, (unsigned) pictureWidth, (unsigned) pictureHeight, 0);
			if (own) {
				glesYield();
			}
			return;
		}
	}
	readPorts();
	stickCalibrationSave(false);
	if (cheatCart && machine->cheat.flash) {
		unsigned const button = optionIs(environment, "arq_n64_cheat_button", "l3") ? RETRO_DEVICE_ID_JOYPAD_L3
		                        : optionIs(environment, "arq_n64_cheat_button", "disabled")   ? UINT_MAX
		                                                                                     : RETRO_DEVICE_ID_JOYPAD_R3;
		machine->cheat.button = button != UINT_MAX && inputState(0, RETRO_DEVICE_JOYPAD, 0, button);
	}
	if (machine->skip.automatic) {
		// A longer audio buffer gives the skips time to catch up.
		if (!latencySet) {
			unsigned latency = pal ? 120 : 100;
			environment(RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY, &latency);
			latencySet = true;
		}
		machine->skip.behind = audioBehind;
	}
	machine->viFilters = optionIs(environment, "arq_n64_vi_filters", "on") ||
	                     (!optionIs(environment, "arq_n64_vi_filters", "off") && machine->accuracy != ACCURACY_HLE && !machine->rdpGl);
	cheatsApply(machine, &cheats);
	n64RunField(machine);
	// A lost GPU: the game goes on, on a context of the core's own made again, or without the GPU where it's the
	// frontend's.
	if (n64GpuLost(machine, !shared)) {
		notify(!machine->gpuGone ? "The graphics driver stopped working: the renderer was started again"
		       : own             ? "The graphics driver stopped working: drawing on the CPU from here"
		                         : "The graphics driver stopped working: drawing on the CPU. If the picture stays frozen, restart the frontend");
	}
	int width = 0, height = 0;
	// The GPU RDP's picture goes from the VI's texture to the frontend's framebuffer without passing through
	// the CPU. So does the GL renderer's.
	struct GfxTexture* gpuPicture = NULL;
	int x = 0, y = 0;
	if (machine->glr && n64PictureSkipped(machine)) {
		videoRefresh(NULL, (unsigned) pictureWidth, (unsigned) pictureHeight, 0);
	} else if (shared && hwReady && n64GlPicture(machine, &gpuPicture, &x, &y, &width, &height) && width && height) {
		width *= machine->glrScale, height *= machine->glrScale;
		presentGl(gpuPicture, x, y, width, height);
	} else if (shared && hwReady && n64PictureStart(machine, &width, &height) && width && height && (gpuPicture = n64PictureTexture(machine))) {
		presentPicture(gpuPicture, width, height);
	} else if (n64Picture(machine, picture, &width, &height) && width && height) {
		showPicture(width, height, shared);
	} else {
		videoRefresh(NULL, (unsigned) pictureWidth, (unsigned) pictureHeight, 0);
	}
	if (own) {
		glesYield();
	}
	playAudio();
	tellFallbacks();
	if (machine->saveDirty) {
		paksSync(machine);
		saveExport();
		machine->saveDirty = false;
	}
	diskSave();
	transferPaksSave();
	if (ramView) {
		for (uint32_t p = 0; p < (RDRAM_SIZE >> 12); ++p) {
			if (!machine->dirtyPages[p]) {
				swapWords(ramView + (p << 12), machine->rdram + (p << 12), 4096);
				machine->dirtyPages[p] = 0xFF;
			}
		}
	}
}

size_t retro_serialize_size(void) {
	// With a cheat that fits the Expansion Pak on the first run, the size it will have. In netplay always
	// that of a machine with it: a guest takes only a state of its own size.
	size_t const size = n64StateSize(machine && ((!started && cheatsNeedPak(&cheats)) || netplayState()) ? NULL : machine);
	if (!machine) {
		return size;
	}
	stateSize = size > stateSize ? size : stateSize;
	return stateSize;
}

// Save states: the GPU's pictures come back to RDRAM, and go on loading, in the core's own GL
// context when it has one.
bool retro_serialize(void* data, size_t size) {
	if (!machine) {
		return false;
	}
	bool own = hw.context_type == RETRO_HW_CONTEXT_NONE;
	if (own) {
		glesResume();
	}
	bool const quick = quickState();
	if (netplayState()) {
		netplay = NETPLAY_FIELDS;
	}
	bool saved = n64StateSave(machine, data, size, quick);
	if (quick) {
		startAtState.startFields = startFields, startAtState.startPulse = startPulse, startAtState.startUsed = startUsed;
	}
	// Netplay compares its sides' whole states.
	size_t const used = n64StateSize(machine);
	if (saved && size > used && netplayState()) {
		memset((uint8_t*) data + used, 0, size - used);
	}
	if (own) {
		glesYield();
	}
	return saved;
}

bool retro_unserialize(const void* data, size_t size) {
	if (!machine) {
		return false;
	}
	bool own = hw.context_type == RETRO_HW_CONTEXT_NONE;
	if (own) {
		glesResume();
	}
	bool const quick = quickState();
	if (netplayState()) {
		netplay = NETPLAY_FIELDS;
	}
	bool loaded = n64StateLoad(machine, data, size, quick);
	if (loaded && !quick && !netplayState()) {
		paksLoaded(machine);
	}
	// Start's count goes back with the machine, so the fields run ahead don't count twice.
	if (loaded && quick) {
		startFields = startAtState.startFields, startPulse = startAtState.startPulse, startUsed = startAtState.startUsed;
	}
	if (own) {
		glesYield();
	}
	// The resampler's place as saved; a state from before it was saved has zeros there.
	if (!(machine->audioPhase >= -1.0 && machine->audioPhase < 4.0)) {
		machine->audioPhase = 0;
	}
	// The state's saves stand (the save file takes them on the next run).
	saveGiven |= loaded;
	started |= loaded;
	return loaded;
}

void retro_cheat_reset(void) {
	cheatsClear(&cheats);
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	cheatsSet(&cheats, index, enabled, code);
}

unsigned retro_get_region(void) {
	return pal ? RETRO_REGION_PAL : RETRO_REGION_NTSC;
}

void* retro_get_memory_data(unsigned id) {
	if (id == RETRO_MEMORY_SAVE_RAM) {
		return cheatCart ? cheatFlash : saveMemory;
	}
	if (id == RETRO_MEMORY_SYSTEM_RAM && machine) {
		if (!ramView && (ramView = malloc(RDRAM_SIZE))) {
			swapWords(ramView, machine->rdram, RDRAM_SIZE);
			memset(machine->dirtyPages, 0xFF, sizeof(machine->dirtyPages));
		}
		return ramView;
	}
	return NULL;
}

size_t retro_get_memory_size(unsigned id) {
	if (id == RETRO_MEMORY_SAVE_RAM) {
		return cheatCart ? CHEAT_FLASH_SIZE : SAVE_SIZE;
	}
	if (id == RETRO_MEMORY_SYSTEM_RAM && machine) {
		return RDRAM_SIZE;
	}
	return 0;
}
