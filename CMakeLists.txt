# =============================================================================
#  tlou-ii-mp -- TLOU Part II Remastered multiplayer mod (TO1)
#
#  One SHARED target -> winmm.dll: the game's statically-imported winmm proxy
#  and the mod itself in a single file, no separate .asi to load. Third-party:
#  safetyhook (+Zydis) and ws2_32 only.
#
#  One solution, two configurations -- pick the flavor in the VS dropdown:
#    TO1Debug    TO1_LOG diagnostics + the NET debug menu (F1 / R3+Down)
#    TO1Release  shipping build (diagnostics compiled out)
#
#    cmake --preset vs2022                 # build/tlou-ii-mp.sln       (VS2022)
#    cmake --preset vs2026                 # build-vs2026/tlou-ii-mp.slnx (VS2026)
#    cmake --build --preset to1-debug      # or build from inside VS
#    cmake --preset ninja-debug            # clang-cl + Ninja, any prompt (no vcvars needed)
#    cmake --build --preset ninja-debug
#
#  The Ninja path needs only an LLVM toolchain on PATH (clang-cl, lld-link,
#  llvm-rc, llvm-ml, llvm-lib, llvm-strip) plus an installed MSVC + Windows SDK
#  for headers/libs, which clang-cl and lld-link locate on their own.
# =============================================================================
cmake_minimum_required(VERSION 3.25)

foreach(kind EXE SHARED MODULE)
    set(CMAKE_${kind}_LINKER_FLAGS_INIT "${CMAKE_${kind}_LINKER_FLAGS_INIT} /MANIFEST:NO")
endforeach()

project(tlou2-coop VERSION 0.1.0 LANGUAGES C CXX RC)

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR
        "This project builds with clang-cl only; MSVC cl is untested here (SEH + attribute use, "
        "and the raw mid-hooks are only validated under clang /Od). In Visual Studio, install the "
        "\"C++ Clang tools for Windows\" component and pick a ClangCL preset -- see README/CMakePresets.json.")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)


set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CONFIGURATION_TYPES "TO1Debug;TO1Release" CACHE STRING "" FORCE)
foreach(lang C CXX)
    set(CMAKE_${lang}_FLAGS_TO1DEBUG   "${CMAKE_${lang}_FLAGS_RELEASE} /Z7")
    set(CMAKE_${lang}_FLAGS_TO1RELEASE "${CMAKE_${lang}_FLAGS_RELEASE}")
endforeach()
foreach(kind EXE SHARED STATIC MODULE)
    set(CMAKE_${kind}_LINKER_FLAGS_TO1DEBUG   "${CMAKE_${kind}_LINKER_FLAGS_RELEASE}")
    set(CMAKE_${kind}_LINKER_FLAGS_TO1RELEASE "${CMAKE_${kind}_LINKER_FLAGS_RELEASE}")
endforeach()
foreach(kind EXE SHARED MODULE)
    set(CMAKE_${kind}_LINKER_FLAGS_TO1DEBUG   "${CMAKE_${kind}_LINKER_FLAGS_TO1DEBUG} /DEBUG /Brepro")
    set(CMAKE_${kind}_LINKER_FLAGS_TO1RELEASE "${CMAKE_${kind}_LINKER_FLAGS_TO1RELEASE} /Brepro")
endforeach()

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")

include("${CMAKE_CURRENT_SOURCE_DIR}/local-config.cmake" OPTIONAL RESULT_VARIABLE TO1_LOCAL_CONFIG)
if(NOT TO1_LOCAL_CONFIG)
    message(FATAL_ERROR
        "local-config.cmake not found. Copy local-config.cmake.example to local-config.cmake "
        "(gitignored) and set TO1_GAME_INSTALLS to your TLOU2 install path(s).")
endif()
if(NOT TO1_GAME_INSTALLS)
    message(FATAL_ERROR "local-config.cmake does not set TO1_GAME_INSTALLS -- it is required.")
