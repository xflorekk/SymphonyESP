idf_component_register(
    SRCS "ai2s.c"
    INCLUDE_DIRS "include" 
    REQUIRES  freertos esp_common esp_driver_i2s
)