#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <stdint.h>
#include <stdlib.h>

#include "driver/uart.h" 
#include "driver/gpio.h"
#include "driver/spi_master.h"

#include "esp_log.h" 
#include "cJSON.h"
#include "esp_err.h"

#include "esp_netif_types.h"
#include "esp_wifi_types_generic.h"
#include "freertos/FreeRTOS.h"
#include "freertos/projdefs.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_heap_caps.h"

#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"

#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "nvs_flash.h"
#include "mqtt_client.h"
#include <inttypes.h>

#include "dht.h"

#include "portmacro.h"
#include "secrets.h"

/* =====================================================
   CONFIGURACAO DOS PINOS
   ===================================================== */

/* TFT ST7789 */
#define TFT_WIDTH 170
#define TFT_HEIGHT 320

#define TFT_SCLK GPIO_NUM_14
#define TFT_MOSI GPIO_NUM_13
#define TFT_CS GPIO_NUM_33
#define TFT_DC GPIO_NUM_21
#define TFT_RST GPIO_NUM_22

/* BLK deve ser alimentado conforme o circuito da placa.
   Nao conecte o backlight diretamente a um GPIO. */

/* Demais componentes */
#define PIN_DHT_DATA GPIO_NUM_32
#define PIN_RELAY GPIO_NUM_23
#define PIN_BUZZER GPIO_NUM_19
#define PIN_BUTTON GPIO_NUM_18

#define PIN_LED_GREEN GPIO_NUM_25
#define PIN_LED_YELLOW GPIO_NUM_26
#define PIN_LED_RED GPIO_NUM_27

#define UART_PC UART_NUM_0
#define UART_BAUD 115200
#define JSON_BUFFER_SIZE 1024

#define CPU_WARNING_C 80.0f
#define CPU_CRITICAL_C 89.0f

#define RELAY_ON_LEVEL 0
#define SIMULAR_DADOS_PC 0 //se 0, desativa

#define COLOR_BLACK 0x0000
#define COLOR_WHITE 0xFFFF
#define COLOR_RED 0xF800
#define COLOR_GREEN 0x07E0
#define COLOR_BLUE 0x001F
#define COLOR_YELLOW 0xFFE0
#define COLOR_CYAN 0x07FF
#define COLOR_GRAY 0x7BEF
#define COLOR_DARK 0x2104
#define COLOR_ORANGE 0xFD20

#define PC_WATCHDOG_TIMEOUT_SECONDS 40

/* =====================================================
   ESTRUTURAS DE DADOS
   ===================================================== */

typedef struct
{
    float cpu_usage;
    float cpu_temp;

    float ram_usage;
    float ram_used_gb;
    float ram_total_gb;

    float gpu_usage;
    float gpu_memory_used_gb;
    float gpu_memory_total_gb;

    bool cpu_temp_valid;
    bool gpu_usage_valid;
    bool gpu_memory_valid;
    bool pc_data_received;
} pc_metrics_t;

typedef struct
{
    float temperature;
    float humidity;
    bool valid;
} dht_metrics_t;

static pc_metrics_t pc = {0};
static dht_metrics_t dht = {0};
static volatile float simulated_cpu_temp = 35.0f;

static portMUX_TYPE data_mux = portMUX_INITIALIZER_UNLOCKED;
static SemaphoreHandle_t machine_situation_mutex = NULL;

static esp_lcd_panel_handle_t panel = NULL;
static esp_lcd_panel_io_handle_t panel_io = NULL;

static uint16_t *framebuffer = NULL;

static volatile int current_screen = 0;
static const int total_screens = 4;

static int64_t last_pc_data_time_us = 0;

static bool pc_frozen = false;

#define RX_BUF_SIZE 1024

/*
 * ================================================================
 * Configurações de WIFI e ADAFRUIT IO
 * ================================================================
 */
//#define WIFI_SSID "SSID"
//#define WIFI_PASS "PASSWORD"

//#define AIO_USER "USERNAME"
//#define AIO_KEY  "KEY"

//#define BROKER_URI "mqtt://address:port"

static const char *TAG = "SERIAL_RECEIVER";
static const char *TAG_WIFI = "WIFI";
static const char *TAG_MQTT = "MQTT";
static const char *TAG_UART_PC = "UART_PC";
static const char *TAG_DHT22 = "DHT22";

static esp_mqtt_client_handle_t mqtt_client = NULL;

static bool mqtt_connected = false;

static bool machine_state = true;

static char power_topic[128];

static void wifi_event_handler(
	void *arg,
	esp_event_base_t event_base,
	int32_t event_id,
	void *event_data);

static void mqtt_event_handler(
	void *handler_args,
	esp_event_base_t base,
	int32_t event_id,
	void *event_data);

static void initialize_mqtt(void);

static void initialize_nvs(void) { 
    esp_err_t ret = nvs_flash_init();

    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || 
	ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
	ESP_ERROR_CHECK(nvs_flash_erase());

	ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
}

static void initialize_net(void) {
    ESP_ERROR_CHECK(esp_netif_init());

    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_create_default_wifi_sta();
}

