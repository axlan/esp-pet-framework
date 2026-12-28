idf_component_register(SRCS "main.c" "trace.cpp")
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_restart_noos")
