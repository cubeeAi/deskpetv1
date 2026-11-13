#include "services/mqtt_protocol.h"
#include "services/thing_model.h"

#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace mqtt_protocol;

// 断言协议外部行为；失败时输出用例说明并使测试进程返回非零。
void require(bool condition, const char *message)
{
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// 验证正式 TLS 入口、旧库存入口迁移与非法输入拒绝，所有成功结果都不能降级明文。
void test_tls_broker_uri()
{
    require(tls_broker_uri("mqtt.cubee.chat", 8883) == "mqtts://mqtt.cubee.chat:8883", "production TLS endpoint");
    for (const auto &host : {"43.153.134.2", "mqtt.cubee.chat"}) {
        require(tls_broker_uri(host, 1883) == "mqtts://mqtt.cubee.chat:8883", "known legacy endpoint migrates to verified domain");
    }
    require(tls_broker_uri("broker.example.com", 8884) == "mqtts://broker.example.com:8884", "custom endpoint still requires TLS");
    require(tls_broker_uri("other.example.com", 1883).empty(), "unknown plaintext endpoint disabled");
    for (const auto &host : {"", "mqtt://mqtt.cubee.chat", "mqtts://mqtt.cubee.chat", "user@broker", "broker/path", "broker:1883", "broker#fragment", "broker?query", "broker\n"}) {
        require(tls_broker_uri(host, 8883).empty(), "URI injection or empty host rejected");
    }
    require(tls_broker_uri(std::string(254, 'a'), 8883).empty(), "oversized host rejected");
    require(tls_broker_uri(std::string("broker\0evil", 11), 8883).empty(), "embedded NUL rejected");
    for (int port : {-1, 0, 65536}) {
        require(tls_broker_uri("mqtt.cubee.chat", port).empty(), "invalid port rejected");
    }
}

// 验证新 Topic 和非法设备身份不会产生越权订阅路径。
void test_topics()
{
    require(topic_base("deskbuddy-v1-000011") == "cubee/deskbuddy-v1-000011", "Cubee topic prefix");
    for (const auto &id : {"", "other/cmd", "device+", "device#", "device\n", "device name"}) {
        require(topic_base(id).empty(), "invalid device topic identity rejected");
    }
}

// 普通下行支持属性写入、重启与进入配网；OTA 独立接单，云端天气不能作为下行。
void test_supported_commands()
{
    for (const auto &type : {"writeProperty", "reboot", "enterConfigMode"}) {
        require(supported_command(type), "implemented command accepted");
    }
    for (const auto &type : {"ota.switch", "getWeather", "setBrightness", "setEmotion", "setPage", "setWeatherConfig", "setWeatherTheme", "startVoiceSession", "move", "speak", "", "setVolume"}) {
        require(!supported_command(type), "unimplemented command rejected before ACCEPTED");
    }
    require(empty_service_payload(nullptr), "no-argument service allows omitted payload");
    auto empty = parse_object("{}");
    require(empty_service_payload(empty.get()), "no-argument service accepts empty object");
    for (const auto &payload : {"null", "[]", "1", "\"text\"", "{\"ssid\":\"test\"}"}) {
        auto root = parse_object(std::string("{\"payload\":") + payload + "}");
        require(root != nullptr && !empty_service_payload(cJSON_GetObjectItemCaseSensitive(root.get(), "payload")),
                "no-argument service rejects typed values and unknown parameters");
    }
}

// 验证平台字符串时间戳、旧版数字时间戳及严格 JSON 边界。
void test_envelope()
{
    for (const auto &ts : {"\"1730000000\"", "1730000000", "\"9223372036854775807\""}) {
        auto root = parse_object(std::string("{\"schemaVersion\":1,\"type\":\"reboot\",\"reqId\":\"rule-123\",\"ts\":") + ts + "}");
        require(root && valid_envelope(root.get()), "supported timestamp accepted");
    }
    for (const auto &ts : {"null", "-1", "1.5", "\"\"", "\"abc\"", "\"9223372036854775808\""}) {
        auto root = parse_object(std::string("{\"schemaVersion\":1,\"type\":\"reboot\",\"reqId\":\"id\",\"ts\":") + ts + "}");
        require(root && !valid_envelope(root.get()), "invalid timestamp rejected");
    }
    auto fractional_schema = parse_object("{\"schemaVersion\":1.5,\"type\":\"reboot\",\"reqId\":\"id\",\"ts\":0}");
    require(!valid_envelope(fractional_schema.get()), "fractional schema rejected");
    require(!parse_object("{} trailing"), "trailing garbage rejected");
    require(!parse_object(std::string("{}\0{}", 5)), "embedded NUL rejected");
    require(!parse_object("[]"), "non-object envelope rejected");
    require(!parse_object("{\"value\":0,\"value\":100}"), "duplicate property rejected");
    require(!parse_object("{\"value\":\"abc\\u0000def\"}"), "escaped NUL rejected");
    require(!parse_object("{\"value\":" + std::string(30, '[') + "0" + std::string(30, ']') + "}"), "deep nested input rejected");
}

// 验证写亮度不会截断小数、接受字符串或越界值。
void test_percent()
{
    for (const auto &input : {"0", "70", "100", "-1", "101", "70.5", "\"70\"", "null", "true", "1e100"}) {
        auto root = parse_object(std::string("{\"value\":") + input + "}");
        int value = -1;
        const bool valid = read_percent(cJSON_GetObjectItemCaseSensitive(root.get(), "value"), &value);
        const std::string text = input;
        const bool expected = text == "0" || text == "70" || text == "100";
        require(valid == expected, "brightness integer/range validation");
        require(valid || value == -1, "invalid brightness leaves output unchanged");
    }
}

// 验证超过 MQTT 缓冲区的天气响应、续片无 Topic 及错误分片恢复。
void test_fragments()
{
    MessageAssembler receiver;
    const std::string topic = "cubee/device/resp";
    const std::string weather = "{\"days\":[\"" + std::string(3000, 'x') + "\"]}";
    require(receiver.append(topic.data(), topic.size(), weather.data(), 1024, 0, weather.size()) == ReceiveState::Incomplete, "first fragment buffered");
    require(receiver.append(nullptr, 0, weather.data() + 1024, weather.size() - 1024, 1024, weather.size()) == ReceiveState::Complete, "topicless continuation assembled");
    require(receiver.message() == weather && receiver.topic() == topic, "weather response preserved");
    require(receiver.append(topic.data(), topic.size(), "abc", 3, 0, 6) == ReceiveState::Incomplete, "start partial message");
    require(receiver.append(nullptr, 0, "def", 3, 4, 6) == ReceiveState::Rejected, "offset gap rejected");
    require(receiver.append(nullptr, 0, "def", 3, 3, 6) == ReceiveState::Rejected, "orphan fragment rejected");
    require(receiver.append(topic.data(), topic.size(), "abc", 3, 0, kMaxMessageBytes + 1) == ReceiveState::Rejected, "oversized payload rejected");
    require(receiver.append(topic.data(), topic.size(), "{}", 2, 0, 2) == ReceiveState::Complete, "receiver recovers after rejection");
    receiver.reset();
    require(receiver.append(nullptr, 0, "x", 1, 2, 3) == ReceiveState::Rejected, "disconnect discards partial message");
}

// 验证接单时序、在途去重、终态重放和队列满后的可重试性。
void test_command_lifecycle()
{
    CommandInbox inbox;
    require(inbox.reserve("rule-1", "first", "ACCEPTED-1").state == AdmissionState::Accepted, "command admitted");
    require(inbox.take().empty(), "worker waits until ACCEPTED is sent");
    require(inbox.reserve("rule-1", "changed", "new ack").ack == "ACCEPTED-1", "queued duplicate replays ACCEPTED");
    inbox.activate("rule-1");
    require(inbox.take() == "first", "original command executes once");
    require(inbox.take().empty(), "executing command not taken twice");
    inbox.complete("rule-1", "DONE-1-original-time");
    require(inbox.reserve("rule-1", "changed", "new ack").ack == "DONE-1-original-time", "successful duplicate replays original final result");
    for (size_t i = 0; i < kMaxPendingCommands; ++i) {
        const auto id = "pending-" + std::to_string(i);
        require(inbox.reserve(id, id, "ACCEPTED").state == AdmissionState::Accepted, "queue capacity available");
        inbox.activate(id);
    }
    require(inbox.reserve("retry", "retry", "ACCEPTED").state == AdmissionState::Busy, "full queue reports BUSY");
    require(inbox.take() == "pending-0", "worker preserves FIFO");
    inbox.complete("pending-0", "BAD_PAYLOAD-original-time");
    require(inbox.reserve("pending-0", "fix", "ACCEPTED").ack == "BAD_PAYLOAD-original-time", "failed duplicate replays final failure");
    require(inbox.reserve("retry", "retry", "ACCEPTED").state == AdmissionState::Accepted, "BUSY request may retry later");
}

// 验证缓存替换只移除终态记录，不丢失仍在执行的命令身份。
void test_cache_eviction()
{
    CommandInbox inbox;
    inbox.reserve("long-running", "long", "ACCEPTED-long");
    inbox.activate("long-running");
    require(inbox.take() == "long", "long task starts");
    for (size_t i = 0; i < kCommandCacheSize * 3; ++i) {
        const auto id = "completed-" + std::to_string(i);
        require(inbox.reserve(id, id, "ACCEPTED").state == AdmissionState::Accepted, "terminal cache slot reusable");
        inbox.activate(id);
        require(inbox.take() == id, "short command starts");
        inbox.complete(id, "DONE");
    }
    require(inbox.reserve("long-running", "again", "new").ack == "ACCEPTED-long", "executing cache entry survives eviction");
}

// 验证并发到达的同一请求只有一次接单，其他调用只能重放。
void test_concurrent_duplicates()
{
    CommandInbox inbox;
    std::array<AdmissionState, 16> results = {};
    std::vector<std::thread> threads;
    for (size_t i = 0; i < results.size(); ++i) {
        threads.emplace_back([&inbox, &results, i] {
            results[i] = inbox.reserve("same-id", "command", "ACCEPTED").state;
        });
    }
    for (auto &thread : threads) {
        thread.join();
    }
    size_t accepted = 0;
    for (auto result : results) {
        accepted += result == AdmissionState::Accepted;
        require(result != AdmissionState::Busy, "duplicate never consumes queue capacity");
    }
    require(accepted == 1, "exactly one concurrent admission");
}

// 验证整组位置、全部情绪和空预报合同，拒绝用字符串或旧别名绕过新物模型。
void test_thing_model()
{
    for (const auto &name : {"normal", "happy", "sad", "angry", "sleepy", "excited", "love", "surprised", "suspicious", "random", "idle", "confused"}) {
        auto root = parse_object(std::string("{\"value\":\"") + name + "\"}");
        int mood = -1;
        require(thing_model::read_mood(cJSON_GetObjectItemCaseSensitive(root.get(), "value"), &mood) ==
                (std::string(name) != "idle" && std::string(name) != "confused"), "new mood enum contract");
        if (std::string(name) == "random") require(mood == 9, "random is a separate control mode");
    }
    const std::string valid = "{\"latitude\":0,\"longitude\":0,\"timezone\":\"Asia/Shanghai\"}";
    auto root = parse_object(valid);
    thing_model::Location location;
    require(thing_model::read_location(root.get(), &location) && location.city.empty() && location.latitude == 0, "zero coordinates and omitted city valid");
    std::string chinese_city;
    for (int i = 0; i < 64; ++i) chinese_city += "深";
    cJSON_AddStringToObject(root.get(), "city", chinese_city.c_str());
    require(thing_model::read_location(root.get(), &location), "64 Chinese characters accepted without byte truncation");
    cJSON_ReplaceItemInObject(root.get(), "city", cJSON_CreateString((chinese_city + "圳").c_str()));
    require(!thing_model::read_location(root.get(), &location), "65 Chinese characters rejected");
    for (const auto &input : {"{\"latitude\":0}", "{\"latitude\":0,\"longitude\":0,\"timezone\":\"Invalid/Zone\"}",
        "{\"latitude\":91,\"longitude\":0,\"timezone\":\"UTC\"}", "{\"latitude\":\"0\",\"longitude\":0,\"timezone\":\"UTC\"}",
        "{\"latitude\":0,\"longitude\":181,\"timezone\":\"UTC\"}", "{\"latitude\":0,\"longitude\":0,\"timezone\":\"\"}",
        "{\"latitude\":0,\"longitude\":0,\"timezone\":\"UTC\",\"extra\":true}"}) {
        root = parse_object(input);
        require(!thing_model::read_location(root.get(), &location) && location.timezone == "Asia/Shanghai", "invalid location leaves prior value unchanged");
    }
    root = parse_object("{\"city\":\"\",\"timezone\":\"UTC\",\"weatherMain\":\"Clear\",\"weatherDesc\":\"晴\",\"temperature\":0,\"feelsLike\":0,\"humidity\":0,\"weatherForecast\":{\"days\":[]}}");
    require(thing_model::valid_weather(root.get()), "empty forecast with valid current weather accepted");
    cJSON_ReplaceItemInObject(root.get(), "humidity", cJSON_CreateNumber(50.5));
    require(!thing_model::valid_weather(root.get()), "fractional humidity rejected");
    cJSON_ReplaceItemInObject(root.get(), "humidity", cJSON_CreateNumber(101));
    require(!thing_model::valid_weather(root.get()), "out-of-range humidity rejected");
}

// 运行无需设备和网络的协议回归用例；异常说明失败原因。
int main()
{
    try {
        test_tls_broker_uri();
        test_topics();
        test_supported_commands();
        test_envelope();
        test_percent();
        test_fragments();
        test_command_lifecycle();
        test_cache_eviction();
        test_concurrent_duplicates();
        test_thing_model();
        std::cout << "10 MQTT/thing-model test groups passed\n";
        return EXIT_SUCCESS;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
