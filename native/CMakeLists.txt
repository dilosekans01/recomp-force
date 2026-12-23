# recomp-force: Metroid Prime: Federation Force on a Woohoo! Flight School-style runtime (no emulator). The game's code is the module
# the launcher builds from the player's dump (tools/rf/recomp/build_module.py); this program contains none of it.
#   cmake -S native -B build-native -G Ninja && cmake --build build-native
# Compilers: GCC or Clang (MinGW-w64 on Windows). Needs SDL2, Vulkan headers and loader, glslc.
cmake_minimum_required(VERSION 3.16)
project(rf_native C CXX)
set(RF_NATIVE_VERSION "0.0.8")   # the launcher shows it; the native code's module.json records it
# Where the launcher looks for newer releases (GitHub owner/repository; its releases must be public): their packages,
# as tools/package names them, update the installation in place (launcher.cpp)
set(RF_UPDATE_REPO "gminustwo/recomp-force" CACHE STRING "GitHub repository whose releases the launcher offers as updates")
# Discord Rich Presence (runtime/rf/discord.cpp): the project's application on Discord's developer portal (empty: none),
# and its server's invite (the launcher's Join the Discord button)
set(RF_DISCORD_APP_ID "1582648605104275576" CACHE STRING "Discord application ID for Rich Presence (empty: no Rich Presence)")
set(RF_DISCORD_INVITE "https://discord.gg/TKyzP4zdD3" CACHE STRING "The project's Discord invite (empty: no button)")
# Bug reports from the launcher (launcher.cpp, the bug reports section): the client ID of the project's GitHub App the
# player signs in to (GitHub's device sign-in; it opens issues on RF_UPDATE_REPO and makes the log's gist). Empty: the
# REPORT tab opens the repository's bug report form instead.
set(RF_REPORT_CLIENT_ID "" CACHE STRING "GitHub App client ID for the launcher's bug reports (empty: the web form)")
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

set(RF_AOT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../src/core/arm/rf_aot)
# The module is accepted only when it was compiled against the same aot_runtime.h (as src/core/CMakeLists.txt checks).
file(READ ${RF_AOT_DIR}/aot_runtime.h RF_AOT_RUNTIME_TEXT)
string(REPLACE "\r" "" RF_AOT_RUNTIME_TEXT "${RF_AOT_RUNTIME_TEXT}")
# On AArch64 (the Android app) aot_runtime.h's SSE intrinsics are a64/rf_sse_a64.h's: that header is part of the
# runtime the native code must match, as build_module.py --target android-arm64 hashes it.
set(RF_A64 OFF)
if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    set(RF_A64 ON)
    file(READ ${RF_AOT_DIR}/a64/rf_sse_a64.h RF_A64_TEXT)
    string(REPLACE "\r" "" RF_A64_TEXT "${RF_A64_TEXT}")
    string(APPEND RF_AOT_RUNTIME_TEXT "${RF_A64_TEXT}")
endif()
string(SHA256 RF_AOT_RUNTIME_SHA256 "${RF_AOT_RUNTIME_TEXT}")
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)   # inside the main build, src/core already depends on it
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${RF_AOT_DIR}/aot_runtime.h)
endif()

find_package(Threads REQUIRED)
# The Switch (homebrew, an .nro run by Atmosphere's homebrew loader; devkitPro's Switch.cmake): no Vulkan there, so the
# renderer is OpenGL (Mesa, through SDL 2's EGL); the Vulkan code still compiles against the headers alone, its functions
# loaded at run time as on Android (none are found). RF_VULKAN_HEADERS: a folder holding vulkan/vulkan.h (the Vulkan SDK's
# Include).
if (NINTENDO_SWITCH)
    set(CMAKE_DL_LIBS "")   # (dlopen and dlsym are nx.c's)
    set(RF_VULKAN_HEADERS "$ENV{VULKAN_SDK}/Include" CACHE PATH "The Vulkan headers for the Switch build (a folder holding vulkan/vulkan.h)")
    if (NOT EXISTS ${RF_VULKAN_HEADERS}/vulkan/vulkan.h)
        message(FATAL_ERROR "recomp-force: the Switch build needs the Vulkan headers: RF_VULKAN_HEADERS (${RF_VULKAN_HEADERS})")
    endif()
    add_library(Vulkan::Headers INTERFACE IMPORTED)
    set_target_properties(Vulkan::Headers PROPERTIES INTERFACE_INCLUDE_DIRECTORIES ${RF_VULKAN_HEADERS})
    add_library(Vulkan::Vulkan ALIAS Vulkan::Headers)
else()
    find_package(Vulkan REQUIRED)
