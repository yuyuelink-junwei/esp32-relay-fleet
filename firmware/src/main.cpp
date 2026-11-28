/*
 * ESP32 继电器舰队 — 设备端固件
 *
 * 功能一览:
 *  - 首次启动 / GPIO0 长按 5 秒 -> WiFiManager 配网热点 ESP32-XXXXXX
 *  - 配置存 LittleFS /config.json, 断电不丢失, 无硬编码 WiFi / MQTT / 引脚
 *  - device_id 由 MAC 生成 (ESP32-A1B2C3), 6 位认领码 claim_code 有效期 10 分钟
 *  - 1~4 路继电器, 支持反相 (inverted), 上电默认断开 (restore OFF)
 *  - MQTT(TLS) 接 VPS 或 HA Mosquitto, 支持 HA MQTT Discovery
 *  - 局域网 Web 控制 (端口 80, token 鉴权)
 *  - HTTP OTA, 校验失败自动回滚
 *  - 状态 LED (GPIO2), 按键短按切换继电器 1, 长按 5 秒清配置重配网
 *  - 周期上报状态 (retain)、固件版本、RSSI、运行时间
 *
 * 固件版本: 1.0.0
 * 默认: 1 路继电器 / inverted=true / restore=off
 * 默认引脚按芯片区分 (见 kDefaultPins): C3 {4,5,6,7}, S3 {16,17,18,19}, 经典 ESP32 {18,19,21,22}
 * 默认 MQTT: vps.example.com:8883 (TLS), HA 占位: homeassistant.local:1883
 * 编译: PlatformIO, 见 platformio.ini (env: esp32dev / esp32-s3 / esp32-c3)
 */

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiManager.h>      // tzapu/WiFiManager
#include <PubSubClient.h>     // knolleary/PubSubClient
#include <ArduinoJson.h>      // bblanchon/ArduinoJson v7
#include <LittleFS.h>
#include <WebServer.h>
#include <HTTPClient.h>       // ESP32 Arduino 自带 (OTA 手动下载用)
#include <Update.h>           // ESP32 Arduino 自带 (OTA 写入 + MD5 校验 + 回滚)
#include <WiFiClientSecure.h>
#include <esp_task_wdt.h>
#include <esp_idf_version.h>
#include <esp_system.h>

// ---------------- 固件与硬件常量 ----------------
#define FIRMWARE_VERSION "1.0.0"
#define CONFIG_PATH "/config.json"
#define STATE_PATH "/state.json"
#define CA_PATH "/ca.crt"
#define MAX_RELAYS 4

#define PIN_BUTTON 0    // BOOT 键, 低电平有效
#define PIN_LED 2       // 状态 LED
#define LONG_PRESS_MS 5000UL        // 长按 5 秒 -> 清除配网
#define CLAIM_VALID_MS 600000UL    // 认领码有效期 10 分钟
#define STATUS_INTERVAL_MS 30000UL // 周期上报 30 秒
#define MQTT_RECONNECT_MS 5000UL
#define WDT_TIMEOUT_S 30

// 默认引脚 (1~4 路), 可在配置页 / config.json 修改
// 按目标芯片区分, 避开各芯片的特殊引脚:
//  - ESP32-C3: 避开 GPIO18/19 (USB D-/D+), 用 {4, 5, 6, 7}
//  - ESP32-S3: 保持 {16, 17, 18, 19}
//  - 经典 ESP32: 避开 WROVER 的 PSRAM 引脚 16/17, 用 {18, 19, 21, 22}
#if defined(CONFIG_IDF_TARGET_ESP32C3)
static const uint8_t kDefaultPins[MAX_RELAYS] = {4, 5, 6, 7};
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
static const uint8_t kDefaultPins[MAX_RELAYS] = {16, 17, 18, 19};
#else
static const uint8_t kDefaultPins[MAX_RELAYS] = {18, 19, 21, 22};
#endif

// ---------------- 配置结构 ----------------
struct RelayCfg {
  uint8_t id = 1;          // 1..4
  String name = "";        // 如 "继电器 1"
  uint8_t gpio = 16;
  bool inverted = true;    // true=低电平吸合 (常见继电器模块)
  String restore = "off";  // off / on / last
};

struct DeviceConfig {
  String deviceName = "ESP32 继电器";
  String mode = "dual";    // ha / vps / dual
  uint8_t relayCount = 1;  // 1..4
  bool inverted = true;    // 全局反相默认值
  String restore = "off";  // 上电恢复策略: off
  RelayCfg relays[MAX_RELAYS];
  // VPS MQTT (默认 TLS 8883)
  String mqttHost = "vps.example.com";
  uint16_t mqttPort = 8883;
  bool mqttTls = true;
  String mqttUser = "";
  String mqttPass = "";
  // HA Mosquitto (mode=ha 时使用)
  String haMqttHost = "homeassistant.local";
  uint16_t haMqttPort = 1883;
  // 局域网接口 token, 为空时局域网控制一律拒绝 (须在配网页面设置)
  String token = "";
  // 配网热点密码, 为空时首次启动自动生成 8 位随机密码并存入配置
  String ap_password = "";
};

static DeviceConfig g_cfg;

// ---------------- 全局状态 ----------------
static String g_deviceId;        // ESP32-A1B2C3
static String g_apName;          // ESP32-XXXXXX (配网热点)
static String g_claimCode;       // 6 位认领码
static unsigned long g_claimExpiry = 0;
static bool g_relayState[MAX_RELAYS] = {false, false, false, false};
static bool g_lastRelayState[MAX_RELAYS] = {false, false, false, false};
static bool g_shouldSaveConfig = false;
static bool g_provisioning = false;  // 是否处于配网热点模式

static WiFiClient g_plainClient;
static WiFiClientSecure g_secureClient;
static String g_caCert;  // /ca.crt 内容, 全局持有 (WiFiClientSecure 只存指针, 不能用局部变量)
static PubSubClient g_mqtt(g_plainClient);        // VPS Broker
static WiFiClient g_haPlainClient;
static PubSubClient g_mqttHa(g_haPlainClient);    // HA Broker (ha / dual 模式)
static WebServer g_server(80);

static unsigned long g_lastStatusMs = 0;
static unsigned long g_lastMqttRetryMs = 0;
static unsigned long g_lastHaMqttRetryMs = 0;
static unsigned long g_lastLedMs = 0;
static bool g_ledOn = false;
static unsigned long g_rebootAt = 0;  // 非零表示已预约重启 (millis 时间戳)
static String g_customHead;           // 配网页面头 (全局持有, WiFiManager 只存指针)

// WiFiManager 自定义参数 (必须全局, 否则回调后被释放)
static WiFiManagerParameter *p_deviceName = nullptr;
static WiFiManagerParameter *p_relayCount = nullptr;
static WiFiManagerParameter *p_mode = nullptr;
static WiFiManagerParameter *p_mqttHost = nullptr;
static WiFiManagerParameter *p_mqttPort = nullptr;
static WiFiManagerParameter *p_mqttTls = nullptr;
static WiFiManagerParameter *p_mqttUser = nullptr;
static WiFiManagerParameter *p_mqttPass = nullptr;
static WiFiManagerParameter *p_haHost = nullptr;
static WiFiManagerParameter *p_haPort = nullptr;
static WiFiManagerParameter *p_token = nullptr;
static WiFiManagerParameter *p_apPassword = nullptr;

