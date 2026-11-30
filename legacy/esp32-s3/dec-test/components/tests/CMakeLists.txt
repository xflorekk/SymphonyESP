idf_component_register(
    SRCS "tests.c"
    INCLUDE_DIRS "include"
    REQUIRES abuf adec ai2s freertos esp_common
    EMBED_FILES "data/test5s.flac"
)