endif()
# Windows (MinGW): vulkan-1.dll delay-loaded, loaded at the first Vulkan call instead of when the program starts. A PC
# whose graphics have no Vulkan driver often has no vulkan-1.dll at all (Intel HD 4600, #57), and Windows then refused to
# start the program ("vulkan-1.dll was not found") before it could present with OpenGL. Without the DLL, SDL makes no
# Vulkan window and vk_open returns before any Vulkan call (video.c). The delay-load import library is made from the
# Vulkan import library's functions (dlltool; __delayLoadHelper2 is MinGW's libdelayimp). Elsewhere, linked as usual.
set(RF_VULKAN_LIB Vulkan::Vulkan)
if (WIN32 AND MINGW)
    execute_process(COMMAND ${CMAKE_NM} -g ${Vulkan_LIBRARY} OUTPUT_VARIABLE RF_VK_NM RESULT_VARIABLE RF_VK_R)
    string(REGEX MATCHALL "[ \t]T[ \t]vk[A-Za-z0-9_]+" RF_VK_SYMS "${RF_VK_NM}")
    if (RF_VK_R OR NOT RF_VK_SYMS)
        message(FATAL_ERROR "recomp-force: no Vulkan functions listed in ${Vulkan_LIBRARY} (${CMAKE_NM})")
    endif()
    list(TRANSFORM RF_VK_SYMS REPLACE "^[ \t]T[ \t]" "")
    list(REMOVE_DUPLICATES RF_VK_SYMS)
    list(JOIN RF_VK_SYMS "\n" RF_VK_DEF)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/vulkan-1.def "LIBRARY vulkan-1.dll\nEXPORTS\n${RF_VK_DEF}\n")
    execute_process(COMMAND ${CMAKE_DLLTOOL} --input-def vulkan-1.def --dllname vulkan-1.dll --output-delaylib libvulkan-1-delay.a
                    WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR} RESULT_VARIABLE RF_VK_R)
    if (RF_VK_R)
        message(FATAL_ERROR "recomp-force: ${CMAKE_DLLTOOL} could not make vulkan-1.dll's delay-load library")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${Vulkan_LIBRARY})
    add_library(rf_vulkan_delay INTERFACE)
    target_link_libraries(rf_vulkan_delay INTERFACE Vulkan::Headers ${CMAKE_CURRENT_BINARY_DIR}/libvulkan-1-delay.a delayimp)
    set(RF_VULKAN_LIB rf_vulkan_delay)
endif()
# The Android app: Vulkan through volk (externals/volk), every Vulkan function a pointer loaded at run time (runtime/vk_load.c),
# from the system's libvulkan.so or from a GPU driver the player installed (libadrenotools, below). Elsewhere linked as above;
# -DRF_VOLK=ON takes the Android app's way on a PC (a check of it where the game can be run).
if (ANDROID OR NINTENDO_SWITCH)
    set(RF_VOLK_DEFAULT ON)
else()
    set(RF_VOLK_DEFAULT OFF)
endif()
option(RF_VOLK "Vulkan's functions loaded at run time (volk), not linked" ${RF_VOLK_DEFAULT})
if (RF_VOLK)
    set(RF_VULKAN_LIB Vulkan::Headers)
endif()
# SDL2 built from a source folder (static: nothing to ship), e.g. for an AppImage on a system without SDL2's headers
set(RF_SDL2_SOURCE "" CACHE PATH "Build SDL2 statically from this source folder instead of using the system's")
if (ANDROID AND NOT RF_SDL2_SOURCE)
    message(FATAL_ERROR "recomp-force: the Android app needs RF_SDL2_SOURCE (SDL 2's source; its Java side is the app's)")
endif()
if (RF_SDL2_SOURCE AND ANDROID AND NOT TARGET SDL2::SDL2)
    # Android: libSDL2.so beside the program's libmain.so, as SDL's Java side (SDLActivity) loads them
    set(SDL_SHARED ON CACHE BOOL "" FORCE)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    set(SDL2_DISABLE_SDL2MAIN ON CACHE BOOL "" FORCE)
    add_subdirectory(${RF_SDL2_SOURCE} ${CMAKE_CURRENT_BINARY_DIR}/sdl2 EXCLUDE_FROM_ALL)
    add_library(SDL2::SDL2 ALIAS SDL2)
elseif (RF_SDL2_SOURCE AND NOT TARGET SDL2::SDL2)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    set(SDL_TEST OFF CACHE BOOL "" FORCE)
    set(SDL2_DISABLE_SDL2MAIN ON CACHE BOOL "" FORCE)
    set(SDL_STATIC_PIC ON CACHE BOOL "" FORCE)
    add_subdirectory(${RF_SDL2_SOURCE} ${CMAKE_CURRENT_BINARY_DIR}/sdl2 EXCLUDE_FROM_ALL)
    add_library(SDL2::SDL2 ALIAS SDL2-static)
