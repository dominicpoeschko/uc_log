# Stand-in of the fixture beside it: configure_host_build() configures nothing, it writes down what it was called with.
function(configure_host_build)
    cmake_parse_arguments(PARSE_ARGV 0 arg "CLEAR_ENV" "" "FORWARD_VARS")

    # what the switches of FindOrFetch.cmake say decides which packages the tool is built from
    get_property(switches GLOBAL PROPERTY FETCH_SWITCHES)
    foreach(switch IN LISTS switches)
        if(NOT switch IN_LIST arg_FORWARD_VARS)
            message(FATAL_ERROR "${switch} of FindOrFetch.cmake is not forwarded: a shared host build ignores it")
        endif()
    endforeach()

    # one that has a value from the second configure on only gives the tree another shared host build then
    foreach(switch IN ITEMS USE_FORCE_FETCH USE_GIT_BRANCH USE_GIT_TAG)
        if(NOT DEFINED ${switch})
            message(FATAL_ERROR "${switch} has no value at the call: FindOrFetch.cmake is not included before it")
        endif()
    endforeach()

    list(SORT arg_FORWARD_VARS)
    file(WRITE ${CMAKE_BINARY_DIR}/targets "${arg_UNPARSED_ARGUMENTS}")
    file(WRITE ${CMAKE_BINARY_DIR}/forwarded "${arg_FORWARD_VARS}")
    foreach(target IN LISTS arg_UNPARSED_ARGUMENTS)
        add_custom_target(${target})
    endforeach()
endfunction()
