idf_component_register(
    SRCS "abuf.c" "main.c" "wifi.c"
    INCLUDE_DIRS "."
    REQUIRES 
        freertos 
        esp_common 
        heap 
        esp_mm 
        esp_timer 
        esp_wifi nvs_flash
)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wall -Wextra -Werror)