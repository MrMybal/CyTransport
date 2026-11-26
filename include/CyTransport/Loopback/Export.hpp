#pragma once

/// @file Export.hpp
/// Symbol visibility of the CyTransport::Loopback library. The macros are set by CMake:
/// CYTRANSPORT_LOOPBACK_SHARED when the library is built or consumed as a shared library, and
/// CYTRANSPORT_LOOPBACK_BUILDING while compiling the library itself.

#if defined(CYTRANSPORT_LOOPBACK_SHARED)
#    if defined(_WIN32)
#        if defined(CYTRANSPORT_LOOPBACK_BUILDING)
#            define CYTRANSPORT_LOOPBACK_API __declspec(dllexport)
#        else
#            define CYTRANSPORT_LOOPBACK_API __declspec(dllimport)
#        endif
#    else
#        define CYTRANSPORT_LOOPBACK_API __attribute__((visibility("default")))
#    endif
#else
#    define CYTRANSPORT_LOOPBACK_API
#endif
