cmake_minimum_required(VERSION 3.24)
project(Winlanders LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# PowerPC -> C++ recompiler: a library (also linked into the runtime, which recompiles the player's own
# disc on first start: runtime/src/builder.cpp) and the ppcrecomp command line for development.
add_library(ppcrecomp_core STATIC
    recomp/src/main.cpp
    recomp/src/decode.cpp
    recomp/src/image.cpp
    recomp/src/analysis.cpp
    recomp/src/emit.cpp
)
target_include_directories(ppcrecomp_core PUBLIC recomp/src)
add_executable(ppcrecomp recomp/src/cli.cpp)
target_link_libraries(ppcrecomp PRIVATE ppcrecomp_core)

# Dear ImGui (in-game menu): the release source folder under third_party\.
file(GLOB IMGUI_DIR_CANDIDATES LIST_DIRECTORIES true "${CMAKE_SOURCE_DIR}/third_party/imgui*")
list(SORT IMGUI_DIR_CANDIDATES)
list(GET IMGUI_DIR_CANDIDATES -1 IMGUI_DIR)

# Game code (development only; never part of a release). ppcrecomp's output for each game is built into
# game\<module>.dll exactly as the runtime builds it on a player's PC (runtime/src/builder.cpp: keep the flags
# in step): freestanding, no CRT, loaded at start-up by runtime/src/game_dll.cpp.
set(WINLANDERS_GENERATED_DIR "${CMAKE_SOURCE_DIR}/generated" CACHE PATH "ppcrecomp output directory")
set(WINLANDERS_GAMES ssa giants)
foreach(game ${WINLANDERS_GAMES})
    file(GLOB game_sources CONFIGURE_DEPENDS "${WINLANDERS_GENERATED_DIR}/${game}/*.cpp")
    if(game_sources AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_library(game_${game} SHARED ${game_sources} runtime/game_sdk/crt_stub.cpp)
        target_include_directories(game_${game} PRIVATE runtime/include "${WINLANDERS_GENERATED_DIR}/${game}")
        target_compile_definitions(game_${game} PRIVATE WL_GAME_DLL WL_FREESTANDING)
        # Generated code: lots of labels/gotos; FMA is exact for Broadway's fused multiply-add.
        target_compile_options(game_${game} PRIVATE /X /GS- /GR- /Zl -mfma -mavx2 -mlzcnt -clang:-fno-math-errno -fno-strict-aliasing
                               -Wno-unused-label -Wno-unused-variable)
        target_link_options(game_${game} PRIVATE /NOENTRY /NODEFAULTLIB /OPT:REF /OPT:NOICF)
        set_target_properties(game_${game} PROPERTIES OUTPUT_NAME ${game} RUNTIME_OUTPUT_DIRECTORY "${CMAKE_SOURCE_DIR}/game"
                              MSVC_RUNTIME_LIBRARY "")
    endif()
endforeach()
# Native runtime. It contains no game code: that is built on the player's PC into game\<module>.dll.
add_executable(winlanders
    runtime/src/runtime.cpp
    runtime/src/memory.cpp
    runtime/src/hw.cpp
    runtime/assets/winlanders.rc
    runtime/src/audio.cpp
    runtime/src/config.cpp
    runtime/src/gpu_thread.cpp
    runtime/src/irq.cpp
    runtime/src/ios.cpp
    runtime/src/hle_thread.cpp
    runtime/src/hle_os.cpp
    runtime/src/debug.cpp
    runtime/src/disc.cpp
    runtime/src/wiidisc.cpp
    runtime/src/keys.cpp
    runtime/src/gx.cpp
    runtime/src/replay.cpp
    runtime/src/portal.cpp
    runtime/src/game.cpp
    runtime/src/game_dll.cpp
    runtime/src/builder.cpp
    runtime/src/launcher.cpp
    runtime/src/video/d3d11.cpp
    runtime/src/input.cpp
    runtime/src/video/texture.cpp
    runtime/src/ui/menu.cpp
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_win32.cpp
    ${IMGUI_DIR}/backends/imgui_impl_dx11.cpp
)
target_include_directories(winlanders PRIVATE runtime/src runtime/include "${IMGUI_DIR}")
target_link_libraries(winlanders PRIVATE ppcrecomp_core xaudio2 ole32 d3dcompiler dwmapi comctl32)
# Deep guest call chains run on the host stack.
# High-FPS variant (tools\build-highfps.cmd): configurable frame-rate cap, separate exe.
option(WINLANDERS_HIGHFPS "Build the high-FPS variant (winlanders-highfps.exe)" OFF)
if(WINLANDERS_HIGHFPS)
    target_compile_definitions(winlanders PRIVATE WL_HIGHFPS=1)
    set_target_properties(winlanders PROPERTIES OUTPUT_NAME winlanders-highfps)
endif()
# Windows app (no console window); main() stays the entry point. Logs go to winlanders.log.
target_link_options(winlanders PRIVATE /STACK:16777216 /DEBUG /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup)
# Shipped exes must not carry the build machine's paths or build time: record only the PDB's file name
# (not its full path) and a content hash instead of a link timestamp.
target_link_options(winlanders PRIVATE "/PDBALTPATH:%_PDB%" /Brepro)
target_compile_options(winlanders PRIVATE /Zi)
