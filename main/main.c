#include <stdio.h>
#include <string.h>
#include "driver/uart.h" 
#include "esp_log.h" 

#define UART_PORT UART_NUM_0
#define RX_BUF_SIZE 1024

static const char *TAG = "SERIAL_RECEIVER";

void app_main() {
    const uart_config_t uart_config = {
	.baud_rate = 115200,
	.data_bits = UART_DATA_8_BITS,
	.parity = UART_PARITY_DISABLE,
	.stop_bits = UART_STOP_BITS_1,
	.flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
	.source_clk = UART_SCLK_DEFAULT
    };

    ESP_ERROR_CHECK(uart_driver_install(UART_PORT, RX_BUF_SIZE*2, 0, 0, NULL, 0));

    ESP_ERROR_CHECK(uart_param_config(UART_PORT, &uart_config));

    uint8_t data[RX_BUF_SIZE];

    while(1) {
	int length = uart_read_bytes(
		UART_PORT,
		data,
		RX_BUF_SIZE,
		pdMS_TO_TICKS(1000)
		);

	if (length > 0) {
	    data[length] = '\0';
	    ESP_LOGI(TAG, "Recebido: %s", (char *)data);
	}
    }
}
