# esp32-s3-ds4f-iva

运行在 **ESP32-S3** 上的 AI 语音交互 Agent，全面基于 **DeepSeek** API 生态（`deepseek-flash` 对话与联网搜索 + DeepSeek ASR 语音识别 + DeepSeek 双向流式 WebSocket TTS 语音合成），集成本地 `esp-sr` 语音唤醒（`MultiNet7`）与静音判停（`VADNet`），以及适用于常见 ESP32-S3 语音开发板的纯 C 外设驱动模块（I2S 麦克风/功放、I2C SSD1306 OLED、板载 WS2812 RGB LED）。

> **说明**：全栈采用 **DeepSeek** 生态（只需一把 DeepSeek API Key 即可驱动 ASR、LLM 联网对话与流式 TTS），`tts_client` 通过 `tts_audio_sink_t` 接入 `board_audio`（默认音量 `99%`）。

---

## 核心特性

- **ESP32-S3 目标配置**：默认 `sdkconfig.defaults.esp32s3`（16MB Flash + 8MB Octal PSRAM），启用 SoftAP 热点配网支持。
- **Captive Portal Wi-Fi 配网与 DeepSeek Token 持久化**：联网失败、首次未配置、长按板载 `BOOT (GPIO0)` 键或串口输入 `/wifi config` 时进入热点配网模式（开放热点 `XLXL-XXXX`，`http://192.168.4.1`）；长按 **5 秒**（一声短提示音）仅清空 Wi-Fi 并保留旧 DeepSeek Key（留空沿用、输入则替换），长按 **10 秒**（再一声长提示音）清空 Wi-Fi 与 DeepSeek Key 且配网页强制必填 DeepSeek API Key（配置后自动切换 `https://api.deepseek.com` + `deepseek-flash`）。
- **串口与机器人语音风格对话**：连接 DeepSeek 或 OpenAI 兼容 `/chat/completions` 接口（支持 HTTPS 证书校验、SSE 流式输出），默认采用简短干练智能机器人系统提示词（回复尽量不超过 100 字、关闭 Thinking 思考输出），并在开启思考模式过滤时自动屏蔽 `<think>`/`<thinking>` 标签与 `reasoning_content`。
- **语音对话闭环（本地唤醒词“小李小李” / `BOOT (GPIO0)` + 本地 `VADNet` → DeepSeek ASR → DeepSeek 联网对话 → DeepSeek 流式 TTS）**：空闲待机时由本地 `espressif/esp-sr` `MultiNet7`（`mn7_cn`）持续监听自定义中文唤醒词 **“小李小李”**（`xiao li xiao li`），唤醒后播放本地短提示音，随即启动 `VADNet`（`vadnet1_medium`）自动判停录音（带 320 ms 预缓冲防吞字，支持 5 秒无人声超时、尾音静音自动判停或再次短按 `BOOT (GPIO0)` 手动停止）。录音通过 `asr_client` 上传至 **`POST https://api.deepseek.com/v1/tools/asr`** 转写文字，送入 **`deepseek-flash`**（默认开启 `deepseek_web_search` 联网搜索），再边吐字边推送给 **`wss://api.deepseek.com/v1/tools/tts`**（默认男声 `tide`，支持 `stella`/`tide`）直出 24 kHz PCM 实时播报——全程仅需同一把 **DeepSeek API Key**。
- **双向流式 WebSocket TTS（`tts_client`）**：直连 DeepSeek 流式语音合成接口（`wss://api.deepseek.com/v1/tools/tts`），在 LLM 输出正文的同时按句/片段实时推送合成，接收 **24 kHz / 16-bit LE 单声道 PCM** 放入 **512 KB PSRAM 环形缓存**（约 10.9 秒音频），通过 `tts_audio_sink_t` 并发播放。
- **ESP32-S3 纯 C 外设驱动（`main/board/`）**：
  - `board_config.h`：集中管理 ESP32-S3 引脚映射与采样率/分辨率参数（支持 Simplex 与 Duplex I2S 模式切换）。
  - `board_audio.c / .h`：基于 `driver/i2s_std.h` 的纯 C I2S 音频驱动，支持 Simplex / Duplex 模式、24 kHz TX 功放输出与 16 kHz RX 麦克风采集。
  - `board_oled.c / .h`：基于 `driver/i2c_master.h` + `esp_lcd` 的 SSD1306 I2C OLED 驱动（支持 128×32 与 128×64）。

---

## 硬件引脚与外设配置

### 1. 核心硬件与驱动芯片清单

