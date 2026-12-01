cmake_minimum_required(VERSION 3.16)
project(u3la_engine VERSION 0.2.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(U3LA_DEPS_PREFIX "" CACHE PATH "Install prefix of libsigrok and libsigrokdecode")
if(U3LA_DEPS_PREFIX)
    list(PREPEND CMAKE_PREFIX_PATH "${U3LA_DEPS_PREFIX}")
    if(DEFINED ENV{PKG_CONFIG_PATH} AND NOT "$ENV{PKG_CONFIG_PATH}" STREQUAL "")
        set(ENV{PKG_CONFIG_PATH} "${U3LA_DEPS_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
    else()
        set(ENV{PKG_CONFIG_PATH} "${U3LA_DEPS_PREFIX}/lib/pkgconfig")
    endif()
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0>=2.32.0)
pkg_check_modules(LIBZIP REQUIRED IMPORTED_TARGET libzip>=0.10)
pkg_check_modules(SIGROK REQUIRED IMPORTED_TARGET libsigrok)
pkg_check_modules(SIGROKDECODE REQUIRED IMPORTED_TARGET libsigrokdecode)

add_executable(u3la-engine
    src/main.c
    src/json_out.c
    src/sr_reader.c
    src/cmd_info.c
    src/cmd_capture.c
    src/cmd_discover.c
    src/cmd_measure.c
    src/cmd_decode.c
    src/cmd_slice.c
)

target_include_directories(u3la-engine PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(u3la-engine PRIVATE
    PkgConfig::SIGROK
    PkgConfig::SIGROKDECODE
    PkgConfig::LIBZIP
    PkgConfig::GLIB
    m
)

if(WIN32 OR MINGW)
    target_compile_definitions(u3la-engine PRIVATE
        WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0601
    )
endif()

if(MSVC)
    target_compile_options(u3la-engine PRIVATE /W4 /WX)
else()
    target_compile_options(u3la-engine PRIVATE -std=c11 -Wall -Wextra -Werror)
endif()

install(TARGETS u3la-engine RUNTIME DESTINATION bin)
