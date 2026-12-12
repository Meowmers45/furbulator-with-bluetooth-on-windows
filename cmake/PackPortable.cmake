# Included at the end of CMakeLists.txt: `cpack` then packs a build tree into an archive to unpack and
# run, with the docs, templates and firmware next to the programs:
#
#   cmake -S . -B build -DFURBULATOR_PORTABLE=ON   # a self-contained build (see CMakeLists.txt)
#   cmake --build build
#   cd build && cpack -G ZIP                       # (a plain build packs too, for the build's own libraries)
#
# With FURBULATOR_PORTABLE=ON the shared libraries the programs still use at run time are added: on
# macOS the SDL2 the build found installed and the frameworks CoreBluetooth needs; on Linux the system
# libraries SDL2 loads (libX11, libasound...), which the programs find next to them ($ORIGIN/lib). On
# macOS the emulator is also wrapped in a .app: CoreBluetooth only works for a program whose Info.plist
# gives a reason to use it, and a Mac shows a program without a bundle icon and name as a bare square.
# setup_step() is what the GitHub Actions release runs first (see .github/workflows/release.yml).

# One implementation of each build step (the release workflow reads them with --print):
function(setup_step step)
  # CMAKE_SYSTEM_NAME is what project() fills in, and a script run with -P has no project().
  set(system "${CMAKE_SYSTEM_NAME}")
  execute_process(COMMAND uname -s OUTPUT_VARIABLE host OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(host MATCHES "^Linux")
    set(system "Linux")
  elseif(host MATCHES "^Darwin")
    set(system "Darwin")
  elseif(host MATCHES "^(MINGW|MSYS|CYGWIN)")
    set(system "Windows")
  endif()
  message(STATUS "System: ${system}")
  if(step STREQUAL "sdl2")
    # Linux: SDL2's development package (the programs get its static library). macOS: SDL2 built static
    # from source for the runner's macOS, which is the newest (SDL then hands over to it on any other
    # Mac), with the frameworks it needs: the release runs on Apple's runners with Xcode 16, and SDL2
    # 2.30 links against a CoreHaptics framework that only exists from macOS 15.
    if(system STREQUAL "Linux")
      execute_process(COMMAND sudo apt-get update RESULT_VARIABLE _rc OUTPUT_QUIET)
      execute_process(COMMAND sudo apt-get install -y --no-install-recommends libsdl2-dev ninja-build
                      RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "cannot install SDL2 (libsdl2-dev) and Ninja")
      endif()
      # CMake's Ninja Multi-Config generator needs 3.21, newer than ubuntu-22.04's own.
      find_program(cmake "/usr/local/bin/cmake")
      if(cmake)
        message(STATUS "CMake: using /usr/local/bin/cmake (Ubuntu's is older than Ninja wants)")
      else()
        execute_process(COMMAND uname -m OUTPUT_VARIABLE arch OUTPUT_STRIP_TRAILING_WHITESPACE)
        set(url "https://github.com/Kitware/CMake/releases/download/v3.30.5/cmake-3.30.5-linux-${arch}.tar.gz")
        execute_process(COMMAND curl -fsSL -o /tmp/cmake.tar.gz "${url}" RESULT_VARIABLE _rc)
        execute_process(COMMAND sudo -n tar -xzf /tmp/cmake.tar.gz --strip-components=1 -C /usr/local
                        RESULT_VARIABLE _rc)
        if(NOT _rc EQUAL 0)
          message(FATAL_ERROR "cannot install CMake")
        endif()
      endif()
    elseif(system STREQUAL "Darwin")
      # A directory of its own, and not the build tree's: this runs before CMake configures anything, and
      # also with `cmake -P` (no build tree at all).
      if(CMAKE_BINARY_DIR)
        set(build "${CMAKE_BINARY_DIR}/sdl-setup")
      else()
        set(build "${CMAKE_SOURCE_DIR}/build/sdl-setup")
      endif()
      file(MAKE_DIRECTORY "${build}")
      set(sdl "${build}/sdl-source")
      execute_process(COMMAND curl -fsSL --retry 3 -o "${sdl}.tar.gz"
        https://github.com/libsdl-org/SDL/releases/download/release-2.30.9/SDL2-2.30.9.tar.gz
        RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "cannot download SDL2")
      endif()
      file(MAKE_DIRECTORY "${sdl}")
      execute_process(COMMAND tar -xzf "${sdl}.tar.gz" --strip-components=1 -C "${sdl}" RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "cannot unpack SDL2")
      endif()
      execute_process(COMMAND cmake -S "${sdl}" -B "${sdl}/build" -G Ninja
                      -DCMAKE_INSTALL_PREFIX=/usr/local -DSDL_STATIC=ON -DSDL_SHARED=ON -DSDL_TEST=OFF
                      RESULT_VARIABLE _rc)
      execute_process(COMMAND cmake --build "${sdl}/build" RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "cannot build SDL2")
      endif()
      execute_process(COMMAND sudo -n cmake --install "${sdl}/build" RESULT_VARIABLE _rc)
      if(NOT _rc EQUAL 0)
        message(FATAL_ERROR "cannot install SDL2 into /usr/local (needs sudo)")
      endif()
    else()
      message(FATAL_ERROR "unexpected platform for this step")
    endif()
  elseif(step STREQUAL "sdl2-version")
    # The SDL2 the archive carries: its exact version and commit, for the archive's name and the notes.
    set(version "unknown")
    if(EXISTS "/usr/local/include/SDL2/SDL_version.h")
      file(STRINGS "/usr/local/include/SDL2/SDL_version.h" lines
           REGEX "#define SDL_(MAJOR|MINOR|PATCHLEVEL)_VERSION")
      foreach(line ${lines})
        if(line MATCHES "#define SDL_MAJOR_VERSION[ \t]+([0-9]+)")
          set(major "${CMAKE_MATCH_1}")
        elseif(line MATCHES "#define SDL_MINOR_VERSION[ \t]+([0-9]+)")
          set(minor "${CMAKE_MATCH_1}")
        elseif(line MATCHES "#define SDL_PATCHLEVEL_VERSION[ \t]+([0-9]+)")
          set(patch "${CMAKE_MATCH_1}")
        endif()
      endforeach()
      if(major AND minor AND patch)
        set(version "${major}.${minor}.${patch}")

      endif()
    endif()
    message("${version}")
  else()
    message(FATAL_ERROR "unknown step \"${step}\" (sdl2 or sdl2-version)")
  endif()
endfunction()

# `cmake -P cmake/PackPortable.cmake --print STEP`: the release workflow's build steps, in one place.
if(CMAKE_SCRIPT_MODE_FILE)
  set(step "")
  math(EXPR last "${CMAKE_ARGC} - 1")
  foreach(i RANGE 0 ${last})
    if(CMAKE_ARGV${i} STREQUAL "--print" AND i LESS last)
      math(EXPR next "${i} + 1")
      set(step "${CMAKE_ARGV${next}}")
    endif()
  endforeach()
  if(step STREQUAL "")
    message(FATAL_ERROR "usage: cmake -P cmake/PackPortable.cmake --print sdl2|sdl2-version")
  endif()
  # Script mode ends there: everything below configures and installs targets (sdl2-version is the step
  # that reads a file, and does not need CMake to know a project).
  setup_step("${step}")
  return()
endif()

get_target_property(_furbulator_name furbulator OUTPUT_NAME)
if(NOT _furbulator_name)
  set(_furbulator_name furbulator)
endif()

# ---- what goes into the archive ----
if(APPLE AND FURBULATOR_PORTABLE)
  # The emulator in a bundle (furbulator.app), the other programs next to it. A Mac shows a program
  # outside a bundle as a bare white square, and CoreBluetooth needs the bundle's Info.plist.
  set(FURBULATOR_VERSION "${PROJECT_VERSION}")
  set(FURBULATOR_MACOS_MIN "11.0")  # CoreBluetooth's CBPeripheralManager: fine from 10.9, SDL2 from 11
  configure_file("${CMAKE_CURRENT_LIST_DIR}/Info.plist.in" "${CMAKE_BINARY_DIR}/Info.plist" @ONLY)
  set(_bundle "${CMAKE_BINARY_DIR}/furbulator.app")
  file(MAKE_DIRECTORY "${_bundle}/Contents/MacOS" "${_bundle}/Contents/Resources")
  file(COPY "${CMAKE_BINARY_DIR}/Info.plist" DESTINATION "${_bundle}/Contents")
  install(TARGETS furbulator RUNTIME DESTINATION "furbulator.app/Contents/MacOS")
  install(TARGETS furbulator-creator furbulator-romc RUNTIME DESTINATION .)
  install(FILES "${CMAKE_BINARY_DIR}/Info.plist" DESTINATION "furbulator.app/Contents")
else()
  install(TARGETS furbulator furbulator-creator furbulator-romc RUNTIME DESTINATION .)
endif()
install(FILES README.md LICENSE NOTICE.md DESTINATION .)
install(DIRECTORY docs DESTINATION . OPTIONAL)
install(DIRECTORY templates/firmware-dlc DESTINATION templates OPTIONAL)
foreach(d decompiled recompiled)  # the ROM Creator's Firmware window reads these
  install(DIRECTORY firmware-c/${d} DESTINATION . OPTIONAL)
endforeach()
install(FILES roms/furby-connect.fcrom DESTINATION roms OPTIONAL)

# ---- the libraries it still needs ----
if(NOT FURBULATOR_PORTABLE)
  set(_furbulator_rpath "$ORIGIN/../lib")  # the archives' layout before; SDL2 installed on the target
elseif(APPLE)
  set(_furbulator_rpath "@executable_path/../Frameworks" "@loader_path/../Frameworks" "@loader_path")
  # SDL2's dynamic library: at run time SDL looks for it (SDL_DYNAPI_entry) and hands over to it when it
  # is newer than the one linked in (a static SDL2 built on the release runner is older than the SDL2 of
  # most Macs). So the archive's SDL2 goes in even when the programs carry one.
  find_library(_furbulator_sdl2 NAMES SDL2-2.0.0 libSDL2-2.0.0.dylib)
  if(_furbulator_sdl2)
    install(FILES "${_furbulator_sdl2}" DESTINATION Frameworks)
  else()
    message(WARNING "portable: no SDL2-2.0.0.dylib found: the programs carry SDL2, and use it on every Mac")
  endif()
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The system libraries SDL2 loads at run time: they are not linked, so they are looked up by name.
  set(_furbulator_rpath "$ORIGIN/lib")
  set(_furbulator_libs
    "libSDL2-2.0.so.0|SDL2|libsdl2-2.0-0"
    "libX11.so.6|X11|libx11-6"
    "libXext.so.6|Xext|libxext6"
    "libXcursor.so.1|Xcursor|libxcursor1"
    "libXi.so.6|Xi|libxi6"
    "libXfixes.so.3|Xfixes|libxfixes3"
    "libXrandr.so.2|Xrandr|libxrandr2"
    "libXss.so.1|Xss|libxss1"
    "libwayland-client.so.0|WaylandClient|libwayland-client0"
    "libwayland-cursor.so.0|WaylandCursor|libwayland-cursor0"
    "libwayland-egl.so.1|WaylandEGL|libwayland-egl1"
    "libxkbcommon.so.0|xkbcommon|libxkbcommon0"
    "libdecor-0.so.0|decor|libdecor-0-0"
    "libasound.so.2|ALSA|libasound2t64 (24.04) or libasound2"
    "libpulse.so.0|PulseAudio|libpulse0")
  foreach(_entry ${_furbulator_libs})
    string(REPLACE "|" ";" _parts "${_entry}")
    list(GET _parts 0 _soname)
    list(GET _parts 1 _name)
    # The names a distribution gives the package, pointed out when the library is not found.
    list(GET _parts 2 _package)
    # SDL2 for an architecture other than the runner's may come with its X11, wayland and audio libraries:
    # SDL2_DIR is a directory where they can be found (the workflow puts the runner's there).
    find_library(_lib_${_name} NAMES ${_soname} HINTS "${SDL2_DIR}" PATH_SUFFIXES . xkbcommon)
    if(_lib_${_name})
      install(FILES "${_lib_${_name}}" DESTINATION lib)
    else()
      message(STATUS "portable: ${_soname} not found (dia: ${_package}): the programs will need it installed")
    endif()
  endforeach()
endif()
if(_furbulator_rpath)
  set_target_properties(furbulator furbulator-creator furbulator-romc PROPERTIES INSTALL_RPATH "${_furbulator_rpath}")
endif()

# ---- CPack ----
set(CPACK_PACKAGE_NAME "furbulator")
set(CPACK_PACKAGE_VENDOR "furbulator")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Furby Connect emulator")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_STRIP_FILES ON)
set(CPACK_ARCHIVE_COMPONENT_INSTALL OFF)
include(CPack)
