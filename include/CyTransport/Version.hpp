#pragma once

/// @file Version.hpp
/// Library version. This header is the single source of truth: CMakeLists.txt parses the three
/// numeric macros below to set the project version.

#include <string_view>

#define CYTRANSPORT_VERSION_MAJOR 0
#define CYTRANSPORT_VERSION_MINOR 1
#define CYTRANSPORT_VERSION_PATCH 0

#define CYTRANSPORT_DETAIL_STRINGIFY_IMPL(x) #x
#define CYTRANSPORT_DETAIL_STRINGIFY(x) CYTRANSPORT_DETAIL_STRINGIFY_IMPL(x)

/// "MAJOR.MINOR.PATCH" as a string literal.
#define CYTRANSPORT_VERSION_STRING                                                                           \
    CYTRANSPORT_DETAIL_STRINGIFY(CYTRANSPORT_VERSION_MAJOR)                                                  \
    "." CYTRANSPORT_DETAIL_STRINGIFY(CYTRANSPORT_VERSION_MINOR) "." CYTRANSPORT_DETAIL_STRINGIFY(            \
        CYTRANSPORT_VERSION_PATCH)

namespace cytransport {

inline constexpr unsigned kVersionMajor = CYTRANSPORT_VERSION_MAJOR;
inline constexpr unsigned kVersionMinor = CYTRANSPORT_VERSION_MINOR;
inline constexpr unsigned kVersionPatch = CYTRANSPORT_VERSION_PATCH;
inline constexpr std::string_view kVersionString = CYTRANSPORT_VERSION_STRING;

} // namespace cytransport
