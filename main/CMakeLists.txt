idf_component_register(
    SRCS "main.cpp" "app.cpp" "sleep_runtime.cpp"
    PRIV_REQUIRES esp_driver_gpio esp_hw_support
    INCLUDE_DIRS "." "include"
    REQUIRES
        axp2101
        board
        button_service
        device_sleep_service
        display_service
        epaper_panel
        power_service
        sd_card
        storage_service
        system_sound_service
        task_config
        server_status_service
        timezone_service
        wifi_service
        ai_chat_service
        keyboard_ui
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