endif()
if (NINTENDO_SWITCH AND NOT TARGET SDL2::SDL2)
    # devkitPro's SDL 2 (switch-sdl2), with Mesa's EGL and OpenGL for its windows
    add_library(SDL2::SDL2 INTERFACE IMPORTED)
    set_target_properties(SDL2::SDL2 PROPERTIES
        INTERFACE_INCLUDE_DIRECTORIES ${DEVKITPRO}/portlibs/switch/include/SDL2
        INTERFACE_LINK_LIBRARIES "${DEVKITPRO}/portlibs/switch/lib/libSDL2.a;${DEVKITPRO}/portlibs/switch/lib/libEGL.a;${DEVKITPRO}/portlibs/switch/lib/libglapi.a;${DEVKITPRO}/portlibs/switch/lib/libdrm_nouveau.a;stdc++")
endif()
if (NOT TARGET SDL2::SDL2)   # inside the main build the system SDL2 may already be found
    find_package(SDL2 REQUIRED)
endif()
if (ANDROID AND NOT GLSLC)   # the Android app: the NDK's own (shader-tools/<host>/glslc)
    file(GLOB RF_NDK_GLSLC ${ANDROID_NDK}/shader-tools/*/glslc ${ANDROID_NDK}/shader-tools/*/glslc.exe)
    if (RF_NDK_GLSLC)
        list(GET RF_NDK_GLSLC 0 RF_NDK_GLSLC)
        set(GLSLC ${RF_NDK_GLSLC} CACHE FILEPATH "glslc")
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
function(rf_shader out src env)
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
  set(RF_FRAG_DEFS -DGENERIC_SELECTS)
else()
  set(RF_FRAG_DEFS "")
endif()
foreach(sh pica.vert pica_vs.vert)
  rf_shader(${sh}.inc ${sh} vulkan1.3)
  rf_shader(${sh}.11.inc ${sh} vulkan1.1)
endforeach()
rf_shader(pica.frag.inc pica.frag vulkan1.3 ${RF_FRAG_DEFS})
rf_shader(pica.frag.11.inc pica.frag vulkan1.1 ${RF_FRAG_DEFS})
rf_shader(pica_nd.frag.inc pica.frag vulkan1.3 -DNO_FRAG_DEPTH ${RF_FRAG_DEFS})
rf_shader(pica_nd.frag.11.inc pica.frag vulkan1.1 -DNO_FRAG_DEPTH ${RF_FRAG_DEFS})
rf_shader(pica_simple.frag.inc pica_simple.frag vulkan1.1)   # PWR_VK_DBG=simplefs (a GPU cost test), for both modes
foreach(sh present.vert present.frag fsr_easu.frag fsr_rcas.frag rf.vert rf.frag hdr.frag)
  rf_shader(${sh}.inc ${sh} vulkan1.1)
endforeach()

# OpenGL 3.3 (runtime/video_gl.c, pica_gl.c, gl_load.c): presentation and the PICA renderer where Vulkan has no 1.3 device
# (--renderer=auto, or opengl), with the shaders as GLSL text (cmake/glsl2inc.cmake) the driver compiles. Windows and Linux.
if (WIN32 OR NINTENDO_SWITCH OR (UNIX AND NOT APPLE AND NOT ANDROID))
    set(RF_OPENGL_DEFAULT ON)
else()
    set(RF_OPENGL_DEFAULT OFF)
endif()
option(RF_OPENGL "OpenGL presentation as well as Vulkan's" ${RF_OPENGL_DEFAULT})
set(RF_GL_SOURCES "")
if (RF_OPENGL)
    foreach(sh present.vert present.frag rf.vert rf.frag fsr_easu.frag fsr_rcas.frag pica.vert pica.frag pica_vs.vert)
        add_custom_command(OUTPUT ${SHO}/${sh}.glsl.inc
          COMMAND ${CMAKE_COMMAND} -E make_directory ${SHO}
          COMMAND ${CMAKE_COMMAND} -DIN=${SH}/${sh} -DOUT=${SHO}/${sh}.glsl.inc -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/glsl2inc.cmake
          DEPENDS ${SH}/${sh} ${SH}/fsr/ffx_a.h ${SH}/fsr/ffx_fsr1.h ${CMAKE_CURRENT_SOURCE_DIR}/cmake/glsl2inc.cmake)
        list(APPEND RF_GL_SOURCES ${SHO}/${sh}.glsl.inc)
    endforeach()
    list(APPEND RF_GL_SOURCES runtime/video_gl.c runtime/gl_load.c runtime/pica_gl.c)
endif()

