# A stand-alone consumer of the installed package. It is not part of the main build: configure it
# against an install prefix to check that find_package(CyTransport) works.
#
#   cmake --install build/release --prefix <prefix>
#   cmake -S tests/package -B build/package -DCMAKE_PREFIX_PATH=<prefix>
#   cmake --build build/package
#
# The Udp and Tls components are checked when the package has them; for Tls, OpenSSL must then be
# findable too.
cmake_minimum_required(VERSION 3.24)
project(CyTransportPackageTest LANGUAGES CXX)

find_package(CyTransport 0.1 CONFIG REQUIRED COMPONENTS Loopback OPTIONAL_COMPONENTS Udp Channels Tls)

add_executable(CyTransportPackageTest main.cpp)
target_link_libraries(CyTransportPackageTest PRIVATE CyTransport::CyTransport CyTransport::Loopback)
if(CyTransport_Udp_FOUND)
    target_link_libraries(CyTransportPackageTest PRIVATE CyTransport::Udp)
    target_compile_definitions(CyTransportPackageTest PRIVATE CYT_PACKAGE_HAS_UDP)
endif()
if(CyTransport_Channels_FOUND)
    target_link_libraries(CyTransportPackageTest PRIVATE CyTransport::Channels)
    target_compile_definitions(CyTransportPackageTest PRIVATE CYT_PACKAGE_HAS_CHANNELS)
endif()
if(CyTransport_Tls_FOUND)
    target_link_libraries(CyTransportPackageTest PRIVATE CyTransport::Tls)
    target_compile_definitions(CyTransportPackageTest PRIVATE CYT_PACKAGE_HAS_TLS)
endif()
