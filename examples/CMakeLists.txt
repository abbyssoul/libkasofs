# Build examples

add_executable(ram_vfs EXCLUDE_FROM_ALL ram_vfs.cpp)
target_link_libraries(ram_vfs PRIVATE ${PROJECT_NAME})

add_custom_target(examples
    DEPENDS ram_vfs)
