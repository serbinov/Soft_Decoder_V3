idf_component_register(SRCS "app_main.c"
                       INCLUDE_DIRS "."
                       REQUIRES pinmap storage settings dcc motor auxio audio esp_driver_gpio web track provision sound)
