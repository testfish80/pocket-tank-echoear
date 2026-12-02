# Pocket Tank · 喵伴 EchoEar v1.0 移植版 🐟

> 中文说明（本移植版）。上游完整英文文档见 [README.md](README.md)，上游项目：[mediacutlet/pocket-tank](https://github.com/mediacutlet/pocket-tank) v0.4.4。

一个 1400 万参数的小语言模型，在一块 ESP32-S3 芯片上离线养鱼：它决定每条鱼什么时候吃、躲、探索、社交、休息或逃跑，不用联网，不用云。模型只有 7.56 MB，直接从 Flash 里读，鱼缸就装在手掌大的圆屏上。

鱼不是写死的脚本。每条鱼会定期把自己的状态（饿不饿、累不累、怕不怕、附近有谁、性格如何）写成一句话发给模型，模型回一个目标和紧急程度，反射层再把它变成 25–30 帧/秒的游动。模型不确定时，鱼会 visibly 犹豫一下。

## 这个移植版做了什么

上游只支持 4 块 Waveshare 板子，本仓库加了一个新板子：**喵伴 EchoEar v1.0**（ESP32-S3-BOX-3）。

- 圆屏：ST77916 QSPI，360×360，466×466 的圆形鱼缸按 FIT 缩放显示
- 触摸：CST816S，I2C 地址 0x15
- 音频：ES8311
- 联网：WiFi STA + NTP，断网也能离线养鱼
- 弹幕接口：HTTP / WebSocket / MQTT（可选），能接抖音弹幕喂鱼、吓鱼
- 上游 Waveshare 四块板子的支持原样保留，LICENSE / NOTICE 也原样保留

## 硬件：先确认是 v1.0

**v1.0 和 v1.2 引脚不一样，固件混用会黑屏 / 没声音，先看 CoreBoard 丝印：`EchoEar-CoreBoard-V1_0` 才是 v1.0。**

|  | v1.0（本版） | v1.2 |
|---|---|---|
| 模块 | N32R8 / N32R16（32 MB Flash，8 或 16 MB PSRAM） | N16R16（16 MB Flash + 16 MB PSRAM） |
| 音频 DIN / 功放 PA | GPIO15 / GPIO4 | GPIO3 / GPIO15 |
| LCD 复位 | GPIO3 | GPIO47 |
| 滑动触摸垫 | 1 个 | 2 个 |
| 麦克风 | I2S | PDM |

其他注意事项：

- **已知 v1.0 缺陷**：有批 v1.0 板子会反复重启，原因是底板 C1、C10 和 CoreBoard C4 三个 10 µF 电容，先确认你这块有没有拆掉，别一上来就怀疑软件。
- **PSRAM 到底多大不确定**：用户手册说 N32R16V（16 MB PSRAM），原理图符号写的是 N32R8（8 MB PSRAM），Flash 反正都是 32 MB。本版按 8 MB 下限设计，IDF 启动时自动识别，以实物丝印 + `esptool flash_id` 为准。
- **GPIO47 / GPIO48 在 v1.0 上是空脚，别用。** UART0 也没法用来调试（TXD0 GPIO43 是 LED，RXD0 GPIO44 是背光），调试走 USB。
- LCD 复位极性未在真机上验证：本版按 v1.2 的 BSP 来（高电平复位有效），如果真机黑屏，先试反过来的极性。

### 引脚表（v1.0）

| 模块 | 引脚 |
|---|---|
| LCD ST77916 QSPI 360×360 | PCLK 18，DATA0 46，DATA1 13，DATA2 11，DATA3 12，DC 45，CS 14，RST 3，BLK 44，TE 8，EN 9（低电平使能 LCD / SD） |
| 触摸 CST816S（I2C 0x15） | INT 10，RST 与 LCD 共用（驱动 RST 悬空） |
| I2C 总线 | SCL 1，SDA 2（触摸、ES8311 0x18、ES7210 0x40、BQ27220 0x55*、BMI270 0x68） |
| 音频 | MCLK 42，BCK 40，WS 39，DOUT 41，DIN 15，PA 4 |
| SD 卡 | D0 17，CMD 38，CLK 16，EN 9 |
| IMU BMI270 | INT1 21 |

\* BQ27220 地址在官方 v1.0 文档里没印，0x55 只是 TI 默认值，仅供参考，本版不读电池。

## 快速上手

### 方法一：直接烧预编译固件（先测试用）

仓库目前没有发 Release，预编译包在每次构建后由作者另行提供。包里有 5 个文件，按下面地址烧：

| 地址 | 文件 |
|---|---|
| 0x0 | bootloader.bin |
| 0x8000 | partition-table.bin |
| 0x10000 | pocket_tank.bin |
| 0xa90000 | ota_data_initial.bin |
| 0x290000 | model_q4.bin（模型，仓库里自带，`model/out/model_q4.bin`） |

先装 esptool：`pip install esptool`，插上板子：

```bash
esptool.py --chip esp32s3 -p COM3 -b 460800 --before default_reset --after hard_reset write_flash --flash_mode dio --flash_freq 80m --flash_size 32MB 0x0 bootloader.bin 0x8000 partition-table.bin 0x10000 pocket_tank.bin 0xa90000 ota_data_initial.bin 0x290000 model_q4.bin
```

COM3 换成你电脑上实际的串口。预编译包是用临时密钥签的，只能先测试；以后要走 OTA 更新，必须用自己密钥编的版本，否则签名对不上会被拒绝，到时得重新线刷。

### 方法二：自己编译（推荐，长期用）

需要 ESP-IDF **v5.5.1**（v5.4.1 也能编，I2C 补丁在 `firmware/i2c-s3/`；v5.5.1 的补丁在 `firmware/i2c-s3-5.5/`，由 `firmware/CMakeLists.txt` 按版本自动选；新装建议直接用 v5.5.1）。注意：5.5.1 移植是这次新加的，沙箱里还没完整编通过（卡在 IDF 子模块下载上），请在 Windows 上实编验证，有报错贴日志。

```bash
git clone https://github.com/testfish80/pocket-tank-echoear
cd pocket-tank-echoear/firmware
```

先生成自己的签名密钥（只做一次，**备份好，别传进仓库**）：

```bash
bash ../tools/ota_key.sh
```

密钥必须是 **RSA-3072**（`ota_key.sh` 就是按这个生成的：`espsecure.py generate_signing_key --version 2 --scheme rsa3072`）。如果编译到分区表那步报 `espsecure.py sign_data --version 1 ... Incorrect ECDSA private key specified`，不是密钥错了，是目标芯片被带成了 esp32（VS Code / IDF_TARGET 环境变量）：esp32 上 RSA 选项不可用，Kconfig 会静默回退到 ECDSA。先 `idf.py set-target esp32s3`，再用下面那条带 `-DIDF_TARGET=esp32s3` 的命令重编；`sdkconfig.defaults` / `sdkconfig.echoear` 里现在显式关掉了 ECDSA，`firmware/CMakeLists.txt` 选错 ECDSA 时直接在配置阶段报错，不会等到分区表那步才挂。

再编译：

```bash
idf.py -B build-echoear -DIDF_TARGET=esp32s3 -DSDKCONFIG=build-echoear/sdkconfig -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.echoear;sdkconfig.danmaku" build
```

编译通过后烧录：

```bash
idf.py -p COM3 flash
esptool.py --chip esp32s3 -p COM3 write_flash 0x290000 ../model/out/model_q4.bin
```

看串口日志：`idf.py -p COM3 monitor`，退出按 `Ctrl+]`。

> 注意：app 只有 0x271000 字节，分区 ota_0 是 0x280000，只剩 0xf000（2%）空闲，下个功能得自己挣空间。

#### 用 VS Code 编译

1. 装 VS Code + Espressif 官方 `ESP-IDF` 插件，`Ctrl+Shift+P` → `ESP-IDF: Configure ESP-IDF extension` → Express，选 **v5.5.1**（已装 v5.4.1 的也能用，插件里切到 v5.5.1 再编）。
2. 打开文件夹时选 `pocket-tank-echoear\firmware`，**不是仓库根目录**，否则插件认不出工程。
3. `Ctrl+Shift+P` → `ESP-IDF: Open ESP-IDF Terminal`，在里面跑上面的 `ota_key.sh` 和 `idf.py build` 命令。插件自带的 Build 按钮默认不用 echoear 的配置，直接跑命令最稳。
4. PowerShell 里没有 `bash`，报 `无法将“bash”识别为 cmdlet` 时，换 VS Code 终端的 Git Bash 再跑；或者在 ESP-IDF 终端里直接跑 `espsecure.py generate_signing_key --version 2 --scheme rsa3072 keys\ota_signing_key.pem`，效果一样。

## WiFi 与弹幕接口

开着 `POCKET_TANK_DANMAKU` 时，鱼缸保持 WiFi 连接，在局域网提供 HTTP / WebSocket 接口。没配网、路由器挂了都正常：照常离线养鱼，后台每 60 秒重连一次。

配网复用上游的 `wifi set` 命令，SSID / 密码存 NVS。

```bash
# 喂食（普通聊天会让鱼聚到气泡柱）
curl -X POST http://192.168.1.50/api/danmaku \
  -H 'Content-Type: application/json' \
  -d '{"user":"阿强","content":"喂食","type":"chat"}'
# → {"ok":true,"queued":1}

# 吓鱼
curl -X POST http://192.168.1.50/api/danmaku \
  -H 'Content-Type: application/json' \
  -d '{"user":"阿强","content":"吓！！","type":"chat"}'

# 礼物（按数量换算成少量鱼食）
curl -X POST http://192.168.1.50/api/danmaku \
  -H 'Content-Type: application/json' \
  -d '{"user":"阿强","content":"送了礼物","type":"gift","count":30}'
```

接口：`POST /api/danmaku`（200 已入队 / 400 JSON 错误 / 401 token 错误 / 429 限流 / 503 队列满）、`WS /ws/danmaku`、`GET/POST /config`（token 和 MQTT 设置）。

映射规则（只调反射层公开接口，没改 LLM 核心）：

| 弹幕 | 效果 |
|---|---|
| 内容含 喂食 / 吃饭 / 饲料 | 喂 3 颗 |
| 内容含 吓 / 跑 / `!!` | 惊吓一次 |
| gift / like | 按数量喂 1–3 颗，礼物 ≥ 50 再加一次散开 |
| follow / member | 中间喂 1 颗，打招呼 |
| 普通聊天 | 气泡柱处喂 1 颗，鱼聚过来 |

防刷：同一用户 5 秒 1 条，全局每秒最多 5 条，队列最多 20 条（满了丢弃并记日志），每帧最多消费 2 条。

**安全提醒：没设 token 时，局域网里任何人都能喂鱼、吓鱼。** 串口执行 `danmaku token <值>` 设一个，token 存 NVS（命名空间 `"danmaku"`），别把鱼缸暴露到公网，别做端口转发。

**开弹幕时 ESP-NOW 关掉**（一个射频、一个信道）：不能邻居串门、不能跨缸送礼，`link on` 会拒绝并在日志里说明。MQTT 默认不编译进固件，`danmaku mqtt <地址|off>` 只保存地址。

`examples/danmaku-forwarder/` 里有个最小的 Python 转发示例：接 DouyinSpy 的广播（`ws://127.0.0.1:9999`），把每条事件 POST 给鱼缸，固件里没有写死抖音协议。

## 已知降级（设计如此，不是 bug）

- **没有 AXP2101 电源管理芯片**：电池图标一直是空的，没有电源键睡眠 / 关机，也没有充电控制。
- **没有 PCF85063 时钟芯片**：时钟靠存档的时间戳，联网时靠网络对时；启动时的对时被上游的 PMIC 开关挡住了，实际走 keep-alive 的 SNTP，SNTP 是否真的拨动了鱼缸时钟**未验证**。
- **BMI270 没有驱动**（上游的驱动是给 QMI8658 的，在这块板上不响应）：方向固定竖直，鱼缸不会自动翻转。
- 显示默认 FIT（466 的鱼缸最近邻缩放到 360），串口输入 `view` 可切 FULL（裁中间 360×360），触摸走同一套换算。

## 还没在真机上验证

屏能不能点亮（ST77916 初始化表、复位极性、圆形玻璃上的 FIT 缩放）、触摸坐标、v1.0 引脚上的音频、SD 卡、断网启动、弹幕 HTTP / WS 全程、60 秒重连、更新模式下的射频交接、ESP-NOW 拒绝、SNTP 是否拨动鱼缸时钟、STA 常驻时的功耗、LLM 推理速度。以上任何一项，在真机跑通之前都不算验证过。

## 后续计划

- S3 配华夏 2.16 寸 480×480 CO5300 AMOLED 版，另起分支做，不在本版做。

## 玩法（上游原有，简述）

点水面或从顶部往下拖是喂食，点一条鱼看它的状态卡，卡片里有里程碑、商店和设置；按住手指 3 秒，信任你的鱼会游过来；连点 3 下吓鱼；双击开关灯；拖过玻璃擦藻，横划草丛剪草。养得好会长大、会生小鱼、会攒沙币买水草、蜗牛、城堡、珊瑚。完整玩法见英文 README 的 The living tank 一节。
