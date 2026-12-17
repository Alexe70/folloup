idf_component_register(
    SRCS "keyboard.cpp" "keyboard_controller.cpp" "keyboard_layout.cpp"
         "password_input.cpp" "text_input.cpp" "button.cpp"
         "render_utils.cpp" "font_renderer.cpp" "bitmap_font.cpp"
         "generated_epaper_fonts.cpp"
    INCLUDE_DIRS "include"
    REQUIRES design_tokens
)