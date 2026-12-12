idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES tests nvs_flash adec
)