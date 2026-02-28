cmake_minimum_required(VERSION 3.5.0)
set(TARGET_NAME pg_adapter)
project(${TARGET_NAME})

set(EXTENSION_NAME ${TARGET_NAME}_extension)

add_subdirectory(src)

set(PARAMETERS "-no-warnings")
build_loadable_extension(${TARGET_NAME} ${PARAMETERS} ${ALL_OBJECT_FILES})

# Loadable binary
target_include_directories(${TARGET_NAME}_loadable_extension
                           PRIVATE include)
