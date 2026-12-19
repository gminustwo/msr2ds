# msr-native: Samus Returns on a Woohoo! Flight School-style runtime (no emulator). The game's code is the module
# the launcher builds from the player's dump (tools/msr/recomp/build_module.py); this program contains none of it.
#   cmake -S native -B build-native -G Ninja && cmake --build build-native
# Compilers: GCC or Clang (MinGW-w64 on Windows). Needs SDL3, Vulkan headers and loader, glslc.
cmake_minimum_required(VERSION 3.16)
project(msr_native C CXX)
set(MSR_NATIVE_VERSION "2.5.9")   # the launcher shows it; the native code's module.json records it
# Where the launcher looks for newer releases (GitHub owner/repository; its releases must be public): their packages,
# as tools/package names them, update the installation in place (launcher.cpp)
set(MSR_UPDATE_REPO "gminustwo/msr2ds" CACHE STRING "GitHub repository whose releases the launcher offers as updates")
# Discord Rich Presence (runtime/msr/discord.cpp): the project's application on Discord's developer portal (empty: none),
# and its server's invite (the launcher's Join the Discord button)
set(MSR_DISCORD_APP_ID "1574171696209076305" CACHE STRING "Discord application ID for Rich Presence (empty: no Rich Presence)")
set(MSR_DISCORD_INVITE "https://discord.gg/u5SzfU66ZJ" CACHE STRING "The project's Discord invite (empty: no button)")
# Bug reports from the launcher (launcher.cpp, the bug reports section): the client ID of the project's GitHub App the
# player signs in to (GitHub's device sign-in; it opens issues on MSR_UPDATE_REPO and makes the log's gist). Empty: the
# REPORT tab opens the repository's bug report form instead.
set(MSR_REPORT_CLIENT_ID "Iv23li7RlomfomIysbBr" CACHE STRING "GitHub App client ID for the launcher's bug reports (empty: the web form)")
# Online co-op's link (runtime/msr/coop_net.cpp, runtime/netrelay.cpp): libdatachannel over Mbed TLS, static, built by
# tools/build_netdeps.sh into MSR_NETDEPS. Without them the program still builds: online co-op is left out (the CO-OP tab
# says so).
set(MSR_NETDEPS "" CACHE STRING "tools/build_netdeps.sh's prefix: online co-op (empty: left out)")
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()
# Paths in the builder's home folder stay out of the program: a dependency built from source there names its files in
# its assert messages (SDL's did: the AppImages through 2.2.0's first build held /home/<name>/.../SDL/src/...). Linux and
# macOS; Windows and Android builds take their dependencies from elsewhere.
if(NOT CMAKE_HOST_WIN32 AND NOT "$ENV{HOME}" STREQUAL "" AND NOT "$ENV{HOME}" STREQUAL "/" AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
  add_compile_options("-ffile-prefix-map=$ENV{HOME}=~")
endif()

set(MSR_AOT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/arm/msr_aot)
# The module is accepted only when it was compiled against the same aot_runtime.h (as src/core/CMakeLists.txt checks).
file(READ ${MSR_AOT_DIR}/aot_runtime.h MSR_AOT_RUNTIME_TEXT)
string(REPLACE "\r" "" MSR_AOT_RUNTIME_TEXT "${MSR_AOT_RUNTIME_TEXT}")
# On AArch64 (the Android app) aot_runtime.h's SSE intrinsics are a64/msr_sse_a64.h's: that header is part of the
# runtime the native code must match, as build_module.py --target android-arm64 hashes it.
set(MSR_A64 OFF)
if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(MSR_A64 ON)
    file(READ ${MSR_AOT_DIR}/a64/msr_sse_a64.h MSR_A64_TEXT)
    string(REPLACE "\r" "" MSR_A64_TEXT "${MSR_A64_TEXT}")
    string(APPEND MSR_AOT_RUNTIME_TEXT "${MSR_A64_TEXT}")
endif()
string(SHA256 MSR_AOT_RUNTIME_SHA256 "${MSR_AOT_RUNTIME_TEXT}")
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)   # inside the main build, src/core already depends on it
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${MSR_AOT_DIR}/aot_runtime.h)
endif()

find_package(Threads REQUIRED)
# The Switch (homebrew, an .nro run by Atmosphere's homebrew loader; devkitPro's Switch.cmake): no Vulkan there, so the
# renderer is OpenGL (Mesa, through SDL 2's EGL); the Vulkan code still compiles against the headers alone, its functions
# loaded at run time as on Android (none are found). MSR_VULKAN_HEADERS: a folder holding vulkan/vulkan.h (the Vulkan SDK's
# Include).
if (NINTENDO_SWITCH)
    set(CMAKE_DL_LIBS "")   # (dlopen and dlsym are nx.c's)
    set(MSR_VULKAN_HEADERS "$ENV{VULKAN_SDK}/Include" CACHE PATH "The Vulkan headers for the Switch build (a folder holding vulkan/vulkan.h)")
    if (NOT EXISTS ${MSR_VULKAN_HEADERS}/vulkan/vulkan.h)
        message(FATAL_ERROR "msr-native: the Switch build needs the Vulkan headers: MSR_VULKAN_HEADERS (${MSR_VULKAN_HEADERS})")
    endif()
    add_library(Vulkan::Headers INTERFACE IMPORTED)
    set_target_properties(Vulkan::Headers PROPERTIES INTERFACE_INCLUDE_DIRECTORIES ${MSR_VULKAN_HEADERS})
    add_library(Vulkan::Vulkan ALIAS Vulkan::Headers)
