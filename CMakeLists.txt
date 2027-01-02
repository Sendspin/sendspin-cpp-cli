cmake_minimum_required(VERSION 3.16)

project(sendspin-cpp-cli
    VERSION 1.1.0
    DESCRIPTION "Headless CLI/daemon Sendspin audio player"
    HOMEPAGE_URL "https://github.com/Sendspin/sendspin-cpp"
    LANGUAGES CXX
)

# The CoreAudio capture source asks for the microphone through AVFoundation and taps output
# through CATapDescription, both Objective-C.
if(APPLE)
    enable_language(OBJCXX)
endif()

# sendspin-cpp requires C++20.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Static CRT for every target, so the Windows .exe runs without the Visual C++ Redistributable.
if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# Top-level only (PROJECT_IS_TOP_LEVEL needs 3.21): install rules and tests are skipped when vendored.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(SENDSPIN_CLI_IS_TOP_LEVEL ON)
else()
    set(SENDSPIN_CLI_IS_TOP_LEVEL OFF)
endif()

# sendspin-cpp

# sendspin-cpp main after v0.10.0, with Sendspin/sendspin-cpp#287, which always reports the source
# signal (Sendspin/spec#335), until that is in a sendspin-cpp release.
set(SENDSPIN_GIT_REPOSITORY "https://github.com/Sendspin/sendspin-cpp.git" CACHE STRING
    "sendspin-cpp git repository to build against")
set(SENDSPIN_GIT_TAG "c54293b2a069764f95c891d8bd13176f824b1c48" CACHE STRING
    "sendspin-cpp git tag or commit to build against")

# player, metadata, controller (group transport verbs) and source; no FORCE, so -D overrides still win.
set(SENDSPIN_ENABLE_PLAYER ON CACHE BOOL "Enable sendspin player role")
set(SENDSPIN_ENABLE_METADATA ON CACHE BOOL "Enable sendspin metadata role")
set(SENDSPIN_ENABLE_CONTROLLER ON CACHE BOOL "Enable sendspin controller role")
set(SENDSPIN_ENABLE_SOURCE ON CACHE BOOL "Enable sendspin source role")
set(SENDSPIN_ENABLE_COLOR OFF CACHE BOOL "Enable sendspin color role")
set(SENDSPIN_ENABLE_ARTWORK OFF CACHE BOOL "Enable sendspin artwork role")
set(SENDSPIN_ENABLE_VISUALIZER OFF CACHE BOOL "Enable sendspin visualizer role")

# Never build the library's examples.
set(BUILD_EXAMPLES OFF CACHE BOOL "Build sendspin-cpp's own examples")

# Keep IXWebSocket's install rules out of our payload. No FORCE: reconfigure old build trees from scratch.
set(IXWEBSOCKET_INSTALL OFF CACHE BOOL "Install IXWebSocket alongside our own targets")

include(FetchContent)
FetchContent_Declare(
    sendspin
    GIT_REPOSITORY ${SENDSPIN_GIT_REPOSITORY}
    # No GIT_SHALLOW: an overriding commit SHA that is not a branch tip will not shallow-fetch.
    GIT_TAG        ${SENDSPIN_GIT_TAG}
)
FetchContent_MakeAvailable(sendspin)

# Audio backends

# Each backend is auto-detected; OFF forces it out.
option(SENDSPIN_CLI_WITH_ALSA "Build the ALSA output backend if libasound is available" ON)

# macOS only; the frameworks it needs are part of the system, so there is nothing to install.
option(SENDSPIN_CLI_WITH_COREAUDIO "Build the CoreAudio output and capture backend on macOS" ON)

option(SENDSPIN_CLI_WITH_PORTAUDIO
    "Build the PortAudio output and capture backend if libportaudio is available" ON)

# Native sound-server backends; -o alsa:pulse and -o alsa:pipewire work without them.
option(SENDSPIN_CLI_WITH_PULSE
    "Build the PulseAudio output backend if libpulse is available" ON)
option(SENDSPIN_CLI_WITH_PIPEWIRE
    "Build the PipeWire output backend if libpipewire is available" ON)

set(SENDSPIN_CLI_BACKENDS null stdout)
set(SENDSPIN_CLI_ALSA_ENABLED OFF)
set(SENDSPIN_CLI_COREAUDIO_ENABLED OFF)
set(SENDSPIN_CLI_PORTAUDIO_ENABLED OFF)
set(SENDSPIN_CLI_PULSE_ENABLED OFF)
set(SENDSPIN_CLI_PIPEWIRE_ENABLED OFF)

