# RAVEFORM - one CMake tree for the Windows dev build, the Android libmain.so and the iOS app.
# Desktop: scripts/build-desktop.ps1 (native CMake, Ninja, llvm-mingw clang).
# Android: android/ Gradle project points externalNativeBuild here (SDK CMake 3.22.1, NDK r29).
# iOS: scripts/build-ios.sh on a Mac (CMake's Xcode generator, CMAKE_SYSTEM_NAME=iOS, MoltenVK; docs/IOS.md).

cmake_minimum_required(VERSION 3.22)
project(raveform VERSION 0.9.0 LANGUAGES C CXX)  # (the title screen's version, src/core/build_info; android/app versionName too)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)

# iOS (docs/IOS.md): UIKit's glue is Objective-C++ (src/platform/ios); Vulkan is MoltenVK, linked statically.
if(CMAKE_SYSTEM_NAME STREQUAL "iOS")
  set(RF_IOS ON)
  enable_language(OBJCXX)
  set(RF_IOS_BUNDLE_ID "dev.raveform.game" CACHE STRING "The app's bundle identifier")
  set(RF_IOS_TEAM "" CACHE STRING "The Apple development team id that signs the app (Xcode: Signing & Capabilities)")
  set(RF_IOS_DEPLOYMENT "15.0" CACHE STRING "The oldest iOS the app runs on")
  set(RF_IOS_BUILD_NUMBER "1" CACHE STRING "CFBundleVersion (raise it for every TestFlight upload)")
  set(RF_MOLTENVK_XCFRAMEWORK "$ENV{VULKAN_SDK}/../iOS/lib/MoltenVK.xcframework" CACHE PATH
      "The static MoltenVK.xcframework of the Vulkan SDK for macOS (installed with its iOS component)")
  set(RF_MOLTENVK_LIB "${RF_MOLTENVK_XCFRAMEWORK}/ios-arm64/libMoltenVK.a")
  if(NOT EXISTS "${RF_MOLTENVK_LIB}")
    message(FATAL_ERROR "MoltenVK not found at ${RF_MOLTENVK_LIB}: install the Vulkan SDK for macOS with its iOS component and "
                        "set VULKAN_SDK, or pass -DRF_MOLTENVK_XCFRAMEWORK=<path> (docs/IOS.md)")
  endif()
else()
  set(RF_IOS OFF)
endif()

# The browser build (docs/WEB.md): Emscripten (scripts/build-web.ps1), WebGL2 instead of Vulkan, one thread; served by the PC.
# (No WebAssembly SIMD: a browser without it, Safari before iOS 16.4, cannot load the module at all; the owner's phones stopped
# starting when it was on, and the speed came from the start-up and audio fixes, not from it.)
if(EMSCRIPTEN)
  set(RF_WEB ON)
else()
  set(RF_WEB OFF)
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type" FORCE)
endif()

# M7: scripts/sanitize.ps1 configures build/desktop-asan with -fsanitize=address,undefined and RF_SANITIZE: the counted
# operator new is left out (the sanitizer's runtime replaces it) and the tools link dynamically (the ASan runtime is a DLL).
option(RF_SANITIZE "The sanitizer build of the tests and the headless tool" OFF)
set(RF_STATIC_LINK -static)
if(RF_SANITIZE)
  add_compile_definitions(RF_SANITIZE=1)
  set(RF_STATIC_LINK "")
endif()

