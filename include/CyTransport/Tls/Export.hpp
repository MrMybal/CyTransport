#pragma once

/// @file Export.hpp
/// Symbol visibility of the CyTransport::Tls library. The macros are set by CMake:
/// CYTRANSPORT_TLS_SHARED when the library is built or consumed as a shared library, and
/// CYTRANSPORT_TLS_BUILDING while compiling the library itself.

#if defined(CYTRANSPORT_TLS_SHARED)
#    if defined(_WIN32)
#        if defined(CYTRANSPORT_TLS_BUILDING)
#            define CYTRANSPORT_TLS_API __declspec(dllexport)
#        else
#            define CYTRANSPORT_TLS_API __declspec(dllimport)
#        endif
#    else
#        define CYTRANSPORT_TLS_API __attribute__((visibility("default")))
#    endif
#else
#    define CYTRANSPORT_TLS_API
#endif