# PW_KEY_TARGET_OBJECT arrived in 0.3.64; older versions silently ignore the node.
set(SENDSPIN_CLI_PIPEWIRE_MIN_VERSION 0.3.64)

if(SENDSPIN_CLI_WITH_ALSA)
    find_package(ALSA)
    if(ALSA_FOUND)
        set(SENDSPIN_CLI_ALSA_ENABLED ON)
        list(APPEND SENDSPIN_CLI_BACKENDS alsa)
    else()
        message(STATUS
            "sendspin-cli: libasound not found -- building without the ALSA backend. "
            "Install alsa-lib-devel (Fedora) or libasound2-dev (Debian) to enable it.")
    endif()
endif()

if(SENDSPIN_CLI_WITH_COREAUDIO AND APPLE)
    # CoreAudio and AudioToolbox ship with macOS, so there is nothing to find.
    set(SENDSPIN_CLI_COREAUDIO_ENABLED ON)
    list(APPEND SENDSPIN_CLI_BACKENDS coreaudio)
endif()

if(SENDSPIN_CLI_WITH_PORTAUDIO AND WIN32)
    # No pkg-config or system PortAudio on Windows, so it is built from source; it is C.
    enable_language(C)
    FetchContent_Declare(
        portaudio
        GIT_REPOSITORY https://github.com/PortAudio/portaudio.git
        GIT_TAG        v19.7.0
        GIT_SHALLOW    TRUE
    )
    set(PA_BUILD_SHARED OFF CACHE BOOL "Build PortAudio as a shared library")
    # v19.7.0 declares cmake_minimum_required(VERSION 3.1), which CMake 4 rejects.
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
    FetchContent_MakeAvailable(portaudio)
    unset(CMAKE_POLICY_VERSION_MINIMUM)
    set(SENDSPIN_CLI_PORTAUDIO_TARGET portaudio_static)
    set(SENDSPIN_CLI_PORTAUDIO_ENABLED ON)
    list(APPEND SENDSPIN_CLI_BACKENDS portaudio)
elseif(SENDSPIN_CLI_WITH_PORTAUDIO)
    # No CMake module; IMPORTED_TARGET carries macOS framework links through.
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(PORTAUDIO QUIET IMPORTED_TARGET portaudio-2.0)
    endif()

    if(TARGET PkgConfig::PORTAUDIO)
        set(SENDSPIN_CLI_PORTAUDIO_TARGET PkgConfig::PORTAUDIO)
        set(SENDSPIN_CLI_PORTAUDIO_ENABLED ON)
        list(APPEND SENDSPIN_CLI_BACKENDS portaudio)
    elseif(NOT PkgConfig_FOUND)
        # Distinct from "no portaudio", so a missing pkg-config is named.
        message(STATUS
            "sendspin-cli: pkg-config not found -- building without the PortAudio backend. "
            "Install pkgconf (brew install pkgconf) or pkg-config, alongside portaudio, "
            "to enable it.")
    else()
        message(STATUS
            "sendspin-cli: libportaudio not found -- building without the PortAudio backend. "
            "Install portaudio (brew install portaudio) or portaudio19-dev (Debian) "
            "to enable it.")
    endif()
endif()

# Found via pkg-config like PortAudio, and asked for again so disabling PortAudio does not skip them.
if(SENDSPIN_CLI_WITH_PULSE OR SENDSPIN_CLI_WITH_PIPEWIRE)
    find_package(PkgConfig QUIET)
endif()

if(SENDSPIN_CLI_WITH_PULSE)
    if(PkgConfig_FOUND)
        pkg_check_modules(PULSE QUIET IMPORTED_TARGET libpulse)
    endif()

    if(TARGET PkgConfig::PULSE)
        set(SENDSPIN_CLI_PULSE_ENABLED ON)
        list(APPEND SENDSPIN_CLI_BACKENDS pulse)
    elseif(NOT PkgConfig_FOUND)
        message(STATUS
            "sendspin-cli: pkg-config not found -- building without the PulseAudio backend. "
            "Install pkgconf or pkg-config, alongside libpulse, to enable it.")
    else()
        # Suggest the alsa: route only where this build has ALSA.
        set(SENDSPIN_CLI_PULSE_HINT "")
        if(SENDSPIN_CLI_ALSA_ENABLED)
            set(SENDSPIN_CLI_PULSE_HINT
                " A PulseAudio server stays reachable as -o alsa:pulse without it.")
        endif()
        message(STATUS
            "sendspin-cli: libpulse not found -- building without the PulseAudio backend. "
            "Install pulseaudio-libs-devel (Fedora) or libpulse-dev (Debian) to enable "
            "it.${SENDSPIN_CLI_PULSE_HINT}")
    endif()
