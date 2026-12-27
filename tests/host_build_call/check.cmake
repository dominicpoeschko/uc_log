# cmake -DFIXTURE=<tests/host_build_call> -DUC_LOG_DIR=<uc_log> -DCMAKE_HELPERS=<cmake_helpers> -DWORK=<dir>
# -DGENERATOR=<g> -P check.cmake: the arguments of uc_log's configure_host_build() call. Where firmware trees share the
# host build, the variables it names are all the printer gets and what decides which trees share one: with a name lost,
# two different builds share one tree and nothing says so; with one too many, the same printer is built again for each
# of its values.
file(REMOVE_RECURSE "${WORK}")
execute_process(
    COMMAND "${CMAKE_COMMAND}" -S "${FIXTURE}" -B "${WORK}" -G "${GENERATOR}" "-DUC_LOG_DIR=${UC_LOG_DIR}"
            "-DREAL_CMAKE_HELPERS=${CMAKE_HELPERS}" "-DFETCHCONTENT_SOURCE_DIR_CMAKE_HELPERS=${FIXTURE}/cmake_helpers"
    RESULT_VARIABLE configured
    OUTPUT_VARIABLE out
    ERROR_VARIABLE out)
if(NOT configured EQUAL 0)
    message(FATAL_ERROR "the fixture does not configure:\n${out}")
endif()

set(expected_targets uc_log_printer uc_log_probe_tool) # the first one names the shared tree
# sorted; aglio: the printer reads what the target's aglio writes; cmake_helpers: the flags it is compiled with; slook:
# how it finds a probe; the USE_FORCE_FETCH and USE_GIT_* switches: which packages it is built from
set(expected_forwarded
    CMAKE_BUILD_TYPE
    FETCHCONTENT_SOURCE_DIR_AGLIO
    FETCHCONTENT_SOURCE_DIR_CMAKE_HELPERS
    FETCHCONTENT_SOURCE_DIR_SLOOK
    USE_FORCE_FETCH
    USE_GIT_BRANCH
    USE_GIT_TAG)
foreach(what IN ITEMS targets forwarded)
    file(READ "${WORK}/${what}" got)
    if(NOT got STREQUAL expected_${what})
        message(FATAL_ERROR "${what} of the call: ${got}\nexpected: ${expected_${what}}")
    endif()
endforeach()
message(STATUS "host_build_call: ${expected_targets} get ${expected_forwarded}")