# Direct3D 11 presentation (runtime/video_d3d11.c): Windows only, with the overlay's Direct3D 11 backend.
option(RF_DX11 "Direct3D 11 presentation on Windows" ${WIN32})
set(RF_DX11_SOURCES "")
if (RF_DX11 AND WIN32)
    set(RF_DX11_SHADERS "")
    foreach(sh fsr_easu.hlsl fsr_rcas.hlsl)
        add_custom_command(OUTPUT ${SHO}/${sh}.inc
          COMMAND ${CMAKE_COMMAND} -E make_directory ${SHO}
          COMMAND ${CMAKE_COMMAND} -DIN=${SH}/${sh} -DOUT=${SHO}/${sh}.inc -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/hlsl2inc.cmake
          DEPENDS ${SH}/${sh} ${SH}/fsr/ffx_a.h ${SH}/fsr/ffx_fsr1.h ${CMAKE_CURRENT_SOURCE_DIR}/cmake/hlsl2inc.cmake)
        list(APPEND RF_DX11_SHADERS ${SHO}/${sh}.inc)
    endforeach()
    set(RF_DX11_SOURCES runtime/video_d3d11.c runtime/pica_d3d11.c ${RF_DX11_SHADERS})
else()
    set(RF_DX11 OFF)
endif()

set(RF_NATIVE_SOURCES
  runtime/main.c runtime/kernel.c runtime/services.c runtime/sysdata.c runtime/ir.c runtime/uds.c runtime/uds_online.c runtime/netrelay.cpp runtime/cpu_speed.c runtime/fs.c runtime/dump.c runtime/gsp.c runtime/pica.c runtime/video.c
  runtime/dsp.c runtime/pica_sw.c runtime/input.c runtime/pica_vk.c runtime/pica_vsgen.c runtime/runtime.c
  runtime/stubs.c runtime/interp.c runtime/interp_full.c runtime/dispatch.cpp runtime/state.c runtime/vk_push.c runtime/vk_rp.c runtime/vk_diag.c
  runtime/log.c
  runtime/rf/settings.cpp runtime/rf/patches.cpp runtime/rf/compositor.cpp runtime/rf/ff_screen.cpp runtime/rf/anark.cpp runtime/rf/anark_draw.cpp runtime/rf/ff_patches.cpp runtime/rf/ff_glyphs.cpp runtime/rf/cheats.cpp runtime/rf/gui_assets.cpp runtime/rf/gui_tree.cpp runtime/rf/camera_fov.cpp runtime/rf/draw_lists.cpp runtime/rf/minimap.cpp runtime/rf/glyphs.cpp
  runtime/rf/textures.cpp ${CMAKE_CURRENT_SOURCE_DIR}/../src/common/cityhash.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/rf/touch_nav.cpp
  runtime/rf/ini.cpp runtime/rf/user_move.cpp runtime/rf/mods.cpp runtime/rf/patch.cpp runtime/rf/layered_fs.cpp runtime/rf/overlay_host.cpp
  runtime/rf/launcher.cpp runtime/rf/discord.cpp runtime/rf/pack_download.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/rf/overlay.cpp
  ${SHO}/pica.vert.inc ${SHO}/pica_vs.vert.inc ${SHO}/pica.frag.inc
  ${SHO}/present.vert.inc ${SHO}/present.frag.inc
  ${SHO}/fsr_easu.frag.inc ${SHO}/fsr_rcas.frag.inc ${SHO}/pica_nd.frag.inc ${SHO}/rf.vert.inc ${SHO}/rf.frag.inc
  ${SHO}/hdr.frag.inc ${SHO}/pica.vert.11.inc ${SHO}/pica_vs.vert.11.inc ${SHO}/pica.frag.11.inc ${SHO}/pica_nd.frag.11.inc ${SHO}/pica_simple.frag.inc
  ${RF_GL_SOURCES} ${RF_DX11_SOURCES})
if (ANDROID)
    # The Android app (native/android): this program as libmain.so, which SDL's Java side loads and runs (SDL_main);
    # runtime/android.c is what it asks of the app's Java side (RfActivity)
    add_library(recomp-force SHARED ${RF_NATIVE_SOURCES} runtime/android.c)
    set_target_properties(recomp-force PROPERTIES OUTPUT_NAME main)
    target_link_libraries(recomp-force PRIVATE android log)
    # The guest's floating point as the 3DS computes it: no fused multiply-adds (AArch64 compilers fuse by default)
    target_compile_options(recomp-force PRIVATE -ffp-contract=off)
    # its own functions and variables without a table lookup for each use (the game's library still finds them)
    target_link_options(recomp-force PRIVATE "LINKER:-Bsymbolic")
