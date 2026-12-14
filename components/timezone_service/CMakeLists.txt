idf_component_register(
    SRCS "timezone_service.cpp" "rtc_time.cc"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server esp_timer nvs_flash board pcf85063 task_config
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
