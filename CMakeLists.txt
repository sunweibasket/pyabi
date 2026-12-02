cmake_minimum_required(VERSION 3.21)

set(PROJECT_NAME pyabi)
project(${PROJECT_NAME} LANGUAGES CXX VERSION 1.0.0)

include("${CMAKE_CURRENT_LIST_DIR}/../cmake/VersionInfo.cmake")

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Put the compiled DLL / import lib / shared lib in predictable folders
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)

message(STATUS "Start to build the Project ${PROJECT_NAME}" ...)

if(WIN32)
    set(PLAT_DIR "Windows")
else()
    set(PLAT_DIR "RHEL")
endif()

# CPython used to build the library. Consumers never need it at build time.
set(PYABI_PYTHON_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/new/cpython/cpython-3.13.13/install/${PLAT_DIR}"
    CACHE PATH "Root of the CPython 3.13 installation used to build pyabi")

set(Python3_ROOT_DIR "${PYABI_PYTHON_ROOT}")
set(Python3_FIND_STRATEGY LOCATION)
set(Python3_FIND_REGISTRY NEVER)
set(Python3_FIND_VIRTUALENV STANDARD)
find_package(Python3 3.13 EXACT REQUIRED COMPONENTS Development.Embed)
message(STATUS "pyabi: CPython ${Python3_VERSION} from ${PYABI_PYTHON_ROOT}")

file(GLOB SRC_FILES_LIST ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp)
file(GLOB VS_ALL_HEADER_FILES
    ${CMAKE_CURRENT_SOURCE_DIR}/include/*.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/*.hpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.hpp
)
source_group("Header Files" FILES ${VS_ALL_HEADER_FILES})

# Build as a shared library (DLL on Windows, .so on Linux)
add_library(${PROJECT_NAME} SHARED ${SRC_FILES_LIST} ${VS_ALL_HEADER_FILES})
add_library(pyabi::pyabi ALIAS ${PROJECT_NAME})

target_include_directories(${PROJECT_NAME}
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# Tell the export header we are building the DLL (define the export side)
target_compile_definitions(${PROJECT_NAME} PRIVATE PYABI_EXPORTS)
target_link_libraries(${PROJECT_NAME} PRIVATE Python3::Python)

set_target_properties(${PROJECT_NAME} PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

# ---- version info (Windows resources / Linux ELF metadata) ----
math(EXPR SYS_BITS "${CMAKE_SIZEOF_VOID_P} * 8")
set(CXX_COMPILER "${CMAKE_CXX_COMPILER_ID} v${CMAKE_CXX_COMPILER_VERSION} ${SYS_BITS}bit (${CMAKE_SYSTEM_PROCESSOR})")
string(TIMESTAMP DATE_TIME "%Y-%m-%d %H:%M:%S")
execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE GIT_COMMIT_ID
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(NOT GIT_COMMIT_ID)
    set(GIT_COMMIT_ID "unknown")
endif()
execute_process(
    COMMAND git describe --abbrev=0 --tags
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE GIT_TAG_VERSION
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
string(REPLACE "_tag" "" GIT_TAG_VERSION "${GIT_TAG_VERSION}")
if(NOT GIT_TAG_VERSION)
    set(GIT_TAG_VERSION "6.0.0")
endif()
set(MODULE_NAME "${PROJECT_NAME}")
set(MODULE_VERSION "${GIT_TAG_VERSION}")
message(STATUS "${MODULE_NAME} version ${MODULE_VERSION} (${GIT_COMMIT_ID}, ${DATE_TIME})")
add_version_info(${PROJECT_NAME} "${MODULE_VERSION}"
    "${GIT_COMMIT_ID}" "${DATE_TIME}" "${CXX_COMPILER}")

if(MSVC)
    target_compile_options(${PROJECT_NAME} PRIVATE /utf-8 /W4 /permissive- /EHsc)
    target_compile_definitions(${PROJECT_NAME} PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
else()
    target_compile_options(${PROJECT_NAME} PRIVATE -Wall -Wextra)
    target_link_options(${PROJECT_NAME} PRIVATE
        "LINKER:--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/pyabi.map"
        "LINKER:--no-undefined"
        "LINKER:--enable-new-dtags")
    # The build output is deployed as is: libpyabi.so goes to lib/, libpython3.13.so lives in
    # ../Python/lib (the service's RUNPATH does not apply to this transitive dependency).
    set_target_properties(${PROJECT_NAME} PROPERTIES
        BUILD_RPATH_USE_ORIGIN ON
        BUILD_RPATH "\$ORIGIN;\$ORIGIN/../Python/lib"
        INSTALL_RPATH "\$ORIGIN;\$ORIGIN/../Python/lib")
    set_property(TARGET ${PROJECT_NAME} APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/pyabi.map")
endif()

# ---- CMake package: usable from the build tree (TestShellServer) and from an install ----
include(CMakePackageConfigHelpers)

install(TARGETS ${PROJECT_NAME} EXPORT pyabiTargets
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    INCLUDES DESTINATION include
)
install(FILES
    include/pyabi.h
    include/pyabi.hpp
    include/pyabi_export.h
    DESTINATION include
)
install(EXPORT pyabiTargets
    NAMESPACE pyabi::
    DESTINATION lib/cmake/pyabi
)
# build tree: find_package(pyabi CONFIG PATHS <pyabi>/out/build/<preset>)
export(EXPORT pyabiTargets
    NAMESPACE pyabi::
    FILE "${CMAKE_CURRENT_BINARY_DIR}/pyabiTargets.cmake"
)
# the package config only loads the exported targets (same file for the build tree and an install)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/pyabiConfig.cmake"
    "include(\"\${CMAKE_CURRENT_LIST_DIR}/pyabiTargets.cmake\")\n")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/pyabiConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/pyabiConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/pyabiConfigVersion.cmake"
    DESTINATION lib/cmake/pyabi
)
