cmake_minimum_required(VERSION 3.16)
project(soundtesterd CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# The audio path is all float32 block loops (int<->float conversion, gain, mix, min/max,
# FFT butterflies), which the vectorizer handles well. -DNDEBUG must be repeated: overriding
# the flags drops CMake's default, and without it every assert in the header-only third-party
# libraries stays live in the shipped binary.
set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG -ftree-vectorize -fno-math-errno")

# On 32-bit ARM, NEON floats are not fully IEEE-754 conformant, so GCC refuses to
# auto-vectorize float loops with NEON unless unsafe-math is allowed -- without this, -O3
# quietly produces scalar VFP code on the Pi.
# AArch64 NEON is conformant and vectorizes floats without any such flag.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|ARM)" AND NOT CMAKE_SYSTEM_PROCESSOR MATCHES "64")
  set(ST_ARM32_NEON_DEFAULT ON)
else()
  set(ST_ARM32_NEON_DEFAULT OFF)
endif()
option(ST_UNSAFE_MATH "Allow reassociation so 32-bit ARM can use NEON for float loops"
       ${ST_ARM32_NEON_DEFAULT})

if(ST_UNSAFE_MATH)
  # Deliberately NOT -ffast-math: -ffinite-math-only would break the NaN/Inf guards in the
  # analysis code. This only permits reassociation and drops signed-zero/trapping rules.
  string(APPEND CMAKE_CXX_FLAGS_RELEASE " -funsafe-math-optimizations")
  message(STATUS "NEON float vectorization enabled (-funsafe-math-optimizations)")
endif()

option(ST_VECTORIZE_REPORT "Print which loops got vectorized" OFF)
if(ST_VECTORIZE_REPORT)
  string(APPEND CMAKE_CXX_FLAGS_RELEASE " -fopt-info-vec-optimized")
endif()

find_package(PkgConfig REQUIRED)
# IMPORTED_TARGET so the include *and* link directories ride along — plain ${X_LIBRARIES}
# is just "-lopus" and breaks when the library lives outside the default linker path.
pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
# Opus encoder + Ogg muxer for the encoded listen stream. On a dev box:
#   sudo apt install libopus-dev libogg-dev
pkg_check_modules(OPUS REQUIRED IMPORTED_TARGET opus)
pkg_check_modules(OGG REQUIRED IMPORTED_TARGET ogg)
# Asynchronous sample-rate conversion for network senders that are not at the card's rate. In
# poky already (recipes-multimedia/libsamplerate), BSD-2-Clause, and its ratio-per-call interface
# is what lets the conversion double as the clock discipline.
pkg_check_modules(SAMPLERATE REQUIRED IMPORTED_TARGET samplerate)
# Decodes the Vorbis a sender may send instead of PCM. Linked normally here, alongside the ogg and
# opus this already carries; it is the ALSA plugin, installed on arbitrary machines, that loads it
# dynamically so its absence costs nothing there.
pkg_check_modules(VORBIS REQUIRED IMPORTED_TARGET vorbis)
# sd-bus, for BlueZ's D-Bus API: pairing, the agent, scanning, and reading bluez-alsa's PCMs. The
# image runs systemd anyway, so the library is already on the board. On a dev box:
#   sudo apt install libsystemd-dev
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd)
find_package(Threads REQUIRED)

# third_party/* are git submodules pinned at a tag (pocketfft: a commit — it has no tags). All
# header-only: nothing here is built or linked, this just points the include path into their
# trees. Missing headers here mean the submodules were never initialised; see the error below.
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib/httplib.h)
  # The command goes on its own line: message() hard-wraps, and wrapping it mid-command would
  # hand the reader something that does not copy-paste.
  message(FATAL_ERROR "third_party submodules are empty. Run:\n"
                      "    git submodule update --init\n")
endif()

# CLI11 publishes the amalgamated CLI11.hpp only as a release asset — it is not in the repo,
# so the submodule carries the multi-header include/CLI layout instead. Shim it rather than
# make the source spell the library's packaging: <CLI11.hpp> keeps meaning what it always did.
# file(GENERATE), not file(WRITE): WRITE re-touches the header on every configure, and main.cpp
# (which pulls all of CLI11) would be recompiled each time for nothing.
set(CLI11_SHIM ${CMAKE_CURRENT_BINARY_DIR}/cli11-shim)
file(GENERATE OUTPUT ${CLI11_SHIM}/CLI11.hpp CONTENT "#include <CLI/CLI.hpp>\n")

# Render the API reference (docs/api.md) to HTML at build time and drop it into www/, so GET /api
# serves a pre-rendered page and only the HTML — no Markdown, no renderer — ships to the device.
# The converter is the md2html tool: in a Yocto build it comes from md2html-native (on PATH); in a
# plain desktop build it is the repo script run with python3.
set(ST_API_MD ${CMAKE_CURRENT_SOURCE_DIR}/../docs/api.md)
if(NOT EXISTS ${ST_API_MD})
  # The Yocto recipe stages only app/ by default; docs/ must be in SRC_URI so this read works in
  # the cross build too. The command goes on its own line: message() hard-wraps.
  message(FATAL_ERROR "GET /api renders docs/api.md, but it is not at ${ST_API_MD}.\n"
                      "In a Yocto build, add this to SRC_URI in soundtesterd_1.0.bb:\n"
                      "    file://docs\n")