elseif (NINTENDO_SWITCH)
    # The Switch: recomp-force.nro, which Atmosphere's homebrew menu starts (runtime/nx.c: the user folder beside it,
    # the native code built on a PC for Android loaded as it is, the start again with other arguments for Play)
    add_executable(recomp-force ${RF_NATIVE_SOURCES} runtime/nx.c)
    target_compile_options(recomp-force PRIVATE -ffp-contract=off)
    # every thread may run on each of the program's cores (nx.c __wrap_pthread_create)
    # (--wrap=rename: over a file that is there, which the Switch's own refuses: nx.c __wrap_rename)
    target_link_options(recomp-force PRIVATE "LINKER:--wrap=pthread_create" "LINKER:--wrap=rename" "LINKER:--wrap=fchmod" "LINKER:--wrap=chmod")
    # OpenGL contexts that share their objects: devkitPro's EGL drops eglCreateContext's share_context (nx.c)
    target_link_options(recomp-force PRIVATE "LINKER:--wrap=st_create_context")
    # its RomFS: the open-source 3DS system data (externals/open_source_archives), romfs:/sysdata/ (sysdata.c)
    foreach(f bad_word_list.app.romfs shared_font.app.romfs)
        configure_file(${CMAKE_CURRENT_SOURCE_DIR}/../externals/open_source_archives/${f} ${CMAKE_BINARY_DIR}/romfs/sysdata/${f} COPYONLY)
    endforeach()
    nx_generate_nacp(OUTPUT recomp-force.nacp NAME "Recomp Force" AUTHOR "gminustwo" VERSION "${RF_NATIVE_VERSION}")
    nx_create_nro(recomp-force NACP recomp-force.nacp ROMFS ${CMAKE_BINARY_DIR}/romfs)
