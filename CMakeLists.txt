cmake_minimum_required(VERSION 3.21)
project(omarchy-rocks VERSION 2.4.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_definitions(QT_DISABLE_DEPRECATED_BEFORE=0x060800)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(OMARCHY_ROCKS_SYSTEMD_USER_DIR "" CACHE STRING
  "Install directory for systemd user units (defaults to share/systemd/user for ~/.local prefixes, otherwise ${CMAKE_INSTALL_LIBDIR}/systemd/user)")

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Multimedia Qml Quick QuickControls2 DBus Test)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)

string(TOLOWER "${CMAKE_CXX_FLAGS}" _omarchy_cxx_flags_lower)
set(_omarchy_sanitizers OFF)
if(_omarchy_cxx_flags_lower MATCHES "fsanitize")
  set(_omarchy_sanitizers ON)
endif()

# Resolve OmarchyKit cleanly:
#   1. Explicit OMARCHYKIT_SOURCE_DIR (if provided)
#   2. Installed CMake package via find_package(OmarchyKit 0.5 CONFIG QUIET COMPONENTS ...)
#   3. Sibling ../omarchy-kit (or monorepo ../../omarchy-kit) checkout
set(_omarchykit_src_dir "")
if(DEFINED OMARCHYKIT_SOURCE_DIR AND NOT "${OMARCHYKIT_SOURCE_DIR}" STREQUAL "")
  if(EXISTS "${OMARCHYKIT_SOURCE_DIR}/CMakeLists.txt")
    get_filename_component(_omarchykit_src_dir "${OMARCHYKIT_SOURCE_DIR}" ABSOLUTE)
  else()
    message(FATAL_ERROR "OMARCHYKIT_SOURCE_DIR='${OMARCHYKIT_SOURCE_DIR}' does not contain CMakeLists.txt")
  endif()
endif()

