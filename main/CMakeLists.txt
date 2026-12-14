idf_component_register(
    SRCS "main.cpp" "app.cpp"
    INCLUDE_DIRS "."
    REQUIRES
        axp2101
        board
        button_service
        device_sleep_service
        display_service
        epaper_panel
        imu_service
        power_service
        sd_card
        storage_service
        system_sound_service
        task_config
        timezone_service
        wifi_service
)

target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