else()
    add_executable(recomp-force ${RF_NATIVE_SOURCES})
    # The open-source 3DS system font and bad word list (externals/open_source_archives) in sysdata/ beside the program,
    # where the packages put them (sysdata.c looks there after the player's user/sysdata/)
    foreach(f shared_font.app.romfs bad_word_list.app.romfs)
        configure_file(${CMAKE_CURRENT_SOURCE_DIR}/../externals/open_source_archives/${f} ${CMAKE_BINARY_DIR}/sysdata/${f} COPYONLY)
    endforeach()
    if (RF_A64 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # AArch64 Linux: the guest's floating point without fused multiply-adds, as on Android
        target_compile_options(recomp-force PRIVATE -ffp-contract=off)
    endif()
endif()
if (RF_VOLK)
    # Every source sees volk's function pointers in place of the Vulkan library's functions (a later vulkan.h adds
    # nothing); vk_load.c loads them, and Vulkan 1.3's from the device under their extensions' names where needed
    set(RF_VOLK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../externals/volk)
    target_sources(recomp-force PRIVATE ${RF_VOLK_DIR}/volk.c runtime/vk_load.c)
    target_include_directories(recomp-force PRIVATE ${RF_VOLK_DIR})
    target_compile_definitions(recomp-force PRIVATE RF_VOLK VK_NO_PROTOTYPES RF_VK13_FROM_DEVICE)
    target_compile_options(recomp-force PRIVATE "$<$<COMPILE_LANGUAGE:C,CXX>:SHELL:-include ${RF_VOLK_DIR}/volk.h>")
elseif (ANDROID OR WIN32)
    # Vulkan 1.3's functions from the device, not the Vulkan library (runtime/vk13_load.c): Android's has none of them,
    # and Windows' may be older than 1.3, where the program must still start (and render on the CPU)
    target_sources(recomp-force PRIVATE runtime/vk13_load.c)
    target_compile_definitions(recomp-force PRIVATE RF_VK13_FROM_DEVICE)
endif()
if (ANDROID)
    # libadrenotools (externals/libadrenotools, BSD 2-Clause): a GPU driver the player installed (an Adreno driver package,
    # as Azahar and Eden take them: Mesa's Turnip and the like) loaded in place of the phone's own. Its loader is a library
    # of its own, which vk_load.c opens only for such a driver: liblinkernsbypass, inside it, patches the system's linker
    # as it loads. Its two hooks keep the names it opens them by (libhook_impl.so, libmain_hook.so), beside libmain.so
    # in the app's native library folder (the app is packaged with its libraries unpacked: native/android/app).
    set(RF_ADRENOTOOLS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../externals/libadrenotools)
    add_library(rf_linkernsbypass STATIC ${RF_ADRENOTOOLS_DIR}/lib/linkernsbypass/android_linker_ns.cpp
                ${RF_ADRENOTOOLS_DIR}/lib/linkernsbypass/elf_soname_patcher.cpp)
    set_target_properties(rf_linkernsbypass PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(rf_linkernsbypass PUBLIC ${RF_ADRENOTOOLS_DIR}/lib/linkernsbypass)
    target_link_libraries(rf_linkernsbypass PUBLIC android dl log)
    add_library(rf_adrenotools SHARED ${RF_ADRENOTOOLS_DIR}/src/driver.cpp)
    target_include_directories(rf_adrenotools PRIVATE ${RF_ADRENOTOOLS_DIR}/include)
    target_link_libraries(rf_adrenotools PRIVATE rf_linkernsbypass)
    # (their static C++ runtime and liblinkernsbypass kept to themselves: only their own functions are seen)
    target_link_options(rf_adrenotools PRIVATE "LINKER:--exclude-libs,ALL")
    add_library(rf_hook_impl SHARED ${RF_ADRENOTOOLS_DIR}/src/hook/hook_impl.cpp)
    set_target_properties(rf_hook_impl PROPERTIES OUTPUT_NAME hook_impl CXX_VISIBILITY_PRESET hidden)
    target_include_directories(rf_hook_impl PRIVATE ${RF_ADRENOTOOLS_DIR}/include)
    target_link_libraries(rf_hook_impl PRIVATE rf_linkernsbypass)
    target_link_options(rf_hook_impl PRIVATE "LINKER:--exclude-libs,ALL")
    add_library(rf_main_hook SHARED ${RF_ADRENOTOOLS_DIR}/src/hook/main_hook.c)
    set_target_properties(rf_main_hook PROPERTIES OUTPUT_NAME main_hook)
    target_link_options(rf_main_hook PRIVATE "LINKER:-z,global")
    target_link_libraries(rf_main_hook PRIVATE rf_hook_impl)
    add_dependencies(recomp-force rf_adrenotools rf_hook_impl rf_main_hook)
endif()
if (RF_A64)
    target_include_directories(recomp-force BEFORE PRIVATE ${RF_AOT_DIR}/a64)   # <emmintrin.h>, <xmmintrin.h>
endif()
# Samus Returns' features share src/rf's headers with the emulator-based build (rf/compat: the types they use).
target_include_directories(recomp-force PRIVATE runtime/rf/compat runtime ${SHO} ${RF_AOT_DIR}
                           ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_definitions(recomp-force PRIVATE _FILE_OFFSET_BITS=64 RF_AOT_RUNTIME_SHA256="${RF_AOT_RUNTIME_SHA256}" RF_NATIVE
                           RF_NATIVE_VERSION="${RF_NATIVE_VERSION}" RF_UPDATE_REPO="${RF_UPDATE_REPO}")
# Only the two files that use them, so changing an ID rebuilds those two and not the whole game
set_source_files_properties(runtime/rf/launcher.cpp runtime/rf/discord.cpp PROPERTIES COMPILE_DEFINITIONS
                            "RF_DISCORD_APP_ID=\"${RF_DISCORD_APP_ID}\";RF_DISCORD_INVITE=\"${RF_DISCORD_INVITE}\";RF_REPORT_CLIENT_ID=\"${RF_REPORT_CLIENT_ID}\"")
# The log's first line names the build's commit and date (runtime/log.c): build_info.h, brought up to date before each build
add_custom_target(rf-build-info
    COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR}/.. -DOUT=${CMAKE_CURRENT_BINARY_DIR}/build_info.h
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_info.cmake
    BYPRODUCTS ${CMAKE_CURRENT_BINARY_DIR}/build_info.h VERBATIM)
add_dependencies(recomp-force rf-build-info)
target_include_directories(recomp-force PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
# Saved vertex shaders (pwr_shaders.bin) stay valid while their generator is the same: its source's hash, not the build time
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/runtime/pica_vsgen.c RF_VSGEN_TEXT)
string(REPLACE "\r" "" RF_VSGEN_TEXT "${RF_VSGEN_TEXT}")
string(SHA256 RF_VSGEN_SHA256 "${RF_VSGEN_TEXT}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/runtime/pica_vsgen.c)
set_source_files_properties(runtime/pica_vsgen.c PROPERTIES COMPILE_DEFINITIONS RF_VSGEN_SHA256="${RF_VSGEN_SHA256}")
# The settings overlay is the emulator-based build's (src/rf/overlay.cpp) on Dear ImGui (externals/rf-imgui, unmodified
# upstream, MIT), its Vulkan functions loaded at run time as there.
set(RF_IMGUI_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../externals/rf-imgui)
add_library(rf_native_imgui STATIC ${RF_IMGUI_DIR}/imgui.cpp ${RF_IMGUI_DIR}/imgui_draw.cpp ${RF_IMGUI_DIR}/imgui_tables.cpp
            ${RF_IMGUI_DIR}/imgui_widgets.cpp ${RF_IMGUI_DIR}/backends/imgui_impl_vulkan.cpp)
target_include_directories(rf_native_imgui SYSTEM PUBLIC ${RF_IMGUI_DIR})
target_compile_definitions(rf_native_imgui PUBLIC IMGUI_IMPL_VULKAN_NO_PROTOTYPES)
target_link_libraries(rf_native_imgui PUBLIC ${RF_VULKAN_LIB})
if (RF_OPENGL)   # its loader opens the system's OpenGL library itself
    target_sources(rf_native_imgui PRIVATE ${RF_IMGUI_DIR}/backends/imgui_impl_opengl3.cpp)
    target_link_libraries(rf_native_imgui PUBLIC ${CMAKE_DL_LIBS})
    target_compile_definitions(recomp-force PRIVATE RF_OPENGL)
endif()
if (RF_DX11)
    target_sources(rf_native_imgui PRIVATE ${RF_IMGUI_DIR}/backends/imgui_impl_dx11.cpp)
    target_link_libraries(rf_native_imgui PUBLIC d3d11)
    target_compile_definitions(recomp-force PRIVATE RF_DX11)
    target_link_libraries(recomp-force PRIVATE d3d11 dxgi d3dcompiler)
endif()
if (NINTENDO_SWITCH)   # what the Switch's C library lacks (runtime/switch/include: dlfcn.h, implemented in nx.c)
    target_include_directories(rf_native_imgui BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/runtime/switch/include)
    target_compile_definitions(rf_native_imgui PRIVATE IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS)   # (no other programs to open)
endif()
target_link_libraries(recomp-force PRIVATE rf_native_imgui)
target_compile_options(recomp-force PRIVATE $<$<COMPILE_LANGUAGE:C>:-Wno-unused-result>)
target_link_libraries(recomp-force PRIVATE Threads::Threads ${RF_VULKAN_LIB} SDL2::SDL2 m ${CMAKE_DL_LIBS})
# zstd's decoder, for compressed game files (.zcci, .zcxi: runtime/dump.c): built statically from a zstd source folder
# (RF_ZSTD_SOURCE: the emulator-based build's externals/zstd; the Linux release, whose build system has no zstd
# headers), else the system's libzstd (MSYS2: mingw-w64-ucrt-x86_64-zstd; Linux: libzstd-dev)
set(RF_ZSTD_SOURCE "" CACHE PATH "Build zstd's decoder statically from this source folder instead of using the system's")
if (RF_ZSTD_SOURCE)
    file(GLOB RF_ZSTD_FILES ${RF_ZSTD_SOURCE}/lib/common/*.c ${RF_ZSTD_SOURCE}/lib/decompress/*.c)
    add_library(rf_zstd STATIC ${RF_ZSTD_FILES})
    target_include_directories(rf_zstd SYSTEM PUBLIC ${RF_ZSTD_SOURCE}/lib)
    target_compile_definitions(rf_zstd PRIVATE ZSTD_DISABLE_ASM ZSTD_LEGACY_SUPPORT=0 XXH_NAMESPACE=ZSTD_)
    set_target_properties(rf_zstd PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_link_libraries(recomp-force PRIVATE rf_zstd)
else()
    find_path(RF_ZSTD_INCLUDE zstd.h)
    find_library(RF_ZSTD_LIBRARY NAMES zstd)
    if (NOT RF_ZSTD_INCLUDE OR NOT RF_ZSTD_LIBRARY)
        message(FATAL_ERROR "recomp-force: zstd is needed (libzstd, or RF_ZSTD_SOURCE=<a zstd source folder>)")
    endif()
    target_include_directories(recomp-force SYSTEM PRIVATE ${RF_ZSTD_INCLUDE})
    target_link_libraries(recomp-force PRIVATE ${RF_ZSTD_LIBRARY})
endif()
# Save states are compressed with zlib when it is there (it comes with libpng)
find_package(ZLIB)
if (ZLIB_FOUND)
    target_compile_definitions(recomp-force PRIVATE RF_HAVE_ZLIB)
    target_link_libraries(recomp-force PRIVATE ZLIB::ZLIB)
endif()
# Texture packs need libpng (MSYS2: mingw-w64-ucrt-x86_64-libpng; Linux: libpng-dev); without it they are left out.
# RF_PNG_SOURCE: built statically from a libpng source folder (the Android app, whose NDK has zlib but no libpng)
set(RF_PNG_SOURCE "" CACHE PATH "Build libpng statically from this source folder instead of using the system's")
if (RF_PNG_SOURCE AND ZLIB_FOUND AND NOT TARGET PNG::PNG)
    set(PNG_SHARED OFF CACHE BOOL "" FORCE)
    set(PNG_STATIC ON CACHE BOOL "" FORCE)
    set(PNG_TESTS OFF CACHE BOOL "" FORCE)
    set(PNG_TOOLS OFF CACHE BOOL "" FORCE)
    set(PNG_FRAMEWORK OFF CACHE BOOL "" FORCE)
    set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
    add_subdirectory(${RF_PNG_SOURCE} ${CMAKE_CURRENT_BINARY_DIR}/libpng EXCLUDE_FROM_ALL)
    set_target_properties(png_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(png_static PUBLIC ${RF_PNG_SOURCE} ${CMAKE_CURRENT_BINARY_DIR}/libpng)
    add_library(PNG::PNG ALIAS png_static)
    set(PNG_FOUND TRUE)
else()
    find_package(PNG)
endif()
if (PNG_FOUND)
    target_compile_definitions(recomp-force PRIVATE RF_HAVE_PNG)
    target_link_libraries(recomp-force PRIVATE PNG::PNG)
else()
    message(STATUS "recomp-force: no libpng, texture packs are left out")
endif()
# Online rooms (runtime/uds_online.c, netrelay.cpp): libdatachannel over Mbed TLS, static, built by
# tools/build_netdeps.sh into RF_NETDEPS. Without them the program still builds: online play is left out (the menu says so).
set(RF_NETDEPS "" CACHE PATH "tools/build_netdeps.sh's prefix: online rooms (empty: left out)")
if(RF_NETDEPS AND EXISTS "${RF_NETDEPS}/lib/libdatachannel.a")
  set_source_files_properties(runtime/netrelay.cpp PROPERTIES COMPILE_DEFINITIONS "NET_WEBRTC;RTC_STATIC"
                              INCLUDE_DIRECTORIES "${RF_NETDEPS}/include")
  set(RF_NET_LIBS ${RF_NETDEPS}/lib/libdatachannel.a ${RF_NETDEPS}/lib/libjuice.a ${RF_NETDEPS}/lib/libusrsctp.a
                  ${RF_NETDEPS}/lib/libmbedtls.a ${RF_NETDEPS}/lib/libmbedx509.a ${RF_NETDEPS}/lib/libmbedcrypto.a)
  if(WIN32)
    list(APPEND RF_NET_LIBS ws2_32 iphlpapi bcrypt crypt32)
  endif()
  target_link_libraries(recomp-force PRIVATE ${RF_NET_LIBS})
  message(STATUS "online rooms: yes (${RF_NETDEPS})")
else()
  message(STATUS "online rooms: no (no RF_NETDEPS: tools/build_netdeps.sh)")
endif()
if(WIN32)
  enable_language(RC)
  if(MINGW AND CMAKE_HOST_WIN32)
    set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} --preprocessor=gcc --preprocessor-arg=-E --preprocessor-arg=-xc --preprocessor-arg=-DRC_INVOKED")
  endif()
  target_sources(recomp-force PRIVATE runtime/win/pwr.rc runtime/win/hdr_win.c)
  set_source_files_properties(runtime/win/pwr.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win/pwr.manifest;${CMAKE_CURRENT_SOURCE_DIR}/runtime/win/recomp-force.ico")
  target_link_libraries(recomp-force PRIVATE winmm shell32 dxgi dwmapi comdlg32 ole32 uuid ws2_32)   # ole32, uuid: the folder dialog; ws2_32: local play (uds.c)
  # a window program: no console opens with it (the launcher logs to user/launcher.log, the game to the file it is given)
  set_target_properties(recomp-force PROPERTIES WIN32_EXECUTABLE TRUE)
  # recomp-force-direct.exe (runtime/win/direct.c): the game without the launcher. It is inside recomp-force.exe (resource
  # 200), and the launcher writes it beside the program once the native code is built. Windows' libraries only.
  add_executable(recomp-force-direct WIN32 runtime/win/direct.c runtime/win/direct.rc)
  set_target_properties(recomp-force-direct PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/direct)
  set_source_files_properties(runtime/win/direct.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/win/pwr.manifest;${CMAKE_CURRENT_SOURCE_DIR}/runtime/win/recomp-force.ico")
  target_link_options(recomp-force-direct PRIVATE -static -s)
  set(RF_DIRECT_EXE ${CMAKE_CURRENT_BINARY_DIR}/direct/recomp-force-direct.exe)
  configure_file(runtime/win/direct_embed.rc.in ${CMAKE_CURRENT_BINARY_DIR}/direct_embed.rc @ONLY)
  target_sources(recomp-force PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/direct_embed.rc)
  set_source_files_properties(${CMAKE_CURRENT_BINARY_DIR}/direct_embed.rc PROPERTIES OBJECT_DEPENDS ${RF_DIRECT_EXE})
  add_dependencies(recomp-force recomp-force-direct)
endif()
