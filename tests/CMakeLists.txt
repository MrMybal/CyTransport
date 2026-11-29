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

# UDP tests: real sockets on 127.0.0.1 and ::1, identities generated at run time.
if(TARGET CyTransportUdp)
    # Internals: cryptography (known-answer tests), Noise, replay window, reliability layer. The
    # sources are compiled in, the library keeps them private.
    add_executable(CyTransportUdpUnitTests UdpUnitTests.cpp TestMain.cpp TestSupport.hpp
        ../src/udp/Crypto.cpp ../src/udp/Noise.cpp ../src/udp/Transport.cpp)
    target_link_libraries(CyTransportUdpUnitTests PRIVATE CyTransport::CyTransport)
    if(WIN32)
        target_link_libraries(CyTransportUdpUnitTests PRIVATE bcrypt)
        target_compile_definitions(CyTransportUdpUnitTests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    cytransport_set_warnings(CyTransportUdpUnitTests)
    add_test(NAME CyTransport.UdpUnit COMMAND CyTransportUdpUnitTests)

    # The transport contract, end to end over UDP.
    add_executable(CyTransportUdpTests UdpTests.cpp TestMain.cpp Probes.hpp TestSupport.hpp)
    target_link_libraries(CyTransportUdpTests PRIVATE CyTransport::Udp)
    cytransport_set_warnings(CyTransportUdpTests)
    add_test(NAME CyTransport.Udp COMMAND CyTransportUdpTests)
    set_tests_properties(CyTransport.Udp PROPERTIES TIMEOUT 240)

    # A reliable stream and real-time datagrams under simulated WAN loss and jitter.
    add_executable(CyTransportUdpNetworkSimRegression UdpNetworkSimRegression.cpp TestMain.cpp Probes.hpp
        TestSupport.hpp)
    target_link_libraries(CyTransportUdpNetworkSimRegression PRIVATE CyTransport::Udp)
    cytransport_set_warnings(CyTransportUdpNetworkSimRegression)
    add_test(NAME UdpNetworkSimRegression COMMAND CyTransportUdpNetworkSimRegression)
    set_tests_properties(UdpNetworkSimRegression PROPERTIES TIMEOUT 240)

    set_target_properties(CyTransportUdp PROPERTIES VERIFY_INTERFACE_HEADER_SETS ON)
    add_dependencies(CyTransportUdpTests CyTransportUdp_verify_interface_header_sets)
endif()

# Message channels, on Loopback and, when built, on UDP.
if(TARGET CyTransportChannels AND TARGET CyTransportLoopback)
    add_executable(CyTransportChannelsTests ChannelsTests.cpp TestMain.cpp Probes.hpp TestSupport.hpp)
    target_link_libraries(CyTransportChannelsTests PRIVATE CyTransport::Channels CyTransport::Loopback)
    if(TARGET CyTransportUdp)
        target_link_libraries(CyTransportChannelsTests PRIVATE CyTransport::Udp)
        target_compile_definitions(CyTransportChannelsTests PRIVATE CYT_HAS_UDP)
    endif()
    cytransport_set_warnings(CyTransportChannelsTests)
    add_test(NAME CyTransport.Channels COMMAND CyTransportChannelsTests)
    set_tests_properties(CyTransport.Channels PROPERTIES TIMEOUT 180)

    set_target_properties(CyTransportChannels PROPERTIES VERIFY_INTERFACE_HEADER_SETS ON)
    add_dependencies(CyTransportChannelsTests CyTransportChannels_verify_interface_header_sets)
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