static void initialize_wifi_driver(void) {
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();

    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t wifi_config = {
	.sta = {
	    .ssid = WIFI_SSID,
	    .password = WIFI_PASS,
	    .threshold.authmode = WIFI_AUTH_WPA_PSK
	}
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    ESP_ERROR_CHECK(esp_event_handler_register(
		WIFI_EVENT,
		ESP_EVENT_ANY_ID,
		&wifi_event_handler,
		NULL));

    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, 
		IP_EVENT_STA_GOT_IP, 
		&wifi_event_handler, 
		NULL));

    ESP_ERROR_CHECK(esp_wifi_start());
}

static void wifi_event_handler(
	void *arg,
	esp_event_base_t event_base,
	int32_t event_id,
	void *event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
	ESP_LOGI(TAG_WIFI, "Driver Wi-Fi iniciado");
	ESP_ERROR_CHECK(esp_wifi_connect());
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
	ESP_LOGW(TAG_WIFI, "Wi-Fi desconectado");
	ESP_ERROR_CHECK(esp_wifi_connect());
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
	ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;

	ESP_LOGI(TAG_WIFI, "Conectado! Endereco IP: " IPSTR,
		IP2STR(&event->ip_info.ip));
	initialize_mqtt();
    } else {
	ESP_LOGI(TAG_WIFI, "Evento Wi-Fi nao tratado");
    }
}