endif()

if(SENDSPIN_CLI_WITH_PIPEWIRE)
    if(PkgConfig_FOUND)
        pkg_check_modules(PIPEWIRE QUIET IMPORTED_TARGET
            libpipewire-0.3>=${SENDSPIN_CLI_PIPEWIRE_MIN_VERSION})
    endif()

    if(TARGET PkgConfig::PIPEWIRE)
        set(SENDSPIN_CLI_PIPEWIRE_ENABLED ON)
        list(APPEND SENDSPIN_CLI_BACKENDS pipewire)
    elseif(NOT PkgConfig_FOUND)
        message(STATUS
            "sendspin-cli: pkg-config not found -- building without the PipeWire backend. "
            "Install pkgconf or pkg-config, alongside libpipewire, to enable it.")
    else()
        set(SENDSPIN_CLI_PIPEWIRE_HINT "")
        if(SENDSPIN_CLI_ALSA_ENABLED)
            set(SENDSPIN_CLI_PIPEWIRE_HINT
                " A PipeWire server stays reachable as -o alsa:pipewire without it.")
        endif()
        message(STATUS
            "sendspin-cli: libpipewire-0.3 >= ${SENDSPIN_CLI_PIPEWIRE_MIN_VERSION} not found -- "
            "building without the PipeWire backend. Install pipewire-devel (Fedora) or "
            "libpipewire-0.3-dev (Debian) to enable it.${SENDSPIN_CLI_PIPEWIRE_HINT}")
    endif()
endif()

# mDNS

# Auto-detected: Bonjour on macOS, libavahi-compat-libdnssd on Linux, windns on Windows. OFF
# forces it out.
option(SENDSPIN_CLI_WITH_MDNS "Build mDNS advertisement/discovery if dns_sd.h is available" ON)

set(SENDSPIN_CLI_MDNS_ENABLED OFF)
set(SENDSPIN_CLI_MDNS_DESCRIPTION "none")

if(SENDSPIN_CLI_WITH_MDNS)
    if(WIN32)
        # Windows 10 1809+ has DNS-SD in dnsapi, so there is nothing to find.
        set(SENDSPIN_CLI_MDNS_ENABLED ON)
        set(SENDSPIN_CLI_MDNS_DESCRIPTION "windns (built in)")
    elseif(APPLE)
        # dns_sd lives in libSystem here, so there is nothing to find and nothing to link.
        set(SENDSPIN_CLI_MDNS_ENABLED ON)
        set(SENDSPIN_CLI_MDNS_DESCRIPTION "dns_sd (Bonjour, built in)")
    else()
        find_path(SENDSPIN_CLI_DNS_SD_INCLUDE_DIR dns_sd.h)
        find_library(SENDSPIN_CLI_DNS_SD_LIBRARY dns_sd)
        if(SENDSPIN_CLI_DNS_SD_INCLUDE_DIR AND SENDSPIN_CLI_DNS_SD_LIBRARY)
            set(SENDSPIN_CLI_MDNS_ENABLED ON)
            set(SENDSPIN_CLI_MDNS_DESCRIPTION "dns_sd (${SENDSPIN_CLI_DNS_SD_LIBRARY})")
        else()
            message(STATUS
                "sendspin-cli: dns_sd.h not found -- building without mDNS. Install "
                "libavahi-compat-libdnssd-dev (Debian/Ubuntu) or avahi-compat-libdns_sd-devel "
                "(Fedora) to enable it; without it the player cannot be discovered and -s "
                "mdns: is refused at parse time.")
        endif()
    endif()
endif()

