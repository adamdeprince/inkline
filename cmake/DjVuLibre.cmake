include(ExternalProject)

# DjVuLibre is intentionally a pinned source build. Inkline uses its in-memory
# JB2 and IW44 APIs only; JPEG, TIFF, command-line tools, and shared libraries
# are omitted from the tablet artifact.
set(INKLINE_DJVULIBRE_VERSION "3.5.30")
set(INKLINE_DJVULIBRE_SHA256 "ee5e457d4cfebe566f94b99e5e3d3cc7f5c79ddb741c2ac2ba2e456f00329644")
set(_djvu_archive "${PROJECT_SOURCE_DIR}/dependency-sources/djvulibre-${INKLINE_DJVULIBRE_VERSION}.tar.gz")
if(NOT EXISTS "${_djvu_archive}" AND EXISTS "${PROJECT_SOURCE_DIR}/.cache/djvulibre/djvulibre-${INKLINE_DJVULIBRE_VERSION}.tar.gz")
    set(_djvu_archive "${PROJECT_SOURCE_DIR}/.cache/djvulibre/djvulibre-${INKLINE_DJVULIBRE_VERSION}.tar.gz")
endif()
if(EXISTS "${_djvu_archive}")
    set(_djvu_url "${_djvu_archive}")
else()
    set(_djvu_url "https://downloads.sourceforge.net/project/djvu/DjVuLibre/${INKLINE_DJVULIBRE_VERSION}/djvulibre-${INKLINE_DJVULIBRE_VERSION}.tar.gz")
endif()

set(_djvu_source "${CMAKE_BINARY_DIR}/_deps/djvulibre-src")
set(_djvu_build "${CMAKE_BINARY_DIR}/_deps/djvulibre-build")
file(MAKE_DIRECTORY "${_djvu_source}/libdjvu")

set(_djvu_cc "${CMAKE_C_COMPILER}")
set(_djvu_cxx "${CMAKE_CXX_COMPILER}")
if(CMAKE_C_COMPILER_ARG1)
    string(APPEND _djvu_cc " ${CMAKE_C_COMPILER_ARG1}")
endif()
if(CMAKE_CXX_COMPILER_ARG1)
    string(APPEND _djvu_cxx " ${CMAKE_CXX_COMPILER_ARG1}")
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" _djvu_config)
set(_djvu_cflags "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_${_djvu_config}}")
set(_djvu_cxxflags "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${_djvu_config}}")
set(_djvu_host)
if(CMAKE_CROSSCOMPILING)
    list(APPEND _djvu_host --host=arm-linux-gnueabihf)
endif()
find_program(_djvu_make NAMES gmake make REQUIRED)

ExternalProject_Add(inkline_djvulibre_build
    URL "${_djvu_url}"
    URL_HASH "SHA256=${INKLINE_DJVULIBRE_SHA256}"
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    SOURCE_DIR "${_djvu_source}"
    BINARY_DIR "${_djvu_build}"
    CONFIGURE_COMMAND "${CMAKE_COMMAND}" -E env
        "CC=${_djvu_cc}" "CXX=${_djvu_cxx}"
        "CFLAGS=${_djvu_cflags}" "CXXFLAGS=${_djvu_cxxflags}"
        "AR=${CMAKE_AR}" "RANLIB=${CMAKE_RANLIB}"
        <SOURCE_DIR>/configure ${_djvu_host}
        --disable-shared --enable-static --disable-xmltools
        --disable-desktopfiles --with-jpeg=no --with-tiff=no
    BUILD_COMMAND "${_djvu_make}" -C libdjvu libdjvulibre.la
    INSTALL_COMMAND ""
    BUILD_BYPRODUCTS "${_djvu_build}/libdjvu/.libs/libdjvulibre.a"
    EXCLUDE_FROM_ALL TRUE
)

add_library(inkline-djvulibre STATIC IMPORTED GLOBAL)
set_target_properties(inkline-djvulibre PROPERTIES
    IMPORTED_LOCATION "${_djvu_build}/libdjvu/.libs/libdjvulibre.a"
    INTERFACE_INCLUDE_DIRECTORIES "${_djvu_source}/libdjvu;${_djvu_build}"
    INTERFACE_COMPILE_DEFINITIONS HAVE_CONFIG_H
)
add_dependencies(inkline-djvulibre inkline_djvulibre_build)
if(APPLE)
    find_library(_djvu_corefoundation CoreFoundation REQUIRED)
    target_link_libraries(inkline-djvulibre INTERFACE "${_djvu_corefoundation}")
endif()
