cmake_minimum_required(VERSION 3.15)
project(clx VERSION 0.6.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported)
include(GNUInstallDirs)

# LTO switch: GCC 15.3's LTO symtab pass ICEs on the runtime sources and MinGW's
# plain `ar` has no LTO plugin (archives would ship without a symbol index), so
# MinGW builds run without -flto. POSIX GCC/Clang and MSVC keep LTO.
set(CLX_LTO_FLAG -flto=auto)
if(MINGW)
    set(CLX_LTO_FLAG "")
endif()

# GCC 16 on MinGW drops the C4 std::string move constructor with -Os in C++20
# mode (GCC PR 125359), so the -Os runtime archives fail to link. Disabling
# ctor/dtor clonation is the upstream workaround and is harmless on older GCC.
set(CLX_MINGW_DECLONE_FLAG "")
if(MINGW AND CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(CLX_MINGW_DECLONE_FLAG "-fno-declone-ctor-dtor")
endif()

set(MI_BUILD_SHARED OFF CACHE INTERNAL "")
set(MI_BUILD_STATIC OFF CACHE INTERNAL "")
set(MI_BUILD_OBJECT ON CACHE INTERNAL "")
set(MI_BUILD_TESTS OFF CACHE INTERNAL "")
set(MI_OVERRIDE ON CACHE INTERNAL "")

if(WIN32)
    # Standard Windows system install: default to "%ProgramFiles%/clx". The
    # project-local bin/ + lib/ dirs below are reserved for in-tree BUILD
    # OUTPUTS (portable layout); the install prefix is separate and can be
    # overridden with -DCMAKE_INSTALL_PREFIX=...
    if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
        if(DEFINED ENV{ProgramFiles})
            set(CLX_DEFAULT_INSTALL_PREFIX "$ENV{ProgramFiles}/clx")
        else()
            set(CLX_DEFAULT_INSTALL_PREFIX "C:/Program Files/clx")
        endif()
        set(CMAKE_INSTALL_PREFIX "${CLX_DEFAULT_INSTALL_PREFIX}" CACHE PATH "Default install prefix" FORCE)
    endif()

    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/bin)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/lib)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/lib)

    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_SOURCE_DIR}/bin)
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_SOURCE_DIR}/bin)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_SOURCE_DIR}/lib)
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_SOURCE_DIR}/lib)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_SOURCE_DIR}/lib)
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_SOURCE_DIR}/lib)

    set_directory_properties(PROPERTIES ADDITIONAL_MAKE_CLEAN_FILES "${CMAKE_CURRENT_SOURCE_DIR}/bin;${CMAKE_CURRENT_SOURCE_DIR}/lib")
else()
    # Only default /usr/local when the user did not pass -DCMAKE_INSTALL_PREFIX.
    if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT)
        set(CMAKE_INSTALL_PREFIX /usr/local)
    endif()
endif()

# Core runtime: always linked (state, GC, tables, calls, threads, values, lib opener).
# luastd_base/luastd_package live in their own archives but are linked unconditionally
# because LState::open() opens base + package on every state.
set(RUNTIME_SOURCES
    src/runtime/threads.cpp
    src/runtime/values.cpp
    src/runtime/tables.cpp
    src/runtime/state.cpp
    src/runtime/gc.cpp
    src/runtime/calls.cpp
    src/runtime/openlibs.cpp
    src/runtime/fulllibs.cpp
)

#------------------ Std Lua modules: one static archive each (libclx_<name>.a / clx_<name>.lib),
#------------------ installed to <libdir>/clx. --minimal links base + package only; anything else comes
#------------------ in via --modules <name>. Source file differs from module name only for string.
set(CLX_MODULES base package math coroutine string table os utf8 io debug)
set(CLX_MODULE_string_SRC src/runtime/strings.cpp)
set(CLX_MODULE_table_SRC src/runtime/table.cpp)

# The Lua 5.5 C API bridge is built into its own archive; the driver links it only when a precompiled C module needs it.
set(CAPI_SOURCE src/runtime/luaapi.cpp)

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _LOWER_PROC)
set(CLX_CORO_ASM_SOURCES "")
if(NOT WIN32)
    if(_LOWER_PROC MATCHES "arm64|aarch64")
        set(CLX_CORO_ASM_SOURCES src/runtime/coro_switch_aarch64.S)
    elseif(_LOWER_PROC MATCHES "x86_64|amd64" AND NOT APPLE)
        set(CLX_CORO_ASM_SOURCES src/runtime/coro_switch_x86_64.s)
    endif()
