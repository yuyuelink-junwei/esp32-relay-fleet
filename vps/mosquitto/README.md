# Mosquitto（MQTT Broker）说明

VPS 上的 MQTT Broker 只监听 TLS 加密端口：**8883（MQTT over TLS）**和 **9001（WebSocket over TLS）**，不开放明文 1883 端口。所有客户端必须用用户名 + 密码登录（`allow_anonymous false`）。

## 目录结构

```
vps/mosquitto/
├── mosquitto.conf   # Broker 配置
├── acl.conf         # 主题访问控制（见下）
├── passwd           # MQTT 用户密码文件（mosquitto_passwd 生成，勿手工编辑密码哈希）
├── certs/           # TLS 证书：ca.crt、server.crt、server.key
├── data/            # 持久化数据（ retained 消息等）
└── log/             # 日志
```

`passwd`、`certs/`、`data/`、`log/` 首次部署时不存在，需要按下面步骤生成。

## 一、生成 TLS 证书

证书文件必须放在 `vps/mosquitto/certs/`，文件名与 `mosquitto.conf` 一致：`ca.crt`、`server.crt`、`server.key`。

### 测试环境：自签名证书（仅用于测试）

```bash
cd ~/workspace/esp32-relay-fleet/vps/mosquitto
mkdir -p certs data log

# 1. 自签 CA
openssl req -x509 -newkey rsa:2048 -keyout certs/ca.key -out certs/ca.crt \
  -days 3650 -nodes -subj "/CN=relay-ca"

# 2. 服务器证书（CN 必须是 VPS 域名或 IP，ESP32 会校验）
openssl req -newkey rsa:2048 -keyout certs/server.key -out /tmp/server.csr \
  -nodes -subj "/CN=你的VPS域名或IP"
openssl x509 -req -in /tmp/server.csr -CA certs/ca.crt -CAkey certs/ca.key \
  -CAcreateserial -out certs/server.crt -days 3650

chmod 600 certs/server.key certs/ca.key
```

> 自签名证书需要把 `ca.crt` 烧录/内置到 ESP32 固件中做校验（`esp_mqtt_client_config_t.cert_pem`），
> 或测试时跳过校验。生产环境不要用自签名。

### 生产环境：Let's Encrypt（推荐）

```bash
# 以域名 relay.example.com 为例，先用 certbot 申请证书
sudo apt install certbot
sudo certbot certonly --standalone -d relay.example.com

# 复制到 mosquitto 目录（mosquitto.conf 引用的是这些路径）
sudo cp /etc/letsencrypt/live/relay.example.com/fullchain.pem certs/server.crt
sudo cp /etc/letsencrypt/live/relay.example.com/privkey.pem  certs/server.key
sudo cp /etc/letsencrypt/live/relay.example.com/chain.pem     certs/ca.crt
sudo chmod 600 certs/server.key
sudo chown -R 1883:1883 certs   # mosquitto 容器内 uid/gid
```

证书到期前用 `certbot renew` 续期，续期后重新复制并 `docker compose restart mosquitto`。

## 二、创建 MQTT 用户

密码文件用 `mosquitto_passwd` 管理。可以在 VPS 上用容器内的命令操作（不需要在宿主机安装 mosquitto）：

```bash
cd ~/workspace/esp32-relay-fleet/vps

# 首次创建密码文件，同时创建 backend 账号（后端服务用）
docker run --rm -v "$PWD/mosquitto:/mosquitto" eclipse-mosquitto:2 \
  mosquitto_passwd -c -b /mosquitto/passwd backend '<backend密码>'

# 创建管理员账号（人工调试 mosquitto_sub/pub 用）
docker run --rm -v "$PWD/mosquitto:/mosquitto" eclipse-mosquitto:2 \
  mosquitto_passwd -b /mosquitto/passwd admin '<管理员密码>'

# 为每台设备创建账号：用户名 = device_id，密码 = 随机强密码
docker run --rm -v "$PWD/mosquitto:/mosquitto" eclipse-mosquitto:2 \
  mosquitto_passwd -b /mosquitto/passwd relay-01 '<设备密码>'

# 删除用户（设备解绑/报废时）
docker run --rm -v "$PWD/mosquitto:/mosquitto" eclipse-mosquitto:2 \
  mosquitto_passwd -D /mosquitto/passwd relay-01

# 改动密码文件后让 broker 重新加载
docker compose restart mosquitto
```

> 设备首次上电联网后，会把 6 位数字认领码通过 MQTT 主题
> `vps/devices/<device_id>/claim` 上报给后端（JSON `{"device_id", "claim_code", "expires_in_s": 600}`），
> 后端写入 `claims` 表；用户再用 `POST /devices/claim` 认领。
> 设备的 MQTT 账号（用户名 = device_id）需要事先用下面的 `mosquitto_passwd` 命令创建，
> 后端不会自动创建设备账号。手工建账号只用于调试或手工补录。
>
> `-c` 参数会清空重建密码文件，只在首次创建时用一次；追加用户时不要加 `-c`。

## 三、主题隔离（ACL）是怎么工作的

`acl.conf` 中的关键规则：

```
pattern readwrite vps/devices/%u/#
```

`%u` 会被替换成当前登录的 MQTT 用户名，而设备登录用的用户名就是它自己的 `device_id`。
因此设备 `relay-01` 只能读写 `vps/devices/relay-01/#` 下的主题：

| 主题 | 方向 | 内容 |
|---|---|---|
| `vps/devices/relay-01/claim` | 设备 → 后端 | JSON `{"device_id", "claim_code": "123456", "expires_in_s": 600}` 上报认领码 |
| `vps/devices/relay-01/state` | 设备 → 后端 | 上报状态 JSON（retained，含 `firmware_version`、`online`） |
| `vps/devices/relay-01/status` | 设备 → 后端 | 上报状态 JSON，与 `/state` 同一份（retained） |
| `vps/devices/relay-01/online` | 设备 → 后端 | 纯文本 `online` / `offline`（LWT） |
| `vps/devices/relay-01/set/relay/1` | 后端 → 设备 | 纯文本 `ON` / `OFF` 开/关继电器 |
| `vps/devices/relay-01/config` | 后端 → 设备 | JSON 配置 |
| `vps/devices/relay-01/unbind` | 后端 → 设备 | 纯文本 `unbind` 解绑/恢复出厂 |
| `vps/devices/relay-01/ota` | 后端 → 设备 | `{"version": "...", "url": "..."}` |

设备 `relay-01` 订阅 `vps/devices/relay-02/#` 会被 Broker 拒绝，
也就看不到、控制不了别人的设备。后端用的 `backend` 账号有 `vps/devices/#` 的读写权限，
`admin` 账号有全部主题权限（仅供调试）。

## 四、常用调试命令

```bash
# 看 Broker 日志
docker compose logs -f mosquitto

# 订阅某台设备的全部主题（用 admin 账号）
docker exec relay-mosquitto mosquitto_sub -h localhost -p 8883 \
  --cafile /mosquitto/certs/ca.crt -u admin -P '<管理员密码>' \
  -t 'vps/devices/relay-01/#' -v

# 手动给设备发开继电器命令（纯文本 ON / OFF）
docker exec relay-mosquitto mosquitto_pub -h localhost -p 8883 \
  --cafile /mosquitto/certs/ca.crt -u backend -P '<backend密码>' \
  -t 'vps/devices/relay-01/set/relay/1' -m 'ON'
```
