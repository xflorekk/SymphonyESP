idf_component_register(
    SRCS "abuf.c"
    INCLUDE_DIRS "include"
    REQUIRES freertos esp_common heap esp_mm
)