// ---------------- 工具函数声明 ----------------
static String macSuffix();
static void regenerateClaimCode();
static bool claimValid();
static bool loadConfig();
static bool saveConfig();
static void applyDefaults();
static void setRelay(uint8_t index, bool on, bool publish);
static void setAllRelaysOff();
static String topicSet(uint8_t n);
static String topicState(uint8_t n);
static String topicOnline();
static String topicConfig();
static String topicOta();
static String topicUnbind();
static String topicClaim();
static String topicStatus();
static String topicDiscovery(uint8_t n);
static void mqttCallback(char *topic, uint8_t *payload, unsigned int length);
static bool ensureMqtt();
static bool ensureMqttHa();
static bool mqttConnectedAny();
static void publishDiscovery();
static void publishStatus(bool retained);
static void publishRelayState(uint8_t index, bool retained);
static void publishClaim();
static void doUnbind();
static bool loadCaCert();
static void saveRelayState();
static bool readSavedRelayState(uint8_t index);
static String generateApPassword();
static bool isValidMd5(const String &md5);
static void handleOta(const String &url, const String &version, const String &md5);
static bool isNewerVersion(const String &candidate, const String &current);
static bool checkAuth();
static void setupWebServer();
static void setupWifiManager();
static void ledTick();

// ---------------- device_id / 认领码 ----------------

// 取 MAC 后 3 字节, 生成 ESP32-A1B2C3 形式的设备 ID
static String macSuffix() {
  uint64_t mac = ESP.getEfuseMac();
  char buf[7];
  snprintf(buf, sizeof(buf), "%02X%02X%02X",
           (uint8_t)(mac >> 16), (uint8_t)(mac >> 8), (uint8_t)mac);
  return String(buf);
}

static void regenerateClaimCode() {
  // 6 位数字认领码, 有效期 10 分钟, 重启 / 过期后重新生成
  uint32_t code = random(100000, 1000000);
  char buf[7];
  snprintf(buf, sizeof(buf), "%06u", (unsigned)code);
  g_claimCode = String(buf);
  g_claimExpiry = millis() + CLAIM_VALID_MS;
  Serial.printf("[CLAIM] device_id=%s claim_code=%s (10 分钟内有效)\n",
                g_deviceId.c_str(), g_claimCode.c_str());
}

static bool claimValid() {
  // millis() 溢出安全比较: 用有符号差值判断是否过期
  return (int32_t)(millis() - g_claimExpiry) < 0;
}

// ---------------- 配置: 默认值 / 加载 / 保存 ----------------

static void applyDefaults() {
  g_cfg = DeviceConfig();  // 先恢复结构体默认值
  for (uint8_t i = 0; i < MAX_RELAYS; i++) {
    g_cfg.relays[i].id = i + 1;
    g_cfg.relays[i].name = "继电器 " + String(i + 1);
    g_cfg.relays[i].gpio = kDefaultPins[i];
    g_cfg.relays[i].inverted = true;
    g_cfg.relays[i].restore = "off";
  }
  g_cfg.relayCount = 1;  // 默认 1 路
  g_cfg.relays[0].gpio = kDefaultPins[0];
}

static bool loadConfig() {
  applyDefaults();
  if (!LittleFS.exists(CONFIG_PATH)) {
    Serial.println("[CFG] /config.json 不存在, 使用默认值");
    return false;
  }
  File f = LittleFS.open(CONFIG_PATH, "r");
  if (!f) {
    Serial.println("[CFG] 打开 /config.json 失败, 使用默认值");
    return false;
  }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    Serial.printf("[CFG] JSON 解析失败: %s, 使用默认值\n", err.c_str());
    return false;
  }

  g_cfg.deviceName = doc["device_name"].as<String>();
  if (g_cfg.deviceName.length() == 0) g_cfg.deviceName = "ESP32 继电器";
  String mode = doc["mode"].as<String>();
  if (mode == "ha" || mode == "vps" || mode == "dual") g_cfg.mode = mode;
  uint8_t n = doc["relay_count"].as<uint8_t>();
  if (n >= 1 && n <= MAX_RELAYS) g_cfg.relayCount = n;
  g_cfg.inverted = doc["inverted"] | true;
  String restore = doc["restore"].as<String>();
  if (restore == "off" || restore == "on" || restore == "last") g_cfg.restore = restore;
  g_cfg.mqttHost = doc["mqtt_host"].as<String>();
  if (g_cfg.mqttHost.length() == 0) g_cfg.mqttHost = "vps.example.com";
  g_cfg.mqttPort = doc["mqtt_port"] | 8883;
  g_cfg.mqttTls = doc["mqtt_tls"] | true;
  g_cfg.mqttUser = doc["mqtt_user"].as<String>();
  g_cfg.mqttPass = doc["mqtt_pass"].as<String>();
  g_cfg.haMqttHost = doc["ha_mqtt_host"].as<String>();
  if (g_cfg.haMqttHost.length() == 0) g_cfg.haMqttHost = "homeassistant.local";
  g_cfg.haMqttPort = doc["ha_mqtt_port"] | 1883;
  g_cfg.token = doc["token"].as<String>();
  g_cfg.ap_password = doc["ap_password"].as<String>();

  JsonArray relays = doc["relays"].as<JsonArray>();
  uint8_t i = 0;
  for (JsonObject r : relays) {
    if (i >= MAX_RELAYS) break;
    g_cfg.relays[i].id = r["id"] | (i + 1);
    String nm = r["name"].as<String>();
    if (nm.length()) g_cfg.relays[i].name = nm;
    g_cfg.relays[i].gpio = r["gpio"] | kDefaultPins[i];
    g_cfg.relays[i].inverted = r["inverted"] | g_cfg.inverted;
    String rs = r["restore"].as<String>();
    if (rs == "off" || rs == "on" || rs == "last") g_cfg.relays[i].restore = rs;
    i++;
  }
  Serial.printf("[CFG] 已加载: name=%s mode=%s relays=%u mqtt=%s:%u tls=%d\n",
                g_cfg.deviceName.c_str(), g_cfg.mode.c_str(), g_cfg.relayCount,
                g_cfg.mqttHost.c_str(), g_cfg.mqttPort, (int)g_cfg.mqttTls);
  return true;
}

static bool saveConfig() {
  JsonDocument doc;
  doc["device_name"] = g_cfg.deviceName;
  doc["mode"] = g_cfg.mode;
  doc["relay_count"] = g_cfg.relayCount;
  doc["restore"] = g_cfg.restore;
  doc["inverted"] = g_cfg.inverted;
  JsonArray relays = doc["relays"].to<JsonArray>();
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) {
    JsonObject r = relays.add<JsonObject>();
    r["id"] = g_cfg.relays[i].id;
    r["name"] = g_cfg.relays[i].name;
    r["gpio"] = g_cfg.relays[i].gpio;
    r["inverted"] = g_cfg.relays[i].inverted;
    r["restore"] = g_cfg.relays[i].restore;
  }
  doc["mqtt_host"] = g_cfg.mqttHost;
  doc["mqtt_port"] = g_cfg.mqttPort;
  doc["mqtt_tls"] = g_cfg.mqttTls;
  doc["mqtt_user"] = g_cfg.mqttUser;
  doc["mqtt_pass"] = g_cfg.mqttPass;
  doc["ha_mqtt_host"] = g_cfg.haMqttHost;
  doc["ha_mqtt_port"] = g_cfg.haMqttPort;
  doc["token"] = g_cfg.token;
  doc["ap_password"] = g_cfg.ap_password;
  doc["version"] = FIRMWARE_VERSION;

  File f = LittleFS.open(CONFIG_PATH, "w");
  if (!f) {
    Serial.println("[CFG] 保存失败: 无法写入 /config.json");
    return false;
  }
  serializeJson(doc, f);
  f.close();
  Serial.println("[CFG] 已保存 /config.json");
  return true;
}

