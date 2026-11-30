idf_component_register(
    SRCS "test_main.c" 
         "../../components/wifi/test/wifi_test.c"
         "../../components/wifi/wifi.c"
    INCLUDE_DIRS "."
    REQUIRES unity wifi
    WHOLE_ARCHIVE
)