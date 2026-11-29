#pragma once

/// @file Export.hpp
/// Symbol visibility of the CyTransport::Udp library. The macros are set by CMake:
/// CYTRANSPORT_UDP_SHARED when the library is built or consumed as a shared library, and
/// CYTRANSPORT_UDP_BUILDING while compiling the library itself.

#if defined(CYTRANSPORT_UDP_SHARED)
#    if defined(_WIN32)
#        if defined(CYTRANSPORT_UDP_BUILDING)
#            define CYTRANSPORT_UDP_API __declspec(dllexport)
#        else
#            define CYTRANSPORT_UDP_API __declspec(dllimport)
#        endif
#    else
#        define CYTRANSPORT_UDP_API __attribute__((visibility("default")))
#    endif
#else
#    define CYTRANSPORT_UDP_API
#endif