// ---------------- CA 证书 / 状态持久化 / 工具 ----------------

// 从 LittleFS 读 /ca.crt (VPS 的 CA 证书), 供 MQTT TLS 与 OTA HTTPS 校验用.
// 存在则读入全局 g_caCert 并返回 true; 不存在返回 false, 调用方必须拒绝建连,
// 绝不回退到不校验证书的模式.
static bool loadCaCert() {
  if (!LittleFS.exists(CA_PATH)) return false;
  File f = LittleFS.open(CA_PATH, "r");
  if (!f) return false;
  g_caCert = f.readString();
  f.close();
  if (g_caCert.length() == 0) return false;
  return true;
}

// restore=last 持久化: 每次状态变化后把各路状态写到 /state.json.
// {"relays": [true/false...]}; 写入失败只打日志, 不阻塞开关动作.
static void saveRelayState() {
  JsonDocument doc;
  JsonArray relays = doc["relays"].to<JsonArray>();
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) relays.add(g_relayState[i]);
  File f = LittleFS.open(STATE_PATH, "w");
  if (!f) {
    Serial.println("[STATE] 保存 /state.json 失败");
    return;
  }
  serializeJson(doc, f);
  f.close();
}

// 读 /state.json 里指定路的上次状态; 文件不存在 / 损坏 / 越界时按 OFF (false).
static bool readSavedRelayState(uint8_t index) {
  if (!LittleFS.exists(STATE_PATH)) return false;
  File f = LittleFS.open(STATE_PATH, "r");
  if (!f) return false;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) return false;
  JsonArray relays = doc["relays"].as<JsonArray>();
  if (relays.isNull() || index >= relays.size()) return false;
  return relays[index].as<bool>();
}

// 生成 8 位随机字母数字配网热点密码 (去掉易混淆的 0/O/1/l)
static String generateApPassword() {
  static const char kChars[] =
      "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghjkmnpqrstuvwxyz23456789";
  String pw;
  pw.reserve(8);
  for (uint8_t i = 0; i < 8; i++) {
    pw += kChars[esp_random() % (sizeof(kChars) - 1)];
  }
  return pw;
}

// MD5 校验值格式: 32 位 hex (小写/大写均可)
static bool isValidMd5(const String &md5) {
  if (md5.length() != 32) return false;
  for (uint8_t i = 0; i < md5.length(); i++) {
    char c = md5[i];
    bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
               (c >= 'A' && c <= 'F');
    if (!hex) return false;
  }
  return true;
}

// ---------------- 继电器驱动 ----------------

static void applyRelayPin(uint8_t index) {
  RelayCfg &r = g_cfg.relays[index];
  // inverted=true 时低电平吸合: ON -> LOW, OFF -> HIGH
  bool level = g_relayState[index] ? !r.inverted : r.inverted;
  digitalWrite(r.gpio, level ? HIGH : LOW);
}

static void setRelay(uint8_t index, bool on, bool publish) {
  if (index >= g_cfg.relayCount) return;
  g_relayState[index] = on;
  g_lastRelayState[index] = on;
  applyRelayPin(index);
  // restore=last 用: 每次状态变化后持久化到 /state.json (失败不阻塞)
  saveRelayState();
  Serial.printf("[RELAY] #%u %s (GPIO%u, inverted=%d)\n",
                g_cfg.relays[index].id, on ? "ON" : "OFF",
                g_cfg.relays[index].gpio, (int)g_cfg.relays[index].inverted);
  if (publish) publishRelayState(index, true);
}

static void setAllRelaysOff() {
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) setRelay(i, false, false);
}

// 上电恢复: restore=off -> 断开; restore=on -> 吸合;
// restore=last -> 从 /state.json 读上次状态 (文件不存在或损坏按 OFF).
// 先 digitalWrite(目标电平) 再 pinMode(OUTPUT), 避免 pinMode 瞬间默认电平
// 导致继电器吸合一下 (上电抖动).
static void restoreRelays() {
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) {
    bool on = false;
    if (g_cfg.relays[i].restore == "on") {
      on = true;
    } else if (g_cfg.relays[i].restore == "last") {
      on = readSavedRelayState(i);
    }
    g_relayState[i] = on;
    g_lastRelayState[i] = on;
    // 先把目标电平写到输出锁存器, 再设为输出模式
    bool level = on ? !g_cfg.relays[i].inverted : g_cfg.relays[i].inverted;
    digitalWrite(g_cfg.relays[i].gpio, level ? HIGH : LOW);
    pinMode(g_cfg.relays[i].gpio, OUTPUT);
    applyRelayPin(i);
  }
  Serial.printf("[RELAY] 上电恢复完成, 策略=%s\n", g_cfg.restore.c_str());
}

// ---------------- 状态 LED ----------------
// 配网模式快闪, WiFi 未连慢闪, MQTT 未连双闪, 正常常亮
static void ledTick() {
  unsigned long now = millis();
  uint16_t interval;
  bool steady = false;
  if (g_provisioning) {
    interval = 150;
  } else if (WiFi.status() != WL_CONNECTED) {
    interval = 500;
  } else if (!mqttConnectedAny()) {
    interval = 250;
  } else {
    steady = true;
    interval = 1000;
  }
  if (steady) {
    if (!g_ledOn) {
      digitalWrite(PIN_LED, HIGH);
      g_ledOn = true;
    }
    return;
  }
  if (now - g_lastLedMs >= interval) {
    g_lastLedMs = now;
    g_ledOn = !g_ledOn;
    digitalWrite(PIN_LED, g_ledOn ? HIGH : LOW);
  }
}

// ---------------- MQTT 主题 ----------------
// 每设备主题 (device_id 唯一, 不会串设备):
//   vps/devices/<id>/set/relay/<n>     下行控制, 纯文本 ON / OFF
//   vps/devices/<id>/state/relay/<n>   上行继电器状态 (retain)
//   vps/devices/<id>/state             上行状态 JSON (retain)
//   vps/devices/<id>/status            上行状态 JSON, 与 /state 同一份 (retain)
//   vps/devices/<id>/online            在线状态纯文本 online/offline + LWT (retain)
//   vps/devices/<id>/claim             上行认领码 JSON (MQTT 连接后 + 每次重生成后)
//   vps/devices/<id>/config            下行配置
//   vps/devices/<id>/ota               下行 OTA
//   vps/devices/<id>/unbind            下行解绑, 纯文本 "unbind"
//   homeassistant/switch/<id>_relay<n>/config  HA MQTT Discovery (只走 HA Broker)
static String topicSet(uint8_t n) {
  return "vps/devices/" + g_deviceId + "/set/relay/" + String(n);
}
static String topicState(uint8_t n) {
  return "vps/devices/" + g_deviceId + "/state/relay/" + String(n);
}
static String topicOnline() { return "vps/devices/" + g_deviceId + "/online"; }
static String topicConfig() { return "vps/devices/" + g_deviceId + "/config"; }
static String topicOta() { return "vps/devices/" + g_deviceId + "/ota"; }
static String topicUnbind() { return "vps/devices/" + g_deviceId + "/unbind"; }
static String topicClaim() { return "vps/devices/" + g_deviceId + "/claim"; }
static String topicStatus() { return "vps/devices/" + g_deviceId + "/status"; }
static String topicDiscovery(uint8_t n) {
  return "homeassistant/switch/" + g_deviceId + "_relay" + String(n) + "/config";
}

