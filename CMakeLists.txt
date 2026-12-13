# oratan - ReXGlue Recompiled Project
#
# SDK boilerplate lives in generated/rexglue.cmake.

cmake_minimum_required(VERSION 3.25)
project(oratan LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(generated/rexglue.cmake)

# Sources
set(ORATAN_SOURCES
    src/main.cpp
    src/branding.cpp
    src/game_files.cpp
    src/stl_compat.cpp
    src/debug_tools.cpp
    src/frame_stats.cpp
    src/scene_capture.cpp
    src/scene_capture_writer.cpp
    src/options_menu.cpp
    src/settings.cpp
    src/dual_monitor.cpp
    src/relaunch.cpp
    src/local_versus.cpp
    src/select_pages.cpp
    src/replay.cpp
    src/robot_probe.cpp
    src/state_hash.cpp
    src/tick_hooks.cpp
    src/system_link.cpp
    src/netplay.cpp
    src/decomp/decomp.cpp
    src/decomp/game_flow.cpp
    src/decomp/menu.cpp
    src/decomp/robot_camera.cpp
    src/decomp/robot_control.cpp
    src/decomp/robot_damage.cpp
    src/decomp/robot_effects.cpp
    src/decomp/robot_input.cpp
    src/decomp/robot_motion.cpp
    src/decomp/robot_move_number.cpp
    src/decomp/robot_states.cpp
    src/decomp/robot_weapon_gauges_and_ranges.cpp
    src/decomp/robot_loader.cpp
)

if(WIN32)
    # Version info resource. The toolchain is clang/lld, so prefer LLVM's
    # resource compiler (MSVC's rc.exe may not be on PATH).
    if(NOT CMAKE_RC_COMPILER)
        set(CMAKE_RC_COMPILER "llvm-rc")
    endif()
    enable_language(RC)
    add_executable(oratan WIN32 ${ORATAN_SOURCES} src/oratan.rc)
else()
    add_executable(oratan ${ORATAN_SOURCES})
endif()

rexglue_setup_target(oratan GPU_PLUGINS xenos)

option(ORATAN_OPENXR "Build third-person VR support for Windows D3D12" OFF)
if(ORATAN_OPENXR)
    if(NOT WIN32)
        message(FATAL_ERROR "Oratan OpenXR requires the Windows D3D12 renderer")
    endif()
    find_package(OpenXR REQUIRED CONFIG)
    target_sources(oratan PRIVATE src/vr.cpp src/vr_graphics.cpp)
    target_compile_definitions(oratan PRIVATE ORATAN_OPENXR=1)
    target_link_libraries(oratan PRIVATE OpenXR::openxr_loader d3d11 d3d12 dxgi d3dcompiler delayimp)
    target_link_options(oratan PRIVATE "LINKER:/delayload:openxr_loader.dll")
    add_custom_command(TARGET oratan POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:OpenXR::openxr_loader>" "$<TARGET_FILE_DIR:oratan>"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_CURRENT_SOURCE_DIR}/Start VR.bat" "$<TARGET_FILE_DIR:oratan>"
        VERBATIM)
endif()

if(WIN32)
    target_link_libraries(oratan PRIVATE ws2_32 shell32)  # netplay sockets; relaunch argv
endif()

# Window title without the SDK build tag (see src/sdk_version_override.h).
set_source_files_properties("${REXGLUE_SHARE_DIR}/rex_app.cpp"
    TARGET_DIRECTORY oratan
    PROPERTIES COMPILE_OPTIONS
        "-include;${CMAKE_CURRENT_SOURCE_DIR}/src/sdk_version_override.h")
