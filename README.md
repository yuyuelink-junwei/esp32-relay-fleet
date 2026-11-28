# ESP32 继电器舰队（ESP32 Relay Fleet）

用一台 ESP32 控制一路（可扩展多路）继电器，统一管理家里 / 多处的多台设备。
支持两种管理方式，可以只用其中一种，也可以同时用：

- **局域网 Home Assistant（HA）模式**：设备在家里内网，通过 MQTT 自动发现，直接出现在 HA 里开关。
- **VPS 云端模式**：设备通过加密 MQTT 连到自己的 VPS，在网页控制台远程开关、定时、OTA 升级。
- **双模式（dual）**：同时连 HA 和 VPS，两边都能控制。

> 适用人群：家里已有一台内网 Home Assistant，又想在外出时远程管理多台 ESP32 继电器，
> 且不想把 HA 直接暴露到公网的人。

---

## 目录

- [架构](#架构)
- [接口约定](#接口约定)
- [默认配置](#默认配置)
- [硬件接线（1 路继电器）](#硬件接线1-路继电器)
- [安全须知（强电，必读）](#安全须知强电必读)
- [刷固件](#刷固件)
- [快速上手 A：用自己的 Home Assistant（2 分钟）](#快速上手-a用自己的-home-assistant2-分钟)
- [快速上手 B：用 VPS 认领码](#快速上手-b用-vps-认领码)
- [添加 / 删除设备](#添加--删除设备)
- [部署 VPS（Ubuntu 24 + Docker）](#部署-vpsubuntu-24--docker)
- [网页控制台用法](#网页控制台用法)
- [需要你填写的东西](#需要你填写的东西)
- [安全说明](#安全说明)
- [故障排查](#故障排查)
- [项目结构](#项目结构)

---

## 架构

```text
                    ┌──────────────────────────────┐
                    │  ESP32 设备 × N               │
                    │  继电器 1 路（默认引脚按芯片，见下表）│
                    │  模式：ha / vps / dual        │
                    └──────┬───────────────┬───────┘
                           │               │
              局域网 MQTT（可选 TLS）   公网 MQTT over TLS
                           │               │
                           ▼               ▼
              ┌──────────────────┐  ┌──────────────────────────┐
              │ 家里内网          │  │ VPS（Ubuntu 24）          │
              │ Home Assistant   │  │  Mosquitto（MQTT）        │
              │  + MQTT Broker   │  │  FastAPI（后端 /api）      │
              │  自动发现开关实体 │  │  PostgreSQL（设备/用户/定时）│
              │  与家里自动化联动 │  │  Nginx（HTTPS 反代 + 前端） │
              └──────────────────┘  └──────────────────────────┘
                           │               │
                           │               ▼
                           │         网页控制台
                           │         vps/frontend/index.html
                           │         登录 → 认领 → 开关 / 定时 / OTA
                           └───────────────┘
```

要点：

| 链路 | 说明 |
| --- | --- |
| ESP32 → HA | 同一局域网，MQTT 自动发现（Home Assistant Discovery），无需手动建实体 |
| ESP32 → VPS | 公网 MQTT over TLS（8883），设备用账号密码 / 证书认证，只连自己的服务器 |
| 用户 → VPS | HTTPS 访问网页控制台，JWT 登录；Nginx 反代 `/api/` 到 FastAPI |
| HA 与 VPS | **两者互不依赖、互不连通**。HA 只在内网，VPS 只管云端；`dual` 模式是设备同时连两边，不是 HA 与 VPS 互联 |

数据流（以 VPS 开关为例）：

```text
网页点“开” → POST /api/devices/{id}/relay/1 {"on": true}
  → FastAPI 写库并经 Mosquitto 下发纯文本 MQTT 指令 `ON`
  → ESP32 收到 → 对应 GPIO 置低（反向驱动）→ 继电器吸合
  → ESP32 回报状态 → 网页 15 秒刷新 / 下次轮询显示“开”
```

---

## 接口约定

固件、后端、前端、Mosquitto ACL 都按这张表实现，改一处就要同步改全表：

| 方向 | 主题 / 接口 | 载荷 | 说明 |
| --- | --- | --- | --- |
| 设备 → 后端 | `vps/devices/<id>/claim` | JSON `{"device_id": "<id>", "claim_code": "123456", "expires_in_s": 600}` | 6 位数字码；MQTT 每次连接成功后发一次，过期重生成后立即重发；后端 upsert `claims` 表，重新上报则 `used` 复位为 `false` |
| 网页 → 后端 | `POST /devices/claim {"claim_code": "123456"}` | 6 位数字 | 查 `claims` 表认领 |
| 后端 → 设备 | `vps/devices/<id>/set/relay/<n>` | 纯文本 `ON` / `OFF` | 开关接口与定时任务执行器都用此格式；固件同时兼容 `{"on": true/false}` 与 `{"state": "ON"/"OFF"}` |
| 设备 → 后端 | `vps/devices/<id>/state` 与 `/status` | 同一份 JSON，含 `firmware_version`、`online: true` | 后端 `/state` 读 `firmware_version`，`/status` 读 `online` |
| 设备 → 后端 | `vps/devices/<id>/online` | 纯文本 `online` / `offline`（LWT） | 后端按文本更新在线状态与 `last_seen` |
| 后端 → 设备 | `vps/devices/<id>/unbind` | 纯文本 `unbind` | 设备清配置、清 WiFi、重启进配网；`/config` 收到 `{"unbind": true}` 时同样执行解绑 |
| 设备 ↔ HA | `homeassistant/switch/<id>_relay<n>/config` | Discovery JSON | 只走 HA Broker；VPS 客户端绝不发布 `homeassistant/#` |
| 模式 | `ha` / `vps` / `dual` | — | `ha` 只连 HA Broker（明文 1883），`vps` 只连 VPS Broker（TLS 8883），`dual` 两个客户端各连一边，共用一个回调；继电器状态变化向所有已连接的 Broker 各发一份 |
| 定时 | `POST /devices/{id}/schedules` | `{"time": "HH:MM", ...}` | 时间按 **UTC** 执行，北京时间=UTC+8（UTC 07:00 是北京时间 15:00） |

---

## 默认配置

| 项目 | 默认值 | 说明 |
| --- | --- | --- |
| 继电器路数 | 1 路 | 可扩展，见固件 `relay_count` |
| 继电器 GPIO | 按芯片区分（见[硬件接线](#硬件接线1-路继电器)） | 低电平吸合（反向驱动） |
| 继电器逻辑 | 反向（inverted） | GPIO 高 = 断开，GPIO 低 = 吸合 |
| 断电 / 重启后状态 | **OFF（断开）**（`restore=off` 默认） | `restore=last` 时恢复上次状态（已实现，存 `/state.json`）；`restore=on` 时上电吸合 |
| 开发板环境 | `esp32dev` | PlatformIO 默认环境，另有 `esp32-s3`、`esp32-c3` |
| 工作模式 | `dual`（可改 `ha` / `vps`） | 见配网页面 |
| 认领码有效期 | 10 分钟 | 过期后在设备端重新生成 |
| 网页自动刷新 | 15 秒 | 前端 `setInterval(loadDevices, 15000)` |
| 后端接口基址 | `/api/` | 前端相对路径调用，Nginx 反代 |
| 注册规则 | **第一个注册用户自动成为管理员（admin）** | 之后注册的为普通用户；已有用户后默认关闭自由注册，`ALLOW_REGISTRATION=true` 才开放 |
| MQTT（VPS） | TLS 8883 | 明文 1883 只用于内网调试，公网不要开 |

---

## 硬件接线（1 路继电器）

以最常见的 **5V 单路继电器模块（带光耦、低电平触发）** 为例。
默认第 1 路引脚按芯片区分（固件 `kDefaultPins`，可在配网页面 / `config.json` 里改）：

| 芯片 | 默认引脚（1~4 路） | 避让原因 |
| --- | --- | --- |
| ESP32-C3 | GPIO4、5、6、7 | 避开 GPIO18/19（USB D-/D+，接继电器会干扰 USB） |
| ESP32-S3 | GPIO16、17、18、19 | — |
| 经典 ESP32 | GPIO18、19、21、22 | 避开 WROVER 的 PSRAM 引脚 GPIO16/17 |

下表以经典 ESP32 的默认第 1 路 GPIO18 为例；C3 用 GPIO4，S3 用 GPIO16，接法相同。

### 低压侧（ESP32 ↔ 继电器模块）

| 继电器模块引脚 | 接到 | 说明 |
| --- | --- | --- |
| `VCC` | ESP32 `5V`（或模块标称电源） | 继电器线圈电源，**不要接 3.3V**，多数 5V 模块在 3.3V 下吸合不可靠 |
| `GND` | ESP32 `GND` | 共地 |
| `IN` / `IN1` | ESP32 默认第 1 路引脚（经典 ESP32 为 `GPIO18`，C3 为 `GPIO4`，S3 为 `GPIO16`） | 控制信号，低电平触发 |

> 有些模块有 `JD-VCC` 跳线：保留默认跳线（VCC 与 JD-VCC 短接）即可；
> 需要光耦完全隔离时再按模块说明书单独给 JD-VCC 供 5V，本项目默认不拆跳线。

### 强电侧（继电器输出端）

继电器输出是一组**干接点**，本身不输出电压，只是“接通 / 断开”两根线：

| 端子 | 含义 |
| --- | --- |
| `COM` | 公共端，接电源进线（例如火线 L） |
| `NO` | 常开端，继电器**吸合**时与 COM 接通；断开时悬空 |
| `NC` | 常闭端，继电器**断开**时与 COM 接通；吸合时断开 |

典型接法（控制一盏灯 / 一个插座通断）：

```text
火线 L ──→ COM
NO ──→ 灯（或负载）──→ 零线 N
灯亮：继电器吸合（默认第 1 路 GPIO = 低电平）
灯灭：继电器断开（默认第 1 路 GPIO = 高电平，默认状态）
```

- 只想“通电才工作”：用 `COM + NO`（本项目默认推荐）。
- 想“断电 / 故障时默认接通”（例如备用电路）：用 `COM + NC`，并在软件里把逻辑反过来理解，**不推荐新手使用**。

### 扩展到多路

每增加一路继电器，就多占一个 GPIO，接法相同（`VCC/GND` 共用，`INn` 各接一个 GPIO）。
多路模块的电源电流要留够：每路吸合约 70 mA，4 路同时吸合约 280 mA，
请用独立 5V/1A 以上电源给继电器供电，不要长期只靠 ESP32 开发板的 USB 取电。

---

## 安全须知（强电，必读）

继电器一旦接上市电（220V），就是强电工程，**不是普通电子实验**：

1. **接线、改线、装盒前必须断电**：拔掉插头 / 拉下对应空气开关，并用验电笔确认无电再动手。
2. **不确定就请持证电工**：不熟悉市电接线、线径、空开选型时，不要凭感觉接线。
3. **必须装进绝缘外壳 / 配电盒**：裸露的继电器端子、裸线头不能长期暴露在空气中，
   更不能放在易燃物、金属壳内无绝缘的地方；外壳要留散热孔，但手指伸不进去。
4. **不要超额定值**：看清继电器本体印字（常见 `10A 250VAC`），负载电流、功率不得超过标称值；
   感性负载（电机、水泵、老式镇流器灯具）启动电流大，要再降额或用接触器转接。
5. **线径与接线要牢**：市电用 ≥1.5 mm²（10A）铜线，端子压紧、不露铜丝；
   零线、火线、地线不要接错；金属外壳设备要可靠接地。
6. **断电默认 OFF**：本项目默认重启后继电器断开；不要改成“上电自动吸合”，
   否则停电后来电时负载会不受控地通电。
7. **OTA 与远程操作前先确认负载状态**：远程开继电器前，确认现场无人正在检修对应线路。

---

## 刷固件

### 准备

- 安装 [PlatformIO](https://platformio.org/)（推荐 VS Code + PlatformIO 插件，或 `pip install platformio`）。
- USB 数据线连接 ESP32 开发板（确认是能传数据的线，不只是充电线）。
- 固件源码在 `firmware/`，配置在 `firmware/platformio.ini`。

### 编译并上传（默认 ESP32）

```bash
cd firmware

# 只编译
pio run -e esp32dev

# 编译并上传到开发板
pio run -e esp32dev -t upload

# 上传后看串口日志（波特率 115200）
pio device monitor -b 115200
```

### 其他芯片

```bash
# ESP32-S3
pio run -e esp32-s3 -t upload

# ESP32-C3
pio run -e esp32-c3 -t upload
```

> 注意：S3 / C3 的 USB 模式、下载方式与经典 ESP32 不同，
> 首次上传失败时先按住 `BOOT` 再点复位 / 重新插拔，或改用 `pio run -e esp32-s3 -t upload --upload-port /dev/ttyACM0`
>（Linux 下串口一般是 `/dev/ttyUSB0` 或 `/dev/ttyACM0`，Windows 下是 `COMx`）。

### 首次上电

1. 设备未配网时会自动开一个 Wi-Fi 热点（AP），名称类似：

   ```text
   ESP32-XXXXXX
   ```

   其中 `XXXXXX` 是芯片 ID 后 6 位，每台设备不同。
   热点**有密码**：首次启动时固件自动生成 8 位随机字母数字密码，
   存入配置并打印到串口日志（`配网热点密码：xxxx`），连热点时用这个密码；
   之后可在配网页面修改热点密码（留空表示不改）。
2. 手机 / 电脑连上这个热点，浏览器打开配网页面（一般自动弹出，或访问 `http://192.168.4.1`）。
3. 在配网页面填写：Wi-Fi 名称密码、模式（`ha` / `vps` / `dual`）、
   MQTT 服务器与账号（按模式填写，见下两节），**并必须设置局域网 token**：
   未设置 token 时局域网控制不可用（`/api/relay`、`/api/config`、`/api/claim`
   一律返回 401；只读的 `/` 与 `/api/status` 仍可读）。
   密码类字段（MQTT 密码、局域网 token、配网热点密码）在配网页面不回显已存值，
   留空表示不改，不会清空已存密码。
4. 保存后设备重启，自动连 Wi-Fi 并按模式上线；热点消失即表示配网成功。
5. 串口日志出现 `connected` / `MQTT connected` / `claim code` 即表示已联网。

### 上传 CA 证书（VPS TLS 与 OTA 必需）

固件的 VPS MQTT TLS 与 HTTPS OTA 都用 CA 证书校验，不再跳过校验。
把 VPS 的 `ca.crt` 放到 `firmware/data/ca.crt`，再上传文件系统镜像：

```bash
cd firmware
# 先把 ca.crt 放到 firmware/data/ca.crt（不要提交到公开仓库）
pio run -e esp32dev -t uploadfs   # 按芯片换环境：esp32-s3 / esp32-c3
```

缺 `ca.crt` 时 MQTT TLS 拒绝建连、OTA 拒绝执行，串口会打印明确错误。
详见 `firmware/data/ca.crt.README`。HA 内网明文模式（1883）不需要 CA。

---

## 快速上手 A：用自己的 Home Assistant（2 分钟）

前提：家里内网已有 Home Assistant，且已装好 MQTT Broker（Mosquitto 插件或独立 Mosquitto）。

1. **刷固件**（见上一节），设备上电出现 `ESP32-XXXXXX` 热点。
2. **连热点进配网页**，填：
   - 家里 Wi-Fi 名称、密码；
   - 模式选 `ha`；
   - MQTT 服务器填 HA 内网地址，例如 `192.168.1.10`，端口 `1883`；
   - MQTT 用户名 / 密码填 HA 里 Mosquitto 的账号。
3. **保存重启**，等约 10 秒。
4. 打开 HA → **设置 → 设备与服务 → MQTT**，会多出一个新设备，
   名称类似 `ESP32 继电器 XXXXXX`，下面有一个开关（switch）实体。
5. 把开关实体加到仪表盘，或编进自动化（例如“天黑开灯”），完成。

说明：

- HA 模式不需要 VPS、不需要域名、不需要公网，断网外网也能在家里用。
- 设备在 HA 里改名、改房间都在 HA 侧做，不影响 VPS 侧（dual 模式下两边名字各自独立）。
- 若 2 分钟后 HA 里没出现设备，先看 [故障排查](#故障排查) 的“HA 里不出现设备”。

---

## 快速上手 B：用 VPS 认领码

前提：VPS 已按 [部署 VPS](#部署-vpsubuntu-24--docker) 部署好，且你能打开 `https://你的域名/`。

1. **刷固件并配网**：连 `ESP32-XXXXXX` 热点，模式选 `vps` 或 `dual`，
   MQTT 服务器填你的 VPS 域名、端口 `8883`（TLS），填入 VPS 的 MQTT 账号密码。
2. **注册账号**：打开 `https://你的域名/`，点“注册”，
   第一个注册的用户自动成为管理员。注册后自动登录。
3. **取认领码**：设备联网后会在串口日志 / 配网页显示一组认领码，
   或在设备重启后 10 分钟内有效。记下它，形如 `123456`（6 位数字）。
4. **认领**：在网页“添加设备（认领码）”里输入认领码，点“认领设备”，
   设备卡片随即出现在“我的设备”列表。
5. **管理**：点卡片上的继电器按钮开关；点“保存名称/分组”改名；
   展开“定时任务”加定时，展开“OTA 固件升级”推新固件。

认领码注意：

- 有效期 **10 分钟**，过期后需让设备重新生成（重启设备或在配网页重新获取）。
- 一个认领码只能用一次，认领后即失效；设备换账号时要先在原账号删除，再重新认领。
- 认领码只在你手里有效，不要截图发到群里。

---

## 添加 / 删除设备

### VPS 网页端

| 操作 | 做法 |
| --- | --- |
| 添加 | 网页 → 输入认领码 → 认领（见上一节） |
| 改名 / 分组 | 设备卡片里改“设备名称 / 分组”→ 点“保存名称/分组”（`PATCH /devices/{id}`） |
| 删除 | 点卡片上的“删除”，二次确认后解绑（`DELETE /devices/{id}`）。设备本身不断电，只是与账号解绑；想给别人用时，再用新认领码重新认领 |
| 权限 | 普通用户只能管理自己认领的设备；**管理员（admin）可删除任意设备** |

### Home Assistant 端

| 操作 | 做法 |
| --- | --- |
| 添加 | 设备配网选 `ha` / `dual` 后自动发现，无需手动添加 |
| 改名 / 分房间 | HA → 设备页 → 点设备名 / 区域里改 |
| 删除 | HA → 设置 → 设备与服务 → MQTT → 找到设备 → 删除；同时建议把设备恢复出厂（长按复位 / 配网页恢复），否则设备重连后会再次被发现 |

### 恢复出厂（设备端）

- 配网页有“恢复出厂”选项，或按固件约定的复位方式（见 `firmware/src/` 注释）。
- 恢复出厂会清除 Wi-Fi、模式、MQTT 配置，设备重启后重新出现 `ESP32-XXXXXX` 热点。
- 恢复出厂**不会**自动解除 VPS 绑定：还需在网页上点一次“删除”。

---

## 部署 VPS（Ubuntu 24 + Docker）

### 服务器要求

- Ubuntu 24.04（64 位），1 核 / 1GB 内存起步，多设备建议 2GB。
- 一个指向该 VPS 的域名（例如 `relay.example.com`），用于 HTTPS 与 MQTT TLS。
- 放行端口：`80`（HTTP，办证书用）、`443`（HTTPS）、`8883`（MQTT over TLS）。
  内网调试才开 `1883`，公网不要开。

### 1. 安装 Docker

```bash
sudo apt update && sudo apt install -y ca-certificates curl gnupg

sudo install -m 0755 -d /etc/apt/keyrings
curl -fsSL https://download.docker.com/linux/ubuntu/gpg \
  | sudo gpg --dearmor -o /etc/apt/keyrings/docker.gpg
sudo chmod a+r /etc/apt/keyrings/docker.gpg

echo "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/docker.gpg] \
  https://download.docker.com/linux/ubuntu $(. /etc/os-release && echo "$VERSION_CODENAME") stable" \
  | sudo tee /etc/apt/sources.list.d/docker.list > /dev/null

sudo apt update
sudo apt install -y docker-ce docker-ce-cli containerd.io docker-buildx-plugin docker-compose-plugin

# 不加 sudo 也能用 docker（重新登录后生效）
sudo usermod -aG docker "$USER"

docker --version
docker compose version
```

### 2. 复制代码并填 .env

```bash
# 把项目传到服务器（任选其一）
git clone https://github.com/yuyuelink-junwei/esp32-relay-fleet.git
# 或：scp -r esp32-relay-fleet <用户>@<服务器IP>:/opt/

cd esp32-relay-fleet/vps
cp .env.example .env
nano .env
```

`.env` 里必须填的项（见 [需要你填写的东西](#需要你填写的东西)）：

```dotenv
# 域名与数据库
DOMAIN=relay.example.com
POSTGRES_USER=relay
POSTGRES_PASSWORD=请改成随机强密码
POSTGRES_DB=relay_fleet

# 后端 JWT（用随机长串，泄漏后要立即更换）
JWT_SECRET=请用 openssl rand -hex 32 生成

# 注册开关：首个用户随时可注册；已有用户后默认关闭自由注册，
# 需要开放时改为 true 并重启后端
ALLOW_REGISTRATION=false

# MQTT（后端服务用的账号，必须是 backend，否则 ACL 会让后端失去其他设备的控制权；设备账号另用 device_id 单独建，见 vps/mosquitto/README.md）
MQTT_USER=backend
MQTT_PASSWORD=请改成随机强密码
```

生成随机串：

```bash
openssl rand -hex 32
```

### 3. 生成 TLS 证书

推荐用 Let's Encrypt（免费，Nginx 会自动续期；或按 `vps/nginx/` 里的说明用 certbot）：

```bash
sudo apt install -y certbot
sudo certbot certonly --standalone -d relay.example.com
# 证书在 /etc/letsencrypt/live/relay.example.com/
# 按 vps/nginx/nginx.conf 的注释，把证书挂载进 frontend 服务（Nginx 容器 relay-frontend）
```

也可以先用自签证书做内网测试，但浏览器会报不安全、ESP32 需额外信任该证书，
正式使用请用 Let's Encrypt。

> **给固件上传 CA 证书**：VPS 部署好证书后，把 VPS 的 `ca.crt`
> 复制到固件的 `firmware/data/ca.crt`，再执行
> `pio run -e <env> -t uploadfs` 上传到设备（见[刷固件](#刷固件)的“上传 CA 证书”）。
> 没有这一步，设备的 MQTT TLS 连不上、OTA 也会被拒绝。

### 4. 启动

```bash
cd esp32-relay-fleet/vps
docker compose up -d

# 看状态与日志
docker compose ps
docker compose logs -f backend
docker compose logs -f mosquitto
docker compose logs -f frontend
```

正常时：`mosquitto`、`postgres`、`backend`、`frontend` 均为 `Up`，
打开 `https://relay.example.com/` 能看到登录页。

> 端口说明：只有 `80` / `443`（Nginx）和 `8883`（MQTT）对外暴露；
> PostgreSQL（5432）与后端（8000）不映射到宿主机端口，只走 Docker 内网，
> 后端只经 Nginx 反代 `/api/` 访问。需要连数据库维护时用容器内命令，
> 例如 `docker compose exec postgres psql -U relay -d relay`
>（按 `.env` 里的 `POSTGRES_USER` / `POSTGRES_DB` 替换）。

常用运维命令：

```bash
docker compose ps            # 看容器状态
docker compose logs -f        # 看全部日志
docker compose restart backend
docker compose down           # 停掉（数据卷保留）
docker compose up -d          # 改完配置后重建启动
docker compose pull && docker compose up -d   # 更新镜像
```

### 5. 创建第一个管理员

不需要命令行建账号：

1. 打开 `https://你的域名/`；
2. 点“注册”，注册第一个账号；
3. **该账号自动成为管理员（admin）**，可删除任意设备、管理用户。

> 注册开关：第一个账号随时可以注册并自动成为管理员；已有用户后，
> 默认关闭自由注册（`ALLOW_REGISTRATION=false`，见 `vps/.env.example`）。
> 需要开放注册时，在 `.env` 里把 `ALLOW_REGISTRATION` 改为 `true` 并重启后端
>（`docker compose restart backend`）；用完记得改回 `false`。
> 即使开放注册，认领设备仍需认领码。

---

## 网页控制台用法

文件：`vps/frontend/index.html`，纯静态单页，无需构建、不依赖任何 CDN，
由 Nginx 直接托管，后端接口基址 `/api/`。

| 功能 | 操作 | 接口 |
| --- | --- | --- |
| 登录 | 邮箱 + 密码 | `POST /api/auth/login` |
| 注册 | 邮箱 + 密码（两次一致） | `POST /api/auth/register` |
| 退出 | 右上角“退出登录”，清除 localStorage 令牌 | — |
| 添加设备 | 输入认领码认领 | `POST /api/devices/claim {"claim_code": "..."}` |
| 看设备 | 卡片：名称、设备 ID、分组、在线徽标、固件版本、最后在线 | `GET /api/devices` |
| 开关继电器 | 卡片上的“继电器 n：开/关”按钮 | `POST /api/devices/{id}/relay/{n} {"on": true/false}` |
| 改名 / 分组 | 卡片内改名后点“保存名称/分组” | `PATCH /api/devices/{id}` |
| 删除设备 | “删除”→ 二次确认 | `DELETE /api/devices/{id}` |
| 定时 | 展开“定时任务”：先看到已有定时列表（时间、星期、继电器、动作、启用状态），可删除或启用/禁用；新增定时：时间 + 星期几 + 继电器 + 开/关（时间按 UTC 执行，北京时间=UTC+8） | `GET /api/devices/{id}/schedules`、`POST /api/devices/{id}/schedules`、`PATCH` / `DELETE /api/devices/{id}/schedules/{schedule_id}` |
| OTA | 展开“OTA”：目标版本 + 固件 URL（须为 `https://`）+ 固件 MD5（必填，`md5sum firmware.bin` 算出） | `POST /api/devices/{id}/ota` |

其他行为：

- 登录令牌（JWT）存在浏览器 `localStorage`，刷新页面后仍保持登录；
  令牌过期（后端返回 401）会自动退出并提示重新登录。
- 设备列表每 **15 秒**自动刷新，也可点“立即刷新”。
- 接口报错会显示在页面顶部的消息条里（红色为错误，绿色为成功）。

---

## 需要你填写的东西

部署 / 使用前，请逐项确认，不要留默认值上线：

| 位置 | 要填什么 | 备注 |
| --- | --- | --- |
| `vps/.env` | `DOMAIN` | 你的域名，例如 `relay.example.com` |
| `vps/.env` | `POSTGRES_PASSWORD` | 随机强密码 |
| `vps/.env` | `JWT_SECRET` | `openssl rand -hex 32` 生成的随机串 |
| `vps/.env` | `MQTT_USER` / `MQTT_PASSWORD` | 后端服务用的 MQTT 账号（必须是 `backend`）；设备账号另用 device_id 单独建 |
| `vps/nginx/` | TLS 证书路径 | Let's Encrypt 证书，或自签证书（仅测试） |
| 固件配网页 | 家里 Wi-Fi 名称、密码 | 设备连网用 |
| 固件配网页 | 模式 `ha` / `vps` / `dual` | 按使用场景选 |
| 固件配网页 | MQTT 服务器、端口、账号 | HA 模式填 HA 内网地址；VPS 模式填域名 + 8883 |
| 网页注册 | 第一个账号 | 自动成为管理员，请用强密码 |
| OTA 表单 | 目标版本 + 固件 URL + MD5 | URL 须为设备能访问的 `https://` 地址；MD5 用 `md5sum firmware.bin` 算出，设备下载后会校验 |
| `vps/firmware/` | 待下发的固件 `.bin` | 放这里后 OTA 地址即为 `https://<域名>/firmware/firmware-1.2.0.bin`，同时记下 MD5 |

---

## 安全说明

- **JWT**：令牌只存在你自己的浏览器里；不要把令牌、`.env`、`JWT_SECRET` 发给别人或提交到公开仓库。
  怀疑泄漏时，换 `JWT_SECRET` 并重启后端，旧令牌全部失效。
- **MQTT**：公网只开 TLS 8883；设备账号与管理员账号分开，设备账号只有发布 / 订阅自己主题的权限，
  不能订阅别人的设备主题、不能管理 Broker。
- **数据库**：PostgreSQL 不对外暴露端口，只在 Docker 内网给后端用；备份时加密保存。
- **注册**：首位用户即管理员；已有用户后默认关闭自由注册，
  由 `ALLOW_REGISTRATION` 环境变量控制（默认 `false`，见 `vps/.env.example`），
  只有设为 `true` 时才允许新用户自行注册；避免陌生人注册后尝试认领你的设备。
- **认领码**：10 分钟有效、一次一用；不要把认领码贴到公开地方。
- **HTTPS**：全程 HTTPS，Nginx 强制跳转；不要用 HTTP 明文访问控制台。
- **固件 OTA**：只从自己可信的 HTTPS 地址下发固件；不要给设备下发来路不明的 `.bin`。
  OTA 须带 MD5 校验（32 位 hex），且用 `/ca.crt` 做 CA 校验；MD5 只是完整性校验，
  不是非对称签名，不能替代“只从可信地址下发”这一条。
- **强电**：见 [安全须知](#安全须知强电必读)，断电操作、装盒、不超载。

---

## 故障排查

### 继电器一直吸合 / 一直是“开”

1. 先断电，检查 `IN` 是否接到了默认第 1 路引脚（经典 ESP32 为 GPIO18，C3 为 GPIO4，S3 为 GPIO16），有没有错接成常低电平的引脚。
2. 本项目是**反向驱动**：GPIO 高 = 断开，GPIO 低 = 吸合。
   若你的模块是“高电平触发”，吸合逻辑正好相反：要么换低电平触发模块，
   要么在固件里把 `inverted` 改为 `false` 后重刷。
3. 检查模块供电：5V 模块只给 3.3V 时可能半吸合、发烫、乱跳。
4. 上电瞬间默认引脚的电平可能不稳：固件启动时先把目标电平写到输出锁存器
   再设为输出模式（防上电抖动），若仍有瞬间吸合，
   可在继电器输出侧串一个手动开关做二次确认。

### 继电器不动作

- 量 `IN` 脚电压：网页点“开”时应为低电平（约 0V），点“关”时约 3.3V。
- 量模块 `VCC-GND` 是否有 5V；共地是否接好。
- 串口看设备是否收到 MQTT 指令；若没收到，按下一条排查联网。

### 设备连不上 Wi-Fi

- 确认是 2.4GHz Wi-Fi，ESP32 不支持 5GHz 单独频段。
- 密码、中文 SSID、特殊符号都可能导致配网失败，先用简单英文 SSID 测试。
- 恢复出厂后重新配网；串口日志会打印连接失败原因。

### HA 里不出现设备

1. 确认模式是 `ha` 或 `dual`，不是只选了 `vps`。
2. 确认 MQTT 服务器填的是 HA 的内网 IP（不是 `localhost`，不是 VPS 域名）。
3. HA → 设置 → 设备与服务 → MQTT 里看 Broker 是否在线；用 MQTT Explorer 订阅 `#`，
   看有没有 `homeassistant/switch/.../config` 发现消息。
4. 设备与 HA 是否在同一局域网 / 同一网段；AP 隔离、访客网络会挡住 MQTT。

### VPS 网页打不开 / 登录失败

- `docker compose ps` 看四个容器是否都是 `Up`；`docker compose logs -f frontend backend` 看报错。
- 域名是否解析到 VPS IP：`nslookup 你的域名`；证书是否过期：`sudo certbot renew`。
- 登录报 401：密码错或令牌过期，重新登录；刚换过 `JWT_SECRET` 时所有人都要重新登录。
- 前端报“无法连接服务器”：Nginx 到后端的反代是否正常，`/api/` 是否转发到了 FastAPI。

### 设备在 VPS 网页显示离线

- 设备模式是否为 `vps` / `dual`；MQTT 服务器是否为 VPS 域名、端口 `8883`。
- 串口日志看 TLS 握手是否失败：证书域名与服务器域名不一致、自签证书未被信任都会握手失败。
- 服务器 `8883` 端口是否放行；`docker compose logs -f mosquitto` 看设备有没有连上来。
- 认领码过期：重启设备重新生成，10 分钟内完成认领。

### MQTT TLS 相关

| 现象 | 可能原因 |
| --- | --- |
| 握手失败 / `TLS error` | 域名与证书不一致、证书过期、设备时间不对（TLS 校验时间，NTP 未同步会失败） |
| 能连 1883、连不上 8883 | 8883 未放行、Nginx / Mosquitto 的 TLS 配置未挂载证书 |
| 内网 HA 用 8883 失败 | HA 内网 Broker 一般用明文 1883，不要把 VPS 的 TLS 配置抄到 HA 模式 |

### OTA 升级失败

- 固件 URL 须为设备能直接访问的 `https://` 地址，内网地址、外网无法访问的地址都会失败；**非 `https://` 的地址会被后端直接拒绝**。
- `https://` 须经 CA 校验：证书须由可信 CA 签发（例如 Let's Encrypt）且域名一致；自签证书、过期证书、域名不一致都会导致设备校验失败、拒绝下载。
- 下发 OTA 必须提供固件的 MD5（32 位十六进制，用 `md5sum firmware.bin` 算出）；设备下载后会校验 MD5，不一致拒绝升级。后端也会校验 MD5 格式，不带 MD5 时返回 422。
- 固件可放在 VPS 的 `vps/firmware/` 目录（见该目录 README），OTA 地址即为 `https://<域名>/firmware/firmware-1.2.0.bin`。
  非 `https` 地址一律拒绝。
- OTA 必须提供固件的 MD5（32 位 hex），设备用 `Update.setMD5()` 校验，
  缺 MD5、格式不对或 MD5 不符都会拒绝升级；这只是完整性校验，不是非对称签名，
  仍须只从自己可信的 HTTPS 地址下发固件。
- OTA 的 HTTPS 也用 `/ca.crt` 做 CA 校验，缺 CA 文件会拒绝执行，
  先按[刷固件](#刷固件)的“上传 CA 证书”上传 `ca.crt`。

---

## 项目结构

```text
esp32-relay-fleet/
├── README.md                  # 本文件
├── firmware/                  # ESP32 固件（PlatformIO）
│   ├── platformio.ini         # esp32dev / esp32-s3 / esp32-c3
│   ├── src/                   # 主程序：配网、MQTT、继电器、OTA
│   └── data/                  # 配网页面等静态文件
└── vps/                       # VPS 侧（Docker 部署）
    ├── .env.example           # 环境变量模板（复制为 .env 后填写）
    ├── docker-compose.yml     # mosquitto + postgres + backend + nginx
    ├── backend/               # FastAPI：/api/auth、/api/devices…
    ├── db/                    # 数据库初始化 / 迁移
    ├── mosquitto/             # MQTT 配置与 ACL
    ├── nginx/                 # HTTPS 反代与证书挂载
    ├── firmware/              # 待下发的固件 .bin（Nginx 以 /firmware/ 提供，见该目录 README）
    └── frontend/
        └── index.html         # 网页控制台（纯静态，无构建、无 CDN）
```

---

## 许可与说明

本项目为个人 / 家庭自用项目。涉及市电的部分请遵守当地电气规范；
因接线、超载、改装不当造成的损失，由操作者自行承担。