// 解绑: 清除 WiFi 与配置并重启进配网 (/unbind 主题与 /config {"unbind":true} 共用)
static void doUnbind() {
  Serial.println("[MQTT] 收到解绑指令, 清除配置并重启");
  LittleFS.remove(CONFIG_PATH);
  WiFiManager wm;
  wm.resetSettings();
  delay(500);
  ESP.restart();
}

// ---------------- MQTT 回调 ----------------
static void mqttCallback(char *topic, uint8_t *payload, unsigned int length) {
  String t(topic);
  String msg;
  msg.reserve(length);
  for (unsigned int i = 0; i < length; i++) msg += (char)payload[i];
  msg.trim();
  Serial.printf("[MQTT] 收到 %s : %s\n", t.c_str(), msg.c_str());

  // 1) 继电器控制: vps/devices/<id>/set/relay/<n>, 负载 ON / OFF / 1 / 0 / TOGGLE
  if (t.startsWith("vps/devices/" + g_deviceId + "/set/relay/")) {
    int n = t.substring(t.lastIndexOf('/') + 1).toInt();
    if (n < 1 || n > (int)g_cfg.relayCount) return;
    uint8_t idx = (uint8_t)(n - 1);
    String m = msg;
    m.toUpperCase();
    if (m == "ON" || m == "1") {
      setRelay(idx, true, true);
    } else if (m == "OFF" || m == "0") {
      setRelay(idx, false, true);
    } else if (m == "TOGGLE") {
      setRelay(idx, !g_relayState[idx], true);
    } else {
      // 也接受 JSON: {"state":"ON"} / {"on": true}
      JsonDocument doc;
      if (!deserializeJson(doc, msg)) {
        if (doc["on"].is<bool>()) {
          setRelay(idx, doc["on"].as<bool>(), true);
        } else {
          String s = doc["state"].as<String>();
          s.toUpperCase();
          if (s == "ON") setRelay(idx, true, true);
          if (s == "OFF") setRelay(idx, false, true);
        }
      }
    }
    return;
  }

  // 2) 下行配置: vps/devices/<id>/config, JSON, 存盘后重启生效
  if (t == topicConfig()) {
    JsonDocument doc;
    if (deserializeJson(doc, msg)) {
      Serial.println("[MQTT] config JSON 解析失败, 忽略");
      return;
    }
    // 防御性解绑: 若收到 {"unbind": true}, 与 /unbind 主题行为一致
    if (doc["unbind"].is<bool>() && doc["unbind"].as<bool>()) {
      doUnbind();
      return;
    }
    bool changed = false;
    if (doc["device_name"].is<String>()) { g_cfg.deviceName = doc["device_name"].as<String>(); changed = true; }
    if (doc["mode"].is<String>()) {
      String m = doc["mode"].as<String>();
      if (m == "ha" || m == "vps" || m == "dual") { g_cfg.mode = m; changed = true; }
    }
    if (doc["relay_count"].is<uint8_t>()) {
      uint8_t n = doc["relay_count"].as<uint8_t>();
      if (n >= 1 && n <= MAX_RELAYS) { g_cfg.relayCount = n; changed = true; }
    }
    if (doc["mqtt_host"].is<String>()) { g_cfg.mqttHost = doc["mqtt_host"].as<String>(); changed = true; }
    if (doc["mqtt_port"].is<uint16_t>()) { g_cfg.mqttPort = doc["mqtt_port"].as<uint16_t>(); changed = true; }
    if (doc["token"].is<String>()) { g_cfg.token = doc["token"].as<String>(); changed = true; }
    if (changed) {
      saveConfig();
      publishStatus(true);
      Serial.println("[MQTT] 配置已更新并保存, 30 秒后重启生效");
      g_rebootAt = millis() + 30000UL;  // 预约重启, 不在回调里 delay (会触发看门狗)
    }
    return;
  }

  // 3) OTA: vps/devices/<id>/ota, JSON {"url":"...","version":"1.1.0","md5":"<32 位 hex>"}
  if (t == topicOta()) {
    JsonDocument doc;
    if (deserializeJson(doc, msg)) {
      Serial.println("[MQTT] ota JSON 解析失败, 忽略");
      return;
    }
    String url = doc["url"].as<String>();
    String ver = doc["version"].as<String>();
    String md5 = doc["md5"].as<String>();
    if (url.length() == 0) return;
    handleOta(url, ver, md5);
    return;
  }

  // 4) 解绑: vps/devices/<id>/unbind, 纯文本 "unbind", 清除 WiFi 与配置并重启进配网
  if (t == topicUnbind()) {
    doUnbind();
    return;
  }
}

// ---------------- MQTT 连接 / 上报 ----------------

static bool ensureMqtt() {
  // VPS 链路 (mode=vps / dual 时连; mode=ha 时不连 VPS)
  if (g_cfg.mode == "ha") return false;
  if (g_mqtt.connected()) return true;
  if (WiFi.status() != WL_CONNECTED) return false;
  unsigned long now = millis();
  if (now - g_lastMqttRetryMs < MQTT_RECONNECT_MS) return false;
  g_lastMqttRetryMs = now;

  String host = g_cfg.mqttHost;
  uint16_t port = g_cfg.mqttPort;
  bool tls = g_cfg.mqttTls;
  if (host.length() == 0) return false;

  if (tls) {
    // TLS 必须用 /ca.crt 做 CA 校验; 文件缺失则拒绝建连, 绝不回退到不校验
    if (!loadCaCert()) {
      Serial.println("[MQTT] 拒绝 TLS 连接: 缺少 /ca.crt, 请把 VPS 的 ca.crt 放到 "
                     "firmware/data/ca.crt 后用 pio run -t uploadfs 上传");
      return false;
    }
    g_secureClient.setCACert(g_caCert.c_str());
    g_mqtt.setClient(g_secureClient);
  } else {
    g_mqtt.setClient(g_plainClient);
  }
  g_mqtt.setServer(host.c_str(), port);
  g_mqtt.setCallback(mqttCallback);
  g_mqtt.setBufferSize(1024);

  Serial.printf("[MQTT] 连接 VPS %s:%u tls=%d ...\n", host.c_str(), port, (int)tls);
  String clientId = g_deviceId + "-" + String((uint32_t)esp_random(), HEX);
  bool ok;
  if (g_cfg.mqttUser.length() > 0) {
    ok = g_mqtt.connect(clientId.c_str(), g_cfg.mqttUser.c_str(), g_cfg.mqttPass.c_str(),
                        topicOnline().c_str(), 1, true, "offline");
  } else {
    ok = g_mqtt.connect(clientId.c_str(), topicOnline().c_str(), 1, true, "offline");
  }
  if (!ok) {
    Serial.printf("[MQTT] VPS 连接失败, state=%d\n", g_mqtt.state());
    return false;
  }
  Serial.println("[MQTT] VPS 已连接");

  // 订阅本设备主题
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) {
    g_mqtt.subscribe(topicSet(g_cfg.relays[i].id).c_str(), 1);
  }
  g_mqtt.subscribe(topicConfig().c_str(), 1);
  g_mqtt.subscribe(topicOta().c_str(), 1);
  g_mqtt.subscribe(topicUnbind().c_str(), 1);

  publishStatus(true);
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) publishRelayState(i, true);
  publishClaim();
  return true;
}

