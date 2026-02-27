cmake_minimum_required(VERSION 3.5)

# Set extension name here
set(TARGET_NAME pg_adapter)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})
include_directories(include)

set(EXTENSION_SOURCES 
    pg_adapter_extension.cpp
    pg_show_all_settings.cpp
    pg_encoding_to_char.cpp
    pg_tablespace_location.cpp
    set_config.cpp
)

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

# Link OpenSSL in both the static library as the loadable extension
target_link_libraries(${EXTENSION_NAME} core_functions_extension)
target_link_libraries(${LOADABLE_EXTENSION_NAME} core_functions_extension)

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")