endif()

find_program(MD2HTML NAMES md2html)  # md2html-native puts it on PATH in a Yocto build
if(MD2HTML)
  set(MD2HTML_CMD ${MD2HTML})
  set(MD2HTML_DEP ${MD2HTML})
else()
  find_program(PYTHON3 NAMES python3 python REQUIRED)  # desktop build: run the repo script
  set(MD2HTML_TOOL ${CMAKE_CURRENT_SOURCE_DIR}/../tools/md2html)
  set(MD2HTML_CMD ${PYTHON3} ${MD2HTML_TOOL})
  set(MD2HTML_DEP ${MD2HTML_TOOL})
endif()

# Generated into the source www/ (git-ignored) rather than the build tree, so `make deploy-www`
# — which copies app/www — carries it to a running board over ssh with no reflash.
set(ST_API_HTML ${CMAKE_CURRENT_SOURCE_DIR}/www/api.html)
add_custom_command(
  OUTPUT ${ST_API_HTML}
  COMMAND ${MD2HTML_CMD} ${ST_API_MD} ${ST_API_HTML} --title "soundtester HTTP API"
  DEPENDS ${ST_API_MD} ${MD2HTML_DEP}
  COMMENT "Rendering docs/api.md -> www/api.html"
  VERBATIM)
add_custom_target(api_html ALL DEPENDS ${ST_API_HTML})

add_library(third_party INTERFACE)
target_include_directories(third_party SYSTEM INTERFACE
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/httplib
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/pocketfft
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/json/single_include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/spdlog/include
  ${CMAKE_CURRENT_SOURCE_DIR}/third_party/cli11/include
  ${CLI11_SHIM}
)
# Header-only spdlog: no library to link, no fmt to build. CLI11 is header-only too as long as
# CLI11_COMPILE stays undefined.
target_compile_definitions(third_party INTERFACE SPDLOG_HEADER_ONLY)

add_library(soundtester_core STATIC
  src/alsa_devices.cpp
  src/alsa_mixer.cpp
  src/analysis.cpp
  src/audio_backend.cpp
  src/audio_engine.cpp
  src/bluetooth.cpp
  src/board.cpp
  src/bt_input.cpp
  src/bt_player.cpp
  src/capture.cpp
  src/config.cpp
  src/denoiser.cpp
  src/device_input.cpp
  src/device_placer.cpp
  src/devices.cpp
  src/engine_core.cpp
  src/generators.cpp
  src/genie_select.cpp
  src/genie_wait.cpp
  src/genie_watch.cpp
  src/kmsg_watch.cpp
  src/listen_encoder.cpp
  src/listen_stream.cpp
  src/net_audio.cpp
  src/sink_out.cpp
  src/util/log.cpp
  src/util/real_fft.cpp
  src/util/sysinfo.cpp
  src/webserver.cpp
  src/ws_hub.cpp
)
target_include_directories(soundtester_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(soundtester_core PUBLIC third_party
  PkgConfig::ALSA PkgConfig::OPUS PkgConfig::OGG PkgConfig::SAMPLERATE PkgConfig::VORBIS
  PkgConfig::SYSTEMD Threads::Threads)
target_compile_options(soundtester_core PRIVATE -Wall -Wextra)

# Which build this is (GET /api/state `version`): regenerated on every build, since a commit or an
# edit changes it without touching any source CMake knows of. Only the daemon links it, so a new
# timestamp costs one tiny compile and a relink, and the tests not even that.
set(ST_VERSION_GIT "" CACHE STRING "version string to report instead of `git describe`")
set(ST_BUILD_INFO ${CMAKE_CURRENT_BINARY_DIR}/build_info.cpp)
add_custom_target(build_info
  COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${ST_BUILD_INFO}
          -DGIT=${ST_VERSION_GIT} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_info.cmake
  BYPRODUCTS ${ST_BUILD_INFO}
  COMMENT "Stamping the build's version"
  VERBATIM)

add_executable(soundtesterd src/main.cpp ${ST_BUILD_INFO})
add_dependencies(soundtesterd build_info)
target_link_libraries(soundtesterd PRIVATE soundtester_core)

include(GNUInstallDirs)
install(TARGETS soundtesterd RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY www/ DESTINATION ${CMAKE_INSTALL_DATADIR}/soundtester/www)
install(FILES config/default-config.json DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/soundtester
        RENAME config.json)
# What the image says about the board it runs on: see src/board.h. One file per board, chosen by
# the image recipe; a build without it installs none, and the daemon runs as a desktop.
set(ST_BOARD "" CACHE STRING "board file to install as board.json (config/boards/<ST_BOARD>.json)")
if(ST_BOARD)
  install(FILES config/boards/${ST_BOARD}.json DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}/soundtester
          RENAME board.json)
endif()

enable_testing()
add_subdirectory(tests)
