#include "services/network_wifi_driver.h"
#include "services/network_fault_store.h"
#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

extern "C" {
#include "esp_wifi.h"
#include "nvs.h"
#include "sdkconfig.h"
}

namespace {
// 模拟 SDK 资源生命周期及一次性错误；所有恢复算法来自被测生产文件。
bool initialized, started, allow_claim;
wifi_mode_t mode;
wifi_config_t config{}, original{};
wifi_country_t country{}, original_country{};
wifi_ps_type_t ps;
wifi_bandwidth_t bandwidth;
uint8_t protocol;
int8_t tx_power;
std::vector<std::string> trace;
std::string fail_at;
unsigned fence_count, fail_fence;
unsigned cases = 0;

esp_err_t call(const char *name)
{
    trace.emplace_back(name);
    if (fail_at == name) { fail_at.clear(); return ESP_FAIL; }
    return ESP_OK;
}

void defaults()
{
    mode = WIFI_MODE_NULL;
    config = {};
    country = {};
    ps = WIFI_PS_MIN_MODEM;
    bandwidth = WIFI_BW_HT20;
    protocol = 7;
    tx_power = 80;
}

// 每个测试都从不同于默认值的运行态开始，防止未恢复配置也侥幸通过。
void running()
{
    initialized = started = allow_claim = true;
    defaults();
    mode = WIFI_MODE_STA;
    std::memset(&config, 0x5a, sizeof(config));
    config.sta.ssid[0] = 'T';
    original = config;
    country.cc[0] = 'C'; country.cc[1] = 'N'; country.cc[2] = 0;
    country.schan = 1; country.nchan = 13; country.max_tx_power = 20;
    original_country = country;
    ps = WIFI_PS_NONE;
    bandwidth = WIFI_BW_HT40;
    protocol = 3;
    tx_power = 44;
    trace.clear(); fail_at.clear();
    fence_count = fail_fence = 0;
}

bool fence(WifiDriverStep phase, bool expect_event)
{
    trace.emplace_back("fence");
    if (phase == WifiDriverStep::FenceStarted) assert(expect_event);
    return ++fence_count != fail_fence;
}
bool claim(bool)
{
    trace.emplace_back("claim");
    return allow_claim;
}
unsigned count(const std::string &name)
{
    unsigned n = 0;
    for (const auto &s : trace) if (s == name) ++n;
    return n;
}
void restored()
{
    assert(initialized && started && mode == WIFI_MODE_STA);
    assert(std::memcmp(&config, &original, sizeof(config)) == 0);
    assert(std::memcmp(&country, &original_country, sizeof(country)) == 0);
    assert(ps == WIFI_PS_NONE && bandwidth == WIFI_BW_HT40 && protocol == 3);
    assert(tx_power == (CONFIG_DESKPET_WIFI_TX_POWER_QDBM ? CONFIG_DESKPET_WIFI_TX_POWER_QDBM : 44));
}
NetworkFaultRecord record()
{
    NetworkFaultRecord r{};
    r.phase = 1; r.step = static_cast<unsigned>(WifiDriverStep::Complete);
    r.offline_ms = 180000; r.wifi_rebuilds = 1;
    std::memset(r.source_sha256, 'a', 64);
    std::memset(r.config_sha256, 'b', 64);
    return r;
}
std::vector<unsigned char> blob, staged;
std::string nvs_error;
unsigned opens = 0, closes = 0, writes = 0;
esp_err_t nvs_call(const char *name)
{
    if (nvs_error == name) { nvs_error.clear(); return ESP_FAIL; }
    return ESP_OK;
}
} // namespace

