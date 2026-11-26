# Contract tests: header-only, no backend.
add_executable(CyTransportContractTests ContractTests.cpp TestMain.cpp TestSupport.hpp)
target_link_libraries(CyTransportContractTests PRIVATE CyTransport::CyTransport)
cytransport_set_warnings(CyTransportContractTests)
add_test(NAME CyTransport.Contract COMMAND CyTransportContractTests)

# Every public header must compile on its own. CMake generates one translation unit per header of
# the file sets; building the tests builds them too.
set_target_properties(CyTransport PROPERTIES VERIFY_INTERFACE_HEADER_SETS ON)
add_dependencies(CyTransportContractTests CyTransport_verify_interface_header_sets)

if(TARGET CyTransportLoopback)
    add_executable(CyTransportLoopbackTests LoopbackTests.cpp TestMain.cpp Probes.hpp TestSupport.hpp)
    target_link_libraries(CyTransportLoopbackTests PRIVATE CyTransport::Loopback)
    cytransport_set_warnings(CyTransportLoopbackTests)
    add_test(NAME CyTransport.Loopback COMMAND CyTransportLoopbackTests)
    set_tests_properties(CyTransport.Loopback PROPERTIES TIMEOUT 120)

    set_target_properties(CyTransportLoopback PROPERTIES VERIFY_INTERFACE_HEADER_SETS ON)
    add_dependencies(CyTransportLoopbackTests CyTransportLoopback_verify_interface_header_sets)
endif()

# TLS tests: real sockets on 127.0.0.1, certificates generated at run time.
if(TARGET CyTransportTls)
    add_executable(CyTransportTlsTests TlsTests.cpp TestMain.cpp Probes.hpp TestSupport.hpp)
    target_link_libraries(CyTransportTlsTests PRIVATE CyTransport::Tls)
    cytransport_set_warnings(CyTransportTlsTests)
    add_test(NAME CyTransport.Tls COMMAND CyTransportTlsTests)
    set_tests_properties(CyTransport.Tls PROPERTIES TIMEOUT 180)

    set_target_properties(CyTransportTls PROPERTIES VERIFY_INTERFACE_HEADER_SETS ON)
    add_dependencies(CyTransportTlsTests CyTransportTls_verify_interface_header_sets)
endif()