static void initialize_mqtt(void) {
    if (mqtt_client != NULL) { 
	return;
    }
    esp_mqtt_client_config_t mqtt_cfg = {
	.broker.address.uri = BROKER_URI,
	.credentials.username = AIO_USER,
	.credentials.authentication.password = AIO_KEY
    };

    snprintf(power_topic, sizeof(power_topic), "%s/feeds/power", AIO_USER);

    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    if (mqtt_client == NULL) {
	ESP_LOGE(TAG_MQTT, "Falha ao inicializar cliente MQTT");
	return;
    }

    ESP_ERROR_CHECK(esp_mqtt_client_register_event(
		mqtt_client,
		ESP_EVENT_ANY_ID,
		mqtt_event_handler,
		NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(mqtt_client));
}

static void mqtt_event_handler (
	void *handler_args,
	esp_event_base_t base,
	int32_t event_id,
	void *event_data) {
    if (event_id == MQTT_EVENT_CONNECTED) {
	mqtt_connected = true;
	ESP_LOGI(TAG_MQTT, "Conectado ao broker MQTT");

	int msg_id = esp_mqtt_client_subscribe(mqtt_client, power_topic, 1);

	ESP_LOGI(TAG_MQTT, "Inscricao no topico power enviada. ID %d", msg_id);
    } else if (event_id == MQTT_EVENT_DISCONNECTED) {
	mqtt_connected = false;
	ESP_LOGW(TAG_MQTT, "Desconectado do broker MQTT");
    } else if (event_id == MQTT_EVENT_ERROR) {
	ESP_LOGE(TAG_MQTT, "Erro na conexao MQTT");
    } else if (event_id == MQTT_EVENT_DATA) {
	esp_mqtt_event_handle_t event = event_data;

	ESP_LOGI(TAG_MQTT, "Mensagem MQTT recebida");
	if (event->data_len == 1 && event->data[0] == '1') {
	   machine_state = !machine_state;
	   ESP_LOGI(TAG_UART_PC, "%s", machine_state ? ">>> Maquina ligando" : ">>> Maquina desligando");
	   gpio_set_level(PIN_RELAY, machine_state ? RELAY_ON_LEVEL : !RELAY_ON_LEVEL);
	}
    } else {
	ESP_LOGI(TAG_MQTT, "Evento MQTT: %" PRId32, event_id);
    }
}

static int publish_mqtt(const char *topic, const char *message) {
    if (mqtt_client == NULL) {
	ESP_LOGE(TAG_MQTT, "Cliente MQTT nao inicializado");
	return -1;
    }

    if (!mqtt_connected) {
	ESP_LOGW(TAG_MQTT, "Broker MQTT desconectado. Publicacao ignorada");
	return -1;
    }
    int msg_id = esp_mqtt_client_publish(mqtt_client, topic, message, 0, 1, 0);

    if (msg_id < 0) {
	ESP_LOGE(TAG_MQTT, "Falha ao publicar mensagem MQTT");
    }
    return msg_id;
}

static void publish_json_number(cJSON *root, const char *json_key, const char *feed_name) {
    cJSON *item = cJSON_GetObjectItem(root, json_key);

    if (!cJSON_IsNumber(item)) {
	return;
    }

    char payload[24];
    snprintf(payload, sizeof(payload), "%.2f", item->valuedouble);

    char topic[128];
    snprintf(topic, sizeof(topic), "%s/feeds/%s", AIO_USER, feed_name);

    publish_mqtt(topic, payload);
}

static void publish_dht_metrics(void)
{
    dht_metrics_t snapshot;

    portENTER_CRITICAL(&data_mux);
    snapshot = dht;
    portEXIT_CRITICAL(&data_mux);

    if (!snapshot.valid)
    {
        ESP_LOGW(TAG_DHT22, "DHT22 ainda nao possui leitura valida");
        return;
    }
    ESP_LOGI(TAG_DHT22, "Leitura DHT22: %.1f C | %.1f%%", snapshot.temperature, snapshot.humidity);

    char temp_payload[16];
    char hum_payload[16];

    char temp_topic[64];
    char hum_topic[64];

    snprintf(temp_payload, sizeof(temp_payload),
             "%.1f", snapshot.temperature);

    snprintf(hum_payload, sizeof(hum_payload),
             "%.1f", snapshot.humidity);

    snprintf(temp_topic, sizeof(temp_topic),
             "%s/feeds/dht-temp", AIO_USER);

    snprintf(hum_topic, sizeof(hum_topic),
             "%s/feeds/dht-umid", AIO_USER);

    int temp_msg_id = publish_mqtt(temp_topic, temp_payload);
    int hum_msg_id = publish_mqtt(hum_topic, hum_payload);

    ESP_LOGI(TAG, "DHT Temperatura: msg_id = %d", temp_msg_id);
    ESP_LOGI(TAG, "DHT Umidade: msg_id = %d", hum_msg_id);
}

/* =====================================================
   FUNCOES GRAFICAS
   ===================================================== */

static void fill_screen(uint16_t color)
{
    for (int i = 0; i < TFT_WIDTH * TFT_HEIGHT; i++)
    {
        framebuffer[i] = color;
    }
}

static void draw_pixel(int x, int y, uint16_t color)
{
    if (x < 0 || x >= TFT_WIDTH ||
        y < 0 || y >= TFT_HEIGHT)
    {
        return;
    }

    framebuffer[y * TFT_WIDTH + x] = color;
}

static void draw_rect(int x, int y, int w, int h,
                      uint16_t color)
{
    for (int j = y; j < y + h; j++)
    {
        for (int i = x; i < x + w; i++)
        {
            draw_pixel(i, j, color);
        }
    }
}

/* Fonte 5x7: letras maiusculas, numeros e simbolos. */
static const uint8_t *get_glyph(char c)
{
    static const uint8_t blank[5] = {0, 0, 0, 0, 0};

    static const uint8_t font[][5] = {
        {0x3E, 0x51, 0x49, 0x45, 0x3E}, /* 0 */
        {0x00, 0x42, 0x7F, 0x40, 0x00}, /* 1 */
        {0x42, 0x61, 0x51, 0x49, 0x46}, /* 2 */
        {0x21, 0x41, 0x45, 0x4B, 0x31}, /* 3 */
        {0x18, 0x14, 0x12, 0x7F, 0x10}, /* 4 */
        {0x27, 0x45, 0x45, 0x45, 0x39}, /* 5 */
        {0x3C, 0x4A, 0x49, 0x49, 0x30}, /* 6 */
        {0x01, 0x71, 0x09, 0x05, 0x03}, /* 7 */
        {0x36, 0x49, 0x49, 0x49, 0x36}, /* 8 */
        {0x06, 0x49, 0x49, 0x29, 0x1E}, /* 9 */
        {0x7E, 0x11, 0x11, 0x11, 0x7E}, /* A */
        {0x7F, 0x49, 0x49, 0x49, 0x36}, /* B */
        {0x3E, 0x41, 0x41, 0x41, 0x22}, /* C */
        {0x7F, 0x41, 0x41, 0x22, 0x1C}, /* D */
        {0x7F, 0x49, 0x49, 0x49, 0x41}, /* E */
        {0x7F, 0x09, 0x09, 0x09, 0x01}, /* F */
        {0x3E, 0x41, 0x49, 0x49, 0x7A}, /* G */
        {0x7F, 0x08, 0x08, 0x08, 0x7F}, /* H */
        {0x00, 0x41, 0x7F, 0x41, 0x00}, /* I */
        {0x20, 0x40, 0x41, 0x3F, 0x01}, /* J */
        {0x7F, 0x08, 0x14, 0x22, 0x41}, /* K */
        {0x7F, 0x40, 0x40, 0x40, 0x40}, /* L */
        {0x7F, 0x02, 0x0C, 0x02, 0x7F}, /* M */
        {0x7F, 0x04, 0x08, 0x10, 0x7F}, /* N */
        {0x3E, 0x41, 0x41, 0x41, 0x3E}, /* O */
        {0x7F, 0x09, 0x09, 0x09, 0x06}, /* P */
        {0x3E, 0x41, 0x51, 0x21, 0x5E}, /* Q */
        {0x7F, 0x09, 0x19, 0x29, 0x46}, /* R */
        {0x46, 0x49, 0x49, 0x49, 0x31}, /* S */
        {0x01, 0x01, 0x7F, 0x01, 0x01}, /* T */
        {0x3F, 0x40, 0x40, 0x40, 0x3F}, /* U */
        {0x1F, 0x20, 0x40, 0x20, 0x1F}, /* V */
        {0x3F, 0x40, 0x38, 0x40, 0x3F}, /* W */
        {0x63, 0x14, 0x08, 0x14, 0x63}, /* X */
        {0x07, 0x08, 0x70, 0x08, 0x07}, /* Y */
        {0x61, 0x51, 0x49, 0x45, 0x43}, /* Z */
    };

    if (c >= '0' && c <= '9')
        return font[c - '0'];
    if (c >= 'A' && c <= 'Z')
        return font[10 + c - 'A'];

    switch (c)
    {
    case ':':
    {
        static const uint8_t g[5] = {0, 0x36, 0x36, 0, 0};
        return g;
    }
    case '.':
    {
        static const uint8_t g[5] = {0, 0x60, 0x60, 0, 0};
        return g;
    }
    case '%':
    {
        static const uint8_t g[5] = {0x63, 0x13, 0x08, 0x64, 0x63};
        return g;
    }
    case '-':
    {
        static const uint8_t g[5] = {0x08, 0x08, 0x08, 0x08, 0x08};
        return g;
    }
    case '/':
    {
        static const uint8_t g[5] = {0x20, 0x10, 0x08, 0x04, 0x02};
        return g;
    }
    case ' ':
        return blank;
    default:
        return blank;
    }
}

static void draw_char(int x, int y, char c,
                      uint16_t color, int scale)
{
    const uint8_t *glyph = get_glyph(c);

    for (int col = 0; col < 5; col++)
    {
        for (int row = 0; row < 7; row++)
        {
            if (glyph[col] & (1 << row))
            {
                draw_rect(x + col * scale,
                          y + row * scale,
                          scale, scale, color);
            }
        }
    }
}

static void draw_text(int x, int y, const char *text,
                      uint16_t color, int scale)
{
    while (*text)
    {
        char c = *text++;

        if (c >= 'a' && c <= 'z')
        {
            c -= 32;
        }

        draw_char(x, y, c, color, scale);
        x += 6 * scale;
    }
}

static void draw_bar(int x, int y, int width,
                     float percentage, uint16_t color)
{
    if (percentage < 0)
        percentage = 0;
    if (percentage > 100)
        percentage = 100;

    draw_rect(x, y, width, 12, COLOR_DARK);

    int filled = (int)(width * percentage / 100.0f);

    if (filled > 0)
    {
        draw_rect(x, y, filled, 12, color);
    }
}

static void refresh_display(void)
{
    ESP_ERROR_CHECK(
        esp_lcd_panel_draw_bitmap(
            panel, 0, 0, TFT_WIDTH, TFT_HEIGHT,
            framebuffer));
}

/* =====================================================
   INICIALIZACAO DO ST7789
   ===================================================== */

static esp_err_t tft_init(void)
{
    ESP_LOGI(TAG, "Iniciando inicializacao do display");

    framebuffer = heap_caps_malloc(
        TFT_WIDTH * TFT_HEIGHT * sizeof(uint16_t),
        MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);

    if (!framebuffer)
    {
        ESP_LOGE(TAG, "Falha ao alocar framebuffer");
        return ESP_ERR_NO_MEM;
    }

    spi_bus_config_t buscfg = {
        .sclk_io_num = TFT_SCLK,
        .mosi_io_num = TFT_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = TFT_WIDTH * TFT_HEIGHT * 2,
    };

    ESP_ERROR_CHECK(
        spi_bus_initialize(SPI2_HOST, &buscfg, SPI_DMA_CH_AUTO));

	ESP_LOGI(TAG, "Barramento SPI inicializado");

	esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = TFT_DC,
        .cs_gpio_num = TFT_CS,
        .pclk_hz = 20 * 1000 * 1000,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 10,
    };

    ESP_ERROR_CHECK(
        esp_lcd_new_panel_io_spi(
            (esp_lcd_spi_bus_handle_t)SPI2_HOST,
            &io_config,
            &panel_io));

    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = TFT_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };

    ESP_LOGI(TAG, "Interface SPI do display criada");

    ESP_ERROR_CHECK(
        esp_lcd_new_panel_st7789(
            panel_io,
            &panel_config,
            &panel));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));

    /* Ajuste inicial da orientacao e da area visivel.
       Se houver deslocamento, sera necessario ajustar o gap. */
    ESP_ERROR_CHECK(
        esp_lcd_panel_set_gap(panel, 35, 0));

    ESP_ERROR_CHECK(
        esp_lcd_panel_disp_on_off(panel, true));

     ESP_LOGI(TAG, "Painel ST7789 inicializado");

    ESP_LOGI(TAG, "Desenhando tela vermelha");
    fill_screen(COLOR_BLACK);
    refresh_display();

    ESP_LOGI(TAG, "Teste de desenho finalizado");

    ESP_LOGI(TAG, "TFT ST7789 inicializado: %dx%d",
             TFT_WIDTH, TFT_HEIGHT);

    return ESP_OK;
}

