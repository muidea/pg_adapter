include_directories(../include)

add_library(
  pg_ext_library OBJECT
  pg_adapter_extension.cpp
  local_extension_contract.cpp
  local_catalog_inspector.cpp
  pg_show_all_settings.cpp
  pg_encoding_to_char.cpp
  pg_compat_math.cpp
  pg_compat_temporal.cpp
  pg_tablespace_location.cpp
  set_config.cpp)

if(PG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL)
  target_sources(pg_ext_library PRIVATE pg_bind_mutation.cpp)
  target_compile_definitions(pg_ext_library PRIVATE PG_ADAPTER_MUTATION_BINDING_EXPERIMENTAL)
endif()

set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES} $<TARGET_OBJECTS:pg_ext_library>
    PARENT_SCOPE)
