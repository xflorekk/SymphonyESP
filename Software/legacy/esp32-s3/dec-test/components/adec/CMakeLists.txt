idf_component_register(
    SRCS "adec.c"
    INCLUDE_DIRS "include"
    REQUIRES freertos esp_audio_codec
)