// HA 链路 (mode=ha / dual 时连; mode=vps 时不连 HA)
// 明文 1883, 与 VPS 客户端共用 mqttCallback; 只订阅控制主题,
// Discovery 与状态只发到 HA Broker, 绝不经过 VPS 客户端
static bool ensureMqttHa() {
  if (g_cfg.mode == "vps") return false;
  if (g_mqttHa.connected()) return true;
  if (WiFi.status() != WL_CONNECTED) return false;
  unsigned long now = millis();
  if (now - g_lastHaMqttRetryMs < MQTT_RECONNECT_MS) return false;
  g_lastHaMqttRetryMs = now;

  String host = g_cfg.haMqttHost;
  uint16_t port = g_cfg.haMqttPort;
  if (host.length() == 0) return false;

  g_mqttHa.setClient(g_haPlainClient);
  g_mqttHa.setServer(host.c_str(), port);
  g_mqttHa.setCallback(mqttCallback);
  g_mqttHa.setBufferSize(1024);

  Serial.printf("[MQTT] 连接 HA %s:%u ...\n", host.c_str(), port);
  String clientId = g_deviceId + "-ha-" + String((uint32_t)esp_random(), HEX);
  bool ok = g_mqttHa.connect(clientId.c_str(), topicOnline().c_str(), 1, true, "offline");
  if (!ok) {
    Serial.printf("[MQTT] HA 连接失败, state=%d\n", g_mqttHa.state());
    return false;
  }
  Serial.println("[MQTT] HA 已连接");

  for (uint8_t i = 0; i < g_cfg.relayCount; i++) {
    g_mqttHa.subscribe(topicSet(g_cfg.relays[i].id).c_str(), 1);
  }

  publishDiscovery();
  publishStatus(true);
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) publishRelayState(i, true);
  return true;
}

// 任一 Broker 已连接 (供 LED 与状态判断用)
static bool mqttConnectedAny() {
  return g_mqtt.connected() || g_mqttHa.connected();
}

// HA MQTT Discovery: 每个继电器一个 switch 实体
static void publishDiscovery() {
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) {
    uint8_t n = g_cfg.relays[i].id;
    JsonDocument doc;
    doc["name"] = g_cfg.relays[i].name;
    doc["unique_id"] = g_deviceId + "_relay" + String(n);
    doc["state_topic"] = topicState(n);
    doc["command_topic"] = topicSet(n);
    doc["payload_on"] = "ON";
    doc["payload_off"] = "OFF";
    doc["state_on"] = "ON";
    doc["state_off"] = "OFF";
    doc["device"]["identifiers"][0] = g_deviceId;
    doc["device"]["name"] = g_cfg.deviceName;
    doc["device"]["model"] = "ESP32 Relay x" + String(g_cfg.relayCount);
    doc["device"]["manufacturer"] = "ESP32 Relay Fleet";
    doc["device"]["sw_version"] = FIRMWARE_VERSION;
    String payload;
    serializeJson(doc, payload);
    // Discovery 只走 HA Broker, 绝不经过 VPS 客户端
    g_mqttHa.publish(topicDiscovery(n).c_str(), payload.c_str(), true);
    Serial.printf("[HA] Discovery 已发布: relay %u\n", n);
  }
}

// 上报认领码给 VPS 后端 (后端写入 claims 表, 供网页认领用)
// 只走 VPS 客户端; ha 模式下无 VPS 连接时直接跳过
static void publishClaim() {
  if (!g_mqtt.connected() || !claimValid()) return;
  JsonDocument doc;
  doc["device_id"] = g_deviceId;
  doc["claim_code"] = g_claimCode;
  doc["expires_in_s"] = (int)(CLAIM_VALID_MS / 1000);
  String payload;
  serializeJson(doc, payload);
  g_mqtt.publish(topicClaim().c_str(), payload.c_str(), false);
  Serial.printf("[CLAIM] 认领码已上报: %s\n", g_claimCode.c_str());
}

static void publishRelayState(uint8_t index, bool retained) {
  if (index >= g_cfg.relayCount) return;
  String state = g_relayState[index] ? "ON" : "OFF";
  // 向所有已连接的 Broker 各发一份
  if (g_mqtt.connected()) {
    g_mqtt.publish(topicState(g_cfg.relays[index].id).c_str(), state.c_str(), retained);
  }
  if (g_mqttHa.connected()) {
    g_mqttHa.publish(topicState(g_cfg.relays[index].id).c_str(), state.c_str(), retained);
  }
}

static void publishStatus(bool retained) {
  if (!mqttConnectedAny()) return;
  JsonDocument doc;
  doc["device_id"] = g_deviceId;
  doc["device_name"] = g_cfg.deviceName;
  doc["firmware_version"] = FIRMWARE_VERSION;
  doc["online"] = true;
  doc["mode"] = g_cfg.mode;
  doc["rssi"] = WiFi.RSSI();
  doc["uptime_s"] = (uint32_t)(millis() / 1000);
  doc["ip"] = WiFi.localIP().toString();
  doc["free_heap"] = ESP.getFreeHeap();
  JsonArray relays = doc["relays"].to<JsonArray>();
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) {
    JsonObject r = relays.add<JsonObject>();
    r["id"] = g_cfg.relays[i].id;
    r["state"] = g_relayState[i] ? "ON" : "OFF";
    r["gpio"] = g_cfg.relays[i].gpio;
  }
  String payload;
  serializeJson(doc, payload);
  // 同一份 JSON 同时发到 /state 与 /status; 纯文本 online 发到 /online (LWT 主题)
  // 在线主题 + 状态主题都带 retain, 云端 / HA 重启后仍能读到最后状态
  // 向所有已连接的 Broker 各发一份
  if (g_mqtt.connected()) {
    g_mqtt.publish(topicOnline().c_str(), "online", retained);
    g_mqtt.publish(("vps/devices/" + g_deviceId + "/state").c_str(), payload.c_str(), retained);
    g_mqtt.publish(topicStatus().c_str(), payload.c_str(), retained);
  }
  if (g_mqttHa.connected()) {
    g_mqttHa.publish(topicOnline().c_str(), "online", retained);
    g_mqttHa.publish(("vps/devices/" + g_deviceId + "/state").c_str(), payload.c_str(), retained);
    g_mqttHa.publish(topicStatus().c_str(), payload.c_str(), retained);
  }
  Serial.printf("[MQTT] 状态已上报: rssi=%d uptime=%lus\n", WiFi.RSSI(), (unsigned long)(millis() / 1000));
}

// ---------------- 版本比较与 OTA ----------------