if(NOT _omarchykit_src_dir)
  find_package(OmarchyKit 0.5 CONFIG QUIET COMPONENTS Core Dbus Crypto AgentMesh PlaylistReviewTrust PlatformGui UI)
  if(NOT OmarchyKit_FOUND)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../omarchy-kit/CMakeLists.txt")
      get_filename_component(_omarchykit_src_dir "${CMAKE_CURRENT_SOURCE_DIR}/../omarchy-kit" ABSOLUTE)
    elseif(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../omarchy-kit/CMakeLists.txt")
      get_filename_component(_omarchykit_src_dir "${CMAKE_CURRENT_SOURCE_DIR}/../../omarchy-kit" ABSOLUTE)
    endif()
  endif()
endif()

if(_omarchykit_src_dir)
  set(OMARCHYKIT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(OMARCHYKIT_BUILD_MESHD OFF CACHE BOOL "" FORCE)
  set(OMARCHYKIT_ALLOW_SQLITE3_DEV_FALLBACK OFF CACHE BOOL "" FORCE)
  if(_omarchy_sanitizers)
    set(OMARCHYKIT_SANITIZERS ON CACHE BOOL "" FORCE)
  else()
    set(OMARCHYKIT_SANITIZERS OFF CACHE BOOL "" FORCE)
  endif()
  add_subdirectory("${_omarchykit_src_dir}" "${CMAKE_CURRENT_BINARY_DIR}/omarchy-kit-build" EXCLUDE_FROM_ALL)
  get_directory_property(_omarchykit_version DIRECTORY "${_omarchykit_src_dir}" DEFINITION PROJECT_VERSION)
  if(_omarchykit_version VERSION_LESS 0.5)
    message(FATAL_ERROR "Bezz requires OmarchyKit 0.5 or newer for ACP v1 prompt interruption handling")
  endif()
elseif(NOT OmarchyKit_FOUND)
  find_package(OmarchyKit 0.5 REQUIRED CONFIG COMPONENTS Core Dbus Crypto AgentMesh PlaylistReviewTrust PlatformGui UI)
endif()

set(OMARCHY_WARN_FLAGS -Wall -Wextra -Wnon-virtual-dtor)

function(omarchy_rocks_apply_hardening target_name)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" OR CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    target_compile_options(${target_name} PRIVATE
      -fstack-protector-strong
      -fstack-clash-protection
      -D_GLIBCXX_ASSERTIONS
      -Werror=format-security
    )
    if(NOT _omarchy_sanitizers AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
      target_compile_options(${target_name} PRIVATE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=3)
    endif()
    get_target_property(_target_type ${target_name} TYPE)
    if(_target_type STREQUAL "EXECUTABLE" OR _target_type STREQUAL "SHARED_LIBRARY" OR _target_type STREQUAL "MODULE_LIBRARY")
      target_link_options(${target_name} PRIVATE
        -Wl,-z,relro
        -Wl,-z,now
        -Wl,-z,noexecstack
      )
    endif()
  endif()
endfunction()

# Layer 1 — Reusable Omarchy OS Platform Library (backed by OmarchyKit).
add_library(omarchy_platform STATIC
  src/platform/app_identity.h
  src/platform/device_identity.h
  src/platform/fs_util.h
  src/platform/fs_util.cpp
  src/platform/theme.h
  src/platform/fractal_backdrop.h
  src/platform/waving_flag.h
  src/platform/translator.h
  src/platform/mpris_service.h
  src/platform/mpris_service.cpp
  src/platform/idle_inhibitor.h
  src/platform/single_instance.h
  src/platform/desktop_window_controller.h
  src/platform/skin_manager.h
  src/platform/skin_manager.cpp
)
target_include_directories(omarchy_platform PUBLIC src)
target_link_libraries(omarchy_platform PUBLIC
  OmarchyKit::Core
  OmarchyKit::Dbus
  OmarchyKit::Crypto
  OmarchyKit::PlatformGui
  OmarchyKit::UI
  Qt6::Core
  Qt6::Gui
  Qt6::Quick
  Qt6::Network
  Qt6::DBus
  OpenSSL::Crypto
)
target_compile_options(omarchy_platform PUBLIC ${OMARCHY_WARN_FLAGS})
omarchy_rocks_apply_hardening(omarchy_platform)

# Layer 2 — Reusable Omarchy Agent OS SDK (backed by OmarchyKit::AgentMesh).
add_library(omarchy_agent_os STATIC
  src/agent/omarchy_host_probe.h
  src/agent/omarchy_host_probe.cpp
  src/agent/consent_store.h
  src/agent/acp_client.h
  src/agent/cli_agent_client.h
  src/agent/mcp_loopback.h
  src/agent/mcp_loopback.cpp
)
target_include_directories(omarchy_agent_os PUBLIC src)
target_link_libraries(omarchy_agent_os PUBLIC
  omarchy_platform
  OmarchyKit::AgentMesh
  Qt6::Network
)
target_compile_options(omarchy_agent_os PUBLIC ${OMARCHY_WARN_FLAGS})
omarchy_rocks_apply_hardening(omarchy_agent_os)

# Layer 3 — Omarchy Rocks Domain Core (Channels, Connectors, Cast, Bezz, Single-Owner Daemon).
add_library(omarchy_rocks_core STATIC
  src/channel_model.h
  src/channel_model.cpp
  src/playlist_codec.h
  src/playlist_codec.cpp
  src/playlist_hub_client.h
  src/playlist_hub_client.cpp
  src/playlist_items_model.h
  src/playlist_items_model.cpp
  src/preroll_catalog.h
  src/preroll_catalog.cpp
  src/hls_live_edge_proxy.h
  src/hls_live_edge_proxy.cpp
  src/vault_stream_proxy.h
  src/vault_stream_proxy.cpp
  src/ocme_directory_client.h
  src/ocme_directory_client.cpp
  src/ocme_guide_poller.h
  src/ocme_guide_poller.cpp
  src/platform/audio_meter.h
  src/platform/audio_meter.cpp
  src/backend.h
  src/backend.cpp
  src/connectors/content_connector.h
  src/connectors/content_connector.cpp
  src/cast/qr_matrix.h
  src/cast/qr_matrix.cpp
  src/cast/cast_protocols.h
  src/cast/cast_protocols.cpp
  src/cast/cast_relay_server.h
  src/cast/cast_relay_server.cpp
  src/cast/cast_manager.h
  src/cast/cast_manager.cpp
  src/agent/bezz_controller.h
  src/agent/bezz_controller.cpp
  src/daemon/rocks_daemon.h
  src/daemon/rocks_daemon.cpp
  src/daemon/rocks_cli.h
  src/daemon/rocks_cli.cpp
  src/upload/creator_upload_manager.h
  src/upload/creator_upload_manager.cpp
  src/local_vault_manager.h
  src/local_vault_manager.cpp
  src/linked_playlist_manager.h
  src/linked_playlist_manager.cpp
)
target_include_directories(omarchy_rocks_core PUBLIC src)
target_link_libraries(omarchy_rocks_core PUBLIC
  omarchy_platform
  omarchy_agent_os
  OmarchyKit::Core
  OmarchyKit::Dbus
  OmarchyKit::Crypto
  OmarchyKit::AgentMesh
  OmarchyKit::PlatformGui
  OmarchyKit::UI
  ZLIB::ZLIB
  Qt6::Multimedia
  Qt6::Qml
  Qt6::Quick
  Qt6::QuickControls2
)
target_compile_options(omarchy_rocks_core PUBLIC ${OMARCHY_WARN_FLAGS})
omarchy_rocks_apply_hardening(omarchy_rocks_core)

add_executable(omarchy-rocks src/main.cpp src/resources.qrc)
target_link_libraries(omarchy-rocks PRIVATE omarchy_rocks_core)
omarchy_rocks_apply_hardening(omarchy-rocks)

enable_testing()
add_executable(omarchy_rocks_tests tests/aimvc_tests.cpp src/resources.qrc)
target_compile_definitions(omarchy_rocks_tests PRIVATE OMARCHY_ROCKS_TEST_BIN="$<TARGET_FILE:omarchy-rocks>")
target_link_libraries(omarchy_rocks_tests PRIVATE omarchy_rocks_core Qt6::Test)
omarchy_rocks_apply_hardening(omarchy_rocks_tests)
add_test(NAME omarchy_rocks_tests COMMAND omarchy_rocks_tests)
set_tests_properties(omarchy_rocks_tests PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_IM_MODULE=none")

option(OMARCHY_ROCKS_TEST_PLAYLIST_TOOL "Test the local Python playlist tool with a disposable player profile" OFF)
if(OMARCHY_ROCKS_TEST_PLAYLIST_TOOL)
  find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
  find_program(OMARCHY_ROCKS_FFPROBE ffprobe REQUIRED)
  add_executable(omarchy_rocks_playlist_fixture tools/playlist-review/preview_fixture.cpp)
  target_link_libraries(omarchy_rocks_playlist_fixture PRIVATE omarchy_rocks_core)
  omarchy_rocks_apply_hardening(omarchy_rocks_playlist_fixture)
  add_test(NAME omarchy_rocks_playlist_tool_tests
    COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/tools/playlist-review/test_rocks.py" -v)
  set_tests_properties(omarchy_rocks_playlist_tool_tests PROPERTIES
    TIMEOUT 90
    ENVIRONMENT "ROCKS_TEST_PLAYER=$<TARGET_FILE:omarchy-rocks>;ROCKS_TEST_RECEIVER=$<TARGET_FILE:omarchy_rocks_playlist_fixture>")
endif()

include(GNUInstallDirs)
# Offline Bezz playlist review (Linux, Kit 0.5 playlist v1 codec & trust verifier).
option(OMARCHY_ROCKS_BUILD_REVIEW "Build offline Bezz playlist review (Linux, Kit playlist v1)" ON)
if(OMARCHY_ROCKS_BUILD_REVIEW)
  if(_omarchykit_src_dir AND NOT EXISTS "${_omarchykit_src_dir}/include/omarchy_kit/crypto/playlist_handoff_wire.hpp")
    message(FATAL_ERROR "OMARCHY_ROCKS_BUILD_REVIEW requires a Kit checkout with playlist_handoff_wire.hpp")
  endif()
  add_library(omarchy_rocks_review STATIC src/agent/playlist_review.h src/agent/playlist_review.cpp)
  target_include_directories(omarchy_rocks_review PUBLIC src)
  target_link_libraries(omarchy_rocks_review PUBLIC OmarchyKit::Crypto OmarchyKit::AgentMesh Qt6::Core)
  target_compile_options(omarchy_rocks_review PUBLIC ${OMARCHY_WARN_FLAGS})
  omarchy_rocks_apply_hardening(omarchy_rocks_review)

  add_executable(omarchy-rocks-review src/agent/review_cli.cpp)
  target_link_libraries(omarchy-rocks-review PRIVATE omarchy_rocks_review)
  omarchy_rocks_apply_hardening(omarchy-rocks-review)
  install(TARGETS omarchy-rocks-review RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

  # Test actual SmartChannel exports without linking connector code into the CLI.
  add_executable(omarchy_rocks_review_tests tests/playlist_review_tests.cpp
    src/playlist_codec.cpp src/connectors/content_connector.cpp src/platform/fs_util.cpp)
  target_compile_definitions(omarchy_rocks_review_tests PRIVATE
    REVIEW_BIN="$<TARGET_FILE:omarchy-rocks-review>"
    REVIEW_MEDIA="${CMAKE_CURRENT_SOURCE_DIR}/assets/preroll/bezz-booth-decks.mp4")
  add_dependencies(omarchy_rocks_review_tests omarchy-rocks-review)
  target_link_libraries(omarchy_rocks_review_tests PRIVATE omarchy_rocks_review OmarchyKit::PlaylistReviewTrust Qt6::Test Qt6::Network ZLIB::ZLIB util)
  omarchy_rocks_apply_hardening(omarchy_rocks_review_tests)
  add_test(NAME omarchy_rocks_review_tests COMMAND omarchy_rocks_review_tests)
  set_tests_properties(omarchy_rocks_review_tests PROPERTIES TIMEOUT 90)
endif()

install(TARGETS omarchy-rocks RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(PROGRAMS scripts/omarchy-vault-sync.py DESTINATION ${CMAKE_INSTALL_BINDIR} RENAME omarchy-vault-sync)
install(CODE "
  set(_bin_dir \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_BINDIR}\")
  foreach(_alias aimvc aimvc-omarchy)
    execute_process(COMMAND \"${CMAKE_COMMAND}\" -E rm -f \"\${_bin_dir}/\${_alias}\" RESULT_VARIABLE _rm_res)
    if(NOT _rm_res EQUAL 0)
      message(FATAL_ERROR \"Failed to remove pre-existing \${_bin_dir}/\${_alias} (exit \${_rm_res})\")
    endif()
    execute_process(COMMAND \"${CMAKE_COMMAND}\" -E create_symlink omarchy-rocks \"\${_bin_dir}/\${_alias}\" RESULT_VARIABLE _ln_res)
    if(NOT _ln_res EQUAL 0)
      message(FATAL_ERROR \"Failed to create compat symlink \${_bin_dir}/\${_alias} -> omarchy-rocks (exit \${_ln_res})\")
    endif()
  endforeach()
")
install(FILES share/omarchy-rocks.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES share/omarchy-rocks.metainfo.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
install(FILES share/omarchy-rocks.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE NOTICE THIRD_PARTY_LICENSES.md DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/omarchy-rocks)
install(DIRECTORY assets/preroll DESTINATION ${CMAKE_INSTALL_DATADIR}/omarchy-rocks)
install(DIRECTORY assets/skins DESTINATION ${CMAKE_INSTALL_DATADIR}/omarchy-rocks)

set(OMARCHY_ROCKS_EXEC "${CMAKE_INSTALL_FULL_BINDIR}/omarchy-rocks")
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/systemd/omarchy-rocks.service.in
  ${CMAKE_CURRENT_BINARY_DIR}/systemd/omarchy-rocks.service
  @ONLY
)
if(OMARCHY_ROCKS_SYSTEMD_USER_DIR)
  set(_omarchy_rocks_systemd_user_dir "${OMARCHY_ROCKS_SYSTEMD_USER_DIR}")
else()
  string(REGEX REPLACE "/+$" "" _omarchy_rocks_clean_prefix "${CMAKE_INSTALL_PREFIX}")
  if(_omarchy_rocks_clean_prefix MATCHES "/\\.local$")
    set(_omarchy_rocks_systemd_user_dir "${CMAKE_INSTALL_DATADIR}/systemd/user")
  else()
    set(_omarchy_rocks_systemd_user_dir "${CMAKE_INSTALL_LIBDIR}/systemd/user")
  endif()
endif()
install(FILES
  ${CMAKE_CURRENT_BINARY_DIR}/systemd/omarchy-rocks.service
  ${CMAKE_CURRENT_SOURCE_DIR}/systemd/omarchy-rocks-acp.socket
  ${CMAKE_CURRENT_SOURCE_DIR}/systemd/omarchy-rocks-mcp.socket
  ${CMAKE_CURRENT_SOURCE_DIR}/systemd/omarchy-rocks-control.socket
  DESTINATION "${_omarchy_rocks_systemd_user_dir}"
)
