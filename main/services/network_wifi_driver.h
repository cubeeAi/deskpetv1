#pragma once

extern "C" {
#include "esp_err.h"
}

// 每一步的编号也写入本地故障摘要；新增值只追加，避免误读旧记录。
enum class WifiDriverStep : unsigned {
    None, FenceBefore, Capture, Claim, Stop, FenceStopped, Deinit, Init,
    Storage, Mode, Config, Country, Protocol, Bandwidth, PowerSave, Start,
    TxPower, FenceStarted, Complete
};

// started 表示已完成启动及事件栅栏；功率设置失败时仍允许连接并报告错误。
struct WifiDriverResult {
    esp_err_t error = ESP_OK;
    WifiDriverStep step = WifiDriverStep::None;
    bool started = false;
};

// 仅由网络 worker 调用。fence 排空默认事件队列，claim 再核对现场并撤销就绪。
// 失败时保留 RAM 中的参数，下一次普通恢复可继续初始化，不必再次卸载。
WifiDriverResult recover_station_driver(bool rebuild, bool (*fence)(WifiDriverStep, bool), bool (*claim)(bool));

// 首次启动使用同一个单变量选项；默认 0 不调用功率 setter。
esp_err_t apply_station_tx_power();
const char *wifi_driver_step_name(WifiDriverStep step);