// 仅当 candidate > current (x.y.z 逐段比较) 才升级
static bool isNewerVersion(const String &candidate, const String &current) {
  if (candidate.length() == 0) return true;  // 未给版本时按有新包处理
  int c[3] = {0, 0, 0}, o[3] = {0, 0, 0};
  sscanf(candidate.c_str(), "%d.%d.%d", &c[0], &c[1], &c[2]);
  sscanf(current.c_str(), "%d.%d.%d", &o[0], &o[1], &o[2]);
  for (int i = 0; i < 3; i++) {
    if (c[i] > o[i]) return true;
    if (c[i] < o[i]) return false;
  }
  return false;
}

static void handleOta(const String &url, const String &version, const String &md5) {
  if (version.length() && !isNewerVersion(version, FIRMWARE_VERSION)) {
    Serial.printf("[OTA] 已是最新或更新 (%s >= %s), 跳过\n",
                  FIRMWARE_VERSION, version.c_str());
    return;
  }
  // (a) 只接受 https 地址
  if (!url.startsWith("https://")) {
    Serial.printf("[OTA] 拒绝非 https 的 OTA 地址: %s\n", url.c_str());
    return;
  }
  // (c) md5 必填, 须为 32 位 hex
  if (!isValidMd5(md5)) {
    Serial.println("[OTA] 拒绝执行: 缺少有效 md5 (须为 32 位 hex)");
    return;
  }
  // (b) https 必须用 /ca.crt 做 CA 校验, 缺 CA 文件则拒绝
  if (!loadCaCert()) {
    Serial.println("[OTA] 拒绝执行: 缺少 /ca.crt, 请把 VPS 的 ca.crt 放到 "
                   "firmware/data/ca.crt 后用 pio run -t uploadfs 上传");
    return;
  }
  Serial.printf("[OTA] 开始升级: %s (目标版本 %s, md5 %s)\n",
                url.c_str(), version.c_str(), md5.c_str());
  publishStatus(true);
  // OTA 下载会长时间阻塞, 先把看门狗摘掉, 避免 30 秒超时重启
  esp_task_wdt_delete(NULL);

  // 手动下载流程: HTTPClient 流式下载 -> Update.begin -> Update.setMD5(md5)
  // -> 分块写入 -> Update.end() (MD5 不符则 Update.end() 返回 false, 中止升级)
  WiFiClientSecure client;
  client.setCACert(g_caCert.c_str());
  HTTPClient http;
  http.setTimeout(30000);
  if (!http.begin(client, url)) {
    Serial.println("[OTA] HTTPClient begin 失败");
    esp_task_wdt_add(NULL);
    http.end();
    return;
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    Serial.printf("[OTA] 下载失败: HTTP %d\n", code);
    esp_task_wdt_add(NULL);
    http.end();
    return;
  }
  int total = http.getSize();  // -1 表示未知长度 (分块传输)
  if (total > 0 && (size_t)total > ESP.getFreeSketchSpace()) {
    Serial.println("[OTA] 固件过大, 超出空闲 Flash");
    esp_task_wdt_add(NULL);
    http.end();
    return;
  }
  if (!Update.begin(total > 0 ? (size_t)total : UPDATE_SIZE_UNKNOWN)) {
    Serial.printf("[OTA] Update.begin 失败: %s\n", Update.errorString());
    esp_task_wdt_add(NULL);
    http.end();
    return;
  }
  Update.setMD5(md5.c_str());
  WiFiClient *stream = http.getStreamPtr();
  uint8_t buf[1024];
  size_t remaining = total > 0 ? (size_t)total : 0;
  bool ok = true;
  unsigned long lastDataMs = millis();
  while (http.connected() && (total < 0 || remaining > 0)) {
    size_t avail = stream->available();
    if (avail == 0) {
      if (millis() - lastDataMs > 30000UL) {
        Serial.println("[OTA] 下载超时 30 秒无数据");
        ok = false;
        break;
      }
      delay(10);
      continue;
    }
    lastDataMs = millis();
    size_t toRead = avail;
    if (toRead > sizeof(buf)) toRead = sizeof(buf);
    if (total > 0 && toRead > remaining) toRead = remaining;
    int n = stream->readBytes(buf, toRead);
    if (n <= 0) {
      ok = false;
      break;
    }
    if (Update.write(buf, (size_t)n) != (size_t)n) {
      Serial.printf("[OTA] 写入失败: %s\n", Update.errorString());
      ok = false;
      break;
    }
    if (total > 0) remaining -= (size_t)n;
  }
  http.end();
  if (!ok) {
    Serial.println("[OTA] 下载/写入失败, 正在回滚到上一版固件");
    Update.abort();
    if (Update.canRollBack()) {
      Serial.println("[OTA] 正在回滚到上一版固件");
      Update.rollBack();
    }
    ESP.restart();
    return;
  }
  if (!Update.end()) {
    // MD5 不符 (或其它校验失败) 时 Update.end() 返回 false, 旧固件保留
    Serial.printf("[OTA] 校验失败 (MD5 不符?): %s\n", Update.errorString());
    if (Update.canRollBack()) {
      Serial.println("[OTA] 正在回滚到上一版固件");
      Update.rollBack();
    }
    ESP.restart();
    return;
  }
  Serial.println("[OTA] 升级成功, 重启中");
  ESP.restart();  // 成功后重启进新固件 (看门狗不必加回)
}

// ---------------- WiFiManager 配网 ----------------

static void saveConfigCallback() {
  g_shouldSaveConfig = true;
}

static void apCallback(WiFiManager *wm) {
  g_provisioning = true;
  Serial.printf("[AP] 配网热点已开启: %s, 请连接后打开 192.168.4.1\n", g_apName.c_str());
  Serial.printf("[AP] 配网热点密码: %s\n", g_cfg.ap_password.c_str());
  Serial.printf("[AP] 认领码 claim_code=%s (10 分钟内有效)\n", g_claimCode.c_str());
  (void)wm;
}