| 模块类型 | 芯片 / 器件型号 | 通信接口 / 关键规格 | 对应驱动代码 |
| :--- | :--- | :--- | :--- |
| **主控芯片** | **ESP32-S3**（推荐 ESP32-S3-N16R8） | **16MB Flash + 8MB Octal PSRAM**，双核 Xtensa LX7 @ 240 MHz | `main/main.c` |
| **I2S 数字麦克风** | **INMP441**（全向数字 MEMS 麦克风） | `I2S_NUM_1` Philips 标准左声道，16 kHz / 32-bit slot（右移 12 位缩放为 16-bit PCM） | `main/board/board_audio.c` |
| **I2S 数字功放 / DAC** | **MAX98357A**（3W D 类 I2S 功放） | `I2S_NUM_0` Philips 标准左声道，24 kHz / 32-bit slot，支持二次曲线软件音量控制 | `main/board/board_audio.c` |
| **I2C OLED 显示屏** | **SSD1306**（0.91" 128×32 或 0.96" 128×64） | `I2C_NUM_0`，7-bit 地址 `0x3C`，`400 kHz`，开启内部上拉 | `main/board/board_oled.c` |
| **板载 RGB 状态灯** | **WS2812 / WS2812B** | 单线 RMT 驱动，兼容 `GPIO48` 与 `GPIO38`（开发板直连，无需外接） | `main/rgb_led.c` |
| **交互 / 配网按键** | 板载 **BOOT** 轻触按键 | 低电平有效，启用内部上拉（短按唤醒/停录，长按 5s 清 Wi-Fi、10s 全清重配） | `main/board/board_button.c` |

### 2. 外设逐引脚接线说明（默认 Simplex 独立总线模式）

| 外设芯片 | 外设引脚 | ESP32-S3 连接 | 接线注意事项 |
| :--- | :--- | :--- | :--- |
| **INMP441**（麦克风） | `VDD` | `3.3V` | 仅接 `3.3V`，切勿接 `5V` |
| | `GND` | `GND` | 与开发板共地 |
| | `L/R` | `GND` | **必须接地**以选择左声道（`I2S_STD_SLOT_LEFT`） |
| | `WS` | `GPIO4` | I2S 字选择时钟（LRCLK） |
| | `SCK` | `GPIO5` | I2S 位时钟（BCLK） |
| | `SD` | `GPIO6` | I2S 数据输出至 ESP32-S3（`DIN`） |
| **MAX98357A**（功放） | `VIN` | `5V`（或 `3.3V`） | 接 `5V` 输出功率更足；与开发板共地 |
| | `GND` | `GND` | 与开发板共地 |
| | `DIN` | `GPIO7` | I2S 数据输入（来自 ESP32-S3 `DOUT`） |
| | `BCLK` | `GPIO15` | I2S 位时钟 |
| | `LRC` | `GPIO16` | I2S 左右声道时钟（WS） |
| | `SD` / `GAIN` | 悬空 | 默认开启功放（9 dB 增益），按需外接 |
| | `OUT+` / `OUT-` | 扬声器 | 接 4Ω 3W 或 8Ω 扬声器 |
| **SSD1306**（OLED） | `VCC` | `3.3V` | 支持 `3.3V` 供电 |
| | `GND` | `GND` | 与开发板共地 |
| | `SDA` | `GPIO41` | I2C 数据线（默认 `128×32`，可在 `menuconfig` 切 `128×64`） |
| | `SCL` | `GPIO42` | I2C 时钟线 |
| **WS2812**（板载灯） | `DIN` | `GPIO48` | ESP32-S3 开发板板载直连（驱动同步兼容 `GPIO38`） |
| **BOOT 按键**（板载） | `KEY` | `GPIO0` | 开发板自带 `BOOT` 键（低电平有效，内部上拉） |

> **可选 Duplex 共用时钟接线**：如果硬件将麦克风与功放共用 `BCLK` 和 `WS`，可注释 [`main/board/board_config.h`](main/board/board_config.h) 中的 `#define BOARD_AUDIO_I2S_METHOD_SIMPLEX`，接线改为 `WS/LRC → GPIO4`、`SCK/BCLK → GPIO5`、`MIC SD → GPIO6`、`AMP DIN → GPIO7`。
>
> **运行时初始化说明**：`main/board/` 驱动已在 `app_main()` 中默认初始化（若某个外设未接入，串口会给出提示但不会阻塞系统运行）；开机后 OLED 第 0 行默认显示当前模型名（如 `deepseek-flash`），第 1 行在联网后显示本机 IP 地址；`board_audio` 已挂载到 `tts_client`，支持 `/beep`、`/vol`、`/tts` 与 `/oled` 自检。

---

## 软件模块结构

