cmake_minimum_required(VERSION 3.5.0)
set(TARGET_NAME pg_adapter)
project(${TARGET_NAME})

# Diagnostic native-binding bridge. It is never included in release builds
# unless explicitly requested, and does not certify or execute mutations.
option(PG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL "Build nonexecuting mutation binding probe" OFF)

set(EXTENSION_NAME ${TARGET_NAME}_extension)

add_subdirectory(src)

set(PARAMETERS "-no-warnings")
build_loadable_extension(${TARGET_NAME} ${PARAMETERS} ${ALL_OBJECT_FILES})

# Loadable binary
target_include_directories(${TARGET_NAME}_loadable_extension
                           PRIVATE include)
