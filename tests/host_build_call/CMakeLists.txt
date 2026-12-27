# The fixture of uc_log_test_host_build_call: uc_log as a firmware tree has it, in a cross build, with the stand-ins of
# cmake_helpers/ for the helpers - nothing is fetched, no printer is configured. check.cmake configures it.
cmake_minimum_required(VERSION 3.28)
project(uc_log_host_build_call_fixture NONE)

set(CMAKE_CROSSCOMPILING TRUE)
add_subdirectory(${UC_LOG_DIR} uc_log)