set(RF_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
set(RF_TP ${RF_ROOT}/third_party)
set(RF_GEN ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${RF_GEN})

foreach(dep SDL/CMakeLists.txt volk/volk.c vulkan-headers/include/vulkan/vulkan.h enet/host.c)
  if(NOT EXISTS ${RF_TP}/${dep})
    message(FATAL_ERROR "third_party/${dep} is missing - run scripts/fetch-deps.ps1")
  endif()
endforeach()

# User rule: builds use at most 4 parallel jobs. Ninja job pools hold even when the caller does not
# pass -j (the Android Gradle plugin runs Ninja with its default of every core). Set before SDL so its
# targets join the pool too; scripts/env.ps1 also confines the whole process tree to 4 cores.
set(RF_MAX_JOBS 4 CACHE STRING "Parallel compile, link and custom-command jobs (Ninja job pool)")
set_property(GLOBAL APPEND PROPERTY JOB_POOLS rf_jobs=${RF_MAX_JOBS})
set(CMAKE_JOB_POOL_COMPILE rf_jobs)
set(CMAKE_JOB_POOL_LINK rf_jobs)
set(CMAKE_JOB_POOL_PRECOMPILE_HEADER rf_jobs)

# M7 (the release build): debug information in the native libraries; the APK's are stripped by the packaging and the
# unstripped ones are kept beside it (scripts/build-android.ps1 -Config release), to read a crash report with.
if(ANDROID AND CMAKE_BUILD_TYPE STREQUAL "Release")
  add_compile_options(-g)
endif()

# ---- SDL3 (static on Windows, shared on Android) ---------------------------------------------
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
if(ANDROID)
  set(SDL_SHARED ON CACHE BOOL "" FORCE)
  set(SDL_STATIC OFF CACHE BOOL "" FORCE)
else()
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
endif()
add_subdirectory(${RF_TP}/SDL ${CMAKE_CURRENT_BINARY_DIR}/SDL)

# ---- volk + the pinned Vulkan headers (same copy on both platforms) ---------------------------
if(RF_WEB)
  # docs/WEB.md: no Vulkan in a browser. The headers stay for the renderer's interface types (the WebGL2 renderer fills them);
  # volk is not compiled, and nothing calls a Vulkan function.
  add_library(rf_volk INTERFACE)
  target_include_directories(rf_volk SYSTEM INTERFACE ${RF_TP}/vulkan-headers/include ${RF_TP}/volk)
  target_compile_definitions(rf_volk INTERFACE VK_NO_PROTOTYPES)
else()
add_library(rf_volk STATIC ${RF_TP}/volk/volk.c)
target_include_directories(rf_volk SYSTEM PUBLIC ${RF_TP}/vulkan-headers/include ${RF_TP}/volk)
target_compile_definitions(rf_volk PUBLIC VK_NO_PROTOTYPES)
endif()
if(ANDROID)
  # The surface is created from our own ANativeWindow reference (vkCreateAndroidSurfaceKHR).
  target_compile_definitions(rf_volk PUBLIC VK_USE_PLATFORM_ANDROID_KHR)
  target_link_libraries(rf_volk PUBLIC dl)
endif()

# ---- Shaders: GLSL -> SPIR-V 1.3 (Vulkan 1.1) embedded as C arrays ---------------------------
# (the browser build: GLSL ES 3.00 instead, by cmake/GlslToEs.cmake, embedded as strings: <name>.es.inc)
if(RF_WEB)
elseif(ANDROID)
  find_program(RF_GLSLC glslc
    HINTS ${ANDROID_NDK}/shader-tools/windows-x86_64 ${ANDROID_NDK}/shader-tools/linux-x86_64
          ${ANDROID_NDK}/shader-tools/darwin-x86_64 ${CMAKE_ANDROID_NDK}/shader-tools/windows-x86_64
    NO_DEFAULT_PATH)
else()
  find_program(RF_GLSLC glslc HINTS $ENV{VULKAN_SDK}/Bin $ENV{VULKAN_SDK}/bin)
endif()
if(NOT RF_GLSLC AND NOT RF_WEB)
  message(FATAL_ERROR "glslc not found (desktop: VULKAN_SDK, Android: NDK shader-tools)")
endif()

set(RF_GENERATED)
# name|source|extra glslc arguments (TECH_SPEC 2: SPIR-V 1.3 for Vulkan 1.1, embedded as C arrays)
set(RF_SHADERS
  "capsule.vert|capsule.vert|"
  "capsule.frag|capsule.frag|"
  "glyph.vert|glyph.vert|"
  "particle.vert|particle.vert|"
  "afterglow.frag|afterglow.frag|"
  "distort.frag|distort.frag|"
  "background.frag|background.frag|"
  "bloom_final.frag|bloom_final.frag|"
  "glow.vert|glow.vert|"
  "glow.frag|glow.frag|"
  "tri.vert|tri.vert|"
  "tri.frag|tri.frag|"
  "fullscreen.vert|fullscreen.vert|"
  "bloom_down.frag|bloom_down.frag|"
  "bloom_up.frag|bloom_up.frag|"
  "composite.frag|composite.frag|")
foreach(entry ${RF_SHADERS})
  string(REPLACE "|" ";" parts "${entry}")
  list(GET parts 0 name)
  list(GET parts 1 source)
  list(LENGTH parts nparts)
  set(extra "")
  if(nparts GREATER 2)
    list(GET parts 2 extra)
  endif()
  set(out ${RF_GEN}/${name}.inc)
  if(source MATCHES "vert$")
    set(stage vert)
  else()
    set(stage frag)
  endif()
  if(RF_WEB)
    set(out ${RF_GEN}/${name}.es.inc)
    add_custom_command(OUTPUT ${out}
      COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/shaders/${source} -DOUT=${out} -DSTAGE=${stage} -P ${RF_ROOT}/cmake/GlslToEs.cmake
      DEPENDS ${RF_ROOT}/shaders/${source} ${RF_ROOT}/cmake/GlslToEs.cmake
      COMMENT "glsl es ${name}"
      JOB_POOL rf_jobs
      VERBATIM)
    list(APPEND RF_GENERATED ${out})
    continue()
  endif()
  add_custom_command(OUTPUT ${out}
    COMMAND ${RF_GLSLC} --target-env=vulkan1.1 -O -Werror -fshader-stage=${stage} ${extra} -mfmt=c -o ${out} ${RF_ROOT}/shaders/${source}
    DEPENDS ${RF_ROOT}/shaders/${source}
    COMMENT "glslc ${name}"
    JOB_POOL rf_jobs
    VERBATIM)
  list(APPEND RF_GENERATED ${out})
endforeach()

# Design data is source data from design/: embedded verbatim and parsed at start-up (never retyped).
foreach(data vector_font.txt look.json look_variants.json palettes.json glyphs.json icons.json)
  add_custom_command(OUTPUT ${RF_GEN}/${data}.inc
    COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/${data} -DOUT=${RF_GEN}/${data}.inc
            -P ${RF_ROOT}/cmake/EmbedText.cmake
    DEPENDS ${RF_ROOT}/design/${data} ${RF_ROOT}/cmake/EmbedText.cmake
    COMMENT "embed ${data}"
    JOB_POOL rf_jobs
    VERBATIM)
  list(APPEND RF_GENERATED ${RF_GEN}/${data}.inc)
endforeach()

# M2 audio begin
# The music (design/music/*.json) and the engine's loudness calibration (src/audio/), embedded like the
# design data above. raveform_audio is the band (engine, synthesis, effects, music data): no SDL, no
# platform code, so the headless renderer and the tests link it too. Its DSP is optimised in every
# configuration, so a Debug build still plays in real time.
set(RF_AUDIO_GENERATED)
foreach(data patches variants conductor track01 track02 track03 track04 track05 track06 track07 track08 track09 track10)
  add_custom_command(OUTPUT ${RF_GEN}/music_${data}.json.inc
    COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/music/${data}.json -DOUT=${RF_GEN}/music_${data}.json.inc
            -P ${RF_ROOT}/cmake/EmbedText.cmake
    DEPENDS ${RF_ROOT}/design/music/${data}.json ${RF_ROOT}/cmake/EmbedText.cmake
    COMMENT "embed music/${data}.json"
    JOB_POOL rf_jobs
    VERBATIM)
  list(APPEND RF_AUDIO_GENERATED ${RF_GEN}/music_${data}.json.inc)
endforeach()
# M8 part 4: the two bonus Tracks (design/modes/README.md 11), embedded where the lead keeps them (design/tools/bonus_tracks.py
# reads them there): 11 Mirrorball, 12 Toybox.
foreach(data track11 track12)
  add_custom_command(OUTPUT ${RF_GEN}/music_${data}.json.inc
    COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/modes/music/${data}.json -DOUT=${RF_GEN}/music_${data}.json.inc
            -P ${RF_ROOT}/cmake/EmbedText.cmake
    DEPENDS ${RF_ROOT}/design/modes/music/${data}.json ${RF_ROOT}/cmake/EmbedText.cmake
    COMMENT "embed modes/music/${data}.json"
    JOB_POOL rf_jobs
    VERBATIM)
  list(APPEND RF_AUDIO_GENERATED ${RF_GEN}/music_${data}.json.inc)
endforeach()
add_custom_command(OUTPUT ${RF_GEN}/audio_loudness_calibration.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/src/audio/loudness_calibration.json
          -DOUT=${RF_GEN}/audio_loudness_calibration.json.inc -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/src/audio/loudness_calibration.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed audio/loudness_calibration.json"
  JOB_POOL rf_jobs
  VERBATIM)
list(APPEND RF_AUDIO_GENERATED ${RF_GEN}/audio_loudness_calibration.json.inc)
add_library(raveform_audio STATIC
  src/audio/bake.cpp
  src/audio/content_sound.cpp
  src/audio/engine.cpp
  src/audio/fft.cpp
  src/audio/music_data.cpp
  src/audio/reverb.cpp
  src/audio/tempo_map.cpp
  src/audio/wav.cpp
  src/core/save_file.cpp  # (M7: crash-safe saves; the lowest library that writes a file)
  ${RF_AUDIO_GENERATED})
target_include_directories(raveform_audio PUBLIC ${RF_ROOT}/src ${RF_GEN})
target_compile_options(raveform_audio PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti> -fno-math-errno)
target_compile_options(raveform_audio PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Werror $<$<CONFIG:Debug>:-O2>)
set_target_properties(raveform_audio PROPERTIES POSITION_INDEPENDENT_CODE ON)
# M2 audio end

# M3 sim begin
# The simulation (TECH_SPEC 7): world, pools, grid, enemies, spawner, player controller and bot. No SDL,
# no Vulkan, no audio: the game, the headless runs and the tests link it. design/species.json is embedded
# like the other design data. Optimised in every configuration, like the band, so a Debug build keeps up.
add_custom_command(OUTPUT ${RF_GEN}/species.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/species.json -DOUT=${RF_GEN}/species.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/species.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed species.json"
  JOB_POOL rf_jobs
  VERBATIM)
# M5: every boss page is embedded the same way.
add_custom_command(OUTPUT ${RF_GEN}/kaleidos.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/kaleidos.json -DOUT=${RF_GEN}/kaleidos.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/kaleidos.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed kaleidos.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/longwave.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/longwave.json -DOUT=${RF_GEN}/longwave.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/longwave.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed longwave.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/horizon.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/horizon.json -DOUT=${RF_GEN}/horizon.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/horizon.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed horizon.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/polyrhythm.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/polyrhythm.json -DOUT=${RF_GEN}/polyrhythm.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/polyrhythm.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed polyrhythm.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/feedback.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/feedback.json -DOUT=${RF_GEN}/feedback.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/feedback.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed feedback.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/choir.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/choir.json -DOUT=${RF_GEN}/choir.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/choir.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed choir.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/minibosses.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/minibosses.json -DOUT=${RF_GEN}/minibosses.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/minibosses.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed minibosses.json"
  JOB_POOL rf_jobs
  VERBATIM)
# M5 part 6: the bosses of Tracks 7 to 10.
add_custom_command(OUTPUT ${RF_GEN}/arpeggiator.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/arpeggiator.json -DOUT=${RF_GEN}/arpeggiator.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/arpeggiator.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed arpeggiator.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/morgana.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/morgana.json -DOUT=${RF_GEN}/morgana.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/morgana.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed morgana.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/reprise.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/reprise.json -DOUT=${RF_GEN}/reprise.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/reprise.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed reprise.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/cadence.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/bosses/cadence.json -DOUT=${RF_GEN}/cadence.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/bosses/cadence.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed cadence.json"
  JOB_POOL rf_jobs
  VERBATIM)
# M5 part 5: the arena (structures and events) and the elites' traits.
add_custom_command(OUTPUT ${RF_GEN}/arena.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/arena.json -DOUT=${RF_GEN}/arena.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/arena.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed arena.json"
  JOB_POOL rf_jobs
  VERBATIM)
add_custom_command(OUTPUT ${RF_GEN}/traits.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/traits.json -DOUT=${RF_GEN}/traits.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/traits.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed traits.json"
  JOB_POOL rf_jobs
  VERBATIM)
# M8 (docs/MODES_PLAN.md 2.9): the modes' numbers, and the two bonus Tracks for the content hash (the band embeds them from
# design/music/ once they move there, in part 4).
add_custom_command(OUTPUT ${RF_GEN}/modes.json.inc
  COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/modes/modes.json -DOUT=${RF_GEN}/modes.json.inc
          -P ${RF_ROOT}/cmake/EmbedText.cmake
  DEPENDS ${RF_ROOT}/design/modes/modes.json ${RF_ROOT}/cmake/EmbedText.cmake
  COMMENT "embed modes/modes.json"
  JOB_POOL rf_jobs
  VERBATIM)
foreach(data track11 track12)
  add_custom_command(OUTPUT ${RF_GEN}/modes_${data}.json.inc
    COMMAND ${CMAKE_COMMAND} -DIN=${RF_ROOT}/design/modes/music/${data}.json -DOUT=${RF_GEN}/modes_${data}.json.inc
            -P ${RF_ROOT}/cmake/EmbedText.cmake
    DEPENDS ${RF_ROOT}/design/modes/music/${data}.json ${RF_ROOT}/cmake/EmbedText.cmake
    COMMENT "embed modes/music/${data}.json"
    JOB_POOL rf_jobs
    VERBATIM)
endforeach()
add_library(raveform_sim STATIC
  src/sim/arena.cpp
  src/sim/boss.cpp
  src/sim/bot.cpp
  src/sim/director.cpp
  src/sim/grid.cpp
  src/sim/player_controller.cpp
  src/sim/sim_runner.cpp
  src/sim/species.cpp
  src/sim/upgrades.cpp
  src/sim/world.cpp
  src/sim/world_arena.cpp
  src/sim/world_boss.cpp
  src/sim/world_cadence.cpp
  src/sim/world_arpeggiator.cpp
  src/sim/world_morgana.cpp
  src/sim/world_reprise.cpp
  src/sim/world_choir.cpp
  src/sim/world_enemies.cpp
  src/sim/world_families.cpp
  src/sim/world_families4.cpp
  src/sim/world_feedback.cpp
  src/sim/world_horizon.cpp
  src/sim/world_longwave.cpp
  src/sim/world_miniboss.cpp
  src/sim/world_miniboss2.cpp
  src/sim/world_miniboss3.cpp
  src/sim/world_net.cpp
  src/sim/world_polyrhythm.cpp
  src/sim/world_spawner.cpp
  src/sim/world_upgrades.cpp
  src/sim/world_upgrades_m5.cpp
  src/sim/world_elites.cpp
  src/sim/modes_data.cpp
  src/sim/world_modes.cpp
  src/sim/world_mode_tracers.cpp
  src/sim/world_mode_songline.cpp
  src/sim/world_mode_jam.cpp
  ${RF_GEN}/modes.json.inc
  ${RF_GEN}/modes_track11.json.inc
  ${RF_GEN}/modes_track12.json.inc
  ${RF_GEN}/arena.json.inc
  ${RF_GEN}/traits.json.inc
  ${RF_GEN}/cadence.json.inc
  ${RF_GEN}/arpeggiator.json.inc
  ${RF_GEN}/morgana.json.inc
  ${RF_GEN}/reprise.json.inc
  ${RF_GEN}/music_track01.json.inc
  ${RF_GEN}/music_track02.json.inc
  ${RF_GEN}/music_track03.json.inc
  ${RF_GEN}/music_track04.json.inc
  ${RF_GEN}/music_track05.json.inc
  ${RF_GEN}/music_track06.json.inc
  ${RF_GEN}/music_track07.json.inc
  ${RF_GEN}/music_track08.json.inc
  ${RF_GEN}/music_track09.json.inc
  ${RF_GEN}/music_track10.json.inc
  ${RF_GEN}/species.json.inc
  ${RF_GEN}/kaleidos.json.inc
  ${RF_GEN}/longwave.json.inc
  ${RF_GEN}/choir.json.inc
  ${RF_GEN}/horizon.json.inc
  ${RF_GEN}/polyrhythm.json.inc
  ${RF_GEN}/feedback.json.inc
  ${RF_GEN}/minibosses.json.inc)
target_include_directories(raveform_sim PUBLIC ${RF_ROOT}/src ${RF_GEN})
target_compile_options(raveform_sim PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti> -fno-math-errno)
target_compile_options(raveform_sim PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Werror $<$<CONFIG:Debug>:-O2>)
set_target_properties(raveform_sim PROPERTIES POSITION_INDEPENDENT_CODE ON)
# M3 sim end

# M4 net begin
# ENet 1.3.18 (scripts/fetch-deps.ps1, pinned by commit). Its protocol sources are compiled with a forced
# include that sends their socket and clock calls to RAVEFORM's datagram layer (src/net/wire.cpp: the
# condition simulator, the loopback network, the simulated clock); its platform file keeps the real ones.
set(RF_ENET ${RF_TP}/enet)
set(RF_ENET_CORE ${RF_ENET}/callbacks.c ${RF_ENET}/compress.c ${RF_ENET}/host.c ${RF_ENET}/list.c ${RF_ENET}/packet.c
                 ${RF_ENET}/peer.c ${RF_ENET}/protocol.c)
if(WIN32)
  set(RF_ENET_PLATFORM ${RF_ENET}/win32.c)
else()
  set(RF_ENET_PLATFORM ${RF_ENET}/unix.c)
endif()
add_library(rf_enet STATIC ${RF_ENET_CORE} ${RF_ENET_PLATFORM})
target_include_directories(rf_enet SYSTEM PUBLIC ${RF_ENET}/include)
set_source_files_properties(${RF_ENET_CORE} PROPERTIES COMPILE_OPTIONS "-include;${RF_ROOT}/src/net/enet_remap.h")
target_compile_options(rf_enet PRIVATE -w $<$<CONFIG:Debug>:-O2>)
if(RF_SANITIZE)
  # (M7: ENet's own idioms, the offsetof through a null pointer and 1 << 31, are undefined in the letter and left as fetched;
  # the sanitizer build keeps AddressSanitizer on ENet and leaves UBSan to our code.)
  target_compile_options(rf_enet PRIVATE -fno-sanitize=undefined)
endif()
if(WIN32)
  target_link_libraries(rf_enet PUBLIC ws2_32 winmm)
else()
  # What ENet's own configure step finds on Linux and Android (bionic has all of it).
  target_compile_definitions(rf_enet PRIVATE HAS_FCNTL=1 HAS_POLL=1 HAS_GETADDRINFO=1 HAS_GETNAMEINFO=1 HAS_GETHOSTBYNAME_R=1
                             HAS_GETHOSTBYADDR_R=1 HAS_INET_PTON=1 HAS_INET_NTOP=1 HAS_MSGHDR_FLAGS=1 HAS_SOCKLEN_T=1)
endif()
set_target_properties(rf_enet PROPERTIES POSITION_INDEPENDENT_CODE ON)
# The co-op network (TECH_SPEC 8): transport, protocol, time and song sync, replication, headless peers. No
# SDL, Vulkan or audio: the game, raveform_headless and the tests link it.
add_library(raveform_net STATIC
  src/net/bots.cpp
  src/net/link.cpp
  src/net/lobby.cpp
  src/net/peer.cpp
  src/net/protocol.cpp
  src/net/session.cpp
  src/net/sync.cpp
  src/net/wire.cpp)
target_include_directories(raveform_net PUBLIC ${RF_ROOT}/src ${RF_GEN})
target_link_libraries(raveform_net PUBLIC raveform_sim rf_enet)
if(WIN32)
  target_link_libraries(raveform_net PUBLIC iphlpapi)  # GetAdaptersAddresses (the lobby's room code and broadcasts)
endif()
target_compile_options(raveform_net PUBLIC $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti> -fno-math-errno)
target_compile_options(raveform_net PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Werror $<$<CONFIG:Debug>:-O2>)
set_target_properties(raveform_net PROPERTIES POSITION_INDEPENDENT_CODE ON)
# M4 net end

# ---- raveform_core: everything except the entry point ----------------------------------------
set(RF_CORE_SOURCES
  src/core/alloc_counter.cpp
  src/core/args.cpp
  src/core/json_doc.cpp
  src/core/log.cpp
  src/core/png.cpp
  src/core/stats.cpp
  src/gfx/capsule.cpp
  src/gfx/frame_pacer.cpp
  src/gfx/gpu_context.cpp
  src/gfx/renderer.cpp
  src/gfx/swapchain.cpp
  src/gfx/vector_font.cpp
  src/audio/test_tone.cpp
  src/content/glyphs.cpp
  src/content/look.cpp
  src/content/palette.cpp
  src/game/glyph_sheet.cpp
  src/game/lattice.cpp
  src/game/m0_scene.cpp
  src/game/rfscene.cpp
  src/game/stage.cpp
  src/game/tiers.cpp
  src/tools/bench.cpp
  src/tools/dev_overlay.cpp
  src/tools/frame_probe.cpp
  src/platform/app.cpp
  src/platform/cpu_affinity.cpp
)
if(ANDROID)
  list(APPEND RF_CORE_SOURCES src/audio/audio_device_oboe.cpp src/platform/android/android_glue.cpp)
else()
  list(APPEND RF_CORE_SOURCES src/audio/audio_device_sdl.cpp)
endif()
if(RF_IOS)
  list(APPEND RF_CORE_SOURCES src/platform/ios/ios_glue.mm)
  set_source_files_properties(src/platform/ios/ios_glue.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
endif()
if(RF_WEB)
  # docs/WEB.md: the WebGL2 renderer in place of the Vulkan one (the same Renderer interface), and the page's glue.
  # The audio output: Web Audio blocks queued ahead (src/audio/audio_device_web.cpp), not SDL's ScriptProcessor.
  list(REMOVE_ITEM RF_CORE_SOURCES src/gfx/frame_pacer.cpp src/gfx/gpu_context.cpp src/gfx/renderer.cpp src/gfx/swapchain.cpp
       src/audio/audio_device_sdl.cpp)
  list(APPEND RF_CORE_SOURCES src/gfx/web/renderer_gl.cpp src/platform/web/web_glue.cpp src/audio/audio_device_web.cpp)
endif()

add_library(raveform_core OBJECT ${RF_CORE_SOURCES} ${RF_GENERATED})
target_include_directories(raveform_core PUBLIC ${RF_ROOT}/src ${RF_GEN})
target_link_libraries(raveform_core PUBLIC rf_volk SDL3::Headers)
# The build stamp (the owner, 2026-11-14: the version and build date at the bottom right of the title): rewritten on every build
# when its minute changes, so only build_info.cpp recompiles.
# The GitHub release workflow passes its build number (the commit count; the release's tag build-<n>); a local build has 0.
set(RF_BUILD_NUMBER 0 CACHE STRING "The GitHub release's build number (docs/RELEASE_PIPELINE.md); 0 for a local build")
add_custom_target(rf_build_stamp ALL
  COMMAND ${CMAKE_COMMAND} -DOUT=${RF_GEN}/build_stamp.h -DSRC=${RF_ROOT} -DVERSION=${PROJECT_VERSION} -DBUILD_NUMBER=${RF_BUILD_NUMBER} -P ${RF_ROOT}/cmake/build_stamp.cmake
  BYPRODUCTS ${RF_GEN}/build_stamp.h
  COMMENT "build stamp")
target_sources(raveform_core PRIVATE src/core/build_info.cpp)
add_dependencies(raveform_core rf_build_stamp)

# (by the configuration, so Xcode's Debug and Release in one project each get theirs: debug, release, else dev)
target_compile_definitions(raveform_core PUBLIC
  "RF_BUILD_NAME=\"$<IF:$<CONFIG:Debug>,debug,$<IF:$<CONFIG:Release>,release,dev>>\""
  $<$<CONFIG:Debug>:RF_DEBUG=1>)
target_compile_options(raveform_core PUBLIC
  $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti>
  -fno-math-errno)
target_compile_options(raveform_core PRIVATE
  -Wall -Wextra -Wno-missing-field-initializers -Werror)

# M2 audio begin
target_link_libraries(raveform_core PUBLIC raveform_audio)
# The band's main-thread side (device clock, heard events, haptics) and the audio scenes.
target_sources(raveform_core PRIVATE
  src/audio/audio_args.cpp
  src/audio/band.cpp
  src/audio/platform_audio.cpp
  src/game/audio_scene.cpp)
# M3: the game (the fight of stage A) on the simulation.
target_link_libraries(raveform_core PUBLIC raveform_sim)
target_sources(raveform_core PRIVATE
  src/content/icons.cpp
  src/game/music_clock.cpp
  src/game/play.cpp
  src/game/play_hud.cpp
  src/game/play_pictures.cpp
  src/game/play_pictures_m5.cpp
  src/game/play_pictures_m6.cpp
  src/game/play_pictures_m8.cpp
  src/game/play_flow_m8.cpp
  src/game/play_modes.cpp
  src/game/play_transitions.cpp
  src/game/play_view.cpp
  src/game/play_view_b.cpp
  src/game/play_view_m5.cpp
  src/game/play_view_m5b.cpp
  src/game/play_view_arena.cpp
  src/game/play_view_m6.cpp
  src/game/play_view_modes.cpp
  src/game/play_view_songline.cpp
  src/game/play_view_jam.cpp
  src/game/pending_sounds.cpp
  src/game/upgrade_sounds.cpp
  src/game/play_view_upgrades.cpp
  src/game/play_view_shots.cpp
  src/game/play_view_feedback.cpp
  src/game/title_v2.cpp
  src/game/screens.cpp
  src/game/screens_credits.cpp
  src/game/screens_modes.cpp
  src/game/settings.cpp
  src/game/save_data.cpp)
# M4: co-op in the game (the network library; the game hosts or joins from the command line).
target_link_libraries(raveform_core PUBLIC raveform_net)
target_sources(raveform_core PRIVATE src/game/play_net.cpp src/game/play_view_coop.cpp src/game/play_coop.cpp src/game/screens_coop.cpp)
if(NOT ANDROID AND NOT RF_IOS AND NOT RF_WEB)
  # The band without a window: offline renders, the loudness calibration, the unit tests.
  set(RF_HEADLESS_CORE src/core/json_doc.cpp src/core/log.cpp src/core/alloc_counter.cpp)
  # (M5 audio: the fights' sounds, game/pending_sounds.cpp, for their listening sheet: --render fights)
  add_executable(raveform_headless src/tools/audio_render.cpp src/tools/sim_headless.cpp src/tools/net_headless.cpp
                 src/game/pending_sounds.cpp ${RF_HEADLESS_CORE})
  target_link_libraries(raveform_headless PRIVATE raveform_sim raveform_audio raveform_net)  # M3: --sim runs; M4: --net
  target_compile_options(raveform_headless PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Werror)
  target_link_options(raveform_headless PRIVATE ${RF_STATIC_LINK})
  # M5: the palettes too (one for each of the ten Tracks).
  add_executable(raveform_tests tests/audio_tests.cpp src/content/palette.cpp ${RF_GEN}/palettes.json.inc ${RF_HEADLESS_CORE})
  target_link_libraries(raveform_tests PRIVATE raveform_audio)
  target_compile_options(raveform_tests PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Werror)
  target_link_options(raveform_tests PRIVATE ${RF_STATIC_LINK})
  # M3: the simulation's unit tests.
  add_executable(raveform_sim_tests tests/sim_tests.cpp ${RF_HEADLESS_CORE})
  target_link_libraries(raveform_sim_tests PRIVATE raveform_sim)
  target_compile_options(raveform_sim_tests PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Werror)
  target_link_options(raveform_sim_tests PRIVATE ${RF_STATIC_LINK})
  # M4: the network's unit tests (packet parsing fuzz, the wire and its condition simulator, clock and song sync,
  # a short loopback session).
  add_executable(raveform_net_tests tests/net_tests.cpp ${RF_HEADLESS_CORE})
  target_link_libraries(raveform_net_tests PRIVATE raveform_net)
  target_compile_options(raveform_net_tests PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Werror)
  target_link_options(raveform_net_tests PRIVATE ${RF_STATIC_LINK})
  # M7: crash-safe saves (settings and hints, high scores, the tier cache, the baked audio): a missing, short or damaged file
  # loads as defaults.
  add_executable(raveform_save_tests tests/save_tests.cpp src/game/save_data.cpp src/game/tiers.cpp ${RF_HEADLESS_CORE})
  target_link_libraries(raveform_save_tests PRIVATE raveform_audio rf_volk SDL3::Headers)
  target_compile_options(raveform_save_tests PRIVATE -Wall -Wextra -Wno-missing-field-initializers -Werror)
  target_link_options(raveform_save_tests PRIVATE ${RF_STATIC_LINK})
endif()
# M2 audio end

if(ANDROID)
  find_package(oboe REQUIRED CONFIG)
  find_package(games-frame-pacing REQUIRED CONFIG)
  target_link_libraries(raveform_core PUBLIC oboe::oboe games-frame-pacing::swappy_static android log)

  # libmain.so is loaded by SDLActivity and its SDL_main() is the entry point.
  add_library(main SHARED src/platform/main.cpp)
  target_link_libraries(main PRIVATE raveform_core SDL3::SDL3-shared)
  target_compile_options(main PRIVATE -Wall -Wextra -Werror)
  target_link_options(main PRIVATE -Wl,--no-undefined)
elseif(RF_IOS)
  # docs/IOS.md: the app bundle (Info.plist from ios/Info.plist.in, whose launch screen gives native resolution; the icon and
  # the launch colour in ios/Assets.xcassets; the privacy manifest), signed by Xcode's automatic signing with RF_IOS_TEAM;
  # MoltenVK and the frameworks it and SDL draw on.
  set(RF_IOS_DIR ${RF_ROOT}/ios)
  set(RF_IOS_RESOURCES ${RF_IOS_DIR}/Assets.xcassets ${RF_IOS_DIR}/PrivacyInfo.xcprivacy)
  add_executable(raveform_ios MACOSX_BUNDLE src/platform/main.cpp ${RF_IOS_RESOURCES})
  set_target_properties(raveform_ios PROPERTIES
    OUTPUT_NAME RAVEFORM
    MACOSX_BUNDLE_INFO_PLIST ${RF_IOS_DIR}/Info.plist.in
    MACOSX_BUNDLE_GUI_IDENTIFIER ${RF_IOS_BUNDLE_ID}
    MACOSX_BUNDLE_BUNDLE_NAME RAVEFORM
    MACOSX_BUNDLE_SHORT_VERSION_STRING ${PROJECT_VERSION}
    MACOSX_BUNDLE_BUNDLE_VERSION ${RF_IOS_BUILD_NUMBER}
    RESOURCE "${RF_IOS_RESOURCES}"
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER ${RF_IOS_BUNDLE_ID}
    XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET ${RF_IOS_DEPLOYMENT}
    XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
    XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic
    XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${RF_IOS_TEAM}"
    XCODE_ATTRIBUTE_ASSETCATALOG_COMPILER_APPICON_NAME AppIcon
    XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES
    XCODE_ATTRIBUTE_ENABLE_BITCODE NO)
  target_link_libraries(raveform_ios PRIVATE raveform_core SDL3::SDL3-static "${RF_MOLTENVK_LIB}"
    "-framework Metal" "-framework QuartzCore" "-framework IOSurface" "-framework UIKit" "-framework Foundation"
    "-framework CoreGraphics")
  # (MoltenVK's entry point: SDL's Vulkan loader finds it in the app's own image; kept by the linker)
  target_link_options(raveform_ios PRIVATE "-Wl,-u,_vkGetInstanceProcAddr")
  target_compile_options(raveform_ios PRIVATE -Wall -Wextra -Werror)
elseif(RF_WEB)
  # docs/WEB.md: raveform.js and raveform.wasm, beside the page (web/index.html), its start-up script and the icons, in the build
  # folder that scripts/serve-web.ps1 serves. One thread (a page served over plain http on the Wi-Fi cannot be cross-origin
  # isolated, so no shared memory); the memory grows as the game asks; the saves live in the browser's IndexedDB (web/pre.js).
  add_executable(raveform_web src/platform/main.cpp)
  set_target_properties(raveform_web PROPERTIES OUTPUT_NAME raveform SUFFIX ".js")
  target_link_libraries(raveform_web PRIVATE raveform_core SDL3::SDL3-static)
  target_compile_options(raveform_web PRIVATE -Wall -Wextra -Werror)
  target_link_options(raveform_web PRIVATE
    -sENVIRONMENT=web -sALLOW_MEMORY_GROWTH=1 -sINITIAL_MEMORY=134217728 -sSTACK_SIZE=4194304
    -sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2 -lidbfs.js "--pre-js=${RF_ROOT}/web/pre.js" "--pre-js=${RF_ROOT}/web/net.js")
  set_property(TARGET raveform_web APPEND PROPERTY LINK_DEPENDS ${RF_ROOT}/web/pre.js ${RF_ROOT}/web/net.js)
  set(RF_WEB_PAGE index.html manifest.webmanifest)
  foreach(f ${RF_WEB_PAGE})
    add_custom_command(TARGET raveform_web POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${RF_ROOT}/web/${f} $<TARGET_FILE_DIR:raveform_web>/${f}
      VERBATIM)
  endforeach()
else()
  add_executable(raveform_desktop src/platform/main.cpp)
  set_target_properties(raveform_desktop PROPERTIES OUTPUT_NAME raveform)
  target_link_libraries(raveform_desktop PRIVATE raveform_core SDL3::SDL3-static)
  target_compile_options(raveform_desktop PRIVATE -Wall -Wextra -Werror)
  # llvm-mingw: link libc++, libunwind and winpthreads statically so the exe runs on its own.
  target_link_options(raveform_desktop PRIVATE -static)
endif()

# ---- M7: the credits (design/screens.md "Credits (M7)"; cmake/Credits.cmake) ------------------------------------------------
# Every library the game's binary links, walked from it: our own targets, the system's libraries (plain names: android, log,
# ws2_32 ...) and the third-party ones, each of which must map to a credits entry; one that does not fails the configure.
function(rf_collect_links tgt)
  get_property(_seen GLOBAL PROPERTY RF_LINK_SEEN)
  if(tgt IN_LIST _seen)
    return()
  endif()
  set_property(GLOBAL APPEND PROPERTY RF_LINK_SEEN ${tgt})
  get_target_property(_real ${tgt} ALIASED_TARGET)
  if(_real)
    set(tgt ${_real})
  endif()
  set(_libs "")
  get_target_property(_type ${tgt} TYPE)
  if(NOT _type STREQUAL "INTERFACE_LIBRARY")
    get_target_property(_l ${tgt} LINK_LIBRARIES)
    if(_l)
      list(APPEND _libs ${_l})
    endif()
  endif()
  get_target_property(_il ${tgt} INTERFACE_LINK_LIBRARIES)
  if(_il)
    list(APPEND _libs ${_il})
  endif()
  foreach(_lib IN LISTS _libs)
    string(REGEX REPLACE "^\\$<LINK_ONLY:(.*)>$" "\\1" _lib "${_lib}")
    if(_lib MATCHES "^\\$<" OR NOT TARGET ${_lib})
      continue()  # (a system library or a generator expression)
    endif()
    set_property(GLOBAL APPEND PROPERTY RF_LINK_TARGETS ${_lib})
    rf_collect_links(${_lib})
  endforeach()
endfunction()
if(ANDROID)
  rf_collect_links(main)
elseif(RF_IOS)
  rf_collect_links(raveform_ios)
elseif(RF_WEB)
  rf_collect_links(raveform_web)
else()
  rf_collect_links(raveform_desktop)
endif()
get_property(_rf_links GLOBAL PROPERTY RF_LINK_TARGETS)
if(RF_IOS)
  set(RF_LINKED_THIRD_PARTY MOLTENVK)  # (MoltenVK is linked by its path, not a target; libc++ is iOS's own)
elseif(RF_WEB)
  set(RF_LINKED_THIRD_PARTY LIBCXX EMSCRIPTEN)  # (Emscripten's runtime and libc++, linked into raveform.js and raveform.wasm)
else()
  set(RF_LINKED_THIRD_PARTY LIBCXX)  # (the C++ standard library: libc++_shared.so on Android, static on the desktop)
endif()
foreach(_lib IN LISTS _rf_links)
  if(_lib MATCHES "^raveform_")
    continue()
  elseif(_lib MATCHES "^SDL3?(::|_|-|$)" OR _lib MATCHES "^SDL_")
    list(APPEND RF_LINKED_THIRD_PARTY SDL)
  elseif(_lib STREQUAL "rf_volk")
    list(APPEND RF_LINKED_THIRD_PARTY VOLK VULKAN_HEADERS)
  elseif(_lib STREQUAL "rf_enet")
    list(APPEND RF_LINKED_THIRD_PARTY ENET)
  elseif(_lib MATCHES "^oboe")
    list(APPEND RF_LINKED_THIRD_PARTY OBOE)
  elseif(_lib MATCHES "^games-frame-pacing")
    list(APPEND RF_LINKED_THIRD_PARTY FRAME_PACING)
  else()
    message(FATAL_ERROR "credits: the build links ${_lib}, which has no credits entry (cmake/Credits.cmake, design/screens.md Credits (M7))")
  endif()
endforeach()
list(REMOVE_DUPLICATES RF_LINKED_THIRD_PARTY)
message(STATUS "credits: ${RF_LINKED_THIRD_PARTY}")
include(${RF_ROOT}/cmake/Credits.cmake)