cmake_minimum_required(VERSION 3.24)
project(SCCTVR LANGUAGES C CXX)

# The game is a 32-bit process, so everything that loads into it must be x86.
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "SCCT-VR must be built as 32-bit (x86). Use the 'x86' preset.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# Static CRT: no Visual C++ redistributable needed on the player's PC.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_compile_options(/utf-8 /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX)
add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/W4> $<$<COMPILE_LANGUAGE:CXX>:/permissive->)

# Vendored MinHook v1.3.4 (BSD-2-Clause), x86 sources only. Built as-is, warnings off.
add_library(minhook STATIC
  third_party/minhook/src/buffer.c
  third_party/minhook/src/hook.c
  third_party/minhook/src/trampoline.c
  third_party/minhook/src/hde/hde32.c
)
target_include_directories(minhook PUBLIC third_party/minhook/include)
target_compile_options(minhook PRIVATE /W0)

# Shared core used by the mod DLL and the unit tests.
add_library(scctvr_core STATIC
  src/core/json.cpp
  src/core/config.cpp
  src/core/exe_check.cpp
  src/diagnostics/log.cpp
  src/input/action_map.cpp
  src/sim/sim_script.cpp
  src/comfort/comfort_logic.cpp
  src/gestures/gesture_logic.cpp
  src/interact/door_logic.cpp
  src/traversal/traversal_logic.cpp
  src/ui/vr_menu_logic.cpp
  src/ui/action_wheel_logic.cpp
)
target_include_directories(scctvr_core PUBLIC src)
target_link_libraries(scctvr_core PUBLIC bcrypt shell32 ole32)

# The mod: a d3d9.dll proxy loaded by splintercell3.exe from its System folder.
add_library(scctvr_d3d9 SHARED
  src/core/dllmain.cpp
  src/core/mod.cpp
  src/core/d3d9_proxy.cpp
  src/core/d3d9.def
  src/core/ue_reflect.cpp
  src/core/recon.cpp
  src/diagnostics/stack.cpp
  src/diagnostics/crash.cpp
  src/diagnostics/profiler.cpp
  src/render/device_hooks.cpp
  src/render/camera_hook.cpp
  src/render/stereo.cpp
  src/input/openxr_probe.cpp
  src/input/xr_session.cpp
  src/locomotion/locomotion.cpp
  src/interact/model_capture.cpp
  src/input/dinput_inject.cpp
  src/input/pointer.cpp
  src/input/buttons.cpp
  src/sim/sim.cpp
  src/comfort/comfort.cpp
  src/gestures/gestures.cpp
  src/interact/touch.cpp
  src/interact/throwing.cpp
  src/interact/markers.cpp
  src/interact/doors.cpp
  src/traversal/traversal.cpp
  src/body/sam_hands.cpp
  src/body/hand_palette.cpp
  src/body/glove_swap.cpp
  src/interact/grab_takedown.cpp
  src/debug/debug_menu.cpp
  src/interact/bodies.cpp
  src/render/copy16.cpp
  src/render/fxaa.cpp
  src/render/managed_pool.cpp
  src/render/gloves.cpp
  src/render/mesh.cpp
  src/render/gun_models.cpp
  src/render/hud_font.cpp
  src/weapons/weapons.cpp
  src/ui/wrist.cpp
  src/ui/vr_menu.cpp
  src/ui/action_wheel.cpp
  src/audio/menu_sounds.cpp
)
set_target_properties(scctvr_d3d9 PROPERTIES OUTPUT_NAME d3d9)
# OpenXR SDK 1.1.63 headers (Apache-2.0); no loader is linked (direct runtime negotiation).
target_include_directories(scctvr_d3d9 PRIVATE third_party/openxr/include)
target_link_libraries(scctvr_d3d9 PRIVATE scctvr_core minhook d3d11 dxgi dxguid windowscodecs winmm)
# Exports come from d3d9.def; avoid MSVC's decorated stdcall names.
# Release builds keep full debug info in build/ (d3d9.pdb + d3d9.map, never installed) so crash
# offsets from the log can be mapped to source lines.
target_compile_options(scctvr_d3d9 PRIVATE $<$<CONFIG:Release>:/Zi>)
target_link_options(scctvr_d3d9 PRIVATE /SAFESEH:NO $<$<CONFIG:Release>:/DEBUG /OPT:REF /OPT:ICF /MAP>)

# Recon tool: read-only class dump of the game's UnrealScript packages.
add_executable(udump tools/udump.cpp)
# Recon tool: read-only probe of the running game's memory from outside, so recon needs no restarts.
add_executable(memprobe tools/memprobe.cpp)
# 7l: reads SCCTVRsam_capture.bin offline (layout, palette slots, posed OBJ and previews; a zoom on one draw).
add_executable(samcap tools/samcap.cpp)
# 7t: frames (and a contact sheet) out of a recorded clip, to look at playtest clips.
add_executable(clipframes tools/clipframes.cpp)
# 8h: the desktop hand tool - sliders for fingers and item placement, written live into user.json.
add_executable(handtool WIN32 tools/handtool.cpp)
set_target_properties(handtool PROPERTIES OUTPUT_NAME "SCCTVR-HandTool")

# Unit checks: pure logic, no game needed.
add_executable(scctvr_tests tests/test_main.cpp)
target_link_libraries(scctvr_tests PRIVATE scctvr_core)
target_compile_definitions(scctvr_tests PRIVATE SCCTVR_CONFIG_DIR="${CMAKE_SOURCE_DIR}/config")