extern "C" {
// Getter 失败不会改输出；setter 严格检查资源是否仍然存在。
#define GETTER(name, type, value) \
esp_err_t name(type *out) { auto e = call(#name); if (e != ESP_OK) return e; \
    if (!initialized) { return ESP_ERR_WIFI_NOT_INIT; } *out = value; return ESP_OK; }
GETTER(esp_wifi_get_mode, wifi_mode_t, mode)
GETTER(esp_wifi_get_country, wifi_country_t, country)
GETTER(esp_wifi_get_ps, wifi_ps_type_t, ps)
esp_err_t esp_wifi_get_config(wifi_interface_t, wifi_config_t *out)
{
    auto e = call("esp_wifi_get_config");
    if (e != ESP_OK) return e;
    if (!initialized) return ESP_ERR_WIFI_NOT_INIT;
    *out = config; return ESP_OK;
}
esp_err_t esp_wifi_get_protocol(wifi_interface_t, uint8_t *out)
{
    auto e = call("esp_wifi_get_protocol");
    if (e != ESP_OK) return e;
    if (!initialized) return ESP_ERR_WIFI_NOT_INIT;
    *out = protocol; return ESP_OK;
}
esp_err_t esp_wifi_get_bandwidth(wifi_interface_t, wifi_bandwidth_t *out)
{
    auto e = call("esp_wifi_get_bandwidth");
    if (e != ESP_OK) return e;
    if (!initialized) return ESP_ERR_WIFI_NOT_INIT;
    *out = bandwidth; return ESP_OK;
}
esp_err_t esp_wifi_get_max_tx_power(int8_t *out)
{
    auto e = call("esp_wifi_get_max_tx_power");
    if (e != ESP_OK) return e;
    if (!initialized) return ESP_ERR_WIFI_NOT_INIT;
    if (!started) return ESP_ERR_WIFI_NOT_STARTED;
    *out = tx_power; return ESP_OK;
}
esp_err_t esp_wifi_stop()
{
    auto e = call("esp_wifi_stop");
    if (e != ESP_OK) return e;
    if (!initialized) return ESP_ERR_WIFI_NOT_INIT;
    if (!started) return ESP_ERR_WIFI_NOT_STARTED;
    started = false; return ESP_OK;
}
esp_err_t esp_wifi_deinit()
{
    auto e = call("esp_wifi_deinit");
    if (e != ESP_OK) return e;
    if (!initialized) return ESP_ERR_WIFI_NOT_INIT;
    assert(!started); initialized = false; defaults(); return ESP_OK;
}
esp_err_t esp_wifi_init(const wifi_init_config_t *p)
{
    assert(p->magic == 42);
    auto e = call("esp_wifi_init");
    if (e != ESP_OK) return e;
    if (!initialized) defaults();
    initialized = true; return ESP_OK;
}
esp_err_t esp_wifi_set_storage(wifi_storage_t storage)
{
    assert(storage == WIFI_STORAGE_RAM);
    auto e = call("esp_wifi_set_storage");
    return e != ESP_OK ? e : initialized ? ESP_OK : ESP_ERR_WIFI_NOT_INIT;
}
#define SETTER(name, type, value) \
esp_err_t name(type in) { auto e = call(#name); if (e != ESP_OK) return e; \
    if (!initialized) { return ESP_ERR_WIFI_NOT_INIT; } value = in; return ESP_OK; }
SETTER(esp_wifi_set_mode, wifi_mode_t, mode)
SETTER(esp_wifi_set_ps, wifi_ps_type_t, ps)
esp_err_t esp_wifi_set_config(wifi_interface_t, wifi_config_t *p)
{
    auto e = call("esp_wifi_set_config");
    if (e != ESP_OK) return e;
    assert(initialized); config = *p; return ESP_OK;
}
esp_err_t esp_wifi_set_country(const wifi_country_t *p)
{
    auto e = call("esp_wifi_set_country");
    if (e != ESP_OK) return e;
    assert(initialized); country = *p; return ESP_OK;
}
esp_err_t esp_wifi_set_protocol(wifi_interface_t, uint8_t p)
{
    auto e = call("esp_wifi_set_protocol");
    if (e != ESP_OK) return e;
    assert(initialized); protocol = p; return ESP_OK;
}
esp_err_t esp_wifi_set_bandwidth(wifi_interface_t, wifi_bandwidth_t p)
{
    auto e = call("esp_wifi_set_bandwidth");
    if (e != ESP_OK) return e;
    assert(initialized); bandwidth = p; return ESP_OK;
}
esp_err_t esp_wifi_start()
{
    auto e = call("esp_wifi_start");
    if (e != ESP_OK) return e;
    assert(initialized && mode == WIFI_MODE_STA); started = true; return ESP_OK;
}
esp_err_t esp_wifi_set_max_tx_power(int8_t p)
{
    auto e = call("esp_wifi_set_max_tx_power");
    if (e != ESP_OK) return e;
    assert(initialized && started && p >= 8 && p <= 84);
    tx_power = p; return ESP_OK;
}

// 持久化故障注入区分 set 与 commit；无擦除或全量覆盖配置能力。
esp_err_t nvs_open(const char *ns, nvs_open_mode_t access, nvs_handle_t *h)
{
    assert(std::string(ns) == "network_diag"); ++opens;
    auto e = nvs_call("open"); if (e != ESP_OK) return e;
    if (access == NVS_READONLY && blob.empty()) return ESP_ERR_NVS_NOT_FOUND;
    *h = 1; return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *p, size_t *n)
{
    assert(h == 1 && std::string(key) == "last_failure");
    auto e = nvs_call("get"); if (e != ESP_OK) return e;
    if (*n < blob.size()) { *n = blob.size(); return ESP_ERR_NVS_INVALID_LENGTH; }
    std::memcpy(p, blob.data(), blob.size()); *n = blob.size(); return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *p, size_t n)
{
    assert(h == 1 && std::string(key) == "last_failure"); ++writes;
    auto e = nvs_call("set"); if (e != ESP_OK) return e;
    auto bytes = static_cast<const unsigned char *>(p);
    staged.assign(bytes, bytes + n); return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h)
{
    assert(h == 1); auto e = nvs_call("commit");
    if (e != ESP_OK) return e;
    blob = staged; return ESP_OK;
}
void nvs_close(nvs_handle_t h) { assert(h == 1); ++closes; }
} // extern C

int main()
{
    // 正常重建保留整块 STA 配置、国家、协议、带宽、省电及指定功率。
    running();
    auto result = recover_station_driver(true, fence, claim);
    assert(result.error == ESP_OK && result.started && result.step == WifiDriverStep::Complete);
    assert(count("esp_wifi_deinit") == 1 && fence_count == 3);
    restored(); ++cases;

    // 普通恢复不卸载驱动；基线首次启动选项不偷偷设置功率。
    running();
    result = recover_station_driver(false, fence, claim);
    assert(result.error == ESP_OK && count("esp_wifi_deinit") == 0);
    restored(); trace.clear(); assert(apply_station_tx_power() == ESP_OK);
    assert(count("esp_wifi_set_max_tx_power") == (CONFIG_DESKPET_WIFI_TX_POWER_QDBM ? 1U : 0U));
    ++cases;

    // 快照读失败或接管被取消时不能停止当前接口。
    for (const char *api : {"esp_wifi_get_mode", "esp_wifi_get_config", "esp_wifi_get_country",
        "esp_wifi_get_protocol", "esp_wifi_get_bandwidth", "esp_wifi_get_ps", "esp_wifi_get_max_tx_power"}) {
        running(); fail_at = api; result = recover_station_driver(true, fence, claim);
        assert(result.error == ESP_FAIL && result.step == WifiDriverStep::Capture);
        assert(started && count("esp_wifi_stop") == 0); ++cases;
    }
    running(); allow_claim = false;
    result = recover_station_driver(true, fence, claim);
    assert(result.step == WifiDriverStep::Claim && started && count("esp_wifi_stop") == 0);
    ++cases;

    // 每个破坏性阶段失败后，普通恢复必须能继续修复，且不再次执行 deinit。
    for (const char *api : {"esp_wifi_stop", "esp_wifi_deinit", "esp_wifi_init", "esp_wifi_set_storage",
        "esp_wifi_set_mode", "esp_wifi_set_config", "esp_wifi_set_country", "esp_wifi_set_protocol",
        "esp_wifi_set_bandwidth", "esp_wifi_set_ps", "esp_wifi_start"}) {
        running(); fail_at = api;
        result = recover_station_driver(true, fence, claim);
        assert(result.error == ESP_FAIL && !result.started);
        const auto deinit_count = count("esp_wifi_deinit");
        result = recover_station_driver(false, fence, claim);
        assert(result.error == ESP_OK && result.started);
        assert(count("esp_wifi_deinit") == deinit_count); restored(); ++cases;
    }
    // 栅栏失败时拒绝继续到下一阶段；START 后栅栏失败也不能提前放行业务事件。
    for (unsigned index : {1U, 2U, 3U}) {
        running(); fail_fence = index;
        result = recover_station_driver(true, fence, claim);
        assert(result.error == ESP_ERR_TIMEOUT && !result.started);
        if (index == 1) assert(count("esp_wifi_stop") == 0);
        if (index == 2) assert(count("esp_wifi_deinit") == 0);
        fail_fence = 0;
        result = recover_station_driver(false, fence, claim);
        assert(result.error == ESP_OK && result.started); restored(); ++cases;
    }
    // 接口已经停止时功率 getter 不可用，也应允许恢复；非法模式和空配置不能接管。
    running(); started = false;
    result = recover_station_driver(false, fence, claim);
    assert(result.error == ESP_OK && result.started); restored(); ++cases;
    running(); mode = WIFI_MODE_APSTA;
    result = recover_station_driver(true, fence, claim);
    assert(result.error == ESP_ERR_INVALID_STATE && count("esp_wifi_stop") == 0); ++cases;
    running(); config.sta.ssid[0] = 0;
    result = recover_station_driver(true, fence, claim);
    assert(result.error == ESP_ERR_INVALID_STATE && count("esp_wifi_stop") == 0); ++cases;

    // 功率设置失败明确返回错误，但不能把已经启动的接口留在隔离状态。
    running(); fail_at = "esp_wifi_set_max_tx_power";
    result = recover_station_driver(true, fence, claim);
    assert(result.error == ESP_FAIL && result.step == WifiDriverStep::TxPower && result.started);
    running(); result = recover_station_driver(false, fence, claim); assert(result.error == ESP_OK);
    ++cases;

    // NVS 缺失、完整往返和写入频率边界。
    {
        NetworkFaultStore store; NetworkFaultRecord out{};
        blob.clear(); assert(store.load(out) == ESP_ERR_NVS_NOT_FOUND);
        const auto in = record(); assert(store.save(in, 0) == ESP_OK);
        assert(store.load(out) == ESP_OK && out.offline_ms == in.offline_ms);
        unsigned before = opens;
        assert(store.save(in, 599999) == ESP_ERR_INVALID_STATE && opens == before);
        assert(store.save(in, 600000) == ESP_OK); ++cases;
    }
    // NVS 满/不可写、set 和 commit 失败均限频，关闭已打开的句柄，不擦除配置。
    for (const char *api : {"open", "set", "commit"}) {
        NetworkFaultStore store; const auto in = record(); nvs_error = api;
        const unsigned before_close = closes;
        assert(store.save(in, 0) == ESP_FAIL);
        assert(closes == before_close + (std::string(api) == "open" ? 0U : 1U));
        const unsigned before = opens;
        assert(store.save(in, 1) == ESP_ERR_INVALID_STATE && opens == before);
        assert(store.save(in, 600000) == ESP_OK); ++cases;
    }
    // 未知版本、坏长度和损坏身份不能覆盖调用者的有效结果。
    {
        NetworkFaultStore store; auto in = record(); NetworkFaultRecord out = in;
        in.version = 99; staged.assign(reinterpret_cast<unsigned char *>(&in),
            reinterpret_cast<unsigned char *>(&in) + sizeof(in)); blob = staged;
        assert(store.load(out) == ESP_ERR_INVALID_SIZE && out.version == 1);
        in = record(); in.source_sha256[64] = 'x';
        blob.assign(reinterpret_cast<unsigned char *>(&in), reinterpret_cast<unsigned char *>(&in) + sizeof(in));
        assert(store.load(out) == ESP_ERR_INVALID_SIZE);
        blob.resize(1); assert(store.load(out) == ESP_ERR_INVALID_SIZE);
        blob.resize(sizeof(in) + 1); assert(store.load(out) == ESP_ERR_NVS_INVALID_LENGTH);
        assert(out.version == 1 && store.save(in, 0) == ESP_ERR_INVALID_ARG); ++cases;
    }
    // 长时间断网也只允许本次启动最多八次写入；时钟回退不绕过预算。
    {
        NetworkFaultStore store; const auto in = record();
        for (uint64_t i = 0; i < 8; ++i) assert(store.save(in, i * 600000) == ESP_OK);
        const unsigned before = opens;
        assert(store.save(in, 4800000) == ESP_ERR_INVALID_STATE && opens == before);
        NetworkFaultStore other; assert(other.save(in, 1000) == ESP_OK);
        assert(other.save(in, 0) == ESP_ERR_INVALID_STATE); ++cases;
    }
    std::cout << cases << " SDK adapter/NVS test groups passed (TX power profile "
        << CONFIG_DESKPET_WIFI_TX_POWER_QDBM << ")\n";
}