# Bonjour-only error enumerators, probed by compiling a use: #ifdef cannot see enumerators.
if(SENDSPIN_CLI_MDNS_ENABLED AND NOT WIN32)
    include(CheckCXXSourceCompiles)

    # The same dns_sd.h include directory the build uses.
    set(CMAKE_REQUIRED_INCLUDES "${SENDSPIN_CLI_DNS_SD_INCLUDE_DIR}")

    check_cxx_source_compiles(
        "#include <dns_sd.h>
         int main() { return kDNSServiceErr_ServiceNotRunning; }"
        SENDSPIN_CLI_HAVE_ERR_SERVICE_NOT_RUNNING)
    check_cxx_source_compiles(
        "#include <dns_sd.h>
         int main() { return kDNSServiceErr_Timeout; }"
        SENDSPIN_CLI_HAVE_ERR_TIMEOUT)

    unset(CMAKE_REQUIRED_INCLUDES)
endif()

# Terminal UI

option(SENDSPIN_CLI_WITH_TUI "Build the sendspin-cli tui subcommand (FTXUI)" ON)

if(SENDSPIN_CLI_WITH_TUI)
    FetchContent_Declare(
        ftxui
        GIT_REPOSITORY https://github.com/ArthurSonzogni/FTXUI.git
        # v7.0.3. No GIT_SHALLOW, as for sendspin-cpp.
        GIT_TAG        f921fad208912747c17d129a8ef75ec7624b6eec
    )
    set(FTXUI_BUILD_EXAMPLES OFF CACHE BOOL "Build FTXUI's examples")
    set(FTXUI_BUILD_TESTS OFF CACHE BOOL "Build FTXUI's tests")
    set(FTXUI_BUILD_DOCS OFF CACHE BOOL "Build FTXUI's docs")
    # Keep FTXUI's install rules out of our payload, as for IXWebSocket.
    set(FTXUI_ENABLE_INSTALL OFF CACHE BOOL "Install FTXUI alongside our own targets")
    set(FTXUI_QUIET ON CACHE BOOL "Keep FTXUI's configure banner quiet")
    FetchContent_MakeAvailable(ftxui)
endif()

# Warnings

# Off by default for contributors on newer compilers; CI turns it on.
option(SENDSPIN_CLI_WERROR "Turn warnings from sendspin-cli's own sources into errors" OFF)

# Applied per target: FetchContent'd trees (ixwebsocket especially) would fail under -Werror.
if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    # clang-cl reads -Wall as -Weverything; /W4 is its -Wall -Wextra.
    set(SENDSPIN_CLI_WARNING_FLAGS /W4 -Wpedantic)
else()
    set(SENDSPIN_CLI_WARNING_FLAGS -Wall -Wextra -Wpedantic)
endif()
if(SENDSPIN_CLI_WERROR)
    list(APPEND SENDSPIN_CLI_WARNING_FLAGS -Werror)
endif()

# sendspin-cli

# A static core library so tests link without main(); definitions and backend libraries are PUBLIC.
add_library(sendspin-cli-core STATIC
    src/cli.cpp
    src/audio_sink.cpp
    src/audio_source.cpp
    src/channel_layout.cpp
    src/signal_detector.cpp
    src/control_client.cpp
    src/control_common.cpp
    src/control_socket.cpp
    src/config_file.cpp
    src/hooks.cpp
    src/key_value_file.cpp
    src/log.cpp
    src/mdns_common.cpp
    src/null_sink.cpp
    src/null_source.cpp
    src/outbound.cpp
    src/pairing_endpoint.cpp
    src/pairing_listener.cpp
    src/pairing_tracker.cpp
    src/pcm_ring.cpp
    src/pcm_volume.cpp
    src/persistence_provider.cpp
    src/player_listener.cpp
    src/sink_recovery.cpp
    src/status_kv.cpp
    src/state_store.cpp
    src/supported_formats.cpp
    src/tui_model.cpp
)

# Windows has no fork(), flock() or /bin/sh, so -z, locks and hooks have their own implementation.
if(WIN32)
    target_sources(sendspin-cli-core PRIVATE src/daemon_win.cpp src/hooks_win.cpp src/win_security.cpp)
    # POSIX names (open, close, unlink, ...) without the CRT's deprecation warnings.
    target_compile_definitions(sendspin-cli-core PUBLIC
        NOMINMAX WIN32_LEAN_AND_MEAN NOGDI _CRT_NONSTDC_NO_WARNINGS _CRT_SECURE_NO_WARNINGS)
    target_link_libraries(sendspin-cli-core PUBLIC ws2_32 advapi32 shell32 ole32 iphlpapi)
