#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "esp_netif.h"
#include "mqtt_client.h"
#include "driver/gpio.h"
#include "cJSON.h"

// ==============================================================================
// CONFIGURAÇÕES DE WI-FI E BROKER MQTT DO IMD
// ==============================================================================
#define WIFI_SSID       "NOME_DA_REDE_WIFI"
#define WIFI_PASS       "SENHA_DO_WIFI"
#define BROKER_URI      "mqtt://ENDERECO_DO_BROKER_IMD:1883"
#define MQTT_TOPIC      "imd0904/hub_termico/telemetria"

// ==============================================================================
// MAPEAMENTO DE PINOS 
// ==============================================================================
#define PIN_LED_VERDE       GPIO_NUM_25
#define PIN_LED_AMARELO     GPIO_NUM_26
#define PIN_LED_VERMELHO    GPIO_NUM_27
#define PIN_BUZZER          GPIO_NUM_14
#define PIN_BOTAO           GPIO_NUM_33   // Ligado entre o pino e o GND (usa pull-up interno)
#define PIN_RELE            GPIO_NUM_32

// Módulos relé azuis de 2 canais geralmente acionam em nível BAIXO (0).

#define RELE_ACIONADO       0
#define RELE_DESACIONADO    1


#define TEMP_ATENCAO        70.0f
#define TEMP_CRITICA        85.0f

static const char *TAG = "HUB_TERMICO";

// Estados globais do sistema
static bool mqtt_iniciado = false;
static bool corte_emergencia_travado = false;
static bool buzzer_silenciado = false;

// ==============================================================================
// CONTROLE DE ATUADORES (LEDS, BUZZER E RELÉ)
// ==============================================================================
static void configurar_gpios(void) {
    gpio_config_t io_out = {
        .pin_bit_mask = (1ULL << PIN_LED_VERDE) |
                        (1ULL << PIN_LED_AMARELO) |
                        (1ULL << PIN_LED_VERMELHO) |
                        (1ULL << PIN_BUZZER) |
                        (1ULL << PIN_RELE),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_out);

    gpio_config_t io_in = {
        .pin_bit_mask = (1ULL << PIN_BOTAO),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE
    };
    gpio_config(&io_in);

    // Estado inicial seguro: LED verde ligado, relé desacionado (energia passando via COM/NF)
    gpio_set_level(PIN_LED_VERDE, 1);
    gpio_set_level(PIN_LED_AMARELO, 0);
    gpio_set_level(PIN_LED_VERMELHO, 0);
    gpio_set_level(PIN_BUZZER, 0);
    gpio_set_level(PIN_RELE, RELE_DESACIONADO);
}

static void atualizar_atuadores(const char *nivel) {
    // Se o corte de emergência já disparou, mantém o relé aberto até pressionar o botão
    if (corte_emergencia_travado) {
        gpio_set_level(PIN_LED_VERDE, 0);
        gpio_set_level(PIN_LED_AMARELO, 0);
        gpio_set_level(PIN_LED_VERMELHO, 1);
        gpio_set_level(PIN_RELE, RELE_ACIONADO);
        gpio_set_level(PIN_BUZZER, buzzer_silenciado ? 0 : 1);
        return;
    }

    if (strcmp(nivel, "CRITICO") == 0) {
        corte_emergencia_travado = true;
        buzzer_silenciado = false;

        gpio_set_level(PIN_LED_VERDE, 0);
        gpio_set_level(PIN_LED_AMARELO, 0);
        gpio_set_level(PIN_LED_VERMELHO, 1);
        gpio_set_level(PIN_RELE, RELE_ACIONADO);   // Abre o contato NF e corta a energia do PC
        gpio_set_level(PIN_BUZZER, 1);

        ESP_LOGE(TAG, "ALERTA CRITICO! Energia interrompida pelo rele.");
    } else if (strcmp(nivel, "ATENCAO") == 0) {
        gpio_set_level(PIN_LED_VERDE, 0);
        gpio_set_level(PIN_LED_AMARELO, 1);
        gpio_set_level(PIN_LED_VERMELHO, 0);
        gpio_set_level(PIN_RELE, RELE_DESACIONADO);
        gpio_set_level(PIN_BUZZER, 0);
    } else {
        // Estado NORMAL
        buzzer_silenciado = false;
        gpio_set_level(PIN_LED_VERDE, 1);
        gpio_set_level(PIN_LED_AMARELO, 0);
        gpio_set_level(PIN_LED_VERMELHO, 0);
        gpio_set_level(PIN_RELE, RELE_DESACIONADO);
        gpio_set_level(PIN_BUZZER, 0);
    }
}