else()
    find_package(Vulkan REQUIRED)
endif()
# Windows (MinGW): vulkan-1.dll delay-loaded, loaded at the first Vulkan call instead of when the program starts. A PC
# whose graphics have no Vulkan driver often has no vulkan-1.dll at all (Intel HD 4600, #57), and Windows then refused to
# start the program ("vulkan-1.dll was not found") before it could present with OpenGL. Without the DLL, SDL makes no
# Vulkan window and vk_open returns before any Vulkan call (video.c). The delay-load import library is made from the
# Vulkan import library's functions (dlltool; __delayLoadHelper2 is MinGW's libdelayimp). Elsewhere, linked as usual.
set(MSR_VULKAN_LIB Vulkan::Vulkan)
if (WIN32 AND MINGW)
    execute_process(COMMAND ${CMAKE_NM} -g ${Vulkan_LIBRARY} OUTPUT_VARIABLE MSR_VK_NM RESULT_VARIABLE MSR_VK_R)
    string(REGEX MATCHALL "[ \t]T[ \t]vk[A-Za-z0-9_]+" MSR_VK_SYMS "${MSR_VK_NM}")
    if (MSR_VK_R OR NOT MSR_VK_SYMS)
        message(FATAL_ERROR "msr-native: no Vulkan functions listed in ${Vulkan_LIBRARY} (${CMAKE_NM})")
    endif()
    list(TRANSFORM MSR_VK_SYMS REPLACE "^[ \t]T[ \t]" "")
    list(REMOVE_DUPLICATES MSR_VK_SYMS)
    list(JOIN MSR_VK_SYMS "\n" MSR_VK_DEF)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/vulkan-1.def "LIBRARY vulkan-1.dll\nEXPORTS\n${MSR_VK_DEF}\n")
    execute_process(COMMAND ${CMAKE_DLLTOOL} --input-def vulkan-1.def --dllname vulkan-1.dll --output-delaylib libvulkan-1-delay.a
                    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} RESULT_VARIABLE MSR_VK_R)
    if (MSR_VK_R)
        message(FATAL_ERROR "msr-native: ${CMAKE_DLLTOOL} could not make vulkan-1.dll's delay-load library")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${Vulkan_LIBRARY})
    add_library(msr_vulkan_delay INTERFACE)
    target_link_libraries(msr_vulkan_delay INTERFACE Vulkan::Headers ${CMAKE_CURRENT_BINARY_DIR}/libvulkan-1-delay.a delayimp)
    set(MSR_VULKAN_LIB msr_vulkan_delay)
endif()
# The Android app: Vulkan through volk (externals/volk), every Vulkan function a pointer loaded at run time (runtime/vk_load.c),
# from the system's libvulkan.so or from a GPU driver the player installed (libadrenotools, below). Elsewhere linked as above;
# -DMSR_VOLK=ON takes the Android app's way on a PC (a check of it where the game can be run).
if (ANDROID OR NINTENDO_SWITCH)
    set(MSR_VOLK_DEFAULT ON)
else()
    set(MSR_VOLK_DEFAULT OFF)
endif()
option(MSR_VOLK "Vulkan's functions loaded at run time (volk), not linked" ${MSR_VOLK_DEFAULT})
if (MSR_VOLK)
    set(MSR_VULKAN_LIB Vulkan::Headers)
endif()
# SDL3 (2026-12-12, #120: the new Steam Controller and other pads SDL 2 does not know), the system's or built from a source
# folder (static: nothing to ship), e.g. for an AppImage on a system without SDL3's headers
set(MSR_SDL3_SOURCE "" CACHE PATH "Build SDL3 statically from this source folder instead of using the system's")
if (ANDROID AND NOT MSR_SDL3_SOURCE)
    message(FATAL_ERROR "msr-native: the Android app needs MSR_SDL3_SOURCE (SDL 3's source; its Java side is the app's)")
endif()
if (NINTENDO_SWITCH)   # SDL 3's source with tools/switch/sdl3-switch.patch; Mesa's EGL and OpenGL for its window
    if (NOT MSR_SDL3_SOURCE)
        message(FATAL_ERROR "msr-native: the Switch build needs MSR_SDL3_SOURCE (SDL 3.4.18's source with tools/switch/sdl3-switch.patch applied)")
    endif()
    set(SWITCH TRUE)   # (the patch's name for the platform)
    set(MSR_SWITCH_GL ${DEVKITPRO}/portlibs/switch/lib/libEGL.a ${DEVKITPRO}/portlibs/switch/lib/libglapi.a ${DEVKITPRO}/portlibs/switch/lib/libdrm_nouveau.a stdc++)
