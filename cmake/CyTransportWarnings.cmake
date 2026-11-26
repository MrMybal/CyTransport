# Warning levels for the targets built by this project (the Loopback library, tests, examples).
# They are PRIVATE on purpose: the INTERFACE target CyTransport::CyTransport never imposes flags on
# the projects that consume it.
function(cytransport_set_warnings target)
    if(MSVC)
        # Covers cl and clang-cl.
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
        if(CYTRANSPORT_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE /WX)
        endif()
    else()
        target_compile_options(${target} PRIVATE
            -Wall
            -Wextra
            -Wpedantic
            -Wshadow
            -Wconversion
            -Wsign-conversion
            -Wnon-virtual-dtor
            -Wold-style-cast
            -Woverloaded-virtual)
        if(CYTRANSPORT_WARNINGS_AS_ERRORS)
            target_compile_options(${target} PRIVATE -Werror)
        endif()
    endif()
endfunction()