// ==============================================================================
// PARSER DO JSON RECEBIDO VIA MQTT
// ==============================================================================
static void processar_telemetria(const char *payload, int len) {
    cJSON *root = cJSON_ParseWithLength(payload, len);
    if (root == NULL) {
        ESP_LOGE(TAG, "JSON invalido recebido via MQTT");
        return;
    }

    float cpu_usage = 0.0f;
    float cpu_temp  = 0.0f;
    float ram_usage = 0.0f;
    float gpu_usage = 0.0f;
    float gpu_temp  = 0.0f;
    const char *nivel = "NORMAL";

    cJSON *_cpu_usage = cJSON_GetObjectItem(root, "cpu_usage");
    cJSON *_cpu_temp  = cJSON_GetObjectItem(root, "cpu_temp");
    cJSON *_ram_usage = cJSON_GetObjectItem(root, "ram_usage");
    cJSON *_ram_used  = cJSON_GetObjectItem(root, "ram_used");
    cJSON *_ram_total = cJSON_GetObjectItem(root, "ram_total");
    cJSON *_gpu_usage = cJSON_GetObjectItem(root, "gpu_usage");
    cJSON *_gpu_temp  = cJSON_GetObjectItem(root, "gpu_temp");
    cJSON *_gpu_mem_u = cJSON_GetObjectItem(root, "gpu_memory_used");
    cJSON *_gpu_mem_t = cJSON_GetObjectItem(root, "gpu_memory_total");
    cJSON *_nivel     = cJSON_GetObjectItem(root, "nivel");
    cJSON *_live_sign = cJSON_GetObjectItem(root, "live_sign");

    if (cJSON_IsNumber(_cpu_usage)) cpu_usage = (float)_cpu_usage->valuedouble;
    if (cJSON_IsNumber(_cpu_temp))  cpu_temp  = (float)_cpu_temp->valuedouble;
    if (cJSON_IsNumber(_ram_usage)) ram_usage = (float)_ram_usage->valuedouble;
    if (cJSON_IsNumber(_gpu_usage)) gpu_usage = (float)_gpu_usage->valuedouble;
    if (cJSON_IsNumber(_gpu_temp))  gpu_temp  = (float)_gpu_temp->valuedouble;

    if (cJSON_IsString(_nivel) && _nivel->valuestring != NULL) {
        nivel = _nivel->valuestring;
    } else {
        float maior = (cpu_temp > gpu_temp) ? cpu_temp : gpu_temp;
        if (maior >= TEMP_CRITICA) nivel = "CRITICO";
        else if (maior >= TEMP_ATENCAO) nivel = "ATENCAO";
    }

    ESP_LOGI(TAG, "CPU: %.1f%% (%.1f C) | GPU: %.1f%% (%.1f C) | RAM: %.1f%% | Nivel: %s",
             cpu_usage, cpu_temp, gpu_usage, gpu_temp, ram_usage, nivel);

    if (cJSON_IsNumber(_ram_used) && cJSON_IsNumber(_ram_total)) {
        ESP_LOGD(TAG, "RAM: %.2f / %.2f GB",
                 _ram_used->valuedouble / 1073741824.0,
                 _ram_total->valuedouble / 1073741824.0);
    }
    if (cJSON_IsNumber(_gpu_mem_u) && cJSON_IsNumber(_gpu_mem_t)) {
        ESP_LOGD(TAG, "VRAM: %.2f / %.2f GB",
                 _gpu_mem_u->valuedouble / 1024.0,
                 _gpu_mem_t->valuedouble / 1024.0);
    }
    if (cJSON_IsBool(_live_sign)) {
        ESP_LOGD(TAG, "Heartbeat: %s", cJSON_IsTrue(_live_sign) ? "ON" : "OFF");
    }

    atualizar_atuadores(nivel);

    // [OLED] Chamar aqui a funcao da Frente 1 para atualizar o display SSD1306:
    // atualizar_display_oled(cpu_usage, cpu_temp, gpu_usage, gpu_temp, ram_usage, nivel, corte_emergencia_travado);

    cJSON_Delete(root);
}

// ==============================================================================
// CLIENTE MQTT (BROKER DO IMD)
// ==============================================================================
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data) {
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "Conectado ao Broker MQTT do IMD!");
            esp_mqtt_client_subscribe(event->client, MQTT_TOPIC, 0);
            ESP_LOGI(TAG, "Inscrito no topico: %s", MQTT_TOPIC);
            break;

        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGW(TAG, "Desconectado do Broker MQTT. Tentando reconectar...");
            break;

        case MQTT_EVENT_DATA:
            processar_telemetria(event->data, event->data_len);
            break;

        case MQTT_EVENT_ERROR:
            ESP_LOGE(TAG, "Erro na comunicacao MQTT");
            break;

        default:
            break;
    }
}

static void iniciar_mqtt(void) {
    if (mqtt_iniciado) return;

    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = BROKER_URI,
    };

    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(client);
    mqtt_iniciado = true;
}

// ==============================================================================
// CONEXÃO WI-FI (STA)
// ==============================================================================
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "Wi-Fi desconectado. Reconectando...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "IP obtido: " IPSTR, IP2STR(&event->ip_info.ip));
        iniciar_mqtt();
    }
}

static void iniciar_wifi(void) {
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
        },
    };

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
}

// ==============================================================================
// TASK DO BOTÃO FÍSICO (SILENCIAR BUZZER / REARMAR RELÉ APÓS CORTE)
// ==============================================================================
static void task_botao(void *pvParameters) {
    int estado_anterior = 1;

    while (1) {
        int estado_atual = gpio_get_level(PIN_BOTAO);

        // Detecta borda de descida (botão pressionado)
        if (estado_anterior == 1 && estado_atual == 0) {
            vTaskDelay(pdMS_TO_TICKS(50)); // Debounce simples
            if (gpio_get_level(PIN_BOTAO) == 0) {
                if (corte_emergencia_travado) {
                    corte_emergencia_travado = false;
                    buzzer_silenciado = false;
                    atualizar_atuadores("NORMAL");
                    ESP_LOGW(TAG, "Botao pressionado: Rele rearmado e alarme resetado.");
                } else {
                    buzzer_silenciado = !buzzer_silenciado;
                    gpio_set_level(PIN_BUZZER, 0);
                    ESP_LOGI(TAG, "Botao pressionado: Buzzer silenciado.");
                }
            }
        }

        estado_anterior = estado_atual;
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    configurar_gpios();
    xTaskCreate(task_botao, "task_botao", 2048, NULL, 5, NULL);
    iniciar_wifi();
}