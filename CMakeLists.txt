cmake_minimum_required(VERSION 3.16)
# src/ble_gatt_server.mm (the Bluetooth LE server on every platform; on macOS it needs CoreBluetooth's
# Objective-C interface) is Objective-C++, a language of its own: C++ targets that come upon an .mm file
# compile it as such, and enabling OBJCXX is not needed (it would also make SDL2's .m files build as C++).
project(furbulator VERSION 1.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(FURBULATOR_FETCH_SDL2 "Download and build SDL2 when it isn't installed" ON)  # (portable builds always do)
# Portable builds (the itch.io packages, tools/make_itch.sh): SDL2 always built from source and linked
# statically, and on Linux the C++ runtime linked in too, so the programs need nothing beyond the
# system's C library, X11/Wayland and audio libraries (SDL loads those at run time).
option(FURBULATOR_PORTABLE "Self-contained programs (bundled static SDL2, static C++ runtime)" OFF)
if(FURBULATOR_PORTABLE AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_link_options(-static-libgcc -static-libstdc++)
endif()

if(MSVC)
  add_compile_options(/utf-8 /W3)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX)
endif()
if(MINGW)
  # One self-contained .exe: no libstdc++/libgcc/winpthread DLLs to ship.
  add_link_options(-static -static-libgcc -static-libstdc++)
endif()

# ---- emulator core ----
file(GLOB FURBY_SOURCES CONFIGURE_DEPENDS src/*.cpp src/*.mm)
# ITU-T G.722.1 reference codec (the Furby's sound format), for the ROM Creator's audio editing.
set(G7221_SOURCES
  third_party/g7221/common/basic_op.c third_party/g7221/common/common.c third_party/g7221/common/huff_tab.c
  third_party/g7221/common/tables.c third_party/g7221/decode/coef2sam.c third_party/g7221/decode/dct4_s.c
  third_party/g7221/decode/decoder.c third_party/g7221/encode/dct4_a.c third_party/g7221/encode/encoder.c
  third_party/g7221/encode/sam2coef.c)
add_library(furby STATIC ${FURBY_SOURCES} third_party/miniz/miniz.c ${G7221_SOURCES})
target_include_directories(furby PUBLIC include PRIVATE third_party/miniz
  third_party/g7221/common third_party/g7221/decode third_party/g7221/encode third_party/g7221/shim)
target_compile_definitions(furby PRIVATE MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
# --version, the archives' names (cmake/PackPortable.cmake)
target_compile_definitions(furby PUBLIC FURBULATOR_VERSION="${PROJECT_VERSION}")
if(NOT MSVC)
  set_source_files_properties(${G7221_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")  # reference code, kept as is
endif()
if(NOT MSVC)
  target_compile_options(furby PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
endif()

# Real Bluetooth LE server (src/ble_gatt_server.mm): the emulator advertises itself as a Furby through
# the host's own Bluetooth stack. Linux uses BlueZ over D-Bus with GIO (optional), Windows uses the
# Windows Runtime's GATT server (built into Windows 10 1703+) and macOS uses CoreBluetooth. Where none
# of them is available it compiles to a stub and the GUI says it is not available.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  find_package(PkgConfig QUIET)
  if(PKG_CONFIG_FOUND)
    pkg_check_modules(GIO IMPORTED_TARGET gio-2.0)
  endif()
  if(GIO_FOUND)
    target_compile_definitions(furby PRIVATE FURBULATOR_HAVE_BLUEZ)
    target_link_libraries(furby PRIVATE PkgConfig::GIO)
    message(STATUS "Bluetooth LE server: enabled (BlueZ)")
  else()
    message(STATUS "Bluetooth LE server: disabled (install libglib2.0-dev for it)")
  endif()
elseif(WIN32)
  # The Windows Runtime projections come with the Windows SDK (C++/WinRT): no package, only the
  # "Windows App Support" (a desktop app) and the Bluetooth capability of a packaged app, if any.
  target_compile_definitions(furby PRIVATE FURBULATOR_HAVE_WINRT)
  message(STATUS "Bluetooth LE server: enabled (Windows Runtime)")
elseif(APPLE)
  target_compile_definitions(furby PRIVATE FURBULATOR_HAVE_IOS_BLUETOOTH)
  # ARC: CoreBluetooth's objects are then freed for us (a delegate call happens on any thread).
  target_compile_options(furby PRIVATE -fobjc-arc)
  target_link_libraries(furby PRIVATE "-framework Foundation" "-framework CoreBluetooth")
  message(STATUS "Bluetooth LE server: enabled (CoreBluetooth)")
endif()

# ---- ROM compiler ----
add_executable(furbulator-romc apps/furbulator_romc.cpp)
target_link_libraries(furbulator-romc PRIVATE furby)

# ---- SDL2 (installed or fetched) ----
# SDL2 provides the ::SDL2 and ::SDL2-static targets, one of each mode. A plain build links the SDL2 that
# is installed (or fetched); a portable one (the release archives) links SDL2's static library, which it
# builds from source, or takes from a source tree in third_party/SDL. With SDL2's static library inside,
# SDL (on macOS) still hands over at run time to a newer SDL2 shared library, when the archive has one.
# (A portable build skips the installed SDL2: packages rarely install its static library, and the shared
# one the programs linked would be needed on the target machine.)
if(NOT FURBULATOR_PORTABLE)
  find_package(SDL2 CONFIG QUIET)
endif()
function(furbulator_fetch_sdl2)
  include(FetchContent)
  FetchContent_Declare(SDL2
    URL https://github.com/libsdl-org/SDL/releases/download/release-2.30.9/SDL2-2.30.9.tar.gz
    URL_HASH SHA256=24b574f71c87a763f50704bbb630cbe38298d544a1f890f099a4696b1d6beba4)
  if(ARGC GREATER 0)  # the source only (the caller adds it as its own subdirectory)
    FetchContent_GetProperties(SDL2)
    if(NOT sdl2_POPULATED)
      FetchContent_Populate(SDL2)
    endif()
    set(FURBULATOR_SDL2_SOURCE "${sdl2_SOURCE_DIR}" PARENT_SCOPE)
  else()
    FetchContent_MakeAvailable(SDL2)
  endif()
endfunction()
if(NOT SDL2_FOUND AND FURBULATOR_PORTABLE)
  set(_sdl_source "${CMAKE_SOURCE_DIR}/third_party/SDL")  # a source tree placed there
  if(EXISTS "${_sdl_source}/CMakeLists.txt")
    message(STATUS "SDL2: building the copy in third_party/SDL")
  else()
    message(STATUS "SDL2 not installed: downloading and building SDL2 2.30.9")
    furbulator_fetch_sdl2(source)
    set(_sdl_source "${FURBULATOR_SDL2_SOURCE}")
  endif()
  # The programs carry SDL2 and may link the OpenGL driver inside its source, which visits the files its
  # khronos headers describe: the build directory gets that layout (the driver's own src files stay in the
  # system images with the other Khronos headers).
  file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/src/video/khronos")
  file(GLOB _khronos "${_sdl_source}/src/video/khronos/*")
  file(COPY ${_khronos} DESTINATION "${CMAKE_BINARY_DIR}/src/video/khronos")
  set(SDL_TEST OFF CACHE BOOL "" FORCE)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL2_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
  add_subdirectory("${_sdl_source}" sdl2-static)  # its own options can be set there
  set(SDL2_FOUND ON)
endif()
if(NOT SDL2_FOUND AND FURBULATOR_FETCH_SDL2)
  furbulator_fetch_sdl2()
  set(SDL_SHARED ON CACHE BOOL "" FORCE)
  set(SDL_STATIC OFF CACHE BOOL "" FORCE)
  set(SDL_TEST OFF CACHE BOOL "" FORCE)
  set(SDL2_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(SDL2)
  set(SDL2_FOUND ON)
endif()
if(FURBULATOR_PORTABLE AND NOT TARGET SDL2::SDL2-static)
  message(FATAL_ERROR "a portable build needs SDL2's static library (SDL2::SDL2-static)")
endif()
if(TARGET SDL2::SDL2)
  set(FURBULATOR_SDL SDL2::SDL2 SDL2::SDL2-static)
elseif(TARGET SDL2-static)  # the package's names, not its CMake's
  set(FURBULATOR_SDL SDL2 SDL2-static)
elseif(TARGET SDL2)
  set(FURBULATOR_SDL SDL2 SDL2)
else()
  message(FATAL_ERROR "SDL2 not found (install it, or configure with -DFURBULATOR_PORTABLE=ON)")
endif()
if(FURBULATOR_PORTABLE)
  set(FURBULATOR_SDL_SHARED SDL2::SDL2-static)  # linked into the programs
else()
  list(GET FURBULATOR_SDL 0 FURBULATOR_SDL_SHARED)
endif()
message(STATUS "SDL2: linking ${FURBULATOR_SDL_SHARED}")
if(TARGET SDL2::SDL2main)
  set(FURBULATOR_SDL_MAIN SDL2::SDL2main)
elseif(TARGET SDL2main)
  set(FURBULATOR_SDL_MAIN SDL2main)
endif()

# ---- Dear ImGui ----
add_library(imgui STATIC
  third_party/imgui/imgui.cpp
  third_party/imgui/imgui_draw.cpp
  third_party/imgui/imgui_tables.cpp
  third_party/imgui/imgui_widgets.cpp
  third_party/imgui/backends/imgui_impl_sdl2.cpp
  third_party/imgui/backends/imgui_impl_sdlrenderer2.cpp)
target_include_directories(imgui PUBLIC third_party/imgui third_party/imgui/backends)
target_link_libraries(imgui PUBLIC ${FURBULATOR_SDL_SHARED})

# ---- the emulator ----
# A compile database for tools (and the release's diagnostics).
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_executable(furbulator WIN32 apps/furbulator.cpp)  # WIN32: a GUI program on Windows (no console)
target_link_libraries(furbulator PRIVATE furby imgui)
if(FURBULATOR_SDL_MAIN)
  target_link_libraries(furbulator PRIVATE ${FURBULATOR_SDL_MAIN})
endif()
find_package(Threads REQUIRED)
target_link_libraries(furbulator PRIVATE Threads::Threads)
if(NOT MSVC)
  target_compile_options(furbulator PRIVATE -Wall -Wextra)
endif()

# ---- the ROM Creator (modding app) ----
add_executable(furbulator-creator WIN32 apps/furbulator_creator.cpp)
target_include_directories(furbulator-creator PRIVATE apps)  # rom_editor_ui.h
target_link_libraries(furbulator-creator PRIVATE furby imgui Threads::Threads)
if(FURBULATOR_SDL_MAIN)
  target_link_libraries(furbulator-creator PRIVATE ${FURBULATOR_SDL_MAIN})
endif()

# The firmware DLC C templates, next to the ROM Creator (it reads templates/firmware-dlc there).
if(EXISTS ${CMAKE_SOURCE_DIR}/templates/firmware-dlc)
  foreach(t furbulator-creator)
    add_custom_command(TARGET ${t} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/templates/firmware-dlc
              $<TARGET_FILE_DIR:${t}>/templates/firmware-dlc)
  endforeach()
  # (installed, with the rest, by cmake/PackPortable.cmake)
endif()

# The included ROM pack next to the programs, where furbulator looks first.
if(EXISTS ${CMAKE_SOURCE_DIR}/roms/furby-connect.fcrom)
  add_custom_command(TARGET furbulator POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:furbulator>/roms
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${CMAKE_SOURCE_DIR}/roms/furby-connect.fcrom
            $<TARGET_FILE_DIR:furbulator>/roms/furby-connect.fcrom)
endif()
# The firmware as C (the ROM Creator's Firmware window reads these from next to the program).
foreach(d decompiled recompiled)
  if(EXISTS ${CMAKE_SOURCE_DIR}/firmware-c/${d})
    add_custom_command(TARGET furbulator-creator POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/firmware-c/${d} $<TARGET_FILE_DIR:furbulator-creator>/${d})
  endif()
endforeach()

# ---- packing (cmake --build, then cpack: see cmake/PackPortable.cmake) ----
include(cmake/PackPortable.cmake)
