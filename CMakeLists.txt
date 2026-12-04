cmake_minimum_required(VERSION 3.24...3.31)

# The version lives in one place, include/CyTransport/Version.hpp.
file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/include/CyTransport/Version.hpp" _cytransport_version_lines
     REGEX "^#define CYTRANSPORT_VERSION_(MAJOR|MINOR|PATCH) +[0-9]+")
foreach(_part MAJOR MINOR PATCH)
    if(NOT "${_cytransport_version_lines}" MATCHES "CYTRANSPORT_VERSION_${_part} +([0-9]+)")
        message(FATAL_ERROR "CYTRANSPORT_VERSION_${_part} not found in include/CyTransport/Version.hpp")
    endif()
    set(_cytransport_version_${_part} "${CMAKE_MATCH_1}")
endforeach()

project(CyTransport
    VERSION "${_cytransport_version_MAJOR}.${_cytransport_version_MINOR}.${_cytransport_version_PATCH}"
    DESCRIPTION "General-purpose C++20 networking library with streams, datagrams and message channels"
    LANGUAGES CXX)

# CyTransport does not use C++20 modules. Without this, CMake 3.28+ scans every C++20 source and
# needs clang-scan-deps, which some toolchains ship separately.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# ---------------------------------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------------------------------
option(CYTRANSPORT_BUILD_LOOPBACK "Build the in-memory backend CyTransport::Loopback" ON)
option(CYTRANSPORT_BUILD_TLS "Build the TLS 1.3 over TCP backend CyTransport::Tls (requires OpenSSL 3)" OFF)
option(CYTRANSPORT_BUILD_UDP "Build the real-time UDP backend CyTransport::Udp" ON)
option(CYTRANSPORT_BUILD_CHANNELS "Build the message channels CyTransport::Channels" ON)
option(CYTRANSPORT_BUILD_TESTS "Build the unit tests" ${PROJECT_IS_TOP_LEVEL})
option(CYTRANSPORT_BUILD_EXAMPLES "Build the examples" ${PROJECT_IS_TOP_LEVEL})
option(CYTRANSPORT_INSTALL "Generate the install and find_package(CyTransport) rules" ${PROJECT_IS_TOP_LEVEL})
option(CYTRANSPORT_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

include(GNUInstallDirs)
include(cmake/CyTransportWarnings.cmake)

if(PROJECT_IS_TOP_LEVEL)
    set(CMAKE_CXX_EXTENSIONS OFF)
    # Executables and shared libraries side by side, so Windows finds the DLLs without PATH changes.
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
endif()

# ---------------------------------------------------------------------------------------------------
# CyTransport::CyTransport, the header-only contract. Standard library only.
# ---------------------------------------------------------------------------------------------------
add_library(CyTransport INTERFACE)
add_library(CyTransport::CyTransport ALIAS CyTransport)
target_compile_features(CyTransport INTERFACE cxx_std_20)
target_sources(CyTransport INTERFACE
    FILE_SET HEADERS
    BASE_DIRS include
    FILES
        include/CyTransport/Bytes.hpp
        include/CyTransport/CyTransport.hpp
        include/CyTransport/IPeerSession.hpp
        include/CyTransport/IStream.hpp
        include/CyTransport/ITransportBackend.hpp
        include/CyTransport/NetworkSim.hpp
        include/CyTransport/Result.hpp
        include/CyTransport/Types.hpp
        include/CyTransport/Version.hpp)

# ---------------------------------------------------------------------------------------------------
# CyTransport::Loopback, the in-memory backend. Static unless BUILD_SHARED_LIBS is ON.
# ---------------------------------------------------------------------------------------------------
if(CYTRANSPORT_BUILD_LOOPBACK)
    find_package(Threads REQUIRED)

    add_library(CyTransportLoopback
        src/loopback/BackendCore.cpp
        src/loopback/BackendCore.hpp
        src/common/DispatchQueue.hpp
        src/common/NetworkSimulator.hpp
        src/loopback/DispatchQueue.hpp
        src/loopback/LoopbackBackend.cpp
        src/loopback/LoopbackSession.cpp
        src/loopback/LoopbackSession.hpp
        src/loopback/LoopbackStream.cpp
        src/loopback/LoopbackStream.hpp)
    add_library(CyTransport::Loopback ALIAS CyTransportLoopback)
    target_sources(CyTransportLoopback PUBLIC
        FILE_SET HEADERS
        BASE_DIRS include
        FILES
            include/CyTransport/Loopback/Export.hpp
            include/CyTransport/Loopback/LoopbackBackend.hpp)
    target_link_libraries(CyTransportLoopback
        PUBLIC CyTransport::CyTransport
        PRIVATE Threads::Threads)
    set_target_properties(CyTransportLoopback PROPERTIES
        EXPORT_NAME Loopback
        VERSION "${PROJECT_VERSION}"
        SOVERSION "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}"
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON)
    get_target_property(_cytransport_loopback_type CyTransportLoopback TYPE)
    if(_cytransport_loopback_type STREQUAL "SHARED_LIBRARY")
        target_compile_definitions(CyTransportLoopback
            PUBLIC CYTRANSPORT_LOOPBACK_SHARED
            PRIVATE CYTRANSPORT_LOOPBACK_BUILDING)
    endif()
    cytransport_set_warnings(CyTransportLoopback)
endif()

# ---------------------------------------------------------------------------------------------------
# CyTransport::Tls, TLS 1.3 over TCP on OpenSSL 3. Off by default: it is the only part of
# CyTransport with an external dependency. Configuration never downloads anything: OpenSSL must be
# installed (OPENSSL_ROOT_DIR, CMAKE_PREFIX_PATH or a vcpkg toolchain).
# ---------------------------------------------------------------------------------------------------
if(CYTRANSPORT_BUILD_TLS)
    find_package(Threads REQUIRED)
    find_package(OpenSSL 3.0 REQUIRED)

    add_library(CyTransportTls
        src/common/DispatchQueue.hpp
        src/tls/Net.cpp
        src/tls/Net.hpp
        src/tls/TlsBackend.cpp
        src/tls/TlsContext.cpp
        src/tls/TlsContext.hpp
        src/tls/TlsCore.cpp
        src/tls/TlsCore.hpp
        src/tls/TlsSession.cpp
        src/tls/TlsSession.hpp
        src/tls/TlsStream.cpp
        src/tls/TlsStream.hpp
        src/tls/Wire.hpp)
    add_library(CyTransport::Tls ALIAS CyTransportTls)
    target_sources(CyTransportTls PUBLIC
        FILE_SET HEADERS
        BASE_DIRS include
        FILES
            include/CyTransport/Tls/Export.hpp
            include/CyTransport/Tls/TlsBackend.hpp)
    target_link_libraries(CyTransportTls
        PUBLIC CyTransport::CyTransport
        PRIVATE OpenSSL::SSL OpenSSL::Crypto Threads::Threads)
    if(WIN32)
        target_link_libraries(CyTransportTls PRIVATE ws2_32 crypt32)
        # The OpenSSL headers include <windows.h>: keep its min/max macros out.
        target_compile_definitions(CyTransportTls PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    set_target_properties(CyTransportTls PROPERTIES
        EXPORT_NAME Tls
        VERSION "${PROJECT_VERSION}"
        SOVERSION "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}"
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON)
    get_target_property(_cytransport_tls_type CyTransportTls TYPE)
    if(_cytransport_tls_type STREQUAL "SHARED_LIBRARY")
        target_compile_definitions(CyTransportTls
            PUBLIC CYTRANSPORT_TLS_SHARED
            PRIVATE CYTRANSPORT_TLS_BUILDING)
    endif()
    cytransport_set_warnings(CyTransportTls)
endif()

# ---------------------------------------------------------------------------------------------------
# CyTransport::Udp, real-time datagrams and reliable streams over UDP, encrypted with Noise IK and
# ChaCha20-Poly1305 implemented in the library itself: no external dependency, nothing downloaded.
# ---------------------------------------------------------------------------------------------------
if(CYTRANSPORT_BUILD_UDP)
    find_package(Threads REQUIRED)

    add_library(CyTransportUdp
        src/common/DispatchQueue.hpp
        src/common/NetworkSimulator.hpp
        src/udp/Crypto.cpp
        src/udp/Crypto.hpp
        src/udp/Fragments.hpp
        src/udp/Noise.cpp
        src/udp/Noise.hpp
        src/udp/Transport.cpp
        src/udp/Transport.hpp
        src/udp/UdpBackend.cpp
        src/udp/UdpCore.cpp
        src/udp/UdpCore.hpp
        src/udp/UdpNet.cpp
        src/udp/UdpNet.hpp
        src/udp/UdpSession.cpp
        src/udp/UdpSession.hpp
        src/udp/UdpStream.cpp
        src/udp/UdpStream.hpp
        src/udp/UdpWire.hpp)
    add_library(CyTransport::Udp ALIAS CyTransportUdp)
    target_sources(CyTransportUdp PUBLIC
        FILE_SET HEADERS
        BASE_DIRS include
        FILES
            include/CyTransport/Udp/Export.hpp
            include/CyTransport/Udp/UdpBackend.hpp)
    target_link_libraries(CyTransportUdp
        PUBLIC CyTransport::CyTransport
        PRIVATE Threads::Threads)
    if(WIN32)
        target_link_libraries(CyTransportUdp PRIVATE ws2_32 bcrypt)
        target_compile_definitions(CyTransportUdp PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    set_target_properties(CyTransportUdp PROPERTIES
        EXPORT_NAME Udp
        VERSION "${PROJECT_VERSION}"
        SOVERSION "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}"
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON)
    get_target_property(_cytransport_udp_type CyTransportUdp TYPE)
    if(_cytransport_udp_type STREQUAL "SHARED_LIBRARY")
        target_compile_definitions(CyTransportUdp
            PUBLIC CYTRANSPORT_UDP_SHARED
            PRIVATE CYTRANSPORT_UDP_BUILDING)
    endif()
    cytransport_set_warnings(CyTransportUdp)
endif()

# ---------------------------------------------------------------------------------------------------
# CyTransport::Channels, message channels (unreliable, sequenced, reliable ordered and unordered)
# over any backend. Contract only.
# ---------------------------------------------------------------------------------------------------
if(CYTRANSPORT_BUILD_CHANNELS)
    add_library(CyTransportChannels src/channels/MessageHub.cpp)
    add_library(CyTransport::Channels ALIAS CyTransportChannels)
    target_sources(CyTransportChannels PUBLIC
        FILE_SET HEADERS
        BASE_DIRS include
        FILES
            include/CyTransport/Channels/Export.hpp
            include/CyTransport/Channels/MessageHub.hpp)
    target_link_libraries(CyTransportChannels PUBLIC CyTransport::CyTransport)
    set_target_properties(CyTransportChannels PROPERTIES
        EXPORT_NAME Channels
        VERSION "${PROJECT_VERSION}"
        SOVERSION "${PROJECT_VERSION_MAJOR}.${PROJECT_VERSION_MINOR}"
        CXX_EXTENSIONS OFF
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        POSITION_INDEPENDENT_CODE ON)
    get_target_property(_cytransport_channels_type CyTransportChannels TYPE)
    if(_cytransport_channels_type STREQUAL "SHARED_LIBRARY")
        target_compile_definitions(CyTransportChannels
            PUBLIC CYTRANSPORT_CHANNELS_SHARED
            PRIVATE CYTRANSPORT_CHANNELS_BUILDING)
    endif()
    cytransport_set_warnings(CyTransportChannels)
endif()

# ---------------------------------------------------------------------------------------------------
# Tests and examples
# ---------------------------------------------------------------------------------------------------
if(DEFINED CYTRANSPORT_INSIGHT_TARGET AND NOT CYTRANSPORT_INSIGHT_TARGET STREQUAL "")
    # The experimental application supplies one common trace policy and owns its session.
    # Keep this development-only dependency out of installed packages and the public contract.
    if(NOT TARGET "${CYTRANSPORT_INSIGHT_TARGET}" OR CYTRANSPORT_INSTALL)
        message(FATAL_ERROR "CyInsight requires a policy target and CYTRANSPORT_INSTALL=OFF; see experiments/cyinsight.")
    endif()
    foreach(_backend CyTransportLoopback CyTransportUdp CyTransportChannels CyTransportTls)
        if(TARGET ${_backend})
            target_link_libraries(${_backend} PRIVATE "${CYTRANSPORT_INSIGHT_TARGET}")
            target_compile_definitions(${_backend} PRIVATE CYTRANSPORT_HAS_CYINSIGHT=1)
        endif()
    endforeach()
endif()

if(CYTRANSPORT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(CYTRANSPORT_BUILD_EXAMPLES AND (CYTRANSPORT_BUILD_LOOPBACK OR CYTRANSPORT_BUILD_TLS OR CYTRANSPORT_BUILD_UDP))
    add_subdirectory(examples)
endif()

# ---------------------------------------------------------------------------------------------------
# Install and package: find_package(CyTransport CONFIG REQUIRED [COMPONENTS Loopback Udp Channels Tls])
# ---------------------------------------------------------------------------------------------------
if(CYTRANSPORT_INSTALL)
    include(CMakePackageConfigHelpers)
    set(_cytransport_cmake_dir "${CMAKE_INSTALL_LIBDIR}/cmake/CyTransport")

    install(TARGETS CyTransport
        EXPORT CyTransportTargets
        FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
    install(EXPORT CyTransportTargets
        NAMESPACE CyTransport::
        DESTINATION "${_cytransport_cmake_dir}")

    # The Loopback targets are exported separately: the package stays usable, and
    # architecture-independent, when the backend is not built.
    if(CYTRANSPORT_BUILD_LOOPBACK)
        install(TARGETS CyTransportLoopback
            EXPORT CyTransportLoopbackTargets
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
        install(EXPORT CyTransportLoopbackTargets
            NAMESPACE CyTransport::
            DESTINATION "${_cytransport_cmake_dir}")
    endif()
    if(CYTRANSPORT_BUILD_TLS)
        install(TARGETS CyTransportTls
            EXPORT CyTransportTlsTargets
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
        install(EXPORT CyTransportTlsTargets
            NAMESPACE CyTransport::
            DESTINATION "${_cytransport_cmake_dir}")
    endif()
    if(CYTRANSPORT_BUILD_UDP)
        install(TARGETS CyTransportUdp
            EXPORT CyTransportUdpTargets
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
        install(EXPORT CyTransportUdpTargets
            NAMESPACE CyTransport::
            DESTINATION "${_cytransport_cmake_dir}")
    endif()
    if(CYTRANSPORT_BUILD_CHANNELS)
        install(TARGETS CyTransportChannels
            EXPORT CyTransportChannelsTargets
            RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}"
            LIBRARY DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
            FILE_SET HEADERS DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
        install(EXPORT CyTransportChannelsTargets
            NAMESPACE CyTransport::
            DESTINATION "${_cytransport_cmake_dir}")
    endif()
    if(CYTRANSPORT_BUILD_LOOPBACK OR CYTRANSPORT_BUILD_TLS OR CYTRANSPORT_BUILD_UDP OR CYTRANSPORT_BUILD_CHANNELS)
        set(_cytransport_arch_independent "")
    else()
        set(_cytransport_arch_independent ARCH_INDEPENDENT)
    endif()

    configure_package_config_file(cmake/CyTransportConfig.cmake.in
        "${CMAKE_CURRENT_BINARY_DIR}/CyTransportConfig.cmake"
        INSTALL_DESTINATION "${_cytransport_cmake_dir}")
    # 0.x: a minor version may break the contract, so only the same minor is compatible.
    write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/CyTransportConfigVersion.cmake"
        VERSION "${PROJECT_VERSION}"
        COMPATIBILITY SameMinorVersion
        ${_cytransport_arch_independent})
    install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/CyTransportConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/CyTransportConfigVersion.cmake"
        DESTINATION "${_cytransport_cmake_dir}")
endif()
