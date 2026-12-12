cmake_minimum_required(VERSION 3.16)
project(furbulator VERSION 1.1.0 LANGUAGES C CXX)
# src/ble_gatt_server.mm (the Bluetooth LE server on every platform; on macOS it needs CoreBluetooth's
# Objective-C interface, so that one file is Objective-C++ and the languages are enabled here).
if(APPLE)
  enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(FURBULATOR_FETCH_SDL2 "Download and build SDL2 when it isn't installed" ON)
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

# ---- SDL2 (installed, or fetched) ----
if(NOT FURBULATOR_PORTABLE)
  find_package(SDL2 CONFIG QUIET)
endif()
if(NOT SDL2_FOUND AND (FURBULATOR_FETCH_SDL2 OR FURBULATOR_PORTABLE))
  message(STATUS "SDL2 not installed: downloading and building SDL2 2.30.9")
  include(FetchContent)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST OFF CACHE BOOL "" FORCE)
  set(SDL2_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
  FetchContent_Declare(SDL2
    URL https://github.com/libsdl-org/SDL/releases/download/release-2.30.9/SDL2-2.30.9.tar.gz
    URL_HASH SHA256=24b574f71c87a763f50704bbb630cbe38298d544a1f890f099a4696b1d6beba4)
  FetchContent_MakeAvailable(SDL2)
  set(SDL2_FOUND ON)
endif()
if(NOT SDL2_FOUND)
  message(FATAL_ERROR "SDL2 not found (install it, or configure with -DFURBULATOR_FETCH_SDL2=ON)")
endif()
if(TARGET SDL2::SDL2)
  set(FURBULATOR_SDL SDL2::SDL2)
elseif(TARGET SDL2::SDL2-static)
  set(FURBULATOR_SDL SDL2::SDL2-static)
elseif(TARGET SDL2-static)
  set(FURBULATOR_SDL SDL2-static)
else()
  set(FURBULATOR_SDL SDL2)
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
target_link_libraries(imgui PUBLIC ${FURBULATOR_SDL})

# ---- the emulator ----
add_executable(furbulator WIN32 apps/furbulator.cpp)  # WIN32: a GUI program on Windows (no console)
target_link_libraries(furbulator PRIVATE furby imgui)
if(TARGET SDL2::SDL2main)
  target_link_libraries(furbulator PRIVATE SDL2::SDL2main)
elseif(TARGET SDL2main)
  target_link_libraries(furbulator PRIVATE SDL2main)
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
if(TARGET SDL2::SDL2main)
  target_link_libraries(furbulator-creator PRIVATE SDL2::SDL2main)
elseif(TARGET SDL2main)
  target_link_libraries(furbulator-creator PRIVATE SDL2main)
endif()

# The firmware DLC C templates, next to the ROM Creator (it reads templates/firmware-dlc there).
if(EXISTS ${CMAKE_SOURCE_DIR}/templates/firmware-dlc)
  foreach(t furbulator-creator)
    add_custom_command(TARGET ${t} POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_SOURCE_DIR}/templates/firmware-dlc
              $<TARGET_FILE_DIR:${t}>/templates/firmware-dlc)
  endforeach()
  install(DIRECTORY templates/firmware-dlc DESTINATION templates)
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
    install(DIRECTORY firmware-c/${d} DESTINATION .)
  endif()
endforeach()

install(TARGETS furbulator furbulator-creator furbulator-romc RUNTIME DESTINATION .)
install(FILES roms/furby-connect.fcrom DESTINATION roms OPTIONAL)
install(FILES README.md LICENSE NOTICE.md DESTINATION .)
install(DIRECTORY docs DESTINATION . OPTIONAL)