endif()
set(TO1_INSTALLS "")
foreach(raw IN LISTS TO1_GAME_INSTALLS)
    file(TO_CMAKE_PATH "${raw}" dir)
    string(REGEX REPLACE "/+$" "" dir "${dir}")
    if(NOT IS_DIRECTORY "${dir}")
        message(FATAL_ERROR "TO1_GAME_INSTALLS lists [${raw}], which is not an existing directory.")
    endif()
    list(APPEND TO1_INSTALLS "${dir}")
endforeach()
option(TO1_STRIP_ASI "Strip symbols from the built winmm.dll (llvm-strip, or strip)" ON)

include(FetchContent)
set(SAFETYHOOK_FETCH_ZYDIS ON)
FetchContent_Declare(safetyhook
    GIT_REPOSITORY https://github.com/cursey/safetyhook
    GIT_TAG        629558c64009a7291ba6ed5cfb49187086a27a47)   # pinned: mid-hook ctx layout is relied on
FetchContent_MakeAvailable(safetyhook)
if(TARGET safetyhook)
    target_compile_options(safetyhook PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/GR->)
endif()

get_filename_component(TO1_LLVM_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
find_program(TO1_LLVM_STRIP
    NAMES llvm-strip strip
    HINTS "${TO1_LLVM_BIN_DIR}"
    DOC "Symbol stripper for the built winmm.dll (llvm-strip preferred, strip accepted)")
if(TO1_LLVM_STRIP)
    get_filename_component(TO1_STRIP_NAME "${TO1_LLVM_STRIP}" NAME_WE)
endif()
if(TO1_STRIP_ASI AND NOT TO1_LLVM_STRIP)
    message(WARNING
        "Neither llvm-strip nor strip was found next to ${CMAKE_CXX_COMPILER} or on PATH -- "
        "symbol stripping is DISABLED. "
        "Fine for local development. Release builds SHOULD be stripped: install LLVM or set TO1_LLVM_STRIP.")
    set(TO1_STRIP_ASI OFF)
endif()

set(TO1_DATA_DIR    "${CMAKE_BINARY_DIR}/data")
if(NOT CMAKE_ASM_MASM_COMPILER)
    get_filename_component(TO1_LLVM_BIN_DIR "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_program(CMAKE_ASM_MASM_COMPILER NAMES llvm-ml64 llvm-ml ml64
        HINTS "${TO1_LLVM_BIN_DIR}"
        DOC "MASM-compatible assembler for src/loader/winmm_thunks.asm")
    if(NOT CMAKE_ASM_MASM_COMPILER)
        message(FATAL_ERROR
            "No MASM assembler found: need llvm-ml64/llvm-ml (LLVM) or ml64 (vcvars) on PATH, "
            "or set CMAKE_ASM_MASM_COMPILER.")
    endif()
endif()
get_filename_component(TO1_MASM_NAME "${CMAKE_ASM_MASM_COMPILER}" NAME_WE)
if(TO1_MASM_NAME STREQUAL "llvm-ml")
    set(CMAKE_ASM_MASM_FLAGS_INIT "-m64")
endif()
enable_language(ASM_MASM)
set(TO1_WINMM_ASM "${CMAKE_CURRENT_SOURCE_DIR}/src/loader/winmm_thunks.asm")
set(TO1_WINMM_DEF "${CMAKE_CURRENT_SOURCE_DIR}/src/loader/winmm_exports.def")
set(TO1_WINMM_INC "${CMAKE_CURRENT_SOURCE_DIR}/src/loader/winmm_names.inc")

add_library(winmm-thunks OBJECT "${TO1_WINMM_ASM}")
source_group("loader" FILES "${TO1_WINMM_ASM}")

file(GLOB_RECURSE MOD_SOURCES CONFIGURE_DEPENDS src/*.cpp src/*.c)
file(GLOB_RECURSE MOD_HEADERS CONFIGURE_DEPENDS src/*.hpp src/*.h)

add_library(tlou-ii-mp SHARED ${MOD_SOURCES} ${MOD_HEADERS}
    "${TO1_WINMM_DEF}" "${TO1_WINMM_INC}")
set_source_files_properties("${TO1_WINMM_INC}" PROPERTIES HEADER_FILE_ONLY TRUE)


source_group(TREE "${CMAKE_CURRENT_SOURCE_DIR}/src" FILES ${MOD_SOURCES} ${MOD_HEADERS})
source_group("loader" FILES "${TO1_WINMM_DEF}" "${TO1_WINMM_INC}")
set_property(GLOBAL PROPERTY USE_FOLDERS ON)
set_property(DIRECTORY PROPERTY VS_STARTUP_PROJECT tlou-ii-mp)
foreach(dep safetyhook Zydis zydis Zycore zycore)
    if(TARGET ${dep})
        set_target_properties(${dep} PROPERTIES FOLDER "third_party")
    endif()
endforeach()

target_include_directories(tlou-ii-mp PRIVATE
    src
    "${CMAKE_BINARY_DIR}/generated"
    src/net/base src/net/protocol src/net/online src/net/match src/net/anim src/net/game src/net/ui)

target_compile_definitions(tlou-ii-mp PRIVATE
    _CRT_SECURE_NO_WARNINGS
    $<$<CONFIG:TO1Debug>:TO1_DEBUG>
    $<$<CONFIG:TO1Release>:TO1_RELEASE>)

# /EHa, not CMake's default /EHsc: with /EHsc clang-cl drops a __try around plain memory reads, so none
# of the mod's "skip it when the pointer is bad" guards did anything (M3.138 crash in anim-bones.cpp).
target_compile_options(tlou-ii-mp PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:/EHa>
    $<$<CONFIG:TO1Debug>:/Od>
    -fno-strict-aliasing
    /GR-
    -Wno-unused-private-field
    -Wno-unused-variable
    -Wno-ignored-qualifiers
    -Wno-reorder-ctor
    -Wno-microsoft-unqualified-friend)

target_link_libraries(tlou-ii-mp PRIVATE safetyhook ws2_32 iphlpapi bcrypt winhttp winmm-thunks)

set_target_properties(tlou-ii-mp PROPERTIES
    OUTPUT_NAME "winmm"
    PREFIX ""
    SUFFIX ".dll"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")

set(TO1_STAMP_DIR "${CMAKE_BINARY_DIR}/stamps/$<CONFIG>")

set(TO1_POST_BUILD_STAMPS "")
set(TO1_POST_BUILD_PREV "$<TARGET_FILE:tlou-ii-mp>")

if(TO1_STRIP_ASI)
    set(stamp "${TO1_STAMP_DIR}/strip.stamp")
    add_custom_command(OUTPUT "${stamp}"
        COMMAND "${TO1_LLVM_STRIP}" --strip-all "$<TARGET_FILE:tlou-ii-mp>"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TO1_STAMP_DIR}"
        COMMAND ${CMAKE_COMMAND} -E touch "${stamp}"
        DEPENDS "${TO1_POST_BUILD_PREV}"
        COMMENT "${TO1_STRIP_NAME}: stripping winmm.dll"
        VERBATIM)
    list(APPEND TO1_POST_BUILD_STAMPS "${stamp}")
    set(TO1_POST_BUILD_PREV "${stamp}")
endif()

set(n 0)
foreach(dir IN LISTS TO1_INSTALLS)
    set(stamp "${TO1_STAMP_DIR}/deploy${n}.stamp")
    add_custom_command(OUTPUT "${stamp}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different "$<TARGET_FILE:tlou-ii-mp>" "${dir}/"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TO1_STAMP_DIR}"
        COMMAND ${CMAKE_COMMAND} -E touch "${stamp}"
        DEPENDS "${TO1_POST_BUILD_PREV}"
        COMMENT "deploy: winmm.dll -> ${dir}"
        VERBATIM)
    list(APPEND TO1_POST_BUILD_STAMPS "${stamp}")
    set(TO1_POST_BUILD_PREV "${stamp}")
    math(EXPR n "${n} + 1")
endforeach()

if(TO1_POST_BUILD_STAMPS)
    add_custom_target(tlou-ii-mp-deploy ALL DEPENDS ${TO1_POST_BUILD_STAMPS})
endif()
