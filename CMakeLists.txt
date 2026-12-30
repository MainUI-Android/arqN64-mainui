cmake_minimum_required(VERSION 3.13)
project(arqN64 C)

# A Mac builds for the other kind of Mac too: the processor asked for, not this one's (one at a time)
if(APPLE AND CMAKE_OSX_ARCHITECTURES)
	set(CMAKE_SYSTEM_PROCESSOR ${CMAKE_OSX_ARCHITECTURES})
endif()

set(CMAKE_C_STANDARD 11)
# The libretro core is a shared library built from the same emulator.
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE Release)
endif()
# Some distributions' toolchain files empty the release flags, which leaves no optimisation at all and
# half the speed. A Debug build, or any -O level already given, is left alone.
string(TOUPPER "${CMAKE_BUILD_TYPE}" ARQ_N64_BUILD_TYPE)
if(NOT ARQ_N64_BUILD_TYPE STREQUAL "DEBUG" AND NOT " ${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_${ARQ_N64_BUILD_TYPE}}" MATCHES " -O")
	message(STATUS "No optimisation level given: building with -O3")
	add_compile_options($<$<COMPILE_LANGUAGE:C>:-O3>)
endif()
# No fused multiply-adds: the FPU and RDP must round the same on every host.
add_compile_options(-Wall -Wextra -Wno-unused-parameter -ffp-contract=off -fno-math-errno)
# GCC 10's SLP vectorizer copies struct N64's misaligned arrays with aligned SSE moves (state loads crash).
if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND CMAKE_C_COMPILER_VERSION VERSION_LESS 11)
	add_compile_options(-fno-tree-slp-vectorize)
endif()
# Turn this off when the toolchain picks the CPU (a distribution's package for each device). ARM builds
# target ARMv8.0 because many handheld CPUs lack the ARMv8.1 atomics; GCC's outline atomics still use
# them on CPUs that have them.
option(ARQ_N64_TUNE "Build for x86-64-v2, or ARMv8.0 tuned for the Cortex-A55" ON)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
	if(ARQ_N64_TUNE)
		add_compile_options(-march=x86-64-v2)
	endif()
	set(JIT_SOURCES src/jit/x64/backend.c src/rsp_jit.c src/rsp_jit/x64/backend.c)
	add_compile_definitions(N64_HAS_JIT)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64" AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/src/jit/a64/backend.c)
	if(ARQ_N64_TUNE)
		add_compile_options(-march=armv8-a -mtune=cortex-a55)
	endif()
	set(JIT_SOURCES src/jit/a64/backend.c src/rsp_jit.c src/rsp_jit/a64/backend.c)
	add_compile_definitions(N64_HAS_JIT)
else()
	set(JIT_SOURCES src/jit/nojit.c)
endif()

add_library(n64 STATIC src/n64.c src/blocks.c ${JIT_SOURCES} src/cpu.c src/fpu.c src/fpu_fast.c src/bus.c src/pif.c src/rsp.c src/rsp_vu.c src/rspthread.c src/rdp.c src/hle.c src/hle/f5a.c src/hle/f5b.c src/hle/turbo3d.c src/hle/zsort.c src/hle/variants.c src/gles.c src/glr.c src/carts.c src/cheatcart.c src/gbcart.c src/dd.c src/state.c src/cheats.c
	src/audio_hle/audio_hle.c src/audio_hle/alist.c src/audio_hle/alist_audio.c src/audio_hle/alist_naudio.c src/audio_hle/alist_nead.c
	src/audio_hle/audio.c src/audio_hle/memory.c src/audio_hle/mp3.c src/audio_hle/musyx.c src/audio_hle/video_frames.c src/audio_hle/hvqm.c)
# The audio HLE stores words into halfword arrays through casts, as mupen64plus does.
set_source_files_properties(src/audio_hle/alist.c src/audio_hle/alist_audio.c src/audio_hle/alist_naudio.c src/audio_hle/alist_nead.c
	src/audio_hle/audio.c src/audio_hle/memory.c src/audio_hle/mp3.c src/audio_hle/musyx.c src/audio_hle/video_frames.c src/audio_hle/hvqm.c src/audio_hle/audio_hle.c
	PROPERTIES COMPILE_OPTIONS -fno-strict-aliasing)
# The RSP's vector unit wraps its 16-bit lanes, and rsp_vu.c's arithmetic on them is written to wrap.
set_source_files_properties(src/rsp_vu.c PROPERTIES COMPILE_OPTIONS -fwrapv)
target_include_directories(n64 PUBLIC src)
find_package(Threads REQUIRED)
# Arqulators, from the arqulators submodule (git submodule update --init): the code generators, the CRC-32,
# the libretro core's helpers, the Pak manager's font, gfx and the app.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/CMakeLists.txt)
	message(FATAL_ERROR "arqN64 builds with the arqulators submodule: git submodule update --init")
