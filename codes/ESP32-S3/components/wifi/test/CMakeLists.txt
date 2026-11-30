idf_component_register(
    SRCS "wifi_test.c" "wifi.c"
    INCLUDE_DIRS "."
    REQUIRES unity wifi
)