else()
    target_sources(sendspin-cli-core PRIVATE src/daemon.cpp src/hooks_posix.cpp)
endif()

# One MdnsService implementation per build.
if(SENDSPIN_CLI_MDNS_ENABLED AND WIN32)
    target_sources(sendspin-cli-core PRIVATE src/mdns_windns.cpp)
    target_compile_definitions(sendspin-cli-core PUBLIC SENDSPIN_CLI_HAVE_MDNS)
    target_link_libraries(sendspin-cli-core PUBLIC dnsapi)
elseif(SENDSPIN_CLI_MDNS_ENABLED)
    target_sources(sendspin-cli-core PRIVATE src/mdns_dnssd.cpp)
    target_compile_definitions(sendspin-cli-core PUBLIC SENDSPIN_CLI_HAVE_MDNS)
    # PRIVATE: only mdns_dnssd.cpp reads these.
    if(SENDSPIN_CLI_HAVE_ERR_SERVICE_NOT_RUNNING)
        target_compile_definitions(sendspin-cli-core PRIVATE
            SENDSPIN_CLI_HAVE_ERR_SERVICE_NOT_RUNNING)
    endif()
    if(SENDSPIN_CLI_HAVE_ERR_TIMEOUT)
        target_compile_definitions(sendspin-cli-core PRIVATE SENDSPIN_CLI_HAVE_ERR_TIMEOUT)
    endif()
    if(NOT APPLE)
        target_include_directories(sendspin-cli-core PRIVATE ${SENDSPIN_CLI_DNS_SD_INCLUDE_DIR})
        target_link_libraries(sendspin-cli-core PUBLIC ${SENDSPIN_CLI_DNS_SD_LIBRARY})
    endif()
else()
    target_sources(sendspin-cli-core PRIVATE src/mdns_null.cpp)
endif()

if(SENDSPIN_CLI_ALSA_ENABLED)
    target_sources(sendspin-cli-core PRIVATE src/alsa_sink.cpp src/alsa_source.cpp)
    target_link_libraries(sendspin-cli-core PUBLIC ALSA::ALSA)
    target_compile_definitions(sendspin-cli-core PUBLIC SENDSPIN_CLI_HAVE_ALSA)
endif()

if(SENDSPIN_CLI_COREAUDIO_ENABLED)
    target_sources(sendspin-cli-core PRIVATE
        src/coreaudio_device.cpp
        src/coreaudio_permission.mm
        src/coreaudio_sink.cpp
        src/coreaudio_source.cpp
        src/coreaudio_tap.mm
    )
    # -Wno-error: blocks and Apple's headers are outside what -Wpedantic was chosen for.
    set_source_files_properties(src/coreaudio_permission.mm src/coreaudio_tap.mm PROPERTIES
        COMPILE_OPTIONS "-fobjc-arc;-Wno-error")
    target_link_libraries(sendspin-cli-core PUBLIC
        "-framework CoreAudio" "-framework AudioToolbox" "-framework CoreFoundation"
        "-framework AVFoundation" "-framework Foundation")
    target_compile_definitions(sendspin-cli-core PUBLIC SENDSPIN_CLI_HAVE_COREAUDIO)
endif()

if(SENDSPIN_CLI_PORTAUDIO_ENABLED)
    target_sources(sendspin-cli-core PRIVATE
        src/portaudio_device.cpp
        src/portaudio_sink.cpp
        src/portaudio_source.cpp
    )
    target_link_libraries(sendspin-cli-core PUBLIC ${SENDSPIN_CLI_PORTAUDIO_TARGET})
    target_compile_definitions(sendspin-cli-core PUBLIC SENDSPIN_CLI_HAVE_PORTAUDIO)
endif()

if(SENDSPIN_CLI_PULSE_ENABLED)
    target_sources(sendspin-cli-core PRIVATE src/pulse_sink.cpp src/pulse_source.cpp)
    target_link_libraries(sendspin-cli-core PUBLIC PkgConfig::PULSE)
    target_compile_definitions(sendspin-cli-core PUBLIC SENDSPIN_CLI_HAVE_PULSE)
endif()

if(SENDSPIN_CLI_PIPEWIRE_ENABLED)
    target_sources(sendspin-cli-core PRIVATE src/pipewire_sink.cpp src/pipewire_source.cpp)
    target_link_libraries(sendspin-cli-core PUBLIC PkgConfig::PIPEWIRE)
    target_compile_definitions(sendspin-cli-core PUBLIC SENDSPIN_CLI_HAVE_PIPEWIRE)
