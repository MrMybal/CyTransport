#pragma once

/// @file Export.hpp
/// Symbol visibility of the CyTransport::Channels library. The macros are set by CMake:
/// CYTRANSPORT_CHANNELS_SHARED when the library is built or consumed as a shared library, and
/// CYTRANSPORT_CHANNELS_BUILDING while compiling the library itself.

#if defined(CYTRANSPORT_CHANNELS_SHARED)
#    if defined(_WIN32)
#        if defined(CYTRANSPORT_CHANNELS_BUILDING)
#            define CYTRANSPORT_CHANNELS_API __declspec(dllexport)
#        else
#            define CYTRANSPORT_CHANNELS_API __declspec(dllimport)
#        endif
#    else
#        define CYTRANSPORT_CHANNELS_API __attribute__((visibility("default")))
#    endif
#else
#    define CYTRANSPORT_CHANNELS_API
#endif
