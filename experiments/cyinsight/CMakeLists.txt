cmake_minimum_required(VERSION 3.24)
project(CyTransportInsight LANGUAGES CXX)

option(CYTRANSPORT_INSIGHT_TRACE "Instrument the application and all CyTransport backends" ON)
option(CYTRANSPORT_INSIGHT_BACKGROUND "Collect traces on a background thread" ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

include(FetchContent)
FetchContent_Declare(CyInsightLib
    GIT_REPOSITORY https://github.com/MrMybal/CyInsightLib.git
    GIT_TAG fc67532b4e4d4a848820e537b594ccb003ef3895
    GIT_SUBMODULES "")
function(provide_cyinsightlib)
    set(BUILD_SHARED_LIBS ON)
    set(CYINSIGHTLIB_ENABLED ON)
    set(CYINSIGHTLIB_BUILD_TESTS OFF)
    set(CYINSIGHTLIB_BUILD_EXAMPLE OFF)
    set(CYINSIGHTLIB_BUILD_BENCHMARK OFF)
    set(CYINSIGHTLIB_INSTALL OFF)
    FetchContent_MakeAvailable(CyInsightLib)
endfunction()
provide_cyinsightlib()

add_library(CyTransportInsightPolicy INTERFACE)
target_link_libraries(CyTransportInsightPolicy INTERFACE CyInsightLib::Headers)
if(CYTRANSPORT_INSIGHT_TRACE)
    target_link_libraries(CyTransportInsightPolicy INTERFACE CyInsightLib::CyInsightLib)
else()
    target_compile_definitions(CyTransportInsightPolicy INTERFACE CYINSIGHTLIB_ENABLED=0)
endif()

set(CYTRANSPORT_INSIGHT_TARGET CyTransportInsightPolicy)
set(CYTRANSPORT_INSTALL OFF)
set(CYTRANSPORT_BUILD_TESTS ON)
set(CYTRANSPORT_BUILD_EXAMPLES OFF)
set(CYTRANSPORT_WARNINGS_AS_ERRORS ON)
enable_testing()
add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../.." transport)
if(NOT TARGET CyTransportLoopback OR NOT TARGET CyTransportUdp OR NOT TARGET CyTransportChannels)
    message(FATAL_ERROR "The integration experiment requires Loopback, UDP and Channels.")
endif()

add_executable(CyTransportInsight Integration.cpp)
target_link_libraries(CyTransportInsight PRIVATE CyTransportInsightPolicy
    CyTransport::Loopback CyTransport::Udp CyTransport::Channels)
target_compile_definitions(CyTransportInsight PRIVATE
    CYT_INSIGHT_EXPECT_ENABLED=$<BOOL:${CYTRANSPORT_INSIGHT_TRACE}>
    CYT_INSIGHT_BACKGROUND=$<BOOL:${CYTRANSPORT_INSIGHT_BACKGROUND}>)
if(TARGET CyTransportTls)
    target_link_libraries(CyTransportInsight PRIVATE CyTransport::Tls)
    target_compile_definitions(CyTransportInsight PRIVATE CYT_INSIGHT_TLS=1)
endif()
if(CYTRANSPORT_INSIGHT_TRACE)
    target_link_libraries(CyTransportInsight PRIVATE CyInsightLib::Trace)
    if(WIN32)
        add_custom_command(TARGET CyTransportInsight POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                $<TARGET_FILE:CyInsightLib::CyInsightLib> $<TARGET_FILE_DIR:CyTransportInsight>)
    endif()
endif()
cytransport_set_warnings(CyTransportInsight)
add_test(NAME CyTransport.Insight COMMAND CyTransportInsight "${CMAKE_BINARY_DIR}/integration.cytrace")
set_tests_properties(CyTransport.Insight PROPERTIES TIMEOUT 90)
if(CYTRANSPORT_INSIGHT_TRACE)
    add_test(NAME CyTransport.InsightStartFailure
        COMMAND CyTransportInsight "${CMAKE_BINARY_DIR}/missing-directory/capture.cytrace" --expect-start-failure)
    set_tests_properties(CyTransport.InsightStartFailure PROPERTIES TIMEOUT 90)
    add_test(NAME CyTransport.InsightManual
        COMMAND CyTransportInsight "${CMAKE_BINARY_DIR}/manual.cytrace" --manual)
    add_test(NAME CyTransport.InsightRestart
        COMMAND CyTransportInsight "${CMAKE_BINARY_DIR}/restart.cytrace" --restart)
    add_test(NAME CyTransport.InsightLiveOnly COMMAND CyTransportInsight "")
    add_test(NAME CyTransport.InsightOverflow
        COMMAND CyTransportInsight "${CMAKE_BINARY_DIR}/overflow.cytrace" --overflow)
    set_tests_properties(CyTransport.InsightManual CyTransport.InsightRestart
        CyTransport.InsightLiveOnly CyTransport.InsightOverflow PROPERTIES TIMEOUT 90)
endif()