endif()

if(CLX_CORO_ASM_SOURCES)
    if(POLICY CMP194)
        cmake_policy(SET CMP194 NEW)
    endif()
    enable_language(ASM)
    list(APPEND RUNTIME_SOURCES ${CLX_CORO_ASM_SOURCES})
endif()

#──────────────── Embedded Lua 5.5 VM (load / loadfile / dofile)
# The Lua VM is built separately from the default runtime; use the vendored sources or override CLX_LUA_SOURCES_DIR for external Lua sources.
set(CLX_VENDORED_LUA_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/runtime/vm/lua")
if(NOT DEFINED CLX_LUA_SOURCES_DIR)
    set(CLX_LUA_SOURCES_DIR "${CLX_VENDORED_LUA_DIR}/src")
endif()
if(NOT EXISTS "${CLX_LUA_SOURCES_DIR}/lua.h")
    message(FATAL_ERROR
        "Lua 5.5 sources not at ${CLX_LUA_SOURCES_DIR}.\n"
        "  Options:\n"
        "    - Use the in-tree vendored sources at src/runtime/vm/lua\n"
        "    - Pass -DCLX_LUA_SOURCES_DIR=/path/to/lua-5.5/src when configuring")
endif()
if(EXISTS "${CLX_VENDORED_LUA_DIR}/CMakeLists.txt" AND
   "${CLX_LUA_SOURCES_DIR}" STREQUAL "${CLX_VENDORED_LUA_DIR}/src")
    # Build the in-tree Lua wrapper by default so clx --dynamic can find libclx_lua.a without adding a Lua-VM dependency to the default runtime.
    if(MSVC)
        add_compile_options(/utf-8)
    endif()
    add_subdirectory("${CLX_VENDORED_LUA_DIR}"
                     "${CMAKE_BINARY_DIR}/clx_lua")
else()
    message(STATUS
        "clx: external Lua at ${CLX_LUA_SOURCES_DIR} — user must build liblua.a")
endif()
message(STATUS "clx: embedding Lua from ${CLX_LUA_SOURCES_DIR}")

# VM bridge sources live in the separate clx_lua library and are linked into user binaries only when clx is invoked with --dynamic.

add_library(clx_static STATIC ${RUNTIME_SOURCES})

if(ipo_supported AND CLX_LTO_FLAG)
    set_property(TARGET clx_static PROPERTY INTERPROCEDURAL_OPTIMIZATION $<$<CONFIG:Release>:TRUE>)
endif()

target_include_directories(clx_static BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# clx_static intentionally has no Lua-VM dependency; the bridge is linked only through clx_lua when --dynamic is used.

if(UNIX)
    set_target_properties(clx_static PROPERTIES OUTPUT_NAME "clx")
    endif()
if(WIN32)
    set_target_properties(clx_static PROPERTIES OUTPUT_NAME "clx")
    endif()

add_library(clx_static_size STATIC ${RUNTIME_SOURCES})

if(ipo_supported AND CLX_LTO_FLAG)
    set_property(TARGET clx_static_size PROPERTY INTERPROCEDURAL_OPTIMIZATION $<$<CONFIG:Release>:TRUE>)
endif()

target_include_directories(clx_static_size BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

# clx_static_size has no Lua-VM dependency. Mirror of clx_static (above).

if(UNIX)
    set_target_properties(clx_static_size PROPERTIES OUTPUT_NAME "clx_size")
    endif()
if(WIN32)
    set_target_properties(clx_static_size PROPERTIES OUTPUT_NAME "clx_size")
    endif()

#──────────────── Link-selected runtime components (libclx_link_*.o): the driver links these
#──────────────── before the core archive when a program does not need full GC/tables/coroutines.
set(CLX_LINK_OBJ_TARGETS "")
foreach(_comp tables gc threads)
    foreach(variant "" "_size")
        set(_tgt clxlink_${_comp}${variant})
        add_library(${_tgt} OBJECT src/runtime/link_${_comp}.cpp)
        target_include_directories(${_tgt} BEFORE PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src)
        if(WIN32)
            set(_dest "${CMAKE_CURRENT_SOURCE_DIR}/lib/clx/clx_link_${_comp}${variant}.obj")
            set(_dest_dir "${CMAKE_CURRENT_SOURCE_DIR}/lib/clx")
            set_target_properties(${_tgt} PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        else()
            set(_dest "${CMAKE_CURRENT_BINARY_DIR}/libclx_link_${_comp}${variant}.o")
            set(_dest_dir "${CMAKE_CURRENT_BINARY_DIR}")
        endif()
        add_custom_target(${_tgt}_copy ALL
            COMMAND ${CMAKE_COMMAND} -E make_directory "${_dest_dir}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_OBJECTS:${_tgt}>" "${_dest}"
            VERBATIM)
        add_dependencies(${_tgt}_copy ${_tgt})
        install(FILES "${_dest}" DESTINATION ${CMAKE_INSTALL_LIBDIR}/clx OPTIONAL)
        list(APPEND CLX_LINK_OBJ_TARGETS ${_tgt}_copy)
    endforeach()
endforeach()

#──────────────── Std module archives (libclx_<name>.a + libclx_<name>_size.a)
set(CLX_MOD_FAST_TARGETS "")
set(CLX_MOD_SIZE_TARGETS "")
function(clx_add_module mod src)
    foreach(variant "" "_size")
        add_library(clxmod_${mod}${variant} STATIC ${src})
        if("${variant}" STREQUAL "")
            list(APPEND CLX_MOD_FAST_TARGETS clxmod_${mod}${variant})
        else()
            list(APPEND CLX_MOD_SIZE_TARGETS clxmod_${mod}${variant})
        endif()
        if(ipo_supported AND CLX_LTO_FLAG)
            set_property(TARGET clxmod_${mod}${variant} PROPERTY INTERPROCEDURAL_OPTIMIZATION $<$<CONFIG:Release>:TRUE>)
        endif()
        target_include_directories(clxmod_${mod}${variant} BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
        set_target_properties(clxmod_${mod}${variant} PROPERTIES OUTPUT_NAME "clx_${mod}${variant}")
        if(WIN32)
            set_target_properties(clxmod_${mod}${variant} PROPERTIES
                ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/lib/clx
                ARCHIVE_OUTPUT_DIRECTORY_DEBUG ${CMAKE_CURRENT_SOURCE_DIR}/lib/clx
                ARCHIVE_OUTPUT_DIRECTORY_RELEASE ${CMAKE_CURRENT_SOURCE_DIR}/lib/clx
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        else()
            # Flat next to libclx.a: build/clx/ collides with the clx driver executable.
            set_target_properties(clxmod_${mod}${variant} PROPERTIES
                ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
        endif()
        install(TARGETS clxmod_${mod}${variant} ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/clx)
    endforeach()
    set(CLX_MOD_FAST_TARGETS "${CLX_MOD_FAST_TARGETS}" PARENT_SCOPE)
    set(CLX_MOD_SIZE_TARGETS "${CLX_MOD_SIZE_TARGETS}" PARENT_SCOPE)
endfunction()

foreach(_mod IN LISTS CLX_MODULES)
    if(DEFINED CLX_MODULE_${_mod}_SRC)
        clx_add_module(${_mod} ${CLX_MODULE_${_mod}_SRC})
    else()
        clx_add_module(${_mod} src/runtime/${_mod}.cpp)
    endif()
endforeach()

#──────────────── clx_capi — Lua 5.5 C API bridge (libclx_capi.a / libclx_capi_size.a)
add_library(clx_capi STATIC ${CAPI_SOURCE})
add_library(clx_capi_size STATIC ${CAPI_SOURCE})

foreach(_capi_target clx_capi clx_capi_size)
    if(ipo_supported AND CLX_LTO_FLAG)
        set_property(TARGET ${_capi_target} PROPERTY INTERPROCEDURAL_OPTIMIZATION $<$<CONFIG:Release>:TRUE>)
    endif()
    target_include_directories(${_capi_target} BEFORE PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
    set_target_properties(${_capi_target} PROPERTIES OUTPUT_NAME ${_capi_target})
endforeach()

string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" SYSTEM_PROC)
if(SYSTEM_PROC MATCHES "amd64|x86_64")
    set(ARCH_IS_X86 TRUE)
elseif(SYSTEM_PROC MATCHES "arm64|aarch64")
    set(ARCH_IS_ARM TRUE)
endif()

#──────────────── CLX_ARCH — target arch override (enumerated)
# x86: sse2 (default, baseline), avx, avx2, native
# ARM: native (default, -mcpu=native), generic (no -mcpu flag)
set(CLX_ARCH "" CACHE STRING "Target arch (x86: sse2|avx|avx2|native | ARM: native|generic)")
if(CLX_ARCH STREQUAL "")
    if(ARCH_IS_X86)
        set(CLX_ARCH "sse2" CACHE STRING "Target arch (x86: sse2|avx|avx2|native | ARM: native|generic)" FORCE)
    elseif(ARCH_IS_ARM)
        set(CLX_ARCH "native" CACHE STRING "Target arch (x86: sse2|avx|avx2|native | ARM: native|generic)" FORCE)
    endif()
endif()

set(CLX_ARCH_GCC_FLAG "")
set(CLX_ARCH_MSVC_FLAG "")
if(ARCH_IS_X86)
    if(CLX_ARCH STREQUAL "sse2")
        set(CLX_ARCH_GCC_FLAG "-msse2")
    elseif(CLX_ARCH STREQUAL "avx")
        set(CLX_ARCH_GCC_FLAG "-mavx")
        set(CLX_ARCH_MSVC_FLAG "/arch:AVX")
    elseif(CLX_ARCH STREQUAL "avx2")
        set(CLX_ARCH_GCC_FLAG "-mavx2")
        set(CLX_ARCH_MSVC_FLAG "/arch:AVX2")
    elseif(CLX_ARCH STREQUAL "native")
        set(CLX_ARCH_GCC_FLAG "-march=native")
        set(CLX_ARCH_MSVC_FLAG "/arch:AVX2")
    elseif(NOT CLX_ARCH STREQUAL "")
        message(FATAL_ERROR "clx: unknown CLX_ARCH='${CLX_ARCH}' for x86 (allowed: sse2|avx|avx2|native)")
    endif()
elseif(ARCH_IS_ARM)
    if(CLX_ARCH STREQUAL "native")
        set(CLX_ARCH_GCC_FLAG "-mcpu=native")
    elseif(CLX_ARCH STREQUAL "generic")
        set(CLX_ARCH_GCC_FLAG "")
    elseif(NOT CLX_ARCH STREQUAL "")
        message(FATAL_ERROR "clx: unknown CLX_ARCH='${CLX_ARCH}' for ARM (allowed: native|generic)")
    endif()
endif()
if(NOT CLX_ARCH STREQUAL "")
    message(STATUS "clx: CLX_ARCH=${CLX_ARCH} (GCC flag: ${CLX_ARCH_GCC_FLAG} MSVC flag: ${CLX_ARCH_MSVC_FLAG})")
endif()

set(SOURCES
    src/clx.cpp
    src/syntax/lexer.cpp
    src/syntax/parser.cpp
    src/optimizer/optimizer.cpp
    src/optimizer/owners.cpp
    src/optimizer/numbers.cpp
    src/optimizer/functions.cpp
    src/optimizer/tables.cpp
    src/optimizer/structs.cpp
    src/codegen/codegen.cpp
    src/codegen/helpers.cpp
    src/codegen/expressions.cpp
    src/codegen/statements.cpp
    src/codegen/loops.cpp
    src/codegen/assignments.cpp
)

add_executable(clx ${SOURCES})
target_include_directories(clx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(clx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
if(CLX_LINK_OBJ_TARGETS)
    add_dependencies(clx ${CLX_LINK_OBJ_TARGETS})
endif()

# clang-cl drives MSVC-style command lines, so it needs its own dialect name for the runtime driver.
if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND MSVC)
    set(CLX_CXX_NAME "ClangCL")
else()
    set(CLX_CXX_NAME "${CMAKE_CXX_COMPILER_ID}")
endif()

target_compile_definitions(clx PRIVATE
    CLX_VERSION="${PROJECT_VERSION}"
    CLX_DEFAULT_CXX="${CMAKE_CXX_COMPILER}"
    CLX_DEFAULT_CXX_NAME="${CLX_CXX_NAME}"
    CLX_INSTALL_PREFIX="${CMAKE_INSTALL_PREFIX}"
    CLX_INSTALL_LIBDIR="${CMAKE_INSTALL_LIBDIR}"
    CLX_INSTALL_INCLUDEDIR="${CMAKE_INSTALL_INCLUDEDIR}"
    CLX_ARCH_GCC_FLAG="${CLX_ARCH_GCC_FLAG}"
    CLX_ARCH_MSVC_FLAG="${CLX_ARCH_MSVC_FLAG}"
)

if(ipo_supported AND CLX_LTO_FLAG)
    set_target_properties(clx PROPERTIES INTERPROCEDURAL_OPTIMIZATION $<$<CONFIG:Release>:TRUE>)
endif()

# MSVC is also true for clang-cl, which takes MSVC-style options (no -flto=auto).
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND NOT MSVC)
    if(ARCH_IS_X86)
        target_compile_options(clx PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG}>)
        target_compile_options(clx_static PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG}>)
        target_compile_options(clx_static_size PRIVATE $<$<CONFIG:Release>:-Os;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG};${CLX_MINGW_DECLONE_FLAG}>)
        target_compile_options(clx_capi PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG}>)
        target_compile_options(clx_capi_size PRIVATE $<$<CONFIG:Release>:-Os;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG};${CLX_MINGW_DECLONE_FLAG}>)
    elseif(ARCH_IS_ARM)
        target_compile_options(clx PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fstrict-aliasing;-fno-math-errno;${CLX_ARCH_GCC_FLAG}>)
        target_compile_options(clx_static PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fstrict-aliasing;-fno-math-errno;${CLX_ARCH_GCC_FLAG}>)
        target_compile_options(clx_static_size PRIVATE $<$<CONFIG:Release>:-Os;${CLX_LTO_FLAG};-fstrict-aliasing;-fno-math-errno;${CLX_ARCH_GCC_FLAG};${CLX_MINGW_DECLONE_FLAG}>)
        target_compile_options(clx_capi PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fstrict-aliasing;-fno-math-errno;${CLX_ARCH_GCC_FLAG}>)
        target_compile_options(clx_capi_size PRIVATE $<$<CONFIG:Release>:-Os;${CLX_LTO_FLAG};-fstrict-aliasing;-fno-math-errno;${CLX_ARCH_GCC_FLAG};${CLX_MINGW_DECLONE_FLAG}>)
    endif()
elseif(MSVC)
    string(APPEND CMAKE_CXX_FLAGS " /D_CRT_SECURE_NO_WARNINGS /utf-8")
    string(REPLACE "/O2" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
    string(REPLACE "/Ob2" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
    string(REPLACE "/O2" "" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")
    string(REPLACE "/Ob2" "" CMAKE_C_FLAGS_RELEASE "${CMAKE_C_FLAGS_RELEASE}")

    #---------- /EHs not /EHsc: the C API bridge throws C++ exceptions from extern "C" lua_* functions (lua_error, CFrameReturn); /EHsc's /EHc declares them non-throwing (C4297)
    string(REPLACE "/EHsc" "/EHs" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    set_target_properties(clx PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    set_target_properties(clx_static PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    set_target_properties(clx_static_size PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    set_target_properties(clx_capi PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    set_target_properties(clx_capi_size PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
    
    if(ARCH_IS_X86)
        target_compile_options(clx PRIVATE $<$<CONFIG:Release>:/O2;/Ob2;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
        target_compile_options(clx_static PRIVATE $<$<CONFIG:Release>:/O2;/Ob2;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
        target_compile_options(clx_static_size PRIVATE $<$<CONFIG:Release>:/O1;/Ob1;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
        target_compile_options(clx_capi PRIVATE $<$<CONFIG:Release>:/O2;/Ob2;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
        target_compile_options(clx_capi_size PRIVATE $<$<CONFIG:Release>:/O1;/Ob1;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
    elseif(ARCH_IS_ARM)
        target_compile_options(clx PRIVATE $<$<CONFIG:Release>:/O2;/Ob2;/fp:strict>)
        target_compile_options(clx_static PRIVATE $<$<CONFIG:Release>:/O2;/Ob2;/fp:strict>)
        target_compile_options(clx_static_size PRIVATE $<$<CONFIG:Release>:/O1;/Ob1;/fp:strict>)
        target_compile_options(clx_capi PRIVATE $<$<CONFIG:Release>:/O2;/Ob2;/fp:strict>)
        target_compile_options(clx_capi_size PRIVATE $<$<CONFIG:Release>:/O1;/Ob1;/fp:strict>)
    endif()
endif()

# Std module archives inherit the fast/size optimization split of the core runtime libs.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND NOT MSVC)
    if(ARCH_IS_X86)
        foreach(_m IN LISTS CLX_MOD_FAST_TARGETS)
            target_compile_options(${_m} PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG}>)
        endforeach()
        foreach(_m IN LISTS CLX_MOD_SIZE_TARGETS)
            target_compile_options(${_m} PRIVATE $<$<CONFIG:Release>:-Os;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG};${CLX_MINGW_DECLONE_FLAG}>)
        endforeach()
    elseif(ARCH_IS_ARM)
        foreach(_m IN LISTS CLX_MOD_FAST_TARGETS)
            target_compile_options(${_m} PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fstrict-aliasing;-fno-math-errno;${CLX_ARCH_GCC_FLAG}>)
        endforeach()
        foreach(_m IN LISTS CLX_MOD_SIZE_TARGETS)
            target_compile_options(${_m} PRIVATE $<$<CONFIG:Release>:-Os;${CLX_LTO_FLAG};-fstrict-aliasing;-fno-math-errno;${CLX_ARCH_GCC_FLAG};${CLX_MINGW_DECLONE_FLAG}>)
        endforeach()
    endif()
elseif(MSVC)
    foreach(_m IN LISTS CLX_MOD_FAST_TARGETS)
        target_compile_options(${_m} PRIVATE $<$<CONFIG:Release>:/O2;/Ob2;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
    endforeach()
    foreach(_m IN LISTS CLX_MOD_SIZE_TARGETS)
        target_compile_options(${_m} PRIVATE $<$<CONFIG:Release>:/O1;/Ob1;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
    endforeach()
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU" AND NOT MSVC)
    foreach(_comp tables gc threads)
        target_compile_options(clxlink_${_comp} PRIVATE $<$<CONFIG:Release>:-O3;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG};-ffunction-sections;-fdata-sections>)
        target_compile_options(clxlink_${_comp}_size PRIVATE $<$<CONFIG:Release>:-Os;${CLX_LTO_FLAG};-fno-math-errno;${CLX_ARCH_GCC_FLAG};${CLX_MINGW_DECLONE_FLAG};-ffunction-sections;-fdata-sections>)
    endforeach()
elseif(MSVC)
    foreach(_comp tables gc threads)
        target_compile_options(clxlink_${_comp} PRIVATE $<$<CONFIG:Release>:/O2;/Ob2;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
        target_compile_options(clxlink_${_comp}_size PRIVATE $<$<CONFIG:Release>:/O1;/Ob1;${CLX_ARCH_MSVC_FLAG};/fp:strict>)
    endforeach()
endif()

if(APPLE)
    target_compile_options(clx PRIVATE -Wno-deprecated-declarations)
    target_compile_options(clx_static PRIVATE -Wno-deprecated-declarations)
    target_compile_options(clx_static_size PRIVATE -Wno-deprecated-declarations)
    target_compile_options(clx_capi PRIVATE -Wno-deprecated-declarations)
    target_compile_options(clx_capi_size PRIVATE -Wno-deprecated-declarations)
    foreach(_m IN LISTS CLX_MOD_FAST_TARGETS CLX_MOD_SIZE_TARGETS)
        target_compile_options(${_m} PRIVATE -Wno-deprecated-declarations)
    endforeach()
endif()

install(TARGETS clx RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(TARGETS clx_static ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(TARGETS clx_static_size ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(TARGETS clx_capi ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(TARGETS clx_capi_size ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})

if(TARGET clx_lua)
    install(TARGETS clx_lua ARCHIVE
            DESTINATION ${CMAKE_INSTALL_LIBDIR} OPTIONAL)
endif()
install(FILES include/clx.h include/clx.hpp include/clx_runtime.h include/clx_simd.h
              OPTIONAL DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES include/lua.h include/lauxlib.h include/lualib.h
              OPTIONAL DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(FILES doc/dynamic-lua.md
        OPTIONAL DESTINATION ${CMAKE_INSTALL_DOCDIR})
