idf_component_register(
    SRCS "ai_chat_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES audio_hal board esp_http_client esp_timer mbedtls nvs_flash wifi_service
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)