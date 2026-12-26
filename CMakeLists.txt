cmake_minimum_required(VERSION 3.20)
project(kasofs
  DESCRIPTION "Virtual File system in modern C++"
  LANGUAGES CXX
)

set(PROJECT_DESCRIPTION "Virtual File system in modern C++")

option(COVERAGE "Generate coverage data" OFF)
option(SANITIZE "Enable 'sanitize' compiler flag" OFF)
option(PROFILE "Enable profile information" OFF)
option(PKG_CONFIG "Enable installation of pkgconfig file" OFF)
option(KASOFS_BUILD_TESTS "Build unit tests (requires GTest)" ON)
option(KASOFS_BUILD_EXAMPLES "Build examples" ON)

# A shared library on Windows exports every symbol: the sources carry no export annotations.
set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS ON)

# Include common compile flag
include(cmake/compile_flags.cmake)
include(GNUInstallDirs)

find_package(libsolace CONFIG REQUIRED)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

# Configure the project:
configure_file(lib${PROJECT_NAME}.pc.in lib${PROJECT_NAME}.pc @ONLY)

# ---------------------------------
# Build project dependencies
# ---------------------------------
add_subdirectory(src)

# Test and example targets are EXCLUDE_FROM_ALL themselves. Their directories must not be: the Visual Studio
# generator leaves targets of an EXCLUDE_FROM_ALL directory out of the top-level solution, so
# `cmake --build --target test_kasofs` can not find them.
if (KASOFS_BUILD_TESTS)
  enable_testing()
  add_subdirectory(test)
endif()

if (KASOFS_BUILD_EXAMPLES)
  add_subdirectory(examples)
endif()

# Install include headers
install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

# Install pkgconfig descriptor
if (PKG_CONFIG)
  install(FILES ${CMAKE_BINARY_DIR}/lib${PROJECT_NAME}.pc
      DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
endif()

# ---------------------------------
# Show build configuration status:
# ---------------------------------
message(STATUS "BUILD_TYPE: ${CMAKE_BUILD_TYPE}")
message(STATUS "CXXFLAGS: ${CMAKE_CXX_FLAGS}")
message(STATUS "SANITIZE: ${SANITIZE}")
message(STATUS "COVERAGE: ${COVERAGE}")
