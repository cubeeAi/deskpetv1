#pragma once
// 产品编码绑定平台产品，硬件型号绑定签名清单；版本同时写入 ESP-IDF 镜像描述。
#define DESKBUDDY_FIRMWARE_VERSION "1.1.4"
// 主控模块编码用于版本、进度与签名绑定，大小写必须完全一致。
#define DESKBUDDY_MODULE_CODE "MAIN"
#define DESKBUDDY_PRODUCT_KEY "CBDBTHKJHOJH"
#define DESKBUDDY_HARDWARE_MODEL "CB-DPT-001"
#define DESKBUDDY_CHIP_MODEL "ESP32-C3"
#define DESKBUDDY_OTA_SLOT_BYTES 0x1F0000
