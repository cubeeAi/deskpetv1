#pragma once
#include "esp_err.h"
#include <stdint.h>
// 只提供被测生产适配器使用的 SDK 契约；配置尾部哨兵验证整块配置未被截断。
typedef enum { WIFI_MODE_NULL, WIFI_MODE_STA, WIFI_MODE_APSTA } wifi_mode_t;
typedef enum { WIFI_IF_STA } wifi_interface_t;
typedef enum { WIFI_STORAGE_RAM } wifi_storage_t;
typedef enum { WIFI_PS_NONE, WIFI_PS_MIN_MODEM } wifi_ps_type_t;
typedef enum { WIFI_BW_HT20, WIFI_BW_HT40 } wifi_bandwidth_t;
typedef struct { uint8_t ssid[32]; uint8_t password[64]; uint8_t options[128]; } wifi_sta_config_t;
typedef struct { wifi_sta_config_t sta; } wifi_config_t;
typedef struct { char cc[3]; uint8_t schan; uint8_t nchan; int8_t max_tx_power; uint8_t policy; } wifi_country_t;
typedef struct { int magic; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() wifi_init_config_t{42}
esp_err_t esp_wifi_get_mode(wifi_mode_t *);
esp_err_t esp_wifi_get_config(wifi_interface_t, wifi_config_t *);
esp_err_t esp_wifi_get_country(wifi_country_t *);
esp_err_t esp_wifi_get_protocol(wifi_interface_t, uint8_t *);
esp_err_t esp_wifi_get_bandwidth(wifi_interface_t, wifi_bandwidth_t *);
esp_err_t esp_wifi_get_ps(wifi_ps_type_t *);
esp_err_t esp_wifi_get_max_tx_power(int8_t *);
esp_err_t esp_wifi_stop(void);
esp_err_t esp_wifi_deinit(void);
esp_err_t esp_wifi_init(const wifi_init_config_t *);
esp_err_t esp_wifi_set_storage(wifi_storage_t);
esp_err_t esp_wifi_set_mode(wifi_mode_t);
esp_err_t esp_wifi_set_config(wifi_interface_t, wifi_config_t *);
esp_err_t esp_wifi_set_country(const wifi_country_t *);
esp_err_t esp_wifi_set_protocol(wifi_interface_t, uint8_t);
esp_err_t esp_wifi_set_bandwidth(wifi_interface_t, wifi_bandwidth_t);
esp_err_t esp_wifi_set_ps(wifi_ps_type_t);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_set_max_tx_power(int8_t);
