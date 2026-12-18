# 立创·实战派 ESP32-S3 的 Muse Gadget（lichuang-dev）

这是 Meta [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) 面向 **LCKFB 立创·实战派 / Szpi ESP32-S3** 开发板的社区移植版本。板卡 ID 为 `lichuang_dev`，采用 ESP32-S3R8（16 MiB Flash、8 MiB Octal PSRAM）。

> 本仓库是立创板适配与功能扩展版本，不是 Meta 官方支持的板卡配置。请使用 ESP-IDF **v6.0.3** 构建。

## 当前功能

### 板卡与基础能力

- **显示与交互**：320×240 横屏 ST7789、FT6336 触摸、PCA9557 IO 扩展器、GPIO42 反相背光。
- **音频**：ES8311 扬声器 Codec、ES7210 双 MEMS 麦克风 Codec；支持 Muse 语音笔记、语音回复及实验性实时语音通话。
- **按键与配对**：BOOT / GPIO0 作为说话键和配对确认键。
- **网络与 Muse 账号**：Wi-Fi 配网、BLE 配对、Muse Link/VM 会话，以及网络代理配置均沿用 SDK 能力。
- **扩展硬件**：GC0308 相机（照片笔记、Home Link 相机命令、Xiaozhi MCP 工具）与 TF 卡（挂载、文件浏览、图片查看、MP3 播放和本地 HTTP 文件服务）。

### 页面与应用

- **首页 / 天气**：时间、日期、上海天气和空气质量；天气来自 Open-Meteo，无需 API Key。
- **Muse 页面**：Muse 对话、语音笔记、回复字幕和语音播放。
- **Komari 页面**：服务器状态轮播，包括在线状态、CPU、内存、磁盘、网络、运行时间和套餐到期信息。面板地址从设备 Settings 设置并保存到 NVS，不随源码发布。
- **Xiaozhi 页面**：兼容 xiaozhi-esp32 协议的语音助手；支持官方服务或在 Settings 中配置自建服务。
- **TF 页面**：浏览 TF 卡内容、播放媒体、查看图片，以及按需开启本地文件服务。

### 设置与回复语音

- **Brightness**：亮度已位于 Settings 根目录，进入后可调整屏幕亮度及文字大小。
- **Muse reply voice**：独立的回复音色子菜单；根目录显示当前引擎，子菜单用对勾标记当前选择。
- **ESP32 local Chinese**：ESP-SR `xiaole` 离线中文 TTS。语料从独立 Flash 分区映射读取，合成 PCM 直接复用既有 Muse 回复音频链路，无需网络或 API Key。
- **Volcano TTS**：火山引擎 / 豆包 `seed-tts-2.0` 在线流式 TTS；当前固定音色为 `zh_female_xiaohe_uranus_bigtts`。API Key 从设备的密码式输入框保存到本机 NVS，源码、构建配置与串口日志均不保存或输出它。
- 选择 Volcano TTS 但未保存 API Key 时，回复会自动回退到本地 `xiaole`。

## v1.3.0 升级内容

`v1.3.0` 是立创 Szpi ESP32-S3 移植版的公开基线发布，重点升级如下：

1. **新增双引擎回复语音**
   - 增加 ESP32-S3 离线中文 TTS（ESP-SR `xiaole`）。
   - 增加可选 Volcano / 豆包在线 TTS；Key 改为设备端 NVS 保存，不再写入固件、源码或配置文件。
   - 本地与在线引擎共用原有回复播放管线，避免第二个 I2S 播放写入器造成音频冲突。

2. **重新设计回复音色设置**
   - 将 **Muse reply voice** 独立为 Settings 根目录入口。
   - 进入子菜单后可在 `ESP32 local Chinese` 与 `Volcano TTS` 间切换；当前选项有明确对勾。
   - 根目录同步显示当前正在使用的回复引擎，并显示 Volcano Key 是否已保存。

