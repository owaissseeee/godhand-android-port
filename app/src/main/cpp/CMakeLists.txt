cmake_minimum_required(VERSION 3.22.1)
project(GodHandAndroid LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Strip any -march=armv8.2-a* or -mtune=cortex-a78 injected by build.gradle.kts so Cortex-A53 (ARMv8.0-A) never stalls or traps!
string(REGEX REPLACE "-march=[^ ]+" "" CMAKE_C_FLAGS "${CMAKE_C_FLAGS}")
string(REGEX REPLACE "-march=[^ ]+" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
string(REGEX REPLACE "-mtune=[^ ]+" "" CMAKE_C_FLAGS "${CMAKE_C_FLAGS}")
string(REGEX REPLACE "-mtune=[^ ]+" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")

set(GODHAND_PERF_FLAGS "-O3 -march=armv8-a+crc+simd -mtune=cortex-a55 -ffast-math -fno-finite-math-only -fno-signed-zeros -fno-math-errno -fno-trapping-math -fomit-frame-pointer -fvisibility-inlines-hidden -fno-semantic-interposition -mbranch-protection=none -DNDEBUG")
set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${GODHAND_PERF_FLAGS}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${GODHAND_PERF_FLAGS}")

set(GODHAND_PGO_MODE "OFF" CACHE STRING "Clang IRPGO mode: OFF, GEN, or USE")
set(GODHAND_PGO_PROFILE "" CACHE FILEPATH "Merged .profdata path for GODHAND_PGO_MODE=USE")
if(GODHAND_PGO_MODE STREQUAL "GEN")
    message(STATUS "GodHand IRPGO: instrumentation GEN enabled (-fprofile-generate)")
    add_compile_options(-fprofile-generate)
    add_compile_definitions(GODHAND_PGO_GEN=1)
    add_link_options(-fprofile-generate)
elseif(GODHAND_PGO_MODE STREQUAL "USE")
    if(NOT EXISTS "${GODHAND_PGO_PROFILE}")
        message(FATAL_ERROR "GODHAND_PGO_MODE=USE requires valid -DGODHAND_PGO_PROFILE=<path.profdata>, got '${GODHAND_PGO_PROFILE}'")
    endif()
    message(STATUS "GodHand IRPGO: profile USE enabled (${GODHAND_PGO_PROFILE})")
    add_compile_options(-fprofile-use=${GODHAND_PGO_PROFILE} -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date)
    add_link_options(-fprofile-use=${GODHAND_PGO_PROFILE})
endif()

add_compile_options(
    -include ${CMAKE_CURRENT_SOURCE_DIR}/simd_arm64_compat.h
    -march=armv8-a+crc+simd
    -mtune=cortex-a55
    -mbranch-protection=none
    -O3
    -ffast-math
    -fno-finite-math-only
    -fno-signed-zeros
    -fno-math-errno
    -fno-trapping-math
    -ffp-contract=fast
    -fomit-frame-pointer
    -momit-leaf-frame-pointer
    -finline-functions
    -fvisibility-inlines-hidden
    -fno-semantic-interposition
    -fno-plt
    -moutline-atomics
    -Wno-unused-variable
    -Wno-unused-but-set-variable
    -Wno-sign-compare
    -Wno-unused-command-line-argument
)

add_link_options(
    -flto=thin
    -Wl,-Bsymbolic-functions
    -Wl,--icf=safe
    -Wl,--gc-sections
    -Wl,-O3
    -Wl,-z,noexecstack
    -Wl,-z,max-page-size=16384
    -Wl,-z,common-page-size=16384
)

# 1. Third-Party Libraries (adrenotools, oboe, pcsx2-gs-android)
add_subdirectory(thirdparty/adrenotools EXCLUDE_FROM_ALL)
add_subdirectory(thirdparty/oboe EXCLUDE_FROM_ALL)
add_subdirectory(thirdparty/pcsx2-gs-android)

# 2. PS2Recomp Runtime & IOP (ps2xRuntime, ps2xIOP)
add_subdirectory(runtime)

# 3. Recompiled SLUS_215.03 Unity Batches (65 batches) & SNR2 Module Unity Batches (81 modules)
file(GLOB GODHAND_UNITY_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/generated_unity/gh_unity_batch_*.cpp")
file(GLOB GODHAND_MODULE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/generated_modules_unity/gh_mod_unity_*.cpp")
file(GLOB GODHAND_HOST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/godhand/*.cpp")

set(KAMITE_RENDER_SOURCES
    src/kamite/render/vu1_programs.cpp
    src/kamite/render/scenery_strip.cpp
    src/kamite/render/character_skin.cpp
    src/kamite/render/character_specular.cpp
    src/kamite/render/clip_scenery.cpp
    src/kamite/render/native_render.cpp
)

set(KAMITE_NATIVE_SOURCES
    src/kamite/native/native.cpp
    src/kamite/native/recording.cpp
    src/kamite/native/draw_list.cpp
    src/kamite/native/effect_draws.cpp
    src/kamite/native/hud_draws.cpp
    src/kamite/native/screen_draws.cpp
    src/kamite/native/libvu0.cpp
    src/kamite/native/packet.cpp
    src/kamite/native/motion.cpp
    src/kamite/native/collision.cpp
    src/kamite/native/cloth.cpp
    src/kamite/game/effects/EspAnim.cpp
    src/kamite/audio/cri_native.cpp
    src/kamite/audio/iop_report.cpp
    src/kamite/audio/snd_native.cpp
    src/kamite/audio/spu2.cpp
    src/kamite/sio/controllers.cpp
    src/kamite/sio/dualshock2.cpp
    src/kamite/sio/pad_native.cpp
)

set_source_files_properties(${KAMITE_RENDER_SOURCES} ${KAMITE_NATIVE_SOURCES} PROPERTIES
    COMPILE_DEFINITIONS "KAMITE_RELEASE=1"
)

# Native VU1/EE code relies on exact VU single-step rounding and IEEE FPCR control (no FMA contraction or fast-math).
set_source_files_properties(
    src/kamite/render/scenery_strip.cpp
    src/kamite/render/character_skin.cpp
    src/kamite/render/character_specular.cpp
    src/kamite/render/clip_scenery.cpp
    src/kamite/native/libvu0.cpp
    src/kamite/native/packet.cpp
    src/kamite/native/motion.cpp
    src/kamite/native/collision.cpp
    src/kamite/native/cloth.cpp
    src/kamite/game/effects/EspAnim.cpp
    src/kamite/audio/cri_native.cpp
    src/kamite/audio/snd_native.cpp
    src/kamite/sio/pad_native.cpp
    PROPERTIES COMPILE_OPTIONS "-fno-fast-math;-fsigned-zeros;-ffp-contract=off"
)

set_source_files_properties(${GODHAND_UNITY_SOURCES} ${GODHAND_MODULE_SOURCES} PROPERTIES
    COMPILE_FLAGS "-O3 -ffast-math -fno-finite-math-only -mtune=cortex-a55 -falign-functions=16 -fno-stack-protector"
)

add_library(godhand_android SHARED
    jni_bridge.cpp
    godhand_patches_mobile.cpp
    snr2_unified_registry.cpp
    src/main.cpp
    src/godhand/cheats_engine.cpp
    src/godhand/frame_patches.cpp
    src/godhand/freeze_watchdog.cpp
    src/godhand/save_state_manager.cpp
    src/godhand/menu_touch_controller.cpp
    ${GODHAND_HOST_SOURCES}
    ${KAMITE_RENDER_SOURCES}
    ${KAMITE_NATIVE_SOURCES}
    ${GODHAND_UNITY_SOURCES}
    ${GODHAND_MODULE_SOURCES}
)

target_include_directories(godhand_android PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/godhand
    ${CMAKE_CURRENT_SOURCE_DIR}/generated
    ${CMAKE_CURRENT_SOURCE_DIR}/generated_modules
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/ps2xRuntime/include
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/ps2xRuntime/src/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/runtime/ps2xIOP/include
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/simde
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/pcsx2-gs-android/include
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/adrenotools/include
    ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/oboe/include
)

target_link_libraries(godhand_android PRIVATE
    ps2_runtime
    ps2_iop
    pcsx2gs
    adrenotools
    oboe
    android
    nativewindow
    vulkan
    EGL
    GLESv3
    log
    dl
    z
)

# 4. Ahead-Of-Time (AOT) Recompiled VU1 Microprograms
file(GLOB GODHAND_VU1_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/generated/vu1/*.cpp")
if(GODHAND_VU1_SOURCES)
    add_library(godhand_vu1_code STATIC ${GODHAND_VU1_SOURCES})
    target_compile_options(godhand_vu1_code PRIVATE
        -O3
        -fomit-frame-pointer
        -finline-functions
        -fno-stack-protector
        -ffast-math
        -fno-finite-math-only
        -fno-signed-zeros
        -fno-math-errno
        -fno-trapping-math
        -mtune=cortex-a55
        -falign-functions=16
    )
    target_include_directories(godhand_vu1_code PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/runtime/ps2xRuntime/src/lib/vu
        ${CMAKE_CURRENT_SOURCE_DIR}/runtime/ps2xRuntime/include
        ${CMAKE_CURRENT_SOURCE_DIR}/runtime/ps2xRuntime/src/lib
        ${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/simde
    )
    target_link_libraries(godhand_vu1_code PUBLIC ps2_runtime)
    target_link_libraries(godhand_android PRIVATE godhand_vu1_code)
    target_compile_definitions(godhand_android PRIVATE GODHAND_HAS_VU1_PROGRAMS=1)
endif()