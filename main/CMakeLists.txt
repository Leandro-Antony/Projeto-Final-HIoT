idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
	esp_driver_uart
        esp_driver_gpio
        esp_driver_i2c
	esp_driver_spi
	esp_lcd
	esp_timer
	esp_rom
	heap
	cjson
	dht
        esp_wifi
        esp_netif
        esp_event
        nvs_flash
        mqtt
)