3. **调整设置页面结构**
   - 将 **Brightness** 从 Sound 页面移至 Settings 根目录。
   - 亮度和文字大小在独立亮度页面统一管理。

4. **扩展 Flash 分区以容纳离线声库**
   - 16 MiB Flash 调整为 **12 MiB 单 App 分区**和 **3 MiB `voice_data` 分区**。
   - `voice_data` 存放约 2.8 MiB 的 `xiaole` 中文声库；当前 App 镜像约 3.88 MiB，App 分区仍有约 **68% / 8.12 MiB** 可用空间。
   - 保留 NVS、OTA-data 和 PHY 分区的位置，以保护已有 Wi-Fi、配对、设置与保存的 Volcano API Key。

5. **实机验证**
   - 已验证显示、触摸、Wi-Fi、TF 卡、双 Codec 音频和本地中文 TTS 正常启动。
   - 启动日志会显示 `local Chinese TTS ready`，表示离线语料已正确从 `voice_data` 分区加载。

## Flash 布局与升级注意事项

| 分区 | 地址 | 大小 | 用途 |
|---|---:|---:|---|
| `nvs` | `0x11000` | 48 KiB | 配对、Wi-Fi、设置及可选 Volcano Key |
| `otadata` | `0x1D000` | 8 KiB | 启动选择数据 |
| `phy_init` | `0x1F000` | 4 KiB | 射频初始化数据 |
| `ota_0` | `0x20000` | 12 MiB | 唯一 App 槽 |
| `voice_data` | `0xC20000` | 3 MiB | ESP-SR `xiaole` 语料 |

这是**单 App、USB 串口刷写**布局：没有第二 App 槽，也不支持 OTA 回滚。升级时请不要运行 `erase-flash`，以免清除 NVS 中的配对、Wi-Fi、Settings 和 API Key。

## 构建与刷写

```sh
cd esp32
source "$HOME/esp/esp-idf-v6.0.3/export.sh"
tools/muse/board.sh build lichuang
idf.py -B build-muse-lichuang-dev -p /dev/cu.usbmodem31301 flash
```

串口名称因电脑而异。优先使用板载 ESP32-S3 的原生 USB Serial/JTAG 端口。刷写完成后，在 Muse App 中配对，并按 BOOT 键确认；Muse SDK token 可通过受支持的串口命令设置，或仅保存在被 Git 忽略的构建目录配置中。

## 使用 Volcano TTS

1. 在火山引擎/豆包语音控制台开通语音合成 2.0，并创建 **API Key**（不是 Access Key ID / Secret Access Key）。
2. 在设备上打开：**Settings → Muse reply voice → Volcano API key**。
3. 输入并保存 Key；页面显示 `Saved` 后，选择 **Volcano TTS**。
4. Key 只保存于本机 NVS。请勿把 Key 写入 `sdkconfig`、源码、Issue、日志或 Git 提交。

## 已知限制

- `xiaole` 是小型离线中文声库，音质、自然度和韵律不及云端大模型 TTS；当前没有离线台湾普通话音色。
- Volcano TTS 当前的 speaker 固定为标准小何；台湾腔/其他在线音色尚未做成设备端可选项。
- 3 MiB `voice_data` 分区接近被 `xiaole` 填满；若需要多个完整离线音色，需要重新规划 Flash 分区。
- 单 App 分区没有 OTA 回滚能力。
- 若日志显示已取得 VM 信息但 `/v1/noise` WebSocket 升级返回 HTTP 502，通常是 Muse 云端 VM/网关或账号访问状态问题，不是显示、音频或本地 TTS 故障。

## 版本记录

- **v1.3.0（2026-12-18）**：公开基线发布；增加本地/Volcano 可选回复语音、音色选择子菜单、亮度根目录入口、12 MiB 单 App + 3 MiB 离线声库分区，并完成实机启动验证。
- **2026-12-08**：完成 `voice_data` 声库刷写及启动验证，确认 ESP-SR 本地中文 TTS 可用。