endif()
add_subdirectory(arqulators)
target_link_libraries(n64 arqulators-emit arqulators-common m Threads::Threads ${CMAKE_DL_LIBS})
# The GPU renderer (src/glr.c) draws through Arqulators' gfx, on Vulkan or GL (arqulators/cmake/gfx.cmake).
# The renderer's shaders are compiled to SPIR-V during the build, and to GLSL for GL. gfx needs C++ for
# AMD's Vulkan Memory Allocator.
enable_language(CXX)
include(arqulators/cmake/gfx.cmake)
arqulators_gfx()
arqulators_spirv(n64 src/shaders/draw.vert src/shaders/draw.frag src/shaders/blit.vert src/shaders/blit.frag src/shaders/depth.frag src/shaders/depthread.frag)
# Compute shaders for the GPU RDP (rdp.c) and the GPU VI (n64.c).
arqulators_spirv(n64 src/shaders/rdp.comp src/shaders/vi.comp src/shaders/gather.comp src/shaders/apply.comp src/shaders/hifill.comp)
# More draw.frag variants: one that writes the primitive's depth (DEPTH), one that reads the image where
# it draws (FETCH), one that does both, one that reads the image and the depth words (WORDS),
# and that one with the RDP's own shade steps (SHADE).
arqulators_spirv(n64 src/shaders/draw.frag DEFINES DEPTH PREFIX depth_)
arqulators_spirv(n64 src/shaders/draw.vert DEFINES MARK PREFIX mark_)
arqulators_spirv(n64 src/shaders/draw.vert DEFINES SHADE PREFIX shade_)
arqulators_spirv(n64 src/shaders/draw.frag DEFINES FETCH PREFIX fetch_)
arqulators_spirv(n64 src/shaders/draw.frag DEFINES FETCH DEPTH PREFIX fetch_depth_)
arqulators_spirv(n64 src/shaders/draw.frag DEFINES FETCH WORDS PREFIX fetch_words_)
arqulators_spirv(n64 src/shaders/draw.frag DEFINES FETCH WORDS SHADE PREFIX fetch_words_shade_)
# A GPU RDP variant that reads and writes RDRAM and TMEM a byte or halfword at a time (8- and 16-bit
# storage). Vulkan only.
arqulators_spirv(n64 src/shaders/rdp.comp DEFINES SMALL_STORAGE PREFIX small_ VULKAN 1.1)
target_link_libraries(n64 arqulators-gfx)
set(ARQ_N64_LINKER_LANGUAGE CXX)

add_executable(n64run tools/n64run.c)
target_link_libraries(n64run n64)
set_target_properties(n64run PROPERTIES LINKER_LANGUAGE ${ARQ_N64_LINKER_LANGUAGE})
# A check of the GPU renderer's RDRAM bookkeeping, only built when asked for.
add_executable(glrfills EXCLUDE_FROM_ALL tools/glrfills.c)
target_link_libraries(glrfills n64)
set_target_properties(glrfills PROPERTIES LINKER_LANGUAGE ${ARQ_N64_LINKER_LANGUAGE})

# The libretro core.
# The Controller Pak manager's font (Inter, OFL) as a C array. The core and the app both compile
# paks.c, so the file is made by a target of its own that both wait for: listed in both, it would be
# written twice at once in a parallel make.
set(PAKS_FONT ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/app/fonts/Inter-Medium.otf)
add_custom_command(OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/paks_font.inc
	COMMAND ${CMAKE_COMMAND} -DFONTS=${PAKS_FONT} -DOUT=${CMAKE_CURRENT_BINARY_DIR}/paks_font.inc -P ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/app/fonts/embed.cmake
	DEPENDS ${PAKS_FONT} ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/app/fonts/embed.cmake VERBATIM)
add_custom_target(arq_n64-paks-font DEPENDS ${CMAKE_CURRENT_BINARY_DIR}/paks_font.inc)
set(PAKS_SOURCES libretro/paks.c)
# (stb_truetype.h from Arqulators' app)
set(PAKS_INCLUDES ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/app)

# Games on top of a cheat cartridge read out of a .zip too, with Arqulators' zlib.
add_library(arq_n64_libretro SHARED libretro/libretro.c libretro/games.c ${PAKS_SOURCES})
target_include_directories(arq_n64_libretro PRIVATE ${PAKS_INCLUDES})
target_link_libraries(arq_n64_libretro n64 arqulators-libretro ZLIB::ZLIB)
add_dependencies(arq_n64_libretro arq_n64-paks-font)
set_source_files_properties(libretro/games.c PROPERTIES COMPILE_DEFINITIONS ARQ_N64_ZIP)
set_target_properties(arq_n64_libretro PROPERTIES PREFIX "" LINKER_LANGUAGE ${ARQ_N64_LINKER_LANGUAGE})
if(APPLE)
	# Apple's linker has no version script; it exports by name and refuses undefined names by itself
	target_link_options(arq_n64_libretro PRIVATE -Wl,-exported_symbol,_retro_*)
else()
	target_link_options(arq_n64_libretro PRIVATE -Wl,--version-script=${ARQULATORS_LINK_SCRIPT} -Wl,--no-undefined)
endif()

# arq_n64, the standalone app: Arqulators' (arqulators/app) with the core linked in, named by app.cmake,
# with its own rules from app/.
option(ARQ_N64_APP "Build arq_n64, the standalone SDL2 app" OFF)
if(ARQ_N64_APP)
	set(APP_VULKAN_ARGS)
	if(ARQ_N64_LINKER_LANGUAGE STREQUAL "CXX")
		set(APP_VULKAN_ARGS VULKAN_INCLUDE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/arqulators/deps/vulkan/include)
	endif()
	arqulators_app(arq_n64-app DESCRIPTOR ${CMAKE_CURRENT_SOURCE_DIR}/app.cmake
		SOURCES libretro/libretro.c libretro/games.c ${PAKS_SOURCES} app/hooks.c INCLUDES ${CMAKE_CURRENT_SOURCE_DIR}/libretro ${PAKS_INCLUDES} LIBS n64 ZLIB::ZLIB ${APP_VULKAN_ARGS})
	add_dependencies(arq_n64-app arq_n64-paks-font)
	# The core's options as the app has them: its Video Driver picks Vulkan or GL for the renderer.
	target_compile_definitions(arq_n64-app PRIVATE ARQ_N64_STANDALONE)
endif()
