idf_component_register(SRCS "main.c" INCLUDE_DIRS "."
                       PRIV_REQUIRES driver esp_driver_i2c esp_driver_gpio esp_timer esp_wifi esp_event nvs_flash mbedtls esp_hw_support)
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format-truncation)
