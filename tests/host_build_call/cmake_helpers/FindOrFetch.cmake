# Stand-in of the fixture beside it: the real FindOrFetch.cmake (REAL_CMAKE_HELPERS) with its switches and their
# defaults, but nothing is looked for or fetched. FETCH_SWITCHES: the cache variables it made.
include_guard(GLOBAL)

get_cmake_property(before CACHE_VARIABLES)
include(${REAL_CMAKE_HELPERS}/FindOrFetch.cmake)
get_cmake_property(after CACHE_VARIABLES)
list(REMOVE_ITEM after ${before})
set_property(GLOBAL PROPERTY FETCH_SWITCHES "${after}")

function(find_or_fetch_package)

endfunction()

function(populate_package)

endfunction()
