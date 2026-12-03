#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include "driver/uart.h" 
#include "esp_log.h" 
#include "cJSON.h"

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
    char message[RX_BUF_SIZE];
    int message_index = 0;

    while(1) {
	int length = uart_read_bytes(
		UART_PORT,
		data,
		RX_BUF_SIZE-1,
		pdMS_TO_TICKS(20)
		);

	if (length > 0) {
	    for (int i = 0; i < length; ++i) {
		if (data[i] == '\n') {
		    message[message_index] = '\0';

		    cJSON *root = cJSON_Parse(message);

		    if (root != NULL) {
			cJSON *_cpu_usage = cJSON_GetObjectItem(root, "cpu_usage");
			cJSON *_cpu_temp = cJSON_GetObjectItem(root, "cpu_temp");
			cJSON *_ram_usage = cJSON_GetObjectItem(root, "ram_usage");
			cJSON *_ram_used = cJSON_GetObjectItem(root, "ram_used");
			cJSON *_ram_total = cJSON_GetObjectItem(root, "ram_total");
			cJSON *_gpu_usage = cJSON_GetObjectItem(root, "gpu_usage");
			cJSON *_gpu_memory_used = cJSON_GetObjectItem(root, "gpu_memory_used");
			cJSON *_gpu_memory_total = cJSON_GetObjectItem(root, "gpu_memory_total");
			cJSON *_live_sign = cJSON_GetObjectItem(root, "live_sign");

			if (cJSON_IsNumber(_cpu_usage)) {
			    float cpu_usage = (float)_cpu_usage->valuedouble;
			    ESP_LOGI(TAG, "CPU_usage: %.2f%%", cpu_usage);
			}

			if (cJSON_IsNumber(_cpu_temp)){
			    float cpu_temp = (float)_cpu_temp->valuedouble;
			    ESP_LOGI(TAG, "CPU_temp: %.2f C", cpu_temp);
			}

			if (cJSON_IsNumber(_ram_usage)) {
			    float ram_usage = (float)_ram_usage->valuedouble;
			    ESP_LOGI(TAG, "RAM_usage: %.2f%%", ram_usage);
			}

			if (cJSON_IsNumber(_ram_used)) {
			    double ram_used = ((double)_ram_used->valuedouble)/1073741824;
			    ESP_LOGI(TAG, "RAM_used: %.2f GB", ram_used);
			}

			if (cJSON_IsNumber(_ram_total)) {
			    double ram_total = ((double)_ram_total->valuedouble)/1073741824;
			    ESP_LOGI(TAG, "RAM_total: %.2f GB", ram_total);
			}

			if (cJSON_IsNumber(_gpu_usage)) {
			    float gpu_usage = (float)_gpu_usage->valuedouble;
			    ESP_LOGI(TAG, "GPU_usage: %.2f%%", gpu_usage);
			}

			if (cJSON_IsNumber(_gpu_memory_used)) {
			    double gpu_memory_used = ((double)_gpu_memory_used->valuedouble)/1024;
			    ESP_LOGI(TAG, "GPU_memory_used: %.2f GB", gpu_memory_used);
			}

			if (cJSON_IsNumber(_gpu_memory_total)) {
			    double gpu_memory_total = ((double)_gpu_memory_total->valuedouble)/1024;
			    ESP_LOGI(TAG, "gpu_memory_total: %.2f GB", gpu_memory_total);
			}

			if (cJSON_IsBool(_live_sign)) {
			    bool live_sign = cJSON_IsTrue(_live_sign);
			    ESP_LOGI(TAG, "LIVE_SIGN: %s", live_sign ? "true" : "false");
			}

			cJSON_Delete(root);
		    } else {
			ESP_LOGE(TAG, "JSON invalido");
		    }
		    ESP_LOGI(TAG, "====================================================");
		    message_index = 0;
		} else if (data [i] != '\r') {
		    if (message_index < RX_BUF_SIZE-1) {
			message[message_index] = (char)data[i];
			message_index++;
		    } else {
			ESP_LOGE(TAG, "Mensagem excedeu o limite do buffer");
			message_index = 0;
		    }
		}
	    }
	}
    }
}
