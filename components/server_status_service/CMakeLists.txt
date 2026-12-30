idf_component_register(
    SRCS "server_status_service.cpp"
    INCLUDE_DIRS "include"
    REQUIRES device_sleep_service esp_http_client mbedtls wifi_service
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