endif()
if (MSR_SDL3_SOURCE AND NOT TARGET SDL3::SDL3)
    if (ANDROID)   # libSDL3.so beside the program's libmain.so, as SDL's Java side (SDLActivity) loads them
        set(SDL_SHARED ON CACHE BOOL "" FORCE)
        set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    else()
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(SDL_DEPS_SHARED ON CACHE BOOL "" FORCE)   # (the system's X11, Wayland, sound... loaded at run time)
    endif()
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    add_subdirectory(${MSR_SDL3_SOURCE} ${CMAKE_CURRENT_BINARY_DIR}/sdl3 EXCLUDE_FROM_ALL)
endif()
if (NOT TARGET SDL3::SDL3)
    find_package(SDL3 REQUIRED)
endif()
if (ANDROID AND NOT GLSLC)   # the Android app: the NDK's own (shader-tools/<host>/glslc)
    file(GLOB MSR_NDK_GLSLC ${ANDROID_NDK}/shader-tools/*/glslc ${ANDROID_NDK}/shader-tools/*/glslc.exe)
    if (MSR_NDK_GLSLC)
        list(GET MSR_NDK_GLSLC 0 MSR_NDK_GLSLC)
        set(GLSLC ${MSR_NDK_GLSLC} CACHE FILEPATH "glslc")
    endif()
endif()
find_program(GLSLC glslc)
if (NOT GLSLC)
    # glslangValidator instead (Linux build environments often have only glslang-tools): SPIR-V, then the same C
    # initializer glslc -mfmt=c writes (cmake/spv2inc.cmake)
    find_program(GLSLANG glslangValidator REQUIRED)
endif()

set(SH ${CMAKE_CURRENT_SOURCE_DIR}/runtime/shaders)
set(SHO ${CMAKE_CURRENT_BINARY_DIR}/shaders)
# out: the .inc name; src: the shader; env: the Vulkan version it is for (vulkan1.3, vulkan1.1); extra: defines
function(msr_shader out src env)
  if (GLSLC)
    add_custom_command(OUTPUT ${SHO}/${out}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${SHO}
      COMMAND ${GLSLC} --target-env=${env} -O ${ARGN} -mfmt=c -o ${SHO}/${out} ${SH}/${src}
      DEPENDS ${SH}/${src} ${SH}/fsr/ffx_a.h ${SH}/fsr/ffx_fsr1.h)
  else()
    add_custom_command(OUTPUT ${SHO}/${out}
      COMMAND ${CMAKE_COMMAND} -E make_directory ${SHO}
      COMMAND ${GLSLANG} -V --target-env ${env} ${ARGN} -o ${SHO}/${out}.spv ${SH}/${src}
      COMMAND ${CMAKE_COMMAND} -DIN=${SHO}/${out}.spv -DOUT=${SHO}/${out} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/spv2inc.cmake
      DEPENDS ${SH}/${src} ${SH}/fsr/ffx_a.h ${SH}/fsr/ffx_fsr1.h ${CMAKE_CURRENT_SOURCE_DIR}/cmake/spv2inc.cmake)
  endif()
endfunction()
# The PICA renderer's shaders twice: for Vulkan 1.3 (SPIR-V 1.6; pica.frag's discard becomes a demote to helper
# invocation) and for the Vulkan 1.1 mode (SPIR-V 1.3, *.11.inc; runtime/vk_rp.h). The presenter's are the same for both
# (SPIR-V 1.3: they use nothing newer).
# On Macs pica.frag's generic pipeline makes its selections with selects (pica.frag GENERIC_SELECTS: Apple's GPUs ran it
# about 13 times as long as a specialized pipeline); elsewhere its SPIR-V is as before.
if (APPLE)
  set(MSR_FRAG_DEFS -DGENERIC_SELECTS)
else()
  set(MSR_FRAG_DEFS "")
endif()
foreach(sh pica.vert pica_vs.vert)
  msr_shader(${sh}.inc ${sh} vulkan1.3)
  msr_shader(${sh}.11.inc ${sh} vulkan1.1)
endforeach()
msr_shader(pica.frag.inc pica.frag vulkan1.3 ${MSR_FRAG_DEFS})
msr_shader(pica.frag.11.inc pica.frag vulkan1.1 ${MSR_FRAG_DEFS})
msr_shader(pica_nd.frag.inc pica.frag vulkan1.3 -DNO_FRAG_DEPTH ${MSR_FRAG_DEFS})
msr_shader(pica_nd.frag.11.inc pica.frag vulkan1.1 -DNO_FRAG_DEPTH ${MSR_FRAG_DEFS})
msr_shader(pica_simple.frag.inc pica_simple.frag vulkan1.1)   # PWR_VK_DBG=simplefs (a GPU cost test), for both modes
foreach(sh present.vert present.frag fsr_easu.frag fsr_rcas.frag msr.vert msr.frag hdr.frag)
  msr_shader(${sh}.inc ${sh} vulkan1.1)
endforeach()

# OpenGL 3.3 (runtime/video_gl.c, pica_gl.c, gl_load.c): presentation and the PICA renderer where Vulkan has no 1.3 device
# (--renderer=auto, or opengl), with the shaders as GLSL text (cmake/glsl2inc.cmake) the driver compiles. Windows and Linux.
if (WIN32 OR NINTENDO_SWITCH OR (UNIX AND NOT APPLE AND NOT ANDROID))
    set(MSR_OPENGL_DEFAULT ON)
else()
    set(MSR_OPENGL_DEFAULT OFF)
endif()
option(MSR_OPENGL "OpenGL presentation as well as Vulkan's" ${MSR_OPENGL_DEFAULT})
set(MSR_GL_SOURCES "")
if (MSR_OPENGL)
    foreach(sh present.vert present.frag msr.vert msr.frag fsr_easu.frag fsr_rcas.frag pica.vert pica.frag pica_vs.vert)
        add_custom_command(OUTPUT ${SHO}/${sh}.glsl.inc
          COMMAND ${CMAKE_COMMAND} -E make_directory ${SHO}
          COMMAND ${CMAKE_COMMAND} -DIN=${SH}/${sh} -DOUT=${SHO}/${sh}.glsl.inc -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/glsl2inc.cmake
          DEPENDS ${SH}/${sh} ${SH}/fsr/ffx_a.h ${SH}/fsr/ffx_fsr1.h ${CMAKE_CURRENT_SOURCE_DIR}/cmake/glsl2inc.cmake)
        list(APPEND MSR_GL_SOURCES ${SHO}/${sh}.glsl.inc)
    endforeach()
    list(APPEND MSR_GL_SOURCES runtime/video_gl.c runtime/gl_load.c runtime/pica_gl.c)
endif()

set(MSR_NATIVE_SOURCES
  runtime/main.c runtime/kernel.c runtime/services.c runtime/fs.c runtime/dump.c runtime/gsp.c runtime/pica.c runtime/video.c
  runtime/dsp.c runtime/pica_sw.c runtime/input.c runtime/pica_vk.c runtime/pica_vsgen.c runtime/runtime.c
  runtime/stubs.c runtime/interp.c runtime/interp_full.c runtime/dispatch.cpp runtime/state.c runtime/state_saves.cpp runtime/vk_push.c runtime/vk_rp.c runtime/vk_diag.c runtime/tex_budget.c
  runtime/log.c runtime/release.c runtime/soc.c
  runtime/msr/settings.cpp runtime/msr/patches.cpp runtime/msr/compositor.cpp runtime/msr/cheats.cpp runtime/msr/coop.cpp runtime/msr/coop_game.cpp runtime/msr/coop_partner.cpp runtime/msr/coop_progress.cpp runtime/msr/coop_fight.cpp runtime/msr/coop_net.cpp runtime/netrelay.cpp runtime/msr/coop_menu.cpp runtime/msr/gui_assets.cpp runtime/msr/gui_tree.cpp runtime/msr/camera_fov.cpp runtime/msr/room_fog.cpp runtime/msr/draw_lists.cpp runtime/msr/minimap.cpp runtime/msr/glyphs.cpp
  runtime/msr/textures.cpp runtime/msr/touch_controls.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/cityhash.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/msr/touch_nav.cpp
  runtime/msr/ini.cpp runtime/msr/user_move.cpp runtime/msr/mods.cpp runtime/msr/patch.cpp runtime/msr/layered_fs.cpp runtime/msr/overlay_host.cpp
  runtime/msr/music.cpp runtime/msr/music_decoders.c
  runtime/msr/launcher.cpp runtime/msr/discord.cpp
  runtime/msr/save_sync.cpp runtime/recomp_saves/recomp_saves_client.cpp runtime/recomp_saves/recomp_saves_sync.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/msr/overlay.cpp
  ${SHO}/pica.vert.inc ${SHO}/pica_vs.vert.inc ${SHO}/pica.frag.inc
  ${SHO}/present.vert.inc ${SHO}/present.frag.inc
  ${SHO}/fsr_easu.frag.inc ${SHO}/fsr_rcas.frag.inc ${SHO}/pica_nd.frag.inc ${SHO}/msr.vert.inc ${SHO}/msr.frag.inc
  ${SHO}/hdr.frag.inc ${SHO}/pica.vert.11.inc ${SHO}/pica_vs.vert.11.inc ${SHO}/pica.frag.11.inc ${SHO}/pica_nd.frag.11.inc ${SHO}/pica_simple.frag.inc
  ${MSR_GL_SOURCES})
if (ANDROID)
    # The Android app (native/android): this program as libmain.so, which SDL's Java side loads and runs (SDL_main);
    # runtime/android.c is what it asks of the app's Java side (MsrActivity)
    add_library(msr-native SHARED ${MSR_NATIVE_SOURCES} runtime/android.c)
    set_target_properties(msr-native PROPERTIES OUTPUT_NAME main)
    target_link_libraries(msr-native PRIVATE android log)
    # The guest's floating point as the 3DS computes it: no fused multiply-adds (AArch64 compilers fuse by default)
    target_compile_options(msr-native PRIVATE -ffp-contract=off)
    # its own functions and variables without a table lookup for each use (the game's library still finds them)
    target_link_options(msr-native PRIVATE "LINKER:-Bsymbolic")