endif()

target_include_directories(sendspin-cli-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(sendspin-cli-core PUBLIC sendspin)
target_compile_options(sendspin-cli-core PRIVATE ${SENDSPIN_CLI_WARNING_FLAGS})
target_compile_definitions(sendspin-cli-core PUBLIC
    SENDSPIN_CLI_VERSION="${PROJECT_VERSION}"
    SENDSPIN_CLI_LIB_TAG="${SENDSPIN_GIT_TAG}"
)

add_executable(sendspin-cli src/main.cpp)
target_link_libraries(sendspin-cli PRIVATE sendspin-cli-core)
target_compile_options(sendspin-cli PRIVATE ${SENDSPIN_CLI_WARNING_FLAGS})

# The FTXUI view, apart from the core so no FTXUI header reaches the core or the tests.
if(SENDSPIN_CLI_WITH_TUI)
    add_library(sendspin-cli-tui STATIC src/tui.cpp)
    target_link_libraries(sendspin-cli-tui PUBLIC sendspin-cli-core)
    target_link_libraries(sendspin-cli-tui PRIVATE ftxui::screen ftxui::dom ftxui::component)
    # Our flags only: FTXUI's own targets build with its defaults, and its headers come in as SYSTEM.
    target_compile_options(sendspin-cli-tui PRIVATE ${SENDSPIN_CLI_WARNING_FLAGS})
    target_link_libraries(sendspin-cli PRIVATE sendspin-cli-tui)
    target_compile_definitions(sendspin-cli PRIVATE SENDSPIN_CLI_HAVE_TUI)
endif()

if(SENDSPIN_CLI_COREAUDIO_ENABLED)
    # A bare binary has no bundle, so its microphone usage description rides in the binary.
    set(SENDSPIN_CLI_INFO_PLIST ${CMAKE_CURRENT_BINARY_DIR}/sendspin-cli.Info.plist)
    configure_file(packaging/sendspin-cli.Info.plist.in ${SENDSPIN_CLI_INFO_PLIST} @ONLY)
    target_link_options(sendspin-cli PRIVATE
        "LINKER:-sectcreate,__TEXT,__info_plist,${SENDSPIN_CLI_INFO_PLIST}")
    set_property(TARGET sendspin-cli APPEND PROPERTY LINK_DEPENDS ${SENDSPIN_CLI_INFO_PLIST})
endif()

list(JOIN SENDSPIN_CLI_BACKENDS ", " SENDSPIN_CLI_BACKEND_LIST)
message(STATUS "sendspin-cli ${PROJECT_VERSION} against sendspin-cpp ${SENDSPIN_GIT_TAG}")
message(STATUS "sendspin-cli audio backends: ${SENDSPIN_CLI_BACKEND_LIST}")
message(STATUS "sendspin-cli mDNS: ${SENDSPIN_CLI_MDNS_DESCRIPTION}")

# Install

if(SENDSPIN_CLI_IS_TOP_LEVEL)
    include(GNUInstallDirs)

    # Stage with --component sendspin-cli: ArduinoJson installs its own files unconditionally.
    set(SENDSPIN_CLI_COMPONENT sendspin-cli)

    # Named for the binary, not the project.
    set(SENDSPIN_CLI_DOC_DIR "${CMAKE_INSTALL_DATAROOTDIR}/doc/sendspin-cli")

    install(TARGETS sendspin-cli
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
        COMPONENT ${SENDSPIN_CLI_COMPONENT}
    )

    # sendspin-cli-core is not installed.
    install(FILES
        README.md
        contributors.md
        LICENSE
        packaging/sendspin-cli.conf.example
        DESTINATION ${SENDSPIN_CLI_DOC_DIR}
        COMPONENT ${SENDSPIN_CLI_COMPONENT}
    )

    # Generated with the configure-time prefix, so ExecStart matches where the binary installs.
    set(SENDSPIN_CLI_INSTALLED_BINARY "${CMAKE_INSTALL_FULL_BINDIR}/sendspin-cli")
    configure_file(packaging/sendspin-cli.service.in
        ${CMAKE_CURRENT_BINARY_DIR}/sendspin-cli.service @ONLY)
    configure_file(packaging/sendspin-cli.user.service.in
        ${CMAKE_CURRENT_BINARY_DIR}/sendspin-cli.user.service @ONLY)

    # lib/systemd/system, not the multiarch libdir, where systemd would not look.
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        install(FILES ${CMAKE_CURRENT_BINARY_DIR}/sendspin-cli.service
            DESTINATION lib/systemd/system
            COMPONENT ${SENDSPIN_CLI_COMPONENT}
        )
        install(FILES ${CMAKE_CURRENT_BINARY_DIR}/sendspin-cli.user.service
            DESTINATION lib/systemd/user
            RENAME sendspin-cli.service
            COMPONENT ${SENDSPIN_CLI_COMPONENT}
        )

        # lib/sysusers.d, renamed to the one-.conf-per-package name.
        install(FILES packaging/sendspin-cli.sysusers.conf
            DESTINATION lib/sysusers.d
            RENAME sendspin-cli.conf
            COMPONENT ${SENDSPIN_CLI_COMPONENT}
        )
    endif()
endif()

# Tests

# Defaults ON only at top level.
option(SENDSPIN_CLI_BUILD_TESTS "Build the unit tests" ${SENDSPIN_CLI_IS_TOP_LEVEL})

# Pinned, like SENDSPIN_GIT_TAG.
set(GOOGLETEST_GIT_TAG "v1.17.0" CACHE STRING
    "GoogleTest git tag to build the tests against")

if(SENDSPIN_CLI_BUILD_TESTS)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest.git
        GIT_TAG        ${GOOGLETEST_GIT_TAG}
        GIT_SHALLOW    TRUE
    )
    set(INSTALL_GTEST OFF CACHE BOOL "Install GoogleTest alongside our own targets")
    set(BUILD_GMOCK OFF CACHE BOOL "Build GoogleMock")
    FetchContent_MakeAvailable(googletest)
    if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
        # GoogleTest builds itself with /WX, which newer clang-cl warnings break.
        target_compile_options(gtest PRIVATE -Wno-error)
        target_compile_options(gtest_main PRIVATE -Wno-error)
    endif()

    enable_testing()
    include(GoogleTest)

    add_executable(sendspin-cli-tests
        tests/alsa_channel_order_test.cpp
        tests/alsa_mixer_test.cpp
        tests/audio_source_test.cpp
        tests/channel_layout_test.cpp
        tests/cli_test.cpp
        tests/config_file_test.cpp
        tests/control_exchange_test.cpp
        tests/control_test.cpp
        tests/daemon_test.cpp
        tests/device_spec_test.cpp
        tests/discovery_test.cpp
        tests/hooks_test.cpp
        tests/signal_detector_test.cpp
        tests/null_sink_test.cpp
        tests/pairing_endpoint_test.cpp
        tests/pairing_listener_test.cpp
        tests/pairing_tracker_test.cpp
        tests/pcm_ring_test.cpp
        tests/pcm_volume_test.cpp
        tests/persistence_provider_test.cpp
        tests/pipewire_sink_test.cpp
        tests/player_listener_test.cpp
        tests/portaudio_device_test.cpp
        tests/sink_recovery_test.cpp
        tests/state_store_test.cpp
        tests/status_kv_test.cpp
        tests/supported_formats_test.cpp
        tests/tui_model_test.cpp
    )
    target_link_libraries(sendspin-cli-tests PRIVATE sendspin-cli-core GTest::gtest_main)
    if(SENDSPIN_CLI_PIPEWIRE_ENABLED)
        set_source_files_properties(tests/pipewire_sink_test.cpp PROPERTIES
            INCLUDE_DIRECTORIES "${sendspin_SOURCE_DIR}/src")
    endif()
    target_compile_options(sendspin-cli-tests PRIVATE ${SENDSPIN_CLI_WARNING_FLAGS})
    gtest_discover_tests(sendspin-cli-tests)

    # No GoogleTest: ci.yml also cross-compiles this one file for a big-endian target.
    add_executable(pcm-volume-le-check tests/pcm_volume_le_check.cpp src/pcm_volume.cpp)
    target_include_directories(pcm-volume-le-check PRIVATE src)
    target_compile_options(pcm-volume-le-check PRIVATE ${SENDSPIN_CLI_WARNING_FLAGS})
    add_test(NAME pcm-volume-le-check COMMAND pcm-volume-le-check)
endif()