/* =====================================================
   DHT22 - SENSOR DE TEMPERATURA E UMIDADE
   ===================================================== */

static bool dht22_read(float *temperature, float *humidity)
{
    esp_err_t err = dht_read_float_data(
        DHT_TYPE_AM2301,
        PIN_DHT_DATA,
        humidity,
        temperature);

    if (err != ESP_OK)
    {
        ESP_LOGW(TAG_DHT22, "Erro na leitura do DHT22: %s",
                 esp_err_to_name(err));
        return false;
    }

    return true;
}

static void dht_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(2000));
    while (1)
    {
        float temp = 0;
        float hum = 0;

        bool ok = dht22_read(&temp, &hum);

        if (ok)
        {
	    portENTER_CRITICAL(&data_mux);
            dht.temperature = temp;
            dht.humidity = hum;
            dht.valid = true;
	    portEXIT_CRITICAL(&data_mux);
        }
        else
        {
            ESP_LOGW(TAG_DHT22, "Falha na leitura do DHT22");

            // Mantém a última leitura válida no display.
            // Não apaga os dados por causa de uma falha isolada.
        }

        vTaskDelay(pdMS_TO_TICKS(2500));
    }
}

/* =====================================================
   RECEBIMENTO DOS DADOS DO COMPUTADOR
   ===================================================== */