static void setupWifiManager() {
  // 每次进配网都刷新认领码, 保证 10 分钟有效期从开热点算起
  regenerateClaimCode();

  WiFiManager wm;
  wm.setSaveConfigCallback(saveConfigCallback);
  wm.setAPCallback(apCallback);
  wm.setConfigPortalTimeout(180);        // 3 分钟无人配置自动退出
  wm.setConnectTimeout(20);
  wm.setBreakAfterConfig(true);

  // 配网页面顶部显示设备 ID 与认领码 (给 VPS 认领用)
  // 注意: WiFiManager 只保存指针不拷贝, 必须用全局 String 持有
  g_customHead = "<p>设备 ID: <b>" + g_deviceId + "</b><br>认领码: <b>" +
                 g_claimCode + "</b> (10 分钟内有效)</p>";
  wm.setCustomHeadElement(g_customHead.c_str());

  char bufCount[4], bufMqttPort[6], bufHaPort[6], bufTls[2];
  snprintf(bufCount, sizeof(bufCount), "%u", g_cfg.relayCount);
  snprintf(bufMqttPort, sizeof(bufMqttPort), "%u", g_cfg.mqttPort);
  snprintf(bufHaPort, sizeof(bufHaPort), "%u", g_cfg.haMqttPort);
  snprintf(bufTls, sizeof(bufTls), "%d", g_cfg.mqttTls ? 1 : 0);

  p_deviceName = new WiFiManagerParameter("device_name", "设备名称", g_cfg.deviceName.c_str(), 32);
  p_relayCount = new WiFiManagerParameter("relay_count", "继电器路数 (1-4)", bufCount, 2);
  p_mode = new WiFiManagerParameter("mode", "模式 ha / vps / dual", g_cfg.mode.c_str(), 8);
  p_mqttHost = new WiFiManagerParameter("mqtt_host", "VPS MQTT 地址", g_cfg.mqttHost.c_str(), 64);
  p_mqttPort = new WiFiManagerParameter("mqtt_port", "VPS MQTT 端口", bufMqttPort, 6);
  p_mqttTls = new WiFiManagerParameter("mqtt_tls", "VPS MQTT 用 TLS (1/0)", bufTls, 2);
  p_mqttUser = new WiFiManagerParameter("mqtt_user", "MQTT 用户名 (可空)", g_cfg.mqttUser.c_str(), 32);
  // 密码类字段不预填已存值 (页面留空表示不改); 保存时只在输入非空时才覆盖原值
  p_mqttPass = new WiFiManagerParameter("mqtt_pass", "MQTT 密码 (留空不改)", "", 64);
  p_haHost = new WiFiManagerParameter("ha_mqtt_host", "HA Mosquitto 地址", g_cfg.haMqttHost.c_str(), 64);
  p_haPort = new WiFiManagerParameter("ha_mqtt_port", "HA Mosquitto 端口", bufHaPort, 6);
  p_token = new WiFiManagerParameter("token", "局域网 Token (留空不改, 未设置则局域网控制不可用)", "", 64);
  p_apPassword = new WiFiManagerParameter("ap_password", "配网热点密码 (留空不改)", "", 32);

  wm.addParameter(p_deviceName);
  wm.addParameter(p_relayCount);
  wm.addParameter(p_mode);
  wm.addParameter(p_mqttHost);
  wm.addParameter(p_mqttPort);
  wm.addParameter(p_mqttTls);
  wm.addParameter(p_mqttUser);
  wm.addParameter(p_mqttPass);
  wm.addParameter(p_haHost);
  wm.addParameter(p_haPort);
  wm.addParameter(p_token);
  wm.addParameter(p_apPassword);

  // 配网热点带密码: 首次启动 ap_password 为空时生成 8 位随机密码并存盘
  if (g_cfg.ap_password.length() == 0) {
    g_cfg.ap_password = generateApPassword();
    saveConfig();
  }
  Serial.printf("[AP] 配网热点密码: %s\n", g_cfg.ap_password.c_str());

  // 热点名 ESP32-XXXXXX (MAC 后 3 字节), 带密码
  // autoConnect 最长阻塞 180 秒, 超过 30 秒看门狗, 先摘掉, 返回后再加回
  esp_task_wdt_delete(NULL);
  bool connected = wm.autoConnect(g_apName.c_str(), g_cfg.ap_password.c_str());
  esp_task_wdt_add(NULL);
  if (!connected) {
    Serial.println("[WiFi] 配网超时未连接, 重启重试");
    delay(1000);
    ESP.restart();
  }
  g_provisioning = false;
  Serial.printf("[WiFi] 已连接: %s, IP=%s, RSSI=%d\n",
                WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.RSSI());

  // 用户在配网页改了参数 -> 回写配置
  if (g_shouldSaveConfig && p_deviceName != nullptr) {
    g_cfg.deviceName = p_deviceName->getValue();
    uint8_t n = (uint8_t)atoi(p_relayCount->getValue());
    if (n >= 1 && n <= MAX_RELAYS) g_cfg.relayCount = n;
    String m = p_mode->getValue();
    if (m == "ha" || m == "vps" || m == "dual") g_cfg.mode = m;
    g_cfg.mqttHost = p_mqttHost->getValue();
    g_cfg.mqttPort = (uint16_t)atoi(p_mqttPort->getValue());
    g_cfg.mqttTls = (atoi(p_mqttTls->getValue()) != 0);
    g_cfg.mqttUser = p_mqttUser->getValue();
    // 密码类字段只在用户输入了非空值时才覆盖原值, 留空表示不改 (防清空已存密码)
    if (p_mqttPass->getValue() != nullptr && strlen(p_mqttPass->getValue()) > 0) {
      g_cfg.mqttPass = p_mqttPass->getValue();
    }
    g_cfg.haMqttHost = p_haHost->getValue();
    g_cfg.haMqttPort = (uint16_t)atoi(p_haPort->getValue());
    if (p_token->getValue() != nullptr && strlen(p_token->getValue()) > 0) {
      g_cfg.token = p_token->getValue();
    }
    if (p_apPassword != nullptr && p_apPassword->getValue() != nullptr &&
        strlen(p_apPassword->getValue()) > 0) {
      g_cfg.ap_password = p_apPassword->getValue();
    }
    saveConfig();
    g_shouldSaveConfig = false;
  }
}

// ---------------- 局域网 Web 服务 (端口 80) ----------------

// token 鉴权: Authorization: Bearer <token> 或 ?token=<token>;
// token 未设置时返回 false (局域网控制一律拒绝, 只读的 / 与 /api/status 除外).
// 配网时必须设置局域网 token, 否则 /api/relay、/api/config、/api/claim 均不可用.
static bool checkAuth() {
  if (g_cfg.token.length() == 0) return false;
  if (g_server.hasHeader("Authorization")) {
    String h = g_server.header("Authorization");
    if (h == "Bearer " + g_cfg.token) return true;
  }
  if (g_server.hasArg("token") && g_server.arg("token") == g_cfg.token) return true;
  return false;
}

static void sendJson(int code, const String &body) {
  g_server.send(code, "application/json", body);
}