elseif (NINTENDO_SWITCH)
    # The Switch: msr-native.nro, which Atmosphere's homebrew menu starts (runtime/nx.c: the user folder beside it,
    # the native code built on a PC for Android loaded as it is, the start again with other arguments for Play)
    add_executable(msr-native ${MSR_NATIVE_SOURCES} runtime/nx.c)
    target_compile_options(msr-native PRIVATE -ffp-contract=off)
    # every thread may run on each of the program's cores (nx.c __wrap_pthread_create)
    # (--wrap=rename: over a file that is there, which the Switch's own refuses: nx.c __wrap_rename)
    target_link_options(msr-native PRIVATE "LINKER:--wrap=pthread_create" "LINKER:--wrap=rename" "LINKER:--wrap=fchmod" "LINKER:--wrap=chmod")
    # OpenGL contexts that share their objects: devkitPro's EGL drops eglCreateContext's share_context (nx.c)
    target_link_options(msr-native PRIVATE "LINKER:--wrap=st_create_context")
    nx_generate_nacp(OUTPUT msr-native.nacp NAME "msr2ds" AUTHOR "gminustwo" VERSION "${MSR_NATIVE_VERSION}")
    nx_create_nro(msr-native NACP msr-native.nacp)
else()
    add_executable(msr-native ${MSR_NATIVE_SOURCES})
    if (MSR_A64 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # AArch64 Linux: the guest's floating point without fused multiply-adds, as on Android
        target_compile_options(msr-native PRIVATE -ffp-contract=off)
    endif()
endif()
if (MSR_VOLK)
    # Every source sees volk's function pointers in place of the Vulkan library's functions (a later vulkan.h adds
    # nothing); vk_load.c loads them, and Vulkan 1.3's from the device under their extensions' names where needed
    set(MSR_VOLK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../externals/volk)
    target_sources(msr-native PRIVATE ${MSR_VOLK_DIR}/volk.c runtime/vk_load.c)
    target_include_directories(msr-native PRIVATE ${MSR_VOLK_DIR})
    target_compile_definitions(msr-native PRIVATE MSR_VOLK VK_NO_PROTOTYPES MSR_VK13_FROM_DEVICE)
    target_compile_options(msr-native PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:SHELL:-include ${MSR_VOLK_DIR}/volk.h>")
elseif (ANDROID OR WIN32)
    # Vulkan 1.3's functions from the device, not the Vulkan library (runtime/vk13_load.c): Android's has none of them,
    # and Windows' may be older than 1.3, where the program must still start (and render on the CPU)
    target_sources(msr-native PRIVATE runtime/vk13_load.c)
    target_compile_definitions(msr-native PRIVATE MSR_VK13_FROM_DEVICE)
endif()
if (ANDROID)
    # libadrenotools (externals/libadrenotools, BSD 2-Clause): a GPU driver the player installed (an Adreno driver package,
    # as Azahar and Eden take them: Mesa's Turnip and the like) loaded in place of the phone's own. Its loader is a library
    # of its own, which vk_load.c opens only for such a driver: liblinkernsbypass, inside it, patches the system's linker
    # as it loads. Its two hooks keep the names it opens them by (libhook_impl.so, libmain_hook.so), beside libmain.so
    # in the app's native library folder (the app is packaged with its libraries unpacked: native/android/app).
    set(MSR_ADRENOTOOLS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../externals/libadrenotools)
    add_library(msr_linkernsbypass STATIC ${MSR_ADRENOTOOLS_DIR}/lib/linkernsbypass/android_linker_ns.cpp
                ${MSR_ADRENOTOOLS_DIR}/lib/linkernsbypass/elf_soname_patcher.cpp)
    set_target_properties(msr_linkernsbypass PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(msr_linkernsbypass PUBLIC ${MSR_ADRENOTOOLS_DIR}/lib/linkernsbypass)
    target_link_libraries(msr_linkernsbypass PUBLIC android dl log)
    add_library(msr_adrenotools SHARED ${MSR_ADRENOTOOLS_DIR}/src/driver.cpp)
    target_include_directories(msr_adrenotools PRIVATE ${MSR_ADRENOTOOLS_DIR}/include)
    target_link_libraries(msr_adrenotools PRIVATE msr_linkernsbypass)
    # (their static C++ runtime and liblinkernsbypass kept to themselves: only their own functions are seen)
    target_link_options(msr_adrenotools PRIVATE "LINKER:--exclude-libs,ALL")
    add_library(msr_hook_impl SHARED ${MSR_ADRENOTOOLS_DIR}/src/hook/hook_impl.cpp)
    set_target_properties(msr_hook_impl PROPERTIES OUTPUT_NAME hook_impl CXX_VISIBILITY_PRESET hidden)
    target_include_directories(msr_hook_impl PRIVATE ${MSR_ADRENOTOOLS_DIR}/include)
    target_link_libraries(msr_hook_impl PRIVATE msr_linkernsbypass)
    target_link_options(msr_hook_impl PRIVATE "LINKER:--exclude-libs,ALL")
    add_library(msr_main_hook SHARED ${MSR_ADRENOTOOLS_DIR}/src/hook/main_hook.c)
    set_target_properties(msr_main_hook PROPERTIES OUTPUT_NAME main_hook)
    target_link_options(msr_main_hook PRIVATE "LINKER:-z,global")
    target_link_libraries(msr_main_hook PRIVATE msr_hook_impl)
    add_dependencies(msr-native msr_adrenotools msr_hook_impl msr_main_hook)
endif()
if (MSR_A64)
    target_include_directories(msr-native BEFORE PRIVATE ${MSR_AOT_DIR}/a64)   # <emmintrin.h>, <xmmintrin.h>
endif()
# Samus Returns' features share src/msr's headers with the emulator-based build (msr/compat: the types they use).
target_include_directories(msr-native PRIVATE runtime/msr/compat runtime ${SHO} ${MSR_AOT_DIR}
                           ${CMAKE_CURRENT_SOURCE_DIR}/../src)
# The music mods' decoders (runtime/msr/music.cpp; externals/audio-decoders, unmodified: their warnings left out)
target_include_directories(msr-native PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../externals/audio-decoders)
set_source_files_properties(runtime/msr/music_decoders.c PROPERTIES COMPILE_OPTIONS "-w")
target_compile_definitions(msr-native PRIVATE _FILE_OFFSET_BITS=64 MSR_AOT_RUNTIME_SHA256="${MSR_AOT_RUNTIME_SHA256}" MSR_NATIVE
                           MSR_NATIVE_VERSION="${MSR_NATIVE_VERSION}" MSR_UPDATE_REPO="${MSR_UPDATE_REPO}")
# Only the two files that use them, so changing an ID rebuilds those two and not the whole game
set_source_files_properties(runtime/msr/launcher.cpp runtime/msr/discord.cpp PROPERTIES COMPILE_DEFINITIONS
                            "MSR_DISCORD_APP_ID=\"${MSR_DISCORD_APP_ID}\";MSR_DISCORD_INVITE=\"${MSR_DISCORD_INVITE}\";MSR_REPORT_CLIENT_ID=\"${MSR_REPORT_CLIENT_ID}\"")
# The log's first line names the build's commit and date (runtime/log.c): build_info.h, brought up to date before each build
add_custom_target(msr-build-info
    COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/.. -DOUT=${CMAKE_CURRENT_BINARY_DIR}/build_info.h
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_info.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/build_info.h VERBATIM)
add_dependencies(msr-native msr-build-info)
target_include_directories(msr-native PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
# Saved vertex shaders (pwr_shaders.bin) stay valid while their generator is the same: its source's hash, not the build time
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/runtime/pica_vsgen.c MSR_VSGEN_TEXT)
string(REPLACE "\r" "" MSR_VSGEN_TEXT "${MSR_VSGEN_TEXT}")
string(SHA256 MSR_VSGEN_SHA256 "${MSR_VSGEN_TEXT}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/runtime/pica_vsgen.c)
set_source_files_properties(runtime/pica_vsgen.c PROPERTIES COMPILE_DEFINITIONS MSR_VSGEN_SHA256="${MSR_VSGEN_SHA256}")
# The settings overlay is the emulator-based build's (src/msr/overlay.cpp) on Dear ImGui (externals/msr-imgui, unmodified
# upstream, MIT), its Vulkan functions loaded at run time as there.
set(MSR_IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../externals/msr-imgui)
add_library(msr_native_imgui STATIC ${MSR_IMGUI_DIR}/imgui.cpp ${MSR_IMGUI_DIR}/imgui_draw.cpp ${MSR_IMGUI_DIR}/imgui_tables.cpp
            ${MSR_IMGUI_DIR}/imgui_widgets.cpp ${MSR_IMGUI_DIR}/backends/imgui_impl_vulkan.cpp)
target_include_directories(msr_native_imgui SYSTEM PUBLIC ${MSR_IMGUI_DIR})
target_compile_definitions(msr_native_imgui PUBLIC IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
target_link_libraries(msr_native_imgui PUBLIC ${MSR_VULKAN_LIB})
if (MSR_OPENGL)   # its loader opens the system's OpenGL library itself
    target_sources(msr_native_imgui PRIVATE ${MSR_IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
    target_link_libraries(msr_native_imgui PUBLIC ${CMAKE_DL_LIBS})
    target_compile_definitions(msr-native PRIVATE MSR_OPENGL)
endif()
if (NINTENDO_SWITCH)   # what the Switch's C library lacks (runtime/switch/include: dlfcn.h, implemented in nx.c)
    target_include_directories(msr_native_imgui BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/runtime/switch/include)
    target_compile_definitions(msr_native_imgui PRIVATE IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS)   # (no other programs to open)
endif()
target_link_libraries(msr-native PRIVATE msr_native_imgui)
get_filename_component(MSR_NETDEPS "${MSR_NETDEPS}" ABSOLUTE BASE_DIR "${CMAKE_SOURCE_DIR}/..")   # (a relative one: from the repository)
if(MSR_NETDEPS AND EXISTS "${MSR_NETDEPS}/lib/libdatachannel.a")
  set_source_files_properties(runtime/netrelay.cpp PROPERTIES COMPILE_DEFINITIONS "NET_WEBRTC;RTC_STATIC"
                              INCLUDE_DIRECTORIES "${MSR_NETDEPS}/include")
  set(MSR_NET_LIBS ${MSR_NETDEPS}/lib/libdatachannel.a ${MSR_NETDEPS}/lib/libjuice.a ${MSR_NETDEPS}/lib/libusrsctp.a
                   ${MSR_NETDEPS}/lib/libmbedtls.a ${MSR_NETDEPS}/lib/libmbedx509.a ${MSR_NETDEPS}/lib/libmbedcrypto.a)
  if(WIN32)
    list(APPEND MSR_NET_LIBS ws2_32 iphlpapi bcrypt crypt32)
  endif()
  target_link_libraries(msr-native PRIVATE ${MSR_NET_LIBS})
  message(STATUS "online co-op: yes (${MSR_NETDEPS})")
else()
  message(STATUS "online co-op: no (no MSR_NETDEPS: tools/build_netdeps.sh)")
endif()
target_compile_options(msr-native PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wno-unused-result>)
target_link_libraries(msr-native PRIVATE Threads::Threads ${MSR_VULKAN_LIB} SDL3::SDL3 ${MSR_SWITCH_GL} m ${CMAKE_DL_LIBS})
# zstd's decoder, for compressed game files (.zcci, .zcxi: runtime/dump.c): built statically from a zstd source folder
# (MSR_ZSTD_SOURCE: the emulator-based build's externals/zstd; the Linux release, whose build system has no zstd
# headers), else the system's libzstd (MSYS2: mingw-w64-ucrt-x86_64-zstd; Linux: libzstd-dev)
set(MSR_ZSTD_SOURCE "" CACHE PATH "Build zstd's decoder statically from this source folder instead of using the system's")
if (MSR_ZSTD_SOURCE)
    file(GLOB MSR_ZSTD_FILES ${MSR_ZSTD_SOURCE}/lib/common/*.c ${MSR_ZSTD_SOURCE}/lib/decompress/*.c)
    add_library(msr_zstd STATIC ${MSR_ZSTD_FILES})
    target_include_directories(msr_zstd SYSTEM PUBLIC ${MSR_ZSTD_SOURCE}/lib)
    target_compile_definitions(msr_zstd PRIVATE ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0 XXH_NAMESPACE=ZSTD_)
    set_target_properties(msr_zstd PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(msr-native PRIVATE msr_zstd)
else()
    find_path(MSR_ZSTD_INCLUDE zstd.h)
    find_library(MSR_ZSTD_LIBRARY NAMES zstd)
    if (NOT MSR_ZSTD_INCLUDE OR NOT MSR_ZSTD_LIBRARY)
        message(FATAL_ERROR "msr-native: zstd is needed (libzstd, or MSR_ZSTD_SOURCE=<a zstd source folder>)")
    endif()
    target_include_directories(msr-native SYSTEM PRIVATE ${MSR_ZSTD_INCLUDE})
    target_link_libraries(msr-native PRIVATE ${MSR_ZSTD_LIBRARY})
endif()
# Save states are compressed with zlib when it is there (it comes with libpng)
find_package(ZLIB)
if (ZLIB_FOUND)
    target_compile_definitions(msr-native PRIVATE MSR_HAVE_ZLIB)
    target_link_libraries(msr-native PRIVATE ZLIB::ZLIB)
endif()
# Texture packs need libpng (MSYS2: mingw-w64-ucrt-x86_64-libpng; Linux: libpng-dev); without it they are left out.
# MSR_PNG_SOURCE: built statically from a libpng source folder (the Android app, whose NDK has zlib but no libpng)
set(MSR_PNG_SOURCE "" CACHE PATH "Build libpng statically from this source folder instead of using the system's")
if (MSR_PNG_SOURCE AND ZLIB_FOUND AND NOT TARGET PNG::PNG)
    set(PNG_SHARED OFF CACHE BOOL "" FORCE)
    set(PNG_STATIC ON CACHE BOOL "" FORCE)
    set(PNG_TESTS OFF CACHE BOOL "" FORCE)
    set(PNG_TOOLS OFF CACHE BOOL "" FORCE)
    set(PNG_FRAMEWORK OFF CACHE BOOL "" FORCE)
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
    add_subdirectory(${MSR_PNG_SOURCE} ${CMAKE_CURRENT_BINARY_DIR}/libpng EXCLUDE_FROM_ALL)
    set_target_properties(png_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(png_static PUBLIC ${MSR_PNG_SOURCE} ${CMAKE_CURRENT_BINARY_DIR}/libpng)
    add_library(PNG::PNG ALIAS png_static)
    set(PNG_FOUND TRUE)
else()
    find_package(PNG)
endif()
if (PNG_FOUND)
    target_compile_definitions(msr-native PRIVATE MSR_HAVE_PNG)
    target_link_libraries(msr-native PRIVATE PNG::PNG)
else()
    message(STATUS "msr-native: no libpng, texture packs are left out")
endif()
# Linux: the bottom screen on a panel the compositor leases (drm-lease-v1: a dual-screen handheld's second panel in
# gamescope), runtime/second_display_lease.c and runtime/drm_lease (Azahar's code, GPLv2 or later). Needs wayland-scanner
# and the wayland-client and libdrm headers to build (Debian: libwayland-dev, libwayland-bin, libdrm-dev; Fedora:
# wayland-devel, libdrm-devel). Both libraries are opened when the game runs, so the program
# still starts where they are missing. Without the headers it is left out.
if (UNIX AND NOT APPLE AND NOT ANDROID AND NOT NINTENDO_SWITCH)
    find_package(PkgConfig)
    if (PKG_CONFIG_FOUND)
        pkg_check_modules(MSR_LEASE_DEPS wayland-client libdrm)
    endif()
    find_program(MSR_WAYLAND_SCANNER wayland-scanner)
    if (MSR_LEASE_DEPS_FOUND AND MSR_WAYLAND_SCANNER)
        set(MSR_LEASE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/runtime/drm_lease)
        set(MSR_LEASE_GEN ${CMAKE_CURRENT_BINARY_DIR}/drm_lease)
        file(MAKE_DIRECTORY ${MSR_LEASE_GEN})
        add_custom_command(OUTPUT ${MSR_LEASE_GEN}/drm-lease-v1-client-protocol.h
            COMMAND ${MSR_WAYLAND_SCANNER} client-header ${MSR_LEASE_DIR}/drm-lease-v1.xml ${MSR_LEASE_GEN}/drm-lease-v1-client-protocol.h
            DEPENDS ${MSR_LEASE_DIR}/drm-lease-v1.xml)
        add_custom_command(OUTPUT ${MSR_LEASE_GEN}/drm-lease-v1-protocol.c
            COMMAND ${MSR_WAYLAND_SCANNER} private-code ${MSR_LEASE_DIR}/drm-lease-v1.xml ${MSR_LEASE_GEN}/drm-lease-v1-protocol.c
            DEPENDS ${MSR_LEASE_DIR}/drm-lease-v1.xml)
        target_sources(msr-native PRIVATE runtime/second_display_lease.c
            ${MSR_LEASE_DIR}/drm_display_surface.cpp ${MSR_LEASE_DIR}/drm_lease_client.cpp ${MSR_LEASE_DIR}/drm_lease_dl.cpp
            ${MSR_LEASE_DIR}/drm_lease_touch.cpp ${MSR_LEASE_DIR}/drm_lease_window.cpp
            ${MSR_LEASE_GEN}/drm-lease-v1-client-protocol.h ${MSR_LEASE_GEN}/drm-lease-v1-protocol.c)
        target_include_directories(msr-native PRIVATE ${MSR_LEASE_GEN})
        target_include_directories(msr-native SYSTEM PRIVATE ${MSR_LEASE_DEPS_INCLUDE_DIRS})
        target_compile_definitions(msr-native PRIVATE MSR_DRM_LEASE)
    else()
        message(STATUS "msr-native: no wayland-scanner, wayland-client or libdrm headers, the leased second display is left out")
    endif()
endif()
if(WIN32)
  enable_language(RC)
  if(MINGW AND CMAKE_HOST_WIN32)
    set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} --preprocessor=gcc --preprocessor-arg=-E --preprocessor-arg=-xc --preprocessor-arg=-DRC_INVOKED")
  endif()
  target_sources(msr-native PRIVATE runtime/win/pwr.rc runtime/win/hdr_win.c)
  set_source_files_properties(runtime/win/pwr.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win/pwr.manifest;${CMAKE_CURRENT_SOURCE_DIR}/runtime/win/msr-native.ico")
  target_link_libraries(msr-native PRIVATE winmm shell32 dxgi dwmapi comdlg32 ole32 uuid ws2_32)   # ws2_32: soc.c   # ole32, uuid: the folder dialog
  # a window program: no console opens with it (the launcher logs to user/launcher.log, the game to the file it is given)
  set_target_properties(msr-native PROPERTIES WIN32_EXECUTABLE TRUE)
  # msr-native-direct.exe (runtime/win/direct.c): the game without the launcher. It is inside msr-native.exe (resource
  # 200), and the launcher writes it beside the program once the native code is built. Windows' libraries only.
  add_executable(msr-native-direct WIN32 runtime/win/direct.c runtime/win/direct.rc)
  set_target_properties(msr-native-direct PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/direct)
  set_source_files_properties(runtime/win/direct.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win/pwr.manifest;${CMAKE_CURRENT_SOURCE_DIR}/runtime/win/msr-native.ico")
  target_link_options(msr-native-direct PRIVATE -static -s)
  set(MSR_DIRECT_EXE ${CMAKE_CURRENT_BINARY_DIR}/direct/msr-native-direct.exe)
  configure_file(runtime/win/direct_embed.rc.in ${CMAKE_CURRENT_BINARY_DIR}/direct_embed.rc @ONLY)
  target_sources(msr-native PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/direct_embed.rc)
  set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/direct_embed.rc PROPERTIES OBJECT_DEPENDS ${MSR_DIRECT_EXE})
  add_dependencies(msr-native msr-native-direct)
endif()
