# 立创·实战派 ESP32-S3 Muse Gadget

[![Release](https://img.shields.io/github/v/release/wangwh202412/muse-gadget-lichuang?display_name=tag&sort=semver)](https://github.com/wangwh202412/muse-gadget-lichuang/releases/latest)

面向 **LCKFB 立创·实战派 / Szpi ESP32-S3** 开发板的 [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) 社区移植和功能扩展项目。

- 板卡 ID：`lichuang_dev`
- 硬件：ESP32-S3R8，**16 MiB Flash + 8 MiB Octal PSRAM**
- 开发环境：**ESP-IDF v6.0.3**
- 当前版本：[v1.3.0](https://github.com/wangwh202412/muse-gadget-lichuang/releases/tag/v1.3.0)

> 这是社区维护的立创板适配版本，不是 Meta 官方支持的板卡配置。

## 功能概览

- **硬件驱动**：320×240 ST7789 横屏、FT6336 触摸、PCA9557 IO 扩展、ES8311 扬声器、ES7210 双 MEMS 麦克风、BOOT 说话/配对确认键。
- **Muse 功能**：BLE 配对、Wi-Fi 配网、语音笔记、文字/音频回复、实验性实时语音通话。
- **扩展功能**：首页天气与空气质量、Komari 服务器状态、Xiaozhi 语音助手、GC0308 相机、TF 卡浏览/图片/MP3/本地文件服务。
- **双回复语音**：本地 ESP32 中文 TTS 与 Volcano / 豆包在线 TTS 可在设备设置中切换。

## 回复语音

进入设备：**Settings → Muse reply voice**。

| 引擎 | 特性 | 配置 |
|---|---|---|
| **ESP32 local Chinese** | ESP-SR `xiaole` 离线中文合成；不依赖网络和 API Key | 默认可用 |
| **Volcano TTS** | 火山引擎 / 豆包 `seed-tts-2.0` 在线流式合成；当前固定标准小何音色 | 在设备输入 API Key |

当前选择会在菜单中显示对勾，Settings 根目录也会显示正在使用的引擎。Volcano API Key 通过密码式输入框保存到**设备本机 NVS**；不会写入源码、构建配置、串口日志或 Git。未设置 Key 时选择 Volcano 会自动回退到本地语音。

## v1.3.0 升级重点

- 新增 **ESP32-S3 本地离线中文 TTS**，并与 Volcano TTS 共同使用既有 Muse 回复音频通道，避免第二个 I2S 写入器冲突。
- 新增独立 **Muse reply voice** 子菜单，支持本地/Volcano 选择、当前项对勾与设备端 Key 保存状态。
- 将 **Brightness** 从 Sound 移到 Settings 根目录，亮度和文字大小在独立页面管理。
- Flash 调整为 **12 MiB 单 App + 3 MiB `voice_data`**：可容纳 `xiaole` 离线声库，当前 App 仍有约 **68% / 8.12 MiB** 余量。
- 已在实机验证显示、触摸、Wi-Fi、TF、双 Codec 音频和本地中文 TTS 启动。

完整的功能、分区、资源、火山 TTS 设置和限制请见：

- [立创版本完整说明（中文）](README-lichuang.md)
- [v1.3.0 Release Notes](https://github.com/wangwh202412/muse-gadget-lichuang/releases/tag/v1.3.0)

## 快速构建与刷写

```sh
cd esp32
source "$HOME/esp/esp-idf-v6.0.3/export.sh"
tools/muse/board.sh build lichuang
idf.py -B build-muse-lichuang-dev -p /dev/cu.usbmodem31301 flash
```

串口名称随系统而不同。请优先使用 ESP32-S3 的原生 USB Serial/JTAG 端口。

### Flash 布局

| 分区 | 大小 | 用途 |
|---|---:|---|
| `nvs` | 48 KiB | Wi-Fi、配对、设置和可选 Volcano API Key |
| `ota_0` | 12 MiB | 唯一应用槽 |
| `voice_data` | 3 MiB | `xiaole` 离线语料 |

该布局仅适用于 USB 串口刷写：**没有第二 App 槽，也不支持 OTA 回滚**。升级既有设备时不要执行 `erase-flash`，否则会丢失 NVS 内的 Wi-Fi、配对、设置和已保存 API Key。

## 已知限制

- `xiaole` 为紧凑型离线中文声库，自然度低于云端大模型 TTS，且没有离线台湾普通话音色。
- Volcano TTS 当前固定为标准小何音色；台湾腔及其他在线音色尚未做成设备端选项。
- 若已经获取 VM 信息但 `/v1/noise` WebSocket 返回 HTTP 502，通常属于 Muse 云端 VM、网关或账号访问状态，不是板端显示、音频或本地 TTS 故障。

## 上游与许可证

本项目以 Meta 的 [muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk) 为上游基础，保留其原始目录、版权声明及第三方许可证。除另有说明的第三方文件外，项目沿用 [Apache License 2.0](LICENSE)。
