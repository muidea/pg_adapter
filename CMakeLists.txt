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

option(PG_ADAPTER_BUILD_RESOURCE_TESTS "构建无数据库向量生命周期测试" OFF)
if(PG_ADAPTER_BUILD_RESOURCE_TESTS)
  add_executable(pg_adapter_resource_test
                 test/resource_vector_test.cpp
                 src/set_config.cpp
                 src/pg_tablespace_location.cpp)
  target_include_directories(pg_adapter_resource_test PRIVATE include)
  target_link_libraries(pg_adapter_resource_test duckdb)
  target_compile_definitions(pg_adapter_resource_test PRIVATE
                             PG_ADAPTER_EXTENSION_PATH="${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.duckdb_extension")
  add_dependencies(pg_adapter_resource_test ${TARGET_NAME}_loadable_extension)
  enable_testing()
  add_test(NAME pg_adapter_resource_vector COMMAND pg_adapter_resource_test)

  add_executable(pg_adapter_math_test test/pg_compat_math_test.cpp)
  target_include_directories(pg_adapter_math_test PRIVATE include)
  target_link_libraries(pg_adapter_math_test duckdb)
  target_compile_definitions(pg_adapter_math_test PRIVATE
                             PG_ADAPTER_EXTENSION_PATH="${CMAKE_CURRENT_BINARY_DIR}/${TARGET_NAME}.duckdb_extension")
  add_dependencies(pg_adapter_math_test ${TARGET_NAME}_loadable_extension)
  add_test(NAME pg_adapter_math COMMAND pg_adapter_math_test)
endif()