static void update_pc_metrics(const char *json)
{
    cJSON *root = cJSON_Parse(json);

    if (!cJSON_IsObject(root)) {
        ESP_LOGW(TAG_UART_PC, "JSON invalido ou nao e um objeto");
	cJSON_Delete(root);
        return;
    }

    portENTER_CRITICAL(&data_mux);
    last_pc_data_time_us = esp_timer_get_time();
    portEXIT_CRITICAL(&data_mux);

    pc_metrics_t next = {0};

    cJSON *item;

    item = cJSON_GetObjectItem(root, "cpu_usage");
    if (cJSON_IsNumber(item))
    {
        next.cpu_usage = item->valuedouble;
    }

    item = cJSON_GetObjectItem(root, "cpu_temp");
    if (cJSON_IsNumber(item))
    {
        next.cpu_temp = item->valuedouble;
        next.cpu_temp_valid = true;
    }

    item = cJSON_GetObjectItem(root, "ram_usage");
    if (cJSON_IsNumber(item))
    {
        next.ram_usage = item->valuedouble;
    }

    item = cJSON_GetObjectItem(root, "ram_used");
    if (cJSON_IsNumber(item))
    {
        next.ram_used_gb = item->valuedouble / 1073741824.0;
    }

    item = cJSON_GetObjectItem(root, "ram_total");
    if (cJSON_IsNumber(item))
    {
        next.ram_total_gb = item->valuedouble / 1073741824.0;
    }

    item = cJSON_GetObjectItem(root, "gpu_usage");
    if (cJSON_IsNumber(item))
    {
        next.gpu_usage = item->valuedouble;
        next.gpu_usage_valid = true;
    }

    item = cJSON_GetObjectItem(root, "gpu_memory_used");
    if (cJSON_IsNumber(item))
    {
        next.gpu_memory_used_gb = item->valuedouble / 1024.0;
        next.gpu_memory_valid = true;
    }

    item = cJSON_GetObjectItem(root, "gpu_memory_total");
    if (cJSON_IsNumber(item))
    {
        next.gpu_memory_total_gb = item->valuedouble / 1024.0;
    }
    cJSON *nivel_item = cJSON_GetObjectItem(root, "nivel");

    cJSON *live_item = cJSON_GetObjectItem(root, "live_sign");

    const char *nivel = cJSON_IsString(nivel_item)
			    ? nivel_item->valuestring
			    : "DESCONHECIDO";

    const char *live_status = cJSON_IsTrue(live_item)
				  ? "ATIVO"
				  : "INATIVO";

    if (cJSON_IsString(nivel_item)) {
	char nivel_topic[128];

	snprintf(nivel_topic, sizeof(nivel_topic), "%s/feeds/machine-situation", AIO_USER);

	if(xSemaphoreTake(machine_situation_mutex, portMAX_DELAY) == pdTRUE) {
	    int msg_id = publish_mqtt(nivel_topic, nivel);
	    if (msg_id >= 0) {
		portENTER_CRITICAL(&data_mux);
		bool was_frozen = pc_frozen;
		pc_frozen = false;
		portEXIT_CRITICAL(&data_mux);

		if (was_frozen) {
		    ESP_LOGI(TAG_UART_PC, "Comunicacao com PC restabelecida.");
		}
	    }
	    xSemaphoreGive(machine_situation_mutex);
	}
    }

    ESP_LOGI(TAG_UART_PC, "===== DADOS DO COMPUTADOR =====");

    ESP_LOGI(TAG_UART_PC, "CPU: %.1f%% | %.1f C",
	     next.cpu_usage, next.cpu_temp);

    ESP_LOGI(TAG_UART_PC, "RAM: %.1f%% | %.2f / %.2f GB",
	     next.ram_usage,
	     next.ram_used_gb,
	     next.ram_total_gb);

    if (next.gpu_usage_valid) {
	ESP_LOGI(TAG_UART_PC, "GPU: %.1f%% | %.1f C",
		 next.gpu_usage,
		 cJSON_GetObjectItem(root, "gpu_temp")->valuedouble);
    }

    if (next.gpu_memory_valid) {
	ESP_LOGI(TAG_UART_PC, "VRAM: %.2f / %.2f GB",
		 next.gpu_memory_used_gb,
		 next.gpu_memory_total_gb);
    }

    ESP_LOGI(TAG_UART_PC, "NIVEL: %s", nivel);
    ESP_LOGI(TAG_UART_PC, "LIVE SIGN: %s", live_status);

    ESP_LOGI(TAG_UART_PC, "===============================");

    publish_json_number(root, "cpu_usage", "cpu-uso");
    publish_json_number(root, "cpu_temp", "cpu-temp");
    publish_json_number(root, "ram_usage", "ram-uso");
    publish_json_number(root, "gpu_usage", "gpu-uso");
    publish_json_number(root, "gpu_temp", "gpu-temp");
    publish_dht_metrics();

    item = cJSON_GetObjectItem(root, "live_sign");

    if (cJSON_IsBool(item)) {
	static bool previous_live_sign = false;

	bool live_sign = cJSON_IsTrue(item);

	char payload[2];
	snprintf(payload, sizeof(payload), "%d", previous_live_sign!=live_sign);

	char topic[128];
	snprintf(topic, sizeof(topic), "%s/feeds/live-sign", AIO_USER);

	publish_mqtt(topic, payload);

	previous_live_sign = live_sign;
    }

    next.pc_data_received = true;

    portENTER_CRITICAL(&data_mux);
    pc = next;
    portEXIT_CRITICAL(&data_mux);

    ESP_LOGI(TAG, "Recebido PC");
    cJSON_Delete(root);
}

