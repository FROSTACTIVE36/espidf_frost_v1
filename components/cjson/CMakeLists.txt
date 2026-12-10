# cJSON (MIT licence, see LICENSE), bundled so the project builds on ESP-IDF v5 and v6
# without the component registry.
idf_component_register(SRCS "cJSON.c" INCLUDE_DIRS ".")
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format)
