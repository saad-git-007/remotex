cmake_minimum_required(VERSION 3.20)
project(RemoteXLinux LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# Reuse shared pure-C11 TailRTC with system OpenSSL 3
set(TAILRTC_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(TAILRTC_CRYPTO_BACKEND "openssl" CACHE STRING "" FORCE)
set(TAILRTC_DTLS_SERVER_ONLY ON CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/../tailrtc" "${CMAKE_CURRENT_BINARY_DIR}/tailrtc")

# RemoteX: display backend. "x11" = Xorg (XShm/XDamage capture, XTEST input,
# xclip clipboard, X11 panel); "wayland" = the original Hyprland/wlroots backend.
set(REMOTEX_BACKEND "x11" CACHE STRING "Display backend: x11 or wayland")
set_property(CACHE REMOTEX_BACKEND PROPERTY STRINGS x11 wayland)
if(NOT REMOTEX_BACKEND STREQUAL "x11" AND NOT REMOTEX_BACKEND STREQUAL "wayland")
  message(FATAL_ERROR "REMOTEX_BACKEND must be x11 or wayland")
endif()
message(STATUS "RemoteX display backend: ${REMOTEX_BACKEND}")

find_package(PkgConfig REQUIRED)
if(REMOTEX_BACKEND STREQUAL "x11")
  pkg_check_modules(X11_LIBS REQUIRED IMPORTED_TARGET x11 xext xtst xfixes xdamage xrandr)
endif()
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
pkg_get_variable(WAYLAND_PROTOCOLS_DIR wayland-protocols pkgdatadir)
find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib) # RemoteX: folder downloads
pkg_check_modules(PIPEWIRE QUIET IMPORTED_TARGET libpipewire-0.3)

set(TR_WL_GENERATED_HDRS "")
set(TR_WL_GENERATED_SRCS "")

function(tr_add_wayland_protocol XML_PATH NAME)
  set(_hdr "${CMAKE_CURRENT_BINARY_DIR}/${NAME}-client-protocol.h")
  set(_src "${CMAKE_CURRENT_BINARY_DIR}/${NAME}-protocol.c")
  add_custom_command(
    OUTPUT "${_hdr}"
    COMMAND ${WAYLAND_SCANNER} client-header "${XML_PATH}" "${_hdr}"
    DEPENDS "${XML_PATH}"
    COMMENT "Generating ${NAME}-client-protocol.h"
  )
  add_custom_command(
    OUTPUT "${_src}"
    COMMAND ${WAYLAND_SCANNER} private-code "${XML_PATH}" "${_src}"
    DEPENDS "${XML_PATH}"
    COMMENT "Generating ${NAME}-protocol.c"
  )
  list(APPEND TR_WL_GENERATED_HDRS "${_hdr}")
  list(APPEND TR_WL_GENERATED_SRCS "${_src}")
  set(TR_WL_GENERATED_HDRS "${TR_WL_GENERATED_HDRS}" PARENT_SCOPE)
  set(TR_WL_GENERATED_SRCS "${TR_WL_GENERATED_SRCS}" PARENT_SCOPE)
endfunction()

tr_add_wayland_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-screencopy-unstable-v1.xml" "wlr-screencopy-unstable-v1")
tr_add_wayland_protocol("${WAYLAND_PROTOCOLS_DIR}/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml" "linux-dmabuf-unstable-v1")
tr_add_wayland_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-virtual-pointer-unstable-v1.xml" "wlr-virtual-pointer-unstable-v1")
tr_add_wayland_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/wlr-layer-shell-unstable-v1.xml" "wlr-layer-shell-unstable-v1")
tr_add_wayland_protocol("${CMAKE_CURRENT_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml" "virtual-keyboard-unstable-v1")
tr_add_wayland_protocol("${WAYLAND_PROTOCOLS_DIR}/unstable/idle-inhibit/idle-inhibit-unstable-v1.xml" "idle-inhibit-unstable-v1")
tr_add_wayland_protocol("${WAYLAND_PROTOCOLS_DIR}/stable/xdg-shell/xdg-shell.xml" "xdg-shell")

set(TR_SHARED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../shared")

add_library(tailopus STATIC
  "${TR_SHARED_DIR}/TailOpus.c"
)
target_include_directories(tailopus PUBLIC
  "${TR_SHARED_DIR}"
)
target_compile_options(tailopus PRIVATE
  $<$<CONFIG:Release>:-Os>
  $<$<NOT:$<CONFIG:Release>>:-O2>
  -ffunction-sections -fdata-sections
  $<$<CONFIG:Release>:-fvisibility=hidden -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables -fomit-frame-pointer -fno-ident -fmerge-all-constants>
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)

add_library(tailhttp STATIC
  src/tailhttp/tailhttp.c
  src/tailhttp/tailhttp_request.c
  src/tailhttp/tailhttp_response.c
)
target_include_directories(tailhttp
  PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src"
  PRIVATE "${TR_SHARED_DIR}"
)
target_compile_definitions(tailhttp PRIVATE _GNU_SOURCE)
target_compile_options(tailhttp PRIVATE
  -Wall -Wextra -Werror
  $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  $<$<CONFIG:Release>:-Os -ffunction-sections -fdata-sections -fvisibility=hidden -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables -fomit-frame-pointer -fno-ident -fmerge-all-constants>
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)
target_link_options(tailhttp INTERFACE
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)
target_link_libraries(tailhttp PRIVATE pthread)

set(TR_WOL_SOURCES
  src/wol/tr_wol.c
  src/wol/tr_wol_cache.c
  src/wol/tr_wol_relay.c
)

set(TR_LINUX_SOURCES
  src/tr_json.c
  src/tr_proc.c
  src/tr_local_socket.c
  src/tr_settings.c
  src/tr_tailscale.c
  src/transfer/tr_transfer.c
  src/transfer/tr_transfer_clipboard.c
  src/transfer/tr_files.c
  src/transfer/tr_zip.c
  ${TR_WOL_SOURCES}
  src/host/tr_host.c
  src/host/tr_host_http.c
  src/host/tr_host_status.c
  src/host/tr_host_media.c
  src/host/tr_host_offer.c
  src/host/tr_host_sessions.c
  src/host/tr_host_transfer.c
  src/host/tr_host_windows.c
  src/host/tr_host_extra.c
  src/tr_window_layout.c
  src/tr_apps.c
  src/tr_grid.c
  src/host/tr_host_files.c
  src/encoder/tr_encoder_nvenc.c
  src/encoder/tr_encoder_nvenc_probe.c
  src/encoder/tr_encoder_vaapi.c
  src/encoder/tr_vaapi_device.c
  src/encoder/tr_vaapi_upload.c
  src/encoder/tr_vaapi_bitstream.c
  src/encoder/tr_vaapi_buffers.c
  src/encoder/tr_encoder.c
  src/tr_input_keycodes.c
  src/tr_audio_pipewire.c
  src/tr_omarchy.c
  src/panel/tr_panel_state.c
  src/panel/tr_panel_peers.c
  src/panel/tr_panel_runtime.c
  src/panel/tr_panel_layout.c
  src/panel/tr_panel_draw.c
  src/panel/tr_panel_render.c
  src/panel/tr_panel_actions.c
  src/panel/tr_panel_peer_actions.c
  "${TR_SHARED_DIR}/MiniQr.c"
  src/main.c
  ${TR_WL_GENERATED_SRCS}
  ${TR_WL_GENERATED_HDRS}
)

if(REMOTEX_BACKEND STREQUAL "x11")
  list(APPEND TR_LINUX_SOURCES
    src/x11/tr_x11.c
    src/x11/tr_x11_windows.c
    src/x11/tr_vdisplay_x11.c
    src/x11/tr_vdisplay_run.c
    src/capture/tr_capture_x11.c
    src/capture/tr_capture_grid.c
    src/x11/tr_clipboard_bridge.c
    src/tr_input_x11.c
    src/tr_clipboard_x11.c
    src/tr_clipboard_watch_x11.c
    src/tr_x11_stubs.c
    src/panel/tr_panel_x11.c
  )
else()
  list(APPEND TR_LINUX_SOURCES
    src/capture/tr_capture_hypr.c
    src/capture/tr_capture_displays.c
    src/capture/tr_capture_wayland.c
    src/tr_input_wayland.c
    src/tr_input_keyboard.c
    src/tr_clipboard_wayland.c
    src/tr_clipboard_watch_stub.c
    src/tr_windows_stub.c
    src/tr_vdisplay_stub.c
    src/tr_wayland_dnd.c
    src/tr_wayland_dnd_protocol.c
    src/tr_drop_target_hypr.c
    src/tr_drop_target_geometry.c
    src/panel/tr_panel_events.c
    src/panel/tr_panel_wayland.c
  )
endif()

add_executable(remotex ${TR_LINUX_SOURCES})
target_include_directories(remotex PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${TR_SHARED_DIR}"
  "${CMAKE_CURRENT_BINARY_DIR}"
)
if(NOT DEFINED TAILREMOTE_VERSION)
  set(TAILREMOTE_VERSION "2.1.0-rx12")
endif()
target_compile_definitions(remotex PRIVATE
  TAILREMOTE_VERSION="${TAILREMOTE_VERSION}"
  TAILREMOTE_HAS_VAAPI=1
  _GNU_SOURCE
)
target_compile_options(remotex PRIVATE
  -Wall -Wextra -Werror
  $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  $<$<CONFIG:Release>:-Os -ffunction-sections -fdata-sections -fvisibility=hidden -fno-exceptions -fno-unwind-tables -fno-asynchronous-unwind-tables -fomit-frame-pointer -fno-ident -fmerge-all-constants>
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)
set_source_files_properties(${TR_WL_GENERATED_SRCS} PROPERTIES COMPILE_OPTIONS "-Wno-unused-parameter")

target_link_options(remotex PRIVATE
  $<$<CONFIG:Release>:-Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none>
  $<$<AND:$<CONFIG:Release>,$<C_COMPILER_ID:GNU>>:-flto=auto>
)
target_link_libraries(remotex PRIVATE
  tailrtc
  tailopus
  tailhttp
  PkgConfig::WAYLAND_CLIENT
  PkgConfig::ZLIB
  dl
  pthread
  m
)
if(PIPEWIRE_FOUND)
  target_compile_definitions(remotex PRIVATE TAILREMOTE_HAS_PIPEWIRE=1)
  target_link_libraries(remotex PRIVATE PkgConfig::PIPEWIRE)
endif()
if(REMOTEX_BACKEND STREQUAL "x11")
  target_compile_definitions(remotex PRIVATE REMOTEX_BACKEND_X11=1)
  target_link_libraries(remotex PRIVATE PkgConfig::X11_LIBS)
endif()

include(CTest)
if(BUILD_TESTING)
  add_executable(test_transfer_pacer tests/test_transfer_pacer.c)
  add_test(NAME test_transfer_pacer COMMAND test_transfer_pacer)

  add_executable(test_capture_fit tests/test_capture_fit.c)
  target_compile_definitions(test_capture_fit PRIVATE _GNU_SOURCE)
  target_compile_options(test_capture_fit PRIVATE -Wall -Wextra -Werror)
  add_test(NAME test_capture_fit COMMAND test_capture_fit)

  add_executable(test_window_layout tests/test_window_layout.c src/tr_window_layout.c)
  target_compile_options(test_window_layout PRIVATE -Wall -Wextra -Werror)
  add_test(NAME test_window_layout COMMAND test_window_layout)

  add_executable(test_grid tests/test_grid.c src/tr_grid.c)
  target_include_directories(test_grid PRIVATE src)
  target_compile_options(test_grid PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(test_grid PRIVATE m)
  add_test(NAME test_grid COMMAND test_grid)

  add_executable(test_apps tests/test_apps.c src/tr_apps.c)
  target_include_directories(test_apps PRIVATE src)
  target_compile_options(test_apps PRIVATE -Wall -Wextra -Werror)
  add_test(NAME test_apps COMMAND test_apps)

  add_executable(test_input_keymap tests/test_input_keymap.c)
  target_include_directories(test_input_keymap PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  )
  target_compile_options(test_input_keymap PRIVATE -Wall -Wextra -Werror)
  add_test(NAME test_input_keymap COMMAND test_input_keymap)

  add_executable(test_proc
    tests/test_proc.c
    src/tr_proc.c
  )
  target_include_directories(test_proc PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  )
  target_compile_definitions(test_proc PRIVATE _GNU_SOURCE)
  target_compile_options(test_proc PRIVATE -Wall -Wextra -Werror)
  add_test(NAME test_proc COMMAND test_proc)

  add_executable(test_wol
    tests/test_wol.c
    ${TR_WOL_SOURCES}
    src/tr_settings.c
    src/tr_json.c
  )
  target_include_directories(test_wol PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
  )
  target_compile_definitions(test_wol PRIVATE _GNU_SOURCE)
  target_compile_options(test_wol PRIVATE
    -Wall -Wextra -Werror
    $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  )
  target_link_libraries(test_wol PRIVATE dl)
  add_test(NAME test_wol COMMAND test_wol)

  add_executable(tailhttp_test_host
    tests/tailhttp_test_host.c
    src/tr_json.c
  )
  target_include_directories(tailhttp_test_host PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
  )
  target_compile_definitions(tailhttp_test_host PRIVATE _GNU_SOURCE)
  target_compile_options(tailhttp_test_host PRIVATE
    -Wall -Wextra -Werror
    $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  )
  target_link_libraries(tailhttp_test_host PRIVATE
    tailhttp
    pthread
  )

  add_executable(test_tailhttp_guards
    tests/test_tailhttp_guards.c
    src/tr_json.c
  )
  target_include_directories(test_tailhttp_guards PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${TR_SHARED_DIR}"
  )
  target_compile_definitions(test_tailhttp_guards PRIVATE _GNU_SOURCE)
  target_compile_options(test_tailhttp_guards PRIVATE
    -Wall -Wextra -Werror
    $<$<C_COMPILER_ID:GNU>:-Wno-format-truncation>
  )
  target_link_libraries(test_tailhttp_guards PRIVATE
    tailhttp
    pthread
  )
  add_test(NAME test_tailhttp_guards COMMAND test_tailhttp_guards)

  add_executable(test_tailhttp_peer tests/test_tailhttp_peer.c src/tr_json.c)
  target_include_directories(test_tailhttp_peer PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_compile_definitions(test_tailhttp_peer PRIVATE _GNU_SOURCE)
  target_compile_options(test_tailhttp_peer PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(test_tailhttp_peer PRIVATE tailhttp pthread)
  add_test(NAME test_tailhttp_peer COMMAND test_tailhttp_peer)

  add_executable(test_files tests/test_files.c src/transfer/tr_files.c src/tr_json.c)
  target_include_directories(test_files PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_compile_definitions(test_files PRIVATE _GNU_SOURCE)
  target_compile_options(test_files PRIVATE -Wall -Wextra -Werror)
  add_test(NAME test_files COMMAND test_files)

  add_executable(test_zip tests/test_zip.c src/transfer/tr_zip.c src/transfer/tr_files.c src/tr_json.c)
  target_include_directories(test_zip PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_compile_definitions(test_zip PRIVATE _GNU_SOURCE)
  target_compile_options(test_zip PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(test_zip PRIVATE PkgConfig::ZLIB)
  # Lets test_zip.py make readdir() and fstatat() fail like a failing disk.
  target_link_options(test_zip PRIVATE "LINKER:--wrap=readdir,--wrap=fstatat")

  add_executable(test_vaapi_probe tests/test_vaapi_probe.c)
  target_include_directories(test_vaapi_probe PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/encoder"
    "${TR_SHARED_DIR}"
  )
  target_compile_definitions(test_vaapi_probe PRIVATE _GNU_SOURCE)
  target_compile_options(test_vaapi_probe PRIVATE -Wall -Wextra -Werror)
  target_link_libraries(test_vaapi_probe PRIVATE dl pthread)
  add_test(NAME test_vaapi_probe COMMAND test_vaapi_probe)

  find_package(Python3 COMPONENTS Interpreter QUIET)
  if(Python3_Interpreter_FOUND)
    add_test(
      NAME test_tailhttp_contract
      COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/linux/test_tailhttp_contract.py"
        --host $<TARGET_FILE:tailhttp_test_host>
    )
    add_test(
      NAME test_zip
      COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/linux/test_zip.py"
        --bin $<TARGET_FILE:test_zip>
    )
    add_test(
      NAME test_tailscale_serve
      COMMAND ${Python3_EXECUTABLE}
        "${CMAKE_CURRENT_SOURCE_DIR}/../tests/linux/test_tailscale_serve.py"
        --bin $<TARGET_FILE:remotex>
    )
  endif()
endif()