static void uart_pc_task(void *arg)
{
    uint8_t rx[256];
    char line[JSON_BUFFER_SIZE];
    size_t pos = 0;

    while (1)
    {
        int len = uart_read_bytes(
            UART_PC, rx, sizeof(rx), pdMS_TO_TICKS(100));

        for (int i = 0; i < len; i++)
        {
            if (rx[i] == '\n')
            {
                line[pos] = '\0';

                if (pos > 0)
                {
                    update_pc_metrics(line);
                }

                pos = 0;
            }
            else if (rx[i] != '\r')
            {
                if (pos < sizeof(line) - 1)
                {
                    line[pos++] = rx[i];
                }
                else
                {
                    pos = 0;
                }
            }
        }
    }
}
/* =====================================================
   SIMULACAO DE AUMENTO DA TEMPERATURA DA CPU
   ===================================================== */

static void simulation_task(void *arg)
{
    while (1)
    {

        ESP_LOGI(TAG, "INICIANDO SIMULACAO DE TEMPERATURA");

        for (int temp = 35; temp <= 95; temp += 5)
        {

            simulated_cpu_temp = (float)temp;

            ESP_LOGI(TAG,
                     "TEMPERATURA SIMULADA: %d C",
                     temp);

            if (temp < 80)
            {
                ESP_LOGI(TAG, "ESTADO NORMAL - LED VERDE");
            }
            else if (temp < 89)
            {
                ESP_LOGW(TAG, "ESTADO DE ALERTA - LED AMARELO");
            }
            else
            {
                ESP_LOGE(TAG, "ESTADO CRITICO - LED VERMELHO");
            }

            vTaskDelay(pdMS_TO_TICKS(1000));
        }

        ESP_LOGE(TAG, "MANTENDO TEMPERATURA CRITICA POR 5 SEGUNDOS");

        vTaskDelay(pdMS_TO_TICKS(5000));

        simulated_cpu_temp = 35.0f;

        ESP_LOGI(TAG, "REINICIANDO SIMULACAO");

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

/* =====================================================
   HARDWARE
   ===================================================== */

static void hardware_init(void)
{
    gpio_config_t outputs = {
        .pin_bit_mask =
            (1ULL << PIN_RELAY) |
            (1ULL << PIN_BUZZER) |
            (1ULL << PIN_LED_GREEN) |
            (1ULL << PIN_LED_YELLOW) |
            (1ULL << PIN_LED_RED),

        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_ERROR_CHECK(gpio_config(&outputs));

    gpio_config_t inputs = {
        .pin_bit_mask = (1ULL << PIN_BUTTON),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    ESP_ERROR_CHECK(gpio_config(&inputs));

    gpio_set_level(PIN_RELAY, RELAY_ON_LEVEL);
    gpio_set_level(PIN_BUZZER, 0);

    gpio_set_level(PIN_LED_GREEN, 1);
    gpio_set_level(PIN_LED_YELLOW, 0);
    gpio_set_level(PIN_LED_RED, 0);
}

static void button_task(void *arg)
{
    int previous = 1;

    while (1)
    {
        int current = gpio_get_level(PIN_BUTTON);

        if (previous == 1 && current == 0)
        {
            vTaskDelay(pdMS_TO_TICKS(35));

            if (gpio_get_level(PIN_BUTTON) == 0)
            {
                current_screen =
                    (current_screen + 1) % total_screens;

                ESP_LOGI(TAG, "Tela: %d", current_screen + 1);

                while (gpio_get_level(PIN_BUTTON) == 0)
                {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            }
        }

        previous = current;

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void alert_task(void *arg)
{
    while (1)
    {

        pc_metrics_t p;

	portENTER_CRITICAL(&data_mux);
	p = pc;
	portEXIT_CRITICAL(&data_mux);

#if SIMULAR_DADOS_PC
        if (!p.pc_data_received)
        {
            p.cpu_temp = simulated_cpu_temp;
            p.cpu_temp_valid = true;
        }
#endif

        bool critical =
            p.cpu_temp_valid &&
            p.cpu_temp >= CPU_CRITICAL_C;

        bool warning =
            p.cpu_temp_valid &&
            p.cpu_temp >= CPU_WARNING_C &&
            p.cpu_temp < CPU_CRITICAL_C;

        /* Controle do rele */
        gpio_set_level(
            PIN_RELAY,
            critical ? !RELAY_ON_LEVEL : RELAY_ON_LEVEL);

        /* Controle dos LEDs */
        gpio_set_level(PIN_LED_GREEN, !warning && !critical);
        gpio_set_level(PIN_LED_YELLOW, warning);
        gpio_set_level(PIN_LED_RED, critical);

        /* Controle do buzzer */
        if (critical)
        {

            // Temperatura critica: buzzer continuo
            gpio_set_level(PIN_BUZZER, 1);
        }
        else if (warning)
        {

            // Temperatura de alerta: buzzer intermitente
            gpio_set_level(PIN_BUZZER, 1);
            vTaskDelay(pdMS_TO_TICKS(150));
            gpio_set_level(PIN_BUZZER, 0);
        }
        else
        {

            // Temperatura normal
            gpio_set_level(PIN_BUZZER, 0);
        }

        vTaskDelay(pdMS_TO_TICKS(200));
    }
}
/* =====================================================
   INTERFACE DO DISPLAY
   ===================================================== */

static void display_header(const char *title)
{
    fill_screen(COLOR_BLACK);

    draw_rect(0, 0, TFT_WIDTH, 34, COLOR_DARK);

    draw_text(8, 10, "PC MONITOR",
              COLOR_CYAN, 1);

    draw_text(8, 45, title,
              COLOR_WHITE, 2);

    draw_rect(8, 66, TFT_WIDTH - 16, 2,
              COLOR_CYAN);
}

static void display_task(void *arg)
{
    char value[32];

    while (1)
    {
        pc_metrics_t p;
        dht_metrics_t h;

	portENTER_CRITICAL(&data_mux);
	p = pc;
	h = dht;
	portEXIT_CRITICAL(&data_mux);

#if SIMULAR_DADOS_PC
        if (!p.pc_data_received)
        {

            p.cpu_usage = 24.0f;
            p.cpu_temp = simulated_cpu_temp;
            p.cpu_temp_valid = true;

            p.ram_usage = 56.0f;
            p.ram_used_gb = 8.4f;
            p.ram_total_gb = 16.0f;

            p.gpu_usage = 12.0f;
            p.gpu_usage_valid = true;

            p.gpu_memory_used_gb = 1.2f;
            p.gpu_memory_total_gb = 4.0f;
            p.gpu_memory_valid = true;
        }
#endif

        switch (current_screen)
        {

        /* CPU */
        case 0:
            display_header("CPU");

            draw_text(10, 90, "USO",
                      COLOR_GRAY, 1);

            snprintf(value, sizeof(value),
                     "%.1f%%", p.cpu_usage);

            draw_text(10, 110, value,
                      COLOR_GREEN, 3);

            draw_bar(10, 145, 145,
                     p.cpu_usage, COLOR_GREEN);

            draw_text(10, 190, "TEMP",
                      COLOR_GRAY, 1);

            if (p.cpu_temp_valid)
            {
                snprintf(value, sizeof(value),
                         "%.1f C", p.cpu_temp);

                uint16_t temp_color =
                    p.cpu_temp >= CPU_CRITICAL_C
                        ? COLOR_RED
                    : p.cpu_temp >= CPU_WARNING_C
                        ? COLOR_YELLOW
                        : COLOR_CYAN;

                draw_text(10, 210, value,
                          temp_color, 3);
            }
            else
            {
                draw_text(10, 210, "SEM DADO",
                          COLOR_RED, 2);
            }

            break;

        /* RAM */
        case 1:
            display_header("RAM");

            draw_text(10, 95, "UTILIZACAO",
                      COLOR_GRAY, 1);

            snprintf(value, sizeof(value),
                     "%.1f%%", p.ram_usage);

            draw_text(10, 120, value,
                      COLOR_CYAN, 3);

            draw_bar(10, 165, 145,
                     p.ram_usage, COLOR_CYAN);

            draw_text(10, 205, "MEMORIA GB",
                      COLOR_GRAY, 1);

            snprintf(value, sizeof(value),
                     "%.1f/%.1f",
                     p.ram_used_gb,
                     p.ram_total_gb);

            draw_text(10, 230, value,
                      COLOR_WHITE, 2);

            break;

        /* GPU */
        case 2:
            display_header("GPU");

            draw_text(10, 95, "UTILIZACAO",
                      COLOR_GRAY, 1);

            if (p.gpu_usage_valid)
            {
                snprintf(value, sizeof(value),
                         "%.1f%%", p.gpu_usage);

                draw_text(10, 120, value,
                          COLOR_ORANGE, 3);

                draw_bar(10, 165, 145,
                         p.gpu_usage, COLOR_ORANGE);
            }
            else
            {
                draw_text(10, 120, "SEM DADO",
                          COLOR_RED, 2);
            }

            draw_text(10, 205, "VRAM GB",
                      COLOR_GRAY, 1);

            if (p.gpu_memory_valid)
            {
                snprintf(value, sizeof(value),
                         "%.1f/%.1f",
                         p.gpu_memory_used_gb,
                         p.gpu_memory_total_gb);

                draw_text(10, 230, value,
                          COLOR_WHITE, 2);
            }
            else
            {
                draw_text(10, 230, "SEM DADO",
                          COLOR_RED, 2);
            }

            break;

        /* AMBIENTE */
        default:
            display_header("AMBIENTE");

            draw_text(10, 100, "TEMPERATURA",
                      COLOR_GRAY, 1);

            if (h.valid)
            {
                snprintf(value, sizeof(value),
                         "%.1f C", h.temperature);

                draw_text(10, 125, value,
                          COLOR_YELLOW, 3);

                draw_text(10, 200, "UMIDADE",
                          COLOR_GRAY, 1);

                snprintf(value, sizeof(value),
                         "%.1f%%", h.humidity);

                draw_text(10, 225, value,
                          COLOR_CYAN, 3);
            }
            else
            {
                draw_text(10, 140, "DHT22",
                          COLOR_RED, 2);

                draw_text(10, 175, "SEM LEITURA",
                          COLOR_RED, 1);
            }

            break;
        }

        draw_rect(0, 300, TFT_WIDTH, 20, COLOR_DARK);

        draw_text(8, 306, "BOTAO: TROCAR",
                  COLOR_WHITE, 1);

        refresh_display();

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

static void pc_watchdog_task(void *pvParameters) {
    const int64_t timeout_us =
        (int64_t)PC_WATCHDOG_TIMEOUT_SECONDS * 1000000LL;

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (xSemaphoreTake(machine_situation_mutex, portMAX_DELAY) != pdTRUE)
            continue;

        int64_t last_time;
        bool already_frozen;

        portENTER_CRITICAL(&data_mux);
        last_time = last_pc_data_time_us;
        already_frozen = pc_frozen;
        portEXIT_CRITICAL(&data_mux);

        if (last_time != 0 && !already_frozen) {
            int64_t current_time = esp_timer_get_time();

            if ((current_time - last_time) >= timeout_us) {
                char topic[128];

                snprintf(topic, sizeof(topic),
                         "%s/feeds/machine-situation", AIO_USER);

                int msg_id = publish_mqtt(topic, "TRAVADO");

                if (msg_id >= 0) {
                    portENTER_CRITICAL(&data_mux);
                    pc_frozen = true;
                    portEXIT_CRITICAL(&data_mux);

                    ESP_LOGW(TAG_UART_PC,
                             "WATCHDOG: PC TRAVADO. Comunicacao interrompida.");
                }
            }
        }
        xSemaphoreGive(machine_situation_mutex);
    }
}

void app_main() {
    esp_log_level_set("*", ESP_LOG_NONE);
    esp_log_level_set("WIFI", ESP_LOG_INFO);
    esp_log_level_set("MQTT", ESP_LOG_INFO);
    esp_log_level_set("UART_PC", ESP_LOG_INFO);
    esp_log_level_set("DHT22", ESP_LOG_INFO);


    initialize_nvs();
    initialize_net();
    initialize_wifi_driver();

    hardware_init();

    const uart_config_t uart_config = {
	.baud_rate = 115200,
	.data_bits = UART_DATA_8_BITS,
	.parity = UART_PARITY_DISABLE,
	.stop_bits = UART_STOP_BITS_1,
	.flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
	.source_clk = UART_SCLK_DEFAULT
    };

    ESP_ERROR_CHECK(uart_driver_install(UART_PC, RX_BUF_SIZE*2, 0, 0, NULL, 0));

    ESP_ERROR_CHECK(uart_param_config(UART_PC, &uart_config));

    ESP_LOGI(TAG, "Iniciando monitor de PC com TFT ST7789");

    ESP_ERROR_CHECK(tft_init());

    machine_situation_mutex = xSemaphoreCreateMutex();

    if (machine_situation_mutex == NULL) {
	ESP_LOGE(TAG, "Falha ao criar mutex do estado da máquina");
	return;
    }

    xTaskCreate(uart_pc_task, "uart_pc", 4096, NULL, 5, NULL);
    xTaskCreate(dht_task, "dht", 4096, NULL, 5, NULL);
    xTaskCreate(button_task, "button", 2048, NULL, 5, NULL);
    xTaskCreate(alert_task, "alert", 2048, NULL, 6, NULL);
    xTaskCreate(display_task, "display", 4096, NULL, 4, NULL);
    xTaskCreate(pc_watchdog_task, "pc_watchdog", 3072, NULL, 5, NULL);
    if (SIMULAR_DADOS_PC) {
	xTaskCreate(simulation_task, "simulation", 2048, NULL, 5, NULL);
    }

}
