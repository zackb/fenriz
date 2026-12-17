# Version from git unless a packager supplied one. Generates version.hpp in the binary dir.
if(NOT DEFINED FENRIZ_VERSION)
    execute_process(
        COMMAND git describe --tags --always --dirty
        WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}/..
        OUTPUT_VARIABLE GIT_VERSION
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
    )

    if(GIT_VERSION)
        string(REGEX REPLACE "^v" "" FENRIZ_VERSION "${GIT_VERSION}")
    else()
        set(FENRIZ_VERSION "${PROJECT_VERSION}-unknown")
    endif()
endif()

configure_file(
    ${CMAKE_CURRENT_LIST_DIR}/version.hpp.in
    ${CMAKE_CURRENT_BINARY_DIR}/version.hpp
    @ONLY
)