static void handleRoot() {
  // 只读状态页 (/ 与 /api/status) 不鉴权, 保持可读
  JsonDocument doc;
  doc["device_id"] = g_deviceId;
  doc["device_name"] = g_cfg.deviceName;
  doc["firmware"] = FIRMWARE_VERSION;
  doc["mode"] = g_cfg.mode;
  doc["rssi"] = WiFi.RSSI();
  doc["uptime_s"] = (uint32_t)(millis() / 1000);
  doc["ip"] = WiFi.localIP().toString();
  doc["claim_code_valid"] = claimValid();
  JsonArray relays = doc["relays"].to<JsonArray>();
  for (uint8_t i = 0; i < g_cfg.relayCount; i++) {
    JsonObject r = relays.add<JsonObject>();
    r["id"] = g_cfg.relays[i].id;
    r["name"] = g_cfg.relays[i].name;
    r["gpio"] = g_cfg.relays[i].gpio;
    r["state"] = g_relayState[i] ? "ON" : "OFF";
  }
  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

// GET /api/relay?n=1&state=ON|OFF|TOGGLE
static void handleRelay() {
  if (!checkAuth()) { sendJson(401, "{\"error\":\"unauthorized\"}"); return; }
  if (!g_server.hasArg("n") || !g_server.hasArg("state")) {
    sendJson(400, "{\"error\":\"need ?n=1&state=ON\"}");
    return;
  }
  int n = g_server.arg("n").toInt();
  if (n < 1 || n > (int)g_cfg.relayCount) {
    sendJson(400, "{\"error\":\"relay out of range\"}");
    return;
  }
  String s = g_server.arg("state");
  s.toUpperCase();
  uint8_t idx = (uint8_t)(n - 1);
  if (s == "ON") setRelay(idx, true, true);
  else if (s == "OFF") setRelay(idx, false, true);
  else if (s == "TOGGLE") setRelay(idx, !g_relayState[idx], true);
  else { sendJson(400, "{\"error\":\"state must be ON/OFF/TOGGLE\"}"); return; }
  JsonDocument doc;
  doc["id"] = n;
  doc["state"] = g_relayState[idx] ? "ON" : "OFF";
  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

// POST /api/config (JSON, 需 token): 改模式 / 路数 / MQTT 后存盘重启
static void handleConfigPost() {
  if (!checkAuth()) { sendJson(401, "{\"error\":\"unauthorized\"}"); return; }
  if (!g_server.hasArg("plain")) { sendJson(400, "{\"error\":\"empty body\"}"); return; }
  JsonDocument doc;
  if (deserializeJson(doc, g_server.arg("plain"))) {
    sendJson(400, "{\"error\":\"bad json\"}");
    return;
  }
  bool changed = false;
  if (doc["device_name"].is<String>()) { g_cfg.deviceName = doc["device_name"].as<String>(); changed = true; }
  if (doc["mode"].is<String>()) {
    String m = doc["mode"].as<String>();
    if (m == "ha" || m == "vps" || m == "dual") { g_cfg.mode = m; changed = true; }
  }
  if (doc["relay_count"].is<uint8_t>()) {
    uint8_t n = doc["relay_count"].as<uint8_t>();
    if (n >= 1 && n <= MAX_RELAYS) { g_cfg.relayCount = n; changed = true; }
  }
  if (doc["token"].is<String>()) { g_cfg.token = doc["token"].as<String>(); changed = true; }
  if (!changed) { sendJson(400, "{\"error\":\"nothing changed\"}"); return; }
  saveConfig();
  sendJson(200, "{\"ok\":true,\"rebooting\":true}");
  delay(500);
  ESP.restart();
}

// GET /api/claim: 返回当前认领码 (仅 10 分钟内有效, 过期返回 expired)
// 须通过 token 鉴权; token 未设置时也拒绝 (401, 提示先在配网页面设置局域网 token)
static void handleClaim() {
  if (!checkAuth()) {
    sendJson(401, "{\"error\":\"unauthorized\",\"note\":\"请先在配网页面设置局域网 token\"}");
    return;
  }
  JsonDocument doc;
  doc["device_id"] = g_deviceId;
  if (claimValid()) {
    doc["claim_code"] = g_claimCode;
    doc["valid"] = true;
  } else {
    doc["claim_code"] = nullptr;
    doc["valid"] = false;
    doc["note"] = "expired, press BOOT 5s or reboot to regenerate";
  }
  String out;
  serializeJson(doc, out);
  sendJson(200, out);
}

static void setupWebServer() {
  g_server.on("/", HTTP_GET, handleRoot);
  g_server.on("/api/status", HTTP_GET, handleRoot);
  g_server.on("/api/relay", HTTP_GET, handleRelay);
  g_server.on("/api/config", HTTP_POST, handleConfigPost);
  g_server.on("/api/claim", HTTP_GET, handleClaim);
  g_server.onNotFound([]() {
    sendJson(404, "{\"error\":\"not found\"}");
  });
  const char *headers[] = {"Authorization"};
  g_server.collectHeaders(headers, 1);
  g_server.begin();
  Serial.println("[WEB] 局域网服务已启动: http://<ip>/ (端口 80, 需 token)");
}

// ---------------- 物理按键 ----------------
// 短按: 切换继电器 1; 长按 5 秒: 清除 WiFi + 配置, 重启进配网
static void handleButton() {
  static bool pressed = false;
  static unsigned long pressStart = 0;
  static bool longDone = false;
  bool down = (digitalRead(PIN_BUTTON) == LOW);  // 低电平有效
  unsigned long now = millis();

  if (down && !pressed) {
    pressed = true;
    pressStart = now;
    longDone = false;
  } else if (down && pressed && !longDone && now - pressStart >= LONG_PRESS_MS) {
    longDone = true;
    Serial.println("[BTN] 长按 5 秒: 清除配网与配置, 重启");
    LittleFS.remove(CONFIG_PATH);
    WiFiManager wm;
    wm.resetSettings();
    delay(500);
    ESP.restart();
  } else if (!down && pressed) {
    pressed = false;
    if (!longDone && now - pressStart >= 50) {  // 消抖 50ms
      setRelay(0, !g_relayState[0], true);
      Serial.println("[BTN] 短按: 切换继电器 1");
    }
  }
}

// ---------------- setup / loop ----------------

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.printf("\n[BOOT] ESP32 Relay Fleet v%s\n", FIRMWARE_VERSION);

  // 看门狗 30 秒, 卡死自动重启 (ESP-IDF 5+ 用结构体版 API, 旧版用双参数版)
#if defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR >= 5
  esp_task_wdt_config_t wdtConfig = {
      .timeout_ms = WDT_TIMEOUT_S * 1000,
      .idle_core_mask = 0,
      .trigger_panic = true,
  };
  esp_task_wdt_init(&wdtConfig);
#else
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
  esp_task_wdt_add(NULL);

  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(PIN_LED, OUTPUT);
  digitalWrite(PIN_LED, LOW);

  // 设备 ID 由 MAC 生成, 形如 ESP32-A1B2C3
  g_deviceId = "ESP32-" + macSuffix();
  g_apName = g_deviceId;  // 热点名 ESP32-XXXXXX
  randomSeed((unsigned)esp_random());

  if (!LittleFS.begin(true)) {
    Serial.println("[FS] LittleFS 挂载失败, 尝试格式化后重试");
    LittleFS.begin(true);
  }
  loadConfig();

  // 继电器先按 restore 策略上电 (默认全部断开)
  restoreRelays();

  // WiFi 配网 (首次启动自动开热点, 已配网则直连)
  setupWifiManager();

  // 局域网 Web 服务
  setupWebServer();

  regenerateClaimCode();
  Serial.printf("[BOOT] 就绪: device_id=%s ip=%s claim=%s\n",
                g_deviceId.c_str(), WiFi.localIP().toString().c_str(),
                g_claimCode.c_str());
}

void loop() {
  esp_task_wdt_reset();  // 喂狗
  g_server.handleClient();
  handleButton();
  ledTick();

  // WiFi 断线自动重连 (WiFiManager 的自动重连 + 手动兜底)
  if (WiFi.status() != WL_CONNECTED) {
    static unsigned long lastWifiRetry = 0;
    if (millis() - lastWifiRetry > 10000UL) {
      lastWifiRetry = millis();
      Serial.println("[WiFi] 断线, 尝试重连");
      WiFi.reconnect();
    }
    delay(50);
    return;
  }

  // MQTT 断线自动重连 (按模式连 VPS / HA, dual 两边都连)
  ensureMqtt();
  ensureMqttHa();
  if (g_mqtt.connected()) g_mqtt.loop();
  if (g_mqttHa.connected()) g_mqttHa.loop();

  // 预约重启 (如 MQTT 下发配置后)
  if (g_rebootAt != 0 && (int32_t)(millis() - g_rebootAt) >= 0) {
    Serial.println("[SYS] 预约重启时间到, 重启");
    delay(200);
    ESP.restart();
  }

  // 认领码过期后自动刷新, 若 MQTT 已连接立即重发新码给后端
  if (!claimValid()) {
    regenerateClaimCode();
    publishClaim();
  }

  // 周期上报状态 (retain)
  if (millis() - g_lastStatusMs >= STATUS_INTERVAL_MS) {
    g_lastStatusMs = millis();
    publishStatus(true);
  }

  delay(10);
}
