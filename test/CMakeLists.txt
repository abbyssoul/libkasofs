set(TEST_SOURCE_FILES
        ci/teamcity_messages.cpp
        ci/teamcity_gtest.cpp
        main_gtest.cpp
        test_permissions.cpp
        test_inode.cpp
        test_vfs.cpp
        test_ramfs.cpp
    )

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(APPEND TEST_SOURCE_FILES test_hostfs.cpp)
endif()

find_package(GTest REQUIRED)

add_executable(test_${PROJECT_NAME} EXCLUDE_FROM_ALL ${TEST_SOURCE_FILES})

target_link_libraries(test_${PROJECT_NAME}
    ${PROJECT_NAME}
    GTest::gtest
    $<$<PLATFORM_ID:Linux>:rt>
    )

# Windows has no RPATH: put the library DLL next to the test so the loader finds it.
# A missing DLL raises a "DLL not found" system dialog, which blocks forever on a CI runner.
get_target_property(LIBRARY_TYPE ${PROJECT_NAME} TYPE)
if (WIN32 AND LIBRARY_TYPE STREQUAL "SHARED_LIBRARY")
  add_custom_command(TARGET test_${PROJECT_NAME} POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      $<TARGET_FILE:${PROJECT_NAME}> $<TARGET_FILE_DIR:test_${PROJECT_NAME}>)
endif()

add_test(
    NAME test_${PROJECT_NAME}
    COMMAND test_${PROJECT_NAME}
    )

# This test replaces operator new, which must not affect the others.
if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_executable(test_hostfsAllocation EXCLUDE_FROM_ALL test_hostfsAllocation.cpp)
  target_link_libraries(test_hostfsAllocation PRIVATE ${PROJECT_NAME})
  add_dependencies(test_${PROJECT_NAME} test_hostfsAllocation)
  add_test(NAME test_hostfsAllocation COMMAND test_hostfsAllocation)
  set_tests_properties(test_hostfsAllocation PROPERTIES SKIP_RETURN_CODE 77)
endif()