```text
esp32-s3-ds4f-iva/
├── CMakeLists.txt                # 顶层工程配置（MINIMAL_BUILD ON）
├── LICENSE                       # MIT 开源协议
├── partitions.csv                # 自定义 16MB 分区表（4MB factory + 4MB model SPIFFS）
├── sdkconfig.defaults            # 公共配置：自定义分区表、WS_BUFFER_SIZE=4096、主任务 8KB 栈
├── sdkconfig.defaults.esp32s3    # ESP32-S3 专用：16MB Flash + Octal PSRAM + ESP-SR 模型
└── main/
    ├── idf_component.yml         # 依赖：cjson、led_strip、esp_websocket_client、esp-sr
    ├── Kconfig.projbuild         # Wi-Fi / LLM / LED / OLED / 音量配置项（SSID 与 Key 默认留空）
    ├── main.c                    # UART0 交互终端、Wi-Fi STA、指令处理与 AI 对话主循环
    ├── wifi_config.c / .h        # SoftAP Captive Portal 配网与 NVS 持久化（Wi-Fi + DeepSeek Token）
    ├── ai_client.c / .h          # DeepSeek / OpenAI HTTPS SSE 流式客户端、思考控制与标签过滤
    ├── asr_client.c / .h         # DeepSeek ASR 语音识别客户端（WAV + multipart/form-data）
    ├── tts_client.c / .h         # DeepSeek WebSocket 流式 TTS + tts_audio_sink_t 接口
    ├── vad_recorder.c / .h       # 本地 ESP-SR VADNet（vadnet1_medium）起止判定与 320ms 预缓冲
    ├── wuw_detector.c / .h       # 本地 ESP-SR MultiNet7（mn7_cn）唤醒词监听（默认“小李小李”）
    ├── rgb_led.c / .h            # 状态灯（S3 默认 WS2812 GPIO48/38）
    └── board/
        ├── board_config.h        # ESP32-S3 引脚与外设宏定义
        ├── board_audio.c / .h    # I2S 麦克风（INMP441）与功放（MAX98357A）纯 C 驱动
        ├── board_oled.c / .h     # I2C SSD1306 OLED 纯 C 驱动
        └── board_button.c / .h   # BOOT (GPIO0) 短按/长按事件检测驱动
```

---

## 支持的串口指令

- **直接输入文本 + 回车**：流式对话（支持多轮上下文）
- `/help` — 查看完整命令帮助
- `/status` — 查看 Wi-Fi（IP / RSSI）、LLM、内存与 TTS（含音频 Sink 挂载状态）
- `/wifi [status | config | clear]` — 查看 Wi-Fi 与 DeepSeek NVS 保存状态、手动进入热点配网（`XLXL-XXXX` / `http://192.168.4.1`），或清空 NVS 配置并重启
- `/dskey <token | clear>` — 保存 DeepSeek API Token 到 NVS（并切换到 `https://api.deepseek.com` / `deepseek-flash`）或清除已保存 Token
- `/models` — 查询局域网 AI 服务端可用模型
- `/model <name>` — 运行时切换对话模型
- `/think on|off` — 开关模型思考过程输出（默认 `off`）
- `/search on|off` — 开关 DeepSeek 联网搜索（`deepseek_web_search` + `deepseek_read_url`，默认 `on`）
- `/system <prompt>` — 运行时修改系统提示词
- `/clear` — 清空多轮对话历史
- `/tts on|off` — 开启/关闭对话 AI 回复自动 TTS 语音播报（默认 `on`）
- `/tts <文本>` — 立即流式合成并经 `board_audio`（I2S DAC/PA）播报指定文本
- `/voice on|off` — `/tts on|off` 的兼容别名
- `/speed [0.5..2.0]` — 兼容保留指令（DeepSeek TTS 默认原速）
- `/vol [0..100]` — 查询或调节音量（支持小数如 `0.1`、`0.5`、`5`）
- `/speaker <id>` — 运行时切换 DeepSeek TTS 音色（默认男声 `tide`，可选女声 `stella`）
- `/ttskey <key>` — 运行时在内存中覆盖设置 TTS API Key（默认自动复用 DeepSeek Key）
- `/asrkey <key>` — 运行时在内存中覆盖设置 ASR API Key（默认自动复用 DeepSeek Key）
- `/beep [hz] [ms] [vol]` — 播放三音测试和弦（C5-E5-G5）或指定频率正弦波测试新 DAC/PA
- `/mic` — 进入按键录音测试模式：按住 `BOOT (GPIO0)`（接 `GND`）开始 16 kHz 录音，松开即停止并从喇叭回放（`Ctrl+C` 或 `q` 退出）；也可用 `/mic rec [秒]` 定时录音回放
- `/vad [status | mode <0..4> | silence <300..3000>]` — 查看或设置本地 `VADNet` 灵敏度模式与尾音静音判停时长（毫秒）
- `/wuw [on | off | status | threshold <0.05..0.95> | word <pinyin>]` — 控制本地 `MultiNet7` 唤醒词（默认 `"xiao li xiao li"` / “小李小李”，`thr=0.25`）
- `/oled [cmd]` — OLED 显示控制与测试：`status`（默认 ESP32-S3 + IP 页）、`test`（边框测试页）、`clear`、`on`/`off`、`inv on|off` 或直接传入文本显示
- `/led` — 测试板载 RGB 状态灯
- `Ctrl+C` — 中断当前 AI 生成或 TTS 语音合成

---

## 编译与烧录（ESP32-S3）

```bash
get_idf
cd esp32-s3-ds4f-iva
idf.py set-target esp32s3
idf.py menuconfig   # 按需调整 OLED 型号或默认音量（Wi-Fi 与 DeepSeek Key 建议通过热点配网页配置）
idf.py build
idf.py -p <PORT> flash monitor
```

（退出 `idf.py monitor` 按 `Ctrl+]`；如使用 `minicom`，请关闭硬件流控。）

---

## 开源协议

本项目基于 [MIT License](LICENSE) 开源。
