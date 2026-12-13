# geeko_esp32 — 通用语音终端

基于 **ESP32-S3M-N16R8**（16MB Flash / 8MB PSRAM）与 **ESP-IDF v6.1.0** 的语音终端。

## 定位

**设备端只负责「采集声音」和「播放声音」，具体做什么处理由服务端决定。**

用户长按说话 → 设备把 PCM 传给服务端 → 服务端按当前模式处理
（翻译 / AI 聊天 / 将来更多）→ 回文本上屏 + 回音频播放。

这个划分的好处：新增一种功能模式时，**设备端只需要在枚举里加一项、
名字表里加一行**，主流程一行都不用改；实际处理逻辑全在服务端。

功能清单与验收要求见 [`readme.txt`](readme.txt)，当前进度：

| 序号 | 功能 | 状态 |
| ---- | ---- | ---- |
| 1 | TF 卡数据读写 + 读写准确性验证 | ⏸ 暂时屏蔽（`APP_ENABLE_TF_CARD=0`，待 TF 卡到位后改回 1） |
| 2 | WiFi 配网（Web 配网，凭据存 NVS） | ✅ 已完成 |
| 3 | LED 指示灯（IO1，指示网络状态） | ✅ 已完成 |
| 4 | LCD 显示（ST7789 160x80） | ✅ 已完成（模式 + 音量 + 连接状态 + 状态栏，20fps） |
| 5 | 音频输出（ES8388 + I2S 全双工） | ✅ 已完成 |
| 6 | 录音 + 降噪 + 本地回放 | ✅ 已完成 |
| 7 | 音量按键（IO48 / IO47，NVS 持久化） | ✅ 已完成 |
| 8 | BOOT 按键（长按录音 / 短按切模式） | ✅ 已完成 |
| 9 | Opus 编解码（16kHz，含验证工具） | ✅ 已完成（验证默认关闭） |
| 10 | 语音网关客户端（WebSocket） | ✅ 已完成 |
| 11 | 工作模式切换（翻译 / AI 聊天） | ✅ 已完成 |

功能开关集中在 `main/feature_config.h`，宏为 0 时对应功能被条件编译屏蔽，
对外接口保留桩实现，调用方无需修改。

> ⚠️ 诊断类开关（`*_VERIFY_*`、`*_SELFTEST_*`、`*_DIAG_*`）**默认必须为 0**。
> 2026-12-13 曾因 `OPUS_VERIFY_ON_RECORD=1` 导致"每次录完音设备重启"——
> 它在录音停止路径里同步跑编解码自检，耗时远超看门狗阈值。

## 交互方式

| 操作 | 行为 |
| ---- | ---- |
| **长按 BOOT**（≥300ms，按住即开始录） | 录音 → 松开后上传 → 播放服务端返回的音频 |
| **短按 BOOT** | 循环切换工作模式（`TRANSLATE` ↔ `AI CHAT`） |
| **按 VOL_UP（IO48）** | 音量 +3dB，按住 500ms 后每 200ms 连发 |
| **按 VOL_DN（IO47）** | 音量 -3dB，同上 |

## 目录结构

```
geeko_esp32/
├── CMakeLists.txt          # 工程入口
├── sdkconfig.defaults      # 默认配置：esp32s3 / 16MB Flash / FatFS 长文件名
├── components/             # esp_audio_codec（预编译 libopus）
├── tools/                  # PC 端开发脚本（不参与固件构建）
└── main/
    ├── CMakeLists.txt
    ├── feature_config.h    # 所有功能开关与参数
    ├── main.c              # app_main：初始化各功能 + 1s 主循环
    ├── tf_card.c/.h        # TF 卡驱动（当前屏蔽，桩实现）
    ├── wifi_mgr.c/.h       # WiFi：SoftAP Web 配网、断线重连、外网验证
    ├── led_status.c/.h     # LED 状态指示（IO1）
    ├── lcd_st7789.c/.h     # LCD 底层：ST7789 初始化、通道修正、刷屏
    ├── lcd_ui.c/.h         # LCD 界面：模式 + 音量 + 连接状态 + 状态栏
    ├── font8x16.c/.h       # 8x16 ASCII 点阵字库
    ├── codec_bus.c/.h      # I2C 控制总线（SDA=IO4 / SCL=IO5）
    ├── es8388.c/.h         # ES8388 编解码器驱动（自写，含软复位）
    ├── es8388_diag.c/.h    # 开机寄存器 dump 与读写回环诊断
    ├── audio_i2s.c/.h      # I2S 全双工：24kHz/16bit/立体声，MCLK=6.144MHz
    ├── audio_test.c        # 440Hz 单音测试（默认关闭）
    ├── recorder.c/.h       # 录音 / 降噪 / 回放（PSRAM 缓冲）
    ├── resampler.c/.h      # 多相 FIR 重采样 24k→16k（供 Opus）
    ├── opus_pipeline.c/.h  # Opus 编解码与验证工具
    ├── button.c/.h         # BOOT 按键：长按/短按识别
    ├── volume.c/.h         # 音量按键 + NVS 持久化
    ├── mode.c/.h           # 工作模式管理（枚举 + 循环切换）
    ├── ws_protocol.c/.h    # WebSocket 协议：手写 JSON + 帧构造
    └── ws_client.c/.h      # WebSocket 客户端：连接、上传、接收、播放
```

`tools/` 下是开发期用的 PC 端脚本，不参与固件构建：

| 脚本 | 用途 |
| ---- | ---- |
| `ttf2font_pillow.py` | **推荐**：用 Pillow/FreeType（带 hinting）生成 `main/font8x16.c` |
| `ttf2font.py` | 无依赖回退版：纯标准库几何栅格化，效果略差 |
| `compare_fonts.py` | 并排对比两版字库并统计像素差异，纯文本输出 |
| `preview_ui.py` | 解析生成的 C 字库，用 ASCII art 预览排版 |

## 功能一：TF 卡读写与准确性验证

### 接线（SPI 模式）

| TF 卡 | ESP32-S3 | 说明 |
| ----- | -------- | ---- |
| CS | IO2 | 片选 |
| MOSI | IO11 | 主机输出 |
| SCK | IO12 | 时钟 |
| MISO | IO13 | 主机输入 |
| VCC | 3V3 | 建议就近加 100nF 去耦 |
| GND | GND | 共地 |

- 走线较长或使用杜邦线时，可在 `tf_card.c` 里恢复 `host.max_freq_khz = TFCARD_MAX_FREQ_KHZ` 赋值并从 `20000` 降到 `10000` 提高稳定性（当前参考 xiaozhi 实现使用默认频率）。
- 模块若无板载上拉，SPI 线建议各加 10k 上拉到 3V3。
- 初始化流程参考 xiaozhi-esp32 工程 `xingzhi-abs-2.0` 板的 `InitializeSDcardSpi()`（SPI 模式一步挂载）；引脚宏集中在 `tf_card.c` 顶部，必须与实际接线一致。

### 实现要点

- 使用 `SPI2_HOST` + `esp_vfs_fat_sdspi_mount()` 一步完成「SPI 设备挂载 + FAT 挂载」，挂载点为 `/sdcard`。
- 挂载成功后可直接用 `fopen/fread/fwrite/fseek/stat/opendir` 等 POSIX 接口访问卡内文件（后续 WiFi 凭据文件同理）。
- 默认**不会**自动格式化卡：卡需为 FAT16/FAT32。确认为空白卡时，把 `TFCARD_FORMAT_IF_MOUNT_FAILED` 改成 `1` 即可自动格式化。
- 未插卡时 `app_main` 每 5 秒重试一次，自检失败会自动卸载并重试，不会死机。

### 自检流程（`tf_card_selftest()`）

1. 写：向 `/sdcard/rw_test.bin` 写入 64KB 可复现图案数据（4KB 一个分块），统计耗时与速度，同时累计 CRC32。
2. 读：读回同样长度，先校验文件长度，再**逐字节比对**图案，并重新计算 CRC32 与写入值比对。
3. 追加：以追加模式再写 512 字节，用偏移读取（offset = 64KB）核对，验证 append 语义。
4. 随机读：从文件偏移 12345 处读取 512 字节核对，验证 FATFS 簇/扇区寻址。
5. 打印卡信息、剩余空间及根目录文件列表。

串口预期输出（节选）：

```
I (312) APP: ==================================================
I (312) APP:  ESP32-S3M-N16R8 demo project
I (312) APP:  ESP-IDF v6.1.0
I (312) APP:  feature 1: TF card read / write + verification
I (312) APP: ==================================================
I (322) TFCARD: Initializing SD card over SPI (CS=2 MOSI=11 SCK=12 MISO=13)
I (352) TFCARD: TF card mounted at /sdcard
I (352) TFCARD: ---- TF card info ----
I (352) TFCARD: name        : SD32G
I (352) TFCARD: capacity    : 30436 MB
I (352) TFCARD: filesystem  : 30420 KB total, 30400 KB free
I (352) TFCARD: ----------------------
I (352) TFCARD: ===== TF card read/write self test =====
I (402) TFCARD: write: 65536 bytes in 47 ms (1362 KB/s)
I (452) TFCARD: read : 65536 bytes in 41 ms (1561 KB/s)
I (452) TFCARD: byte compare OK
I (452) TFCARD: CRC32 OK (0x1A2B3C4D)
I (462) TFCARD: random access read OK (offset 65536, 512 bytes)
I (472) TFCARD: append OK (file size = 66048 bytes)
I (482) TFCARD: random access read OK (offset 12345, 512 bytes)
I (492) TFCARD: ===== TF card self test PASSED =====
I (492) APP: TF card is ready for use at /sdcard
```

### 对外接口（`tf_card.h`）

| 接口 | 说明 |
| ---- | ---- |
| `tf_card_init()` / `tf_card_deinit()` | 挂载 / 卸载（可重复调用） |
| `tf_card_is_mounted()` / `tf_card_handle()` | 查询状态、取 `sdmmc_card_t *` |
| `tf_card_print_info()` | 打印卡信息与剩余空间 |
| `tf_card_selftest()` | 读写准确性自检 |
| `tf_card_write_file()` / `tf_card_read_file()` | 整文件覆盖写 / 读取，后续存 WiFi 凭据直接复用 |
| `tf_card_list_dir()` | 列出目录内容 |

## 功能二：WiFi 配网（Web 配网 + 断线重连）

实现于 `wifi_mgr.c`，满足 `readme.txt` 功能点 2 的全部要求：

- **APSTA 模式**：SoftAP `ESP32_DEMO` 常开（开放网络）作为配网入口；STA 负责连接路由器。
- **配网流程**：手机连接 `ESP32_DEMO` → 系统自动弹出「登录网络」/浏览器打开任意网址
  → 页面显示设备实时扫描到的附近热点（下拉选择，支持手动输入隐藏热点）→ 填密码提交
  → 设备保存凭据并连接。
- **凭据存储**：TF 卡可用（`APP_ENABLE_TF_CARD=1` 且挂载成功）时写入
  `/sdcard/wifi_cfg.txt`（`ssid=`/`pass=` 两行）并双写 NVS 兜底；TF 卡屏蔽期间仅写 NVS。
  重启后优先从 TF 卡读取，自动恢复连接。
- **断线重连**：STA 断开由事件驱动立即重连；SoftAP 常开，随时可连回重新配网。
- **外网验证**：每 10s 请求 `generate_204`（URL 见 `NET_CHECK_URL` 可改），连通性反映在
  状态机上。
- **状态机**（`wifi_mgr_get_state()`，供后续 LED/LCD 功能复用）：
  `NO_CRED → CONNECTING → CONNECTED → INTERNET_OK`。

### 门户（captive portal）是怎么工作的

「连上热点就自动弹配网页」不是浏览器自己找上门，而是三件事配合：

1. **DHCP 下发 DNS = 192.168.4.1**（option 6）——否则客户端解析不了域名，
   浏览器敲网址直接报「无法解析」，请求根本到不了 ESP32。
   IDF 的 DHCP 服务端默认**不发** DNS，代码里用 `esp_netif_dhcps_option(DOMAIN_NAME_SERVER)`
   显式打开 `OFFER_DNS`。
2. **DNS 劫持（UDP 53）**——`dns_server_task` 对所有域名的 A 查询都回 `192.168.4.1`，
   于是访问 `www.baidu.com` 也会连到本机。
3. **HTTP 302 跳转**——系统探测路径（Android `generate_204`、iOS `hotspot-detect.html`、
   Windows `connecttest.txt` 等）以及 Host 不是本机 IP 的请求一律 302 到
   `http://192.168.4.1/`，系统据此判断「需要登录」并弹出提示；只有直接访问本机 IP 时才返回配网页。
   另通过 DHCP option 114 广播门户地址，部分系统会直接打开。

> 注意：HTTPS 请求（`https://...`）无法劫持（TLS 握手过不去），所以别用 https 网址测试，
> 用系统弹出的提示或手输 `http://192.168.4.1/`。

### 已配网后换地方，怎么重新配网

设备已经存了 A 地的热点，搬到 B 地后旧热点不存在，STA 会一直停在 `connecting` 状态反复重连。
**ESP-IDF 在 STA 连接过程中不允许扫描**（`esp_wifi_scan_start()` 返回 `ESP_ERR_WIFI_STATE`），
所以早期版本会出现「配网页里一个热点都没有、手动输入也提交不了」的情况。现在的处理：

1. 配网页构建时先正常扫描；若因 STA 正在连接而失败，则**临时暂停自动重连 10s** 并主动
   `esp_wifi_disconnect()`，等状态落下来后重试扫描（最多等 500ms）。
2. 暂停到期由 `wifi_mgr_poll()` 自动恢复重连，不会因为用户只打开页面就永久断网；
   若用户在页面上提交了新凭据，则立即清除暂停、直接连新热点。
3. 表单现在**无论扫描成功与否都会输出**，扫描失败时手动输入热点名照样能提交；
   页面上还有「重新扫描」链接（`/?scan=1`，跳过 5s 页面缓存立即重扫）。
4. 串口会打印 `STA is connecting, scan not allowed -> pause reconnect and retry`，
   紧接着 `scan found N AP(s)`，可作为该路径是否生效的判断依据。
5. 状态机与真实链路解耦：只有 `IP_EVENT_STA_GOT_IP` 会把状态从 `CONNECTING` 推到
   `CONNECTED`。为避免漏掉事件后永久快闪，`wifi_mgr_poll()` 会用 `sta_link_is_up()`
   做自愈（`link recovered`）：必须同时满足「驱动已关联」**和**「STA 已拿到非零 IP」，
   随后外网检测把它升到 `INTERNET_OK`。只看 `esp_wifi_sta_get_ap_info()` 不够 ——
   实测它在 auth/assoc 阶段、或驱动保留上次 AP 缓存时也会返回 `ESP_OK`，会在启动
   1.3s 就误报 link recovered。扫描/换热点时也只在「链路确实没起来」时才断开 STA。

### 首次配网操作步骤

1. 烧录后串口日志出现 `DHCP serves DNS 192.168.4.1 ...` 与
   `Config portal ready: join "ESP32_DEMO", open any URL or http://192.168.4.1/`
2. 手机连接热点 `ESP32_DEMO`（无密码）。**改代码后首次连接要先「忘记网络」再重连**，
   否则手机会沿用旧的 DHCP 租约（里面没有 DNS）。
3. 手机会自动弹「登录网络」提示；没有的话打开浏览器输入 `http://192.168.4.1/` 或任意 http 网址
4. 选择热点、输入密码、点「保存并连接」，页面提示成功后 5s 自动返回首页可查看状态

### IDF v6.1 API 注意

- WiFi 接口枚举用 `WIFI_IF_STA` / `WIFI_IF_AP`（旧 `ESP_IF_WIFI_*` 已移除）
- HTTP 请求体长度直接读 `req->content_len` 字段（旧 `httpd_req_get_content_len()` 已移除）
- 通配 URI 需 `cfg.uri_match_fn = httpd_uri_match_wildcard`，`uri="*"` 可匹配任意路径

## 功能三：LED 状态指示（IO1）

实现于 `led_status.c`，独立低优先级任务按 `wifi_mgr_get_state()` 的状态查表播放闪烁序列，
状态切换时序列从头开始并在串口打印 `LED: state=...`，方便对照验收现象。

| WiFi 状态 | 含义 | LED 行为（readme.txt 要求） |
| ---- | ---- | ---- |
| `NO_CRED` | 未配网 | 熄灭 |
| `CONNECTING` | 已保存凭据但未连上热点 | 快闪 2 下（亮 100ms → 灭 100ms → 亮 100ms）后熄灭 1s，循环 |
| `CONNECTED` | 已连上热点，外网不通 | 慢闪：亮 500ms / 灭 500ms |
| `INTERNET_OK` | 外网连通 | 常亮 |

- 引脚 `LED_GPIO_NUM=1`，亮灭电平 `LED_ACTIVE_LEVEL`（本板为灌电流驱动，**低电平点亮**，
  已实测确认；换高电平驱动的板子改为 1）。
- `APP_ENABLE_LED=0` 时整体条件编译屏蔽（接口返回 `ESP_ERR_NOT_SUPPORTED`）；
  `APP_ENABLE_WIFI=0` 时 LED 仅初始化并保持熄灭（没有网络状态可指示）。

## 功能四：LCD 显示（ST7789 160x80 横屏）

实现于 `lcd_st7789.c`，驱动直接用 **IDF v6.1 内置的 `esp_lcd_panel_st7789`**
（`esp_lcd` 组件），不手写初始化序列。

### 接线

| 屏 | ESP32-S3 | 说明 |
| -- | -------- | ---- |
| CS | IO39 | 片选 |
| DC | IO40 | 数据/命令选择 |
| RST | IO38 | 复位 |
| BL | IO41 | 背光，高电平点亮 |
| SCLK | IO12 | 时钟 |
| MOSI | IO11 | 数据（单向，屏不回读） |

> **与 TF 卡共用总线**：IO11/12/13 是 TF 卡和 LCD 同一条 SPI2 总线（板载就是这样设计的），
> 两者靠各自的 CS 分时复用。`lcd_init()` 遇到 `ESP_ERR_INVALID_STATE` 会当作「总线已被
> 初始化过」直接复用，所以两个功能谁先初始化都行。

### 面板参数（`lcd_st7789.c` 顶部宏）

| 宏 | 默认 | 说明 |
| -- | ---- | ---- |
| `LCD_RGB_ORDER` | `BGR` | 红蓝颠倒时改成 `LCD_RGB_ELEMENT_ORDER_RGB` |
| `LCD_INVERT_COLOR` | `true` | 黑变白/白变黑时取反 |
| `LCD_SWAP_XY` | `true` | 横屏（160 宽 × 80 高） |
| `LCD_MIRROR_X/Y` | `false` / `true` | 上下或左右镜像 |
| `LCD_OFFSET_X/Y` | `1` / `26` | 可见区域在控制器 RAM 中的偏移 |
| `LCD_PIXEL_CLOCK_HZ` | 60 MHz | 缩短写帧窗口抗撕裂；不稳（花屏）降到 40/20 MHz |

颜色用 `LCD_RGB565(r, g, b)` 宏构造（RGB565，传 MCU 原生 `uint16_t`，
所以 `data_endian` 设为 `LCD_RGB_DATA_ENDIAN_LITTLE`）。

### 周期刷屏测试

`feature_config.h` 里的 **`APP_LCD_COLOR_TEST`** 决定 LCD 跑哪种模式：

```c
#define APP_LCD_COLOR_TEST   1   // 逐色刷屏测试（每 3s 换一色）
#define APP_LCD_COLOR_TEST   0   // 正常运行显示界面（模式 + 音量 + 连接状态）—— 当前默认
```

设为 1 时，`lcd_init()` 内部创建 `lcd_sweep` 任务，每 **3 秒**整屏换一种颜色循环，
用于验证屏幕与接线（颜色顺序、反色、偏移、撕裂）：

```
红 → 绿 → 蓝 → 白 → 黑 → 黄 → 青 → 品红 → 红 → ...
```

串口每次打印 `LCD: sweep #N: <color>`。设为 0 时这个任务完全不编译（省 flash），
屏幕由 `lcd_ui` 任务驱动。

### 正常显示界面

`APP_LCD_COLOR_TEST = 0` 时，`lcd_ui_init()` 启动界面任务，**每 50ms（20fps）**刷新一次：

```
TRANSLATE  ▮▮▮▮▮▯  ■              ← 第一行
        正在翻译，请稍候              ← 第二行（居中）
```

| 行 | 内容 | 说明 |
| -- | ---- | ---- |
| 第一行左 | 当前模式名 | `TRANSLATE` / `AI CHAT`，左对齐固定从 x=0 开始 |
| 第一行中 | 音量条 | 6 格竖条，青点亮、暗灰未亮（x=74..103） |
| 第一行右 | 连接状态灯 | **绿实心 = 已连接，红空心 = 未连接**（12×12，x=104..116） |
| 第二行 | 状态 / 识别文本 / 译文 | 居中，颜色随状态变化（见下表） |

**为什么第一行不再显示时间**：设备定位是「通用语音采集/播放工具」，
用户更关心"现在什么模式、连上没有、音量多大"，时间对这类设备没有操作价值。

**状态灯为什么用颜色 + 形状双编码**：纯靠红绿区分对色觉障碍用户不友好，
所以加了「实心/空心」的形状差异，两种线索独立可辨。

第二行颜色语义：

| 状态 | 颜色 | 内容示例 |
| ---- | ---- | -------- |
| 空闲 | 青 | 当前连接的 SSID |
| 录音中 | 红 | `REC 00:12` |
| 上传中 | 黄 | `SENDING...` |
| 等待结果 | 黄 | `THINKING...` |
| 播放中 | 绿 | `PLAY 3s left` |
| 出错 | 红 | `NO WIFI` / `ASR: no speech` |

**字体是 8×16 ASCII 点阵**（95 个字符，1520 字节），每行 20 个字符（160 / 8）。
当前字库由 `tools/ttf2font_pillow.py` 从 **Noto Sans SC 14px**（字重 Regular）生成。
注意 **不支持中文**：服务端返回的中文会显示成 `?`（字库只覆盖 ASCII 32..126）。
需要中文得另做 16×16 点阵，见文末说明。

### 颜色通道修正（重要）

**这块 ST7789 面板的绿色和蓝色通道是反的**：画 `0x07E0`（绿）显示成蓝，
画 `0x001F`（蓝）显示成绿，红色正常。表现为「该显示绿色的地方显示蓝色」。

> 曾经的表现：连接状态灯该绿的时候看着不对，一度被判断为"灯永远是红的"。

几件事需要知道：

1. **改 `panel_cfg.rgb_ele_order`（BGR ↔ RGB）无效**。该字段在当前 `esp_lcd`
   版本下只影响初始化时下发的 MADCTL 命令，不改变内存中 RGB565 位段的解释方式。
   **不要再往这个方向试。**
2. 现行修法：`lcd_st7789.c` 的 **`LCD_SWAP_GB = 1`**，在 `lcd_flush()` 送屏前
   逐像素交换 G/B 位段（G 6 位 → B 5 位右移 1 位，B 5 位 → G 6 位左移 1 位）。
   每帧 12800 像素约 0.1~0.2ms，相对 20fps 可忽略。用独立中转缓冲 `s_swap_buf`（25KB）。
3. **诊断工具 `UI_COLOR_REF`**（`lcd_ui.c`，默认 0）：改成 1 则开机先全屏显示
   「左红 中绿 右蓝」三竖条 4 秒。换屏或改显示配置后颜色异常时，打开它
   一次就能确认通道映射——比「画几个小色块再口述」可靠得多。

### 抗撕裂（tearing）

刷屏时若看到「上半屏一种颜色、下半屏另一种颜色」并一闪而过，中间还夹一条黑线，
这是 **屏幕撕裂（tearing）**，不是 bug，而是 ST7789 没有双缓冲导致的：
屏幕以约 60Hz 持续从显存扫描输出，我们一边往里写，**写入追上扫描线**时就会出现这条分界。

| 手段 | 做法 | 效果 |
| ---- | ---- | ---- |
| 整帧一次传完 | `lcd_fill_rect()` 用整屏缓冲（160×80×2 = 25600 字节）单次 `draw_bitmap`，不再分 4 块 | 分块之间的命令/等待间隙最容易被看到，消除它即大幅改善；整帧 @60MHz 约 3.4ms |
| 提高 SPI 时钟 | `LCD_PIXEL_CLOCK_HZ` = 60MHz（不稳可降 40MHz） | 线性缩短写入窗口 |
| 关显示写帧 | `LCD_FILL_DISPOFF_AROUND = 1` | **彻底无撕裂**，但每帧闪一下，只适合纯色测试 |
| TE 垂直同步 | 硬件接 TE 引脚 | 最正统，但**本板 TE 未引出**，用不了 |

当前默认：整帧传输 + 60MHz（撕裂窗口 ≈ 3.4ms / 16.7ms 一帧，肉眼基本不可见）。
填充缓冲改为一次性分配、反复复用，不再每帧 `malloc/free`。

### 一次性纯色自检（联调用）

`lcd_color_test()` 与刷屏任务分开：需人工诊断时在 `app_main` 里临时调用一次，
它依次整屏刷 **白 → 红 → 绿 → 蓝 → 黑**（各 400ms），最后留 **黑底 2px 白色边框**。
正常启动流程不调用它。

| 现象 | 原因 | 处理 |
| ---- | ---- | ---- |
| 完全不亮 | 背光/接线/CS | 查 BL=IO41 电平、SPI 引脚、共地 |
| 「红」显示成蓝色 | R/B 通道颠倒 | `LCD_RGB_ORDER` 改成 RGB |
| 黑变白、白变黑 | 反色配置反了 | `LCD_INVERT_COLOR` 取反 |
| 边框缺一边 / 偏出屏幕 | 偏移或方向不对 | 调 `LCD_OFFSET_X/Y`、`LCD_MIRROR_*` |
| 刷屏时上下半屏颜色不同、夹黑线，一闪而过 | **屏幕撕裂**（写入追上扫描线） | 已默认整帧传输 + 60MHz；仍明显就开 `LCD_FILL_DISPOFF_AROUND=1` |
| 花屏、雪花 | 时钟太快 / 传输未同步 | 降 `LCD_PIXEL_CLOCK_HZ`（60→40→20）；代码已用传输完成回调等待 |

### 对外接口（`lcd_st7789.h`）

| 接口 | 说明 |
| ---- | ---- |
| `lcd_init()` | 初始化总线 + panel IO + ST7789 + 背光（按 `APP_LCD_COLOR_TEST` 决定是否起刷屏测试） |
| `lcd_backlight(bool)` | 背光开关 |
| `lcd_fill_color(color)` | 整屏填色 |
| `lcd_fill_rect(x,y,w,h,color)` | 填矩形（自动裁剪） |
| `lcd_flush(x,y,w,h,buf)` | 把内存里的一块 RGB565 缓冲送到屏幕（UI 层用） |
| `lcd_color_test()` | 一次性纯色 + 边框自检（人工诊断用，启动流程不调用） |
| `lcd_ui_init()` | 启动 SNTP 对时 + 界面刷新任务（20fps） |

### 重新生成字库 / 换成其他字体

**推荐用 Pillow 版**（FreeType + hinting，笔画会被吸附到像素网格，小字号下明显更整齐）：

```bash
pip install pillow
python tools/ttf2font_pillow.py C:/Windows/Fonts/NotoSansSC-VF.ttf main/font8x16.c 14 --weight Regular
#                              <字体文件>                           <输出>      <字号> <字重>
```

常用选项：

| 选项 | 说明 |
| ---- | ---- |
| `--weight Regular/Medium/DemiLight` | 可变字体字重。Noto VF 默认是 **Thin(100)**，不指定会导致笔画残缺 |
| `--art` | 终端打印若干字符的 ASCII 预览 |
| `--png <路径>` | 把整张字库导出 PNG，便于比对 |
| `--no-hint` | 改用灰度抗锯齿路径，用于对照 |

没有 Pillow 时可用纯标准库回退版（几何栅格化，效果略差但零依赖）：

```bash
python tools/ttf2font.py C:/Windows/Fonts/arial.ttf main/font8x16.c 14 12
#                         <字体文件>                    <输出>      <字号> <基线>
```

改完先预览排版，确认无误再编译：

```bash
python tools/preview_ui.py
python tools/compare_fonts.py main/font8x16.c 其他字库.c 0123456789   # 逐字符对比
```

#### 字体选型实测结论

在同一 8×16 网格、14px、单色 hinting 下实测（文件见 `build/font_cmp/`）：

| 方案 | 数字表现 | 说明 |
| ---- | ---- | ---- |
| **Noto Sans SC 14 Regular**（当前） | 笔画均匀、无错误笔画 | OFL 许可，可安全用于开源；自带中文，将来可扩展 |
| Tahoma 14 | `0` 更饱满、`1` 有旗子和底座 | 视觉最佳，但 Tahoma 是微软商业字体，不宜随开源项目分发其点阵 |
| 几何栅格化（`ttf2font.py`） | 笔画粗细不均 | `a` 多出孤立点、`g` 出现 2px 毛刺、`y` 笔画歪斜 |
| size ≥ 16 | 明显变糊 | 字符达到 7px 宽后相邻字符开始粘连 |

> 想支持中文需要另建大字号点阵（GB2312 常用字 6763 个 × 16B ≈ 108KB），
> 且中文字形无法塞进 8×16 网格，一般要单独做 16×16 字库并按 UTF-8 解码查表。
> Noto Sans SC 已包含完整中文字形，是将来做中文点阵的现成来源。

## 功能五：音频通路（ES8388 + I2S）

### 构成

| 文件 | 职责 |
| ---- | ---- |
| `codec_bus.c` | I2C 控制总线（SDA=IO4 / SCL=IO5），扫描到 ES8388 @ `0x10` |
| `es8388.c` | ES8388 寄存器驱动（**自写**，不是 esp_codec_dev），含软复位流程 |
| `audio_i2s.c` | I2S 全双工（TX+RX 同端口，共享 BCLK/WS） |

参数：**24kHz / 16bit / 立体声**，ESP32 作主机、codec 作从机，MCLK = 6.144MHz。

### 几个必须知道的点

- **ES8388 没有硬件复位脚**。换固件会残留上一次的配置（曾残留 xiaozhi 的配置），
  所以每次 `init` 都先软复位。软复位位不自清零，写 `0x80` 后必须写回 `0x06`。
- **R19 bit2 是 DAC 静音位**，复位默认带静音，必须显式清掉。
- **R0 要写 `0x16` 而不是 `0x12`**：bit2 `EnRef`（参考电压使能）必须为 1，
  否则"寄存器全对、时钟全对、一点声音都没有"。
- **功放 SPK_EN = IO42，低电平使能**（`readme.txt` 原先写错，已改正）。
- **所有 I2C 寄存器配置必须在 `i2s_channel_enable()` 之前完成**。
  I2S 时钟一旦跑起来，I2C 访问会持续 timeout。
- **ADC/DAC 共用一对 LRCK**，录音与回放必须同采样率（全程 24k 是硬约束）。

### I2S DMA 缓冲的演进

| 版本 | 大小 | 解决什么问题 |
| ---- | ---- | ---- |
| 最初 | 5×240（50ms） | — |
| 2026-11-10 | 8×320（106ms） | 录音回放的规律性「哒哒」声（WiFi beacon 突发抢占缓存） |
| 2026-12-13 | **16×512（341ms）** | 服务器音频播放断续（WiFi 重传/漫游时 DMA 断供，`auto_clear` 填静音） |

代价：内部 RAM 约多 32KB/方向；播放首包延迟 106 → 341ms。
对「说话 → 等结果 → 播报」这个流程无感（前面 ASR+MT+TTS 本就要 1~2 秒）。

## 功能六：录音与降噪

实现于 `recorder.c`。缓冲优先放 **PSRAM**（60 秒），拿不到时降级到内部 RAM（4 秒）。
录音存**单声道 16bit**，立体声降混用 `(L+R)/2`；回放时再复制成左右。

### 降噪链路（顺序不能乱）

```
ADC（PGA +24dB，R9=0x88）
  → 高通 100Hz
  → 低通 7kHz
  → 软向下扩展噪声门（前瞻 12ms / 保持 200ms / ratio 3）
  → 峰值归一化 −3dBFS
  → 存入缓冲
```

**根因排查记录**：录音回放杂音大的真正原因是 **WiFi 射频耦合**，不是麦克风或电源。
A/B 实测：射频关时 floor −73 dBFS，射频开时 −52 dBFS 且每约 1 秒一次
−40~−30 dBFS 的爆发。所以 WiFi 侧也做了调整（`APP_WIFI_TX_POWER_QDBM=40`、
`APP_WIFI_AP_BEACON_TU=1000`）。**部署到远距离时要把 TX 功率调回 60/80**，否则可能掉线。

**噪声门必须带前瞻、且用向下扩展而非硬开关**，否则字头（尤其"1/2/3"）会被切断。
增益平滑要非对称：开 2ms / 关 30ms。

录音/空闲时关功放（防正反馈），只在播放期间打开。

## 功能七：音量按键

| 引脚 | 用途 |
| ---- | ---- |
| IO48 | VOL_UP1 |
| IO47 | VOL_DN1 |
| IO0 | BOOT（录音 / 切模式） |

三个键都**低电平有效 + 内部上拉**。`volume.c` 起独立任务 10ms 轮询：
按下立刻跳一档（3dB），按住 500ms 后每 200ms 连发。范围 −60~0 dB。
NVS 持久化（namespace `geeko_vol` / key `level_db`），默认 −18dB。

### ⚠️ 音量只能调一级，否则会"完全没声音"

旧实现同时下调**数字音量**（`0x1A`/`0x1B`）和**模拟输出音量**（`0x2E~0x31`）。
两者是**相乘**关系，实际衰减约为标称值的 1.5 倍：

| 设定 | 实际衰减 |
| ---- | -------- |
| −6 dB | −12 dB |
| −18 dB | −36 dB |
| −30 dB | −60 dB（模拟级已到底） |
| **−60 dB** | **−90 dB ≈ 完全静音** |

**现行策略：只改数字音量，模拟输出固定 `0x1E`（0dB）**，标称 dB 即真实衰减。

另外 `es8388_config_playback()` 会把音量寄存器硬写回 0dB，所以 `audio_init()`
里必须在 `set_mic_pga` 之后、`i2s_channel_enable` 之前重新应用 `volume_get_db()`。

NVS 中低于 `VOL_MIN_AUDIBLE_DB`（−40）的旧值会在开机时自动重置为默认值
（这是旧 bug 留下的脏数据）。

## 功能八：BOOT 按键

`button.c`，10ms 轮询（非中断），BOOT = IO0，低有效。

| 操作 | 判定 | 行为 |
| ---- | ---- | ---- |
| 长按 | 按住 ≥300ms | **达到阈值那一刻**就上报 `LONG_START`（立刻开始录音，不等松开） |
| 松开 | 已上报过 LONG_START | 上报 `LONG_END`，停止录音并上传 |
| 短按 | 松开时未满 300ms | 上报 `SHORT_PRESS` → **切换工作模式** |

> 2026-12-13 变更：短按从「本地回放上一段录音」改为「切换模式」。
> 设备定位改成通用采集/播放工具后，本地回放意义不大，而切模式是高频操作。

**注意 IO0 是 strapping 脚**：按住 BOOT 上电会进下载模式，这是硬件行为，软件无法规避。

## 功能九：Opus 编解码

实现于 `resampler.c` + `opus_pipeline.c`，依赖 `components/esp_audio_codec`
的预编译 libopus（esp32s3 版本，从 xiaozhi 工程复制而来）。

- 录音仍是 24kHz（ES8388 共 LRCK 不能只改一边），用**多相 FIR** 重采样到 16kHz
- 编码参数：16kHz / 单声道 / 24kbps / CBR / complexity 5
- 重采样器是 97 抽头 Kaiser 窗（beta 7），群延迟已补偿，输出与输入采样对齐

### ⚠️ `OPUS_VERIFY_ON_RECORD` 必须为 0

这个开关会在 `do_record_stop()` 里**同步**执行
重采样 → 编码 → 打印十六进制 → 解码 → 比对，10 秒录音要跑数百毫秒到数秒，
**远超任务看门狗阈值**。

2026-12-13 曾因它默认为 1，表现是「每次录完音设备就重启」，且两种模式都一样
（因为这是录音停止的公共路径）。而且它与 WS 上传共用同一份录音缓冲，
即使不重启结果也不可信。

**做 Opus 自检时单独烧一版，验证完立刻改回 0。**

## 功能十：语音网关客户端

`ws_protocol.c` + `ws_client.c`，单任务实现 TCP + 握手 + 帧收发。

### 协议要点

| 帧 | 内容 |
| -- | ---- |
| 文本 | `{"t":"hello","ver":1,"dev":"esp32-geeko","au":{...}}` |
| 文本 | `{"t":"utt_start","id":7,"mode":"translate","from":"auto","to":"en"}` |
| 二进制 | 多个 PCM 帧，每帧 960 字节（24kHz/单声道/16bit/20ms） |
| 文本 | `{"t":"utt_end","id":7}` |

**`mode` 字段是架构核心**——它告诉服务端这一轮要做什么处理。
完整协议见服务端 [`geeko_server/README.md`](../geeko_server/README.md)。

### 手写 JSON 而非 cJSON

服务端特意把协议设计成"扁平、只一层嵌套、键名短"，手写解析比引入 cJSON
省约 10KB flash。**只适用于这种受控格式**，不要拿它解析任意 JSON。

### 踩过的坑

- **mbedTLS 4.x 没有 `mbedtls/sha1.h`**，用 `sha/sha_core.h` 的
  `esp_sha(SHA1, ...)`（硬件引擎）。
- **上传缓冲 480KB 必须放 PSRAM**，否则 `dram0_0_seg` 溢出。
- **上传不要按 20ms 一帧限速**。这是"先录完再发"的场景，限速等于"说 8 秒就传 8 秒"。
  全速发送下 48KB/s 对 WiFi 只是零头，8 秒录音不到 300ms 传完。
- **接收路径不能把"慢"当成"断"**。`recv_all()` 遇 `EAGAIN` 直接返回 false 会导致
  频繁误判断线（帧头分片到达、960 字节音频在公网 50ms 传不完都会触发）。
  已改为 `recv_exact()`：超时窗口内重试（帧头/mask 200ms、帧体 500ms）。
- **服务端下发单声道 PCM，设备 I2S 是立体声**，必须逐帧复制成左右声道。
  直接 `audio_write()` 会让**播放速度和音调都翻倍**（听起来像尖锐急促的滴滴声）。
- **等待结果的超时必须是 idle 超时，不能是总时长超时**（2026-12-13 修）。
  原来是"整轮固定 15 秒"，聊天模式回复长，一到 15 秒就关功放，
  表现是「AI 说到一半突然停了」。现在只要还在持续收数据就不断续期。
- **服务端 uvicorn 默认 `ws_ping_interval=20s`**，设备必须及时回 pong。

## 功能十一：工作模式

`mode.c` 只管一件事：**当前是哪个模式**。名字与协议字符串都在
`ws_protocol.c` 的 `k_modes[]` 表里。

```c
typedef enum {
    WS_MODE_TRANSLATE = 0,   /* 翻译：识别 -> 翻译 -> 合成 */
    WS_MODE_CHAT,            /* AI 聊天：识别 -> 对话 -> 合成 */
    WS_MODE_COUNT,
} ws_mode_t;
```

### 新增一个模式的完整清单

1. **设备端** `ws_protocol.h` 的 `ws_mode_t` 加一项
2. **设备端** `ws_protocol.c` 的 `k_modes[]` 加一行（协议名 + 屏幕显示名）
3. **服务端** `protocol.py` 的 `ServiceMode` 加一项
4. **服务端** `orchestrator.py` 写一个 handler 并注册进 `_HANDLERS`

设备端其余代码（按键、UI、上传、播放）**一行都不用改**。

## 编译与烧录

```bash
# 0) 安装 ESP-IDF v6.1（任意路径），并初始化子模块（否则 bootloader/mbedtls 等无法编译）
cd <你的 esp-idf 目录>
git submodule update --init --recursive

# 1) 激活 IDF 环境
#    Windows（EIM 安装）: 双击桌面的 IDF_v6.1_Powershell.lnk
#    Windows（标准安装）: .\export.ps1
#    Linux/macOS:         . ./export.sh

# 2) 编译
cd geeko_esp32
idf.py set-target esp32s3     # 仅首次；sdkconfig.defaults 已指定 esp32s3
idf.py build

# 3) 烧录并查看日志
idf.py -p COM5 flash monitor
```

> **本机（EIM 安装）注意**：`export.bat` / `activate.py --export` 会失败
>（`idf_tools.py export` 报 "tool xxx has no installed versions"，EIM 的工具状态
> 没写进 IDF 的索引）。只能用桌面快捷方式 `IDF_v6.1_Powershell.lnk`，
> 它等价于 dot-source `C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1`。
>
> **后台编译必须把输出重定向到文件**（`idf.py build > build_log.txt 2>&1`）。
> 实测让 ninja 刷屏走后台管道，缓冲写满后进程会静默卡死十几分钟。
> 判断是否真卡住：看 `build/` 下 `*.obj` 的修改时间是否还在推进。

串口是 **COM5**（`USB\VID_303A&PID_1001`，ESP32-S3 USB-Serial-JTAG）。
如果 `flash` 报 `port is busy`，多半是另一个 monitor / 串口助手还开着。

## 常见问题

| 现象 | 排查方向 |
| ---- | -------- |
| `ESP_ERR_TIMEOUT` / 卡初始化失败 | 检查 3.3V 供电、MOSI/MISO 是否接反、CS 是否为 IO2、共地 |
| 板载 TF 卡座仍超时 | 正点原子 DNESP32S3M 的 **TF 卡与 SPI LCD 共用 IO11/12/13**，确认 LCD 未选中或先拔掉 LCD 屏/跳线；卡要插进板载自锁卡座并插到底 |
| 挂载失败 `ESP_FAIL` | 卡不是 FAT16/FAT32（exFAT 不支持），用 PC 格式化为 FAT32 |
| 读写校验偶发失败 | 降低 `TFCARD_MAX_FREQ_KHZ` 到 10000 或 4000，缩短杜邦线，加去耦电容 |
| 连上 `ESP32_DEMO` 但打不开网页、也不弹配网页 | 先「忘记网络」重连拿新 DHCP 租约（DNS=192.168.4.1）；手输 `http://192.168.4.1/`；别用 https 网址；安卓开了「私人 DNS」会绕过劫持，关掉或用 IP 直连 |
| 门户页能开但点保存没反应 | 看串口是否有 `New credentials:` 日志；页面依赖 POST `/save`，用手机自带浏览器而非内置 WebView |
| 换了地方后配网页里没有热点列表 | 旧热点不在、STA 卡在 connecting 导致无法扫描；当前版本会自动暂停重连再扫（串口有 `pause reconnect and retry`），也可点页面上的「重新扫描」或手动输入热点名 |
| 时间显示正常/能上网，LED 却一直快闪 | 状态机卡在 `CONNECTING` 而链路其实已通（常见于重配同一个热点时 `esp_wifi_connect()` 被驱动拒绝，或配网页反复刷新打断连接）。现由 `sta_link_is_up()`（已关联 + 有 IP）自愈到 `CONNECTED`，随后外网检测升到 `INTERNET_OK` 常亮，串口有 `link recovered` 日志；重配相同凭据时还会打印 `Credentials unchanged ... keep current link`，不会打断现有连接 |
| LCD 颜色不对/花屏/边框偏移 | 见「功能四」：**本板绿蓝通道对调**，已由 `LCD_SWAP_GB` 修正；改 `LCD_RGB_ORDER` 无效。边框偏移调 `LCD_OFFSET_*`，花屏降 `LCD_PIXEL_CLOCK_HZ` |
| 连接状态灯颜色不对 | 先用 `UI_COLOR_REF=1` 确认通道映射（见「功能四」） |
| LCD 第二行显示 `?????` | 内容含中文/非 ASCII，当前字库只覆盖 ASCII |
| LCD 想回到刷屏测试 | `feature_config.h` 里 `APP_LCD_COLOR_TEST` 改回 1 |
| **每次录完音就重启** | 检查 `OPUS_VERIFY_ON_RECORD` 是否为 0（见「功能九」） |
| 完全没声音 | ①检查 `VOL_DEFAULT_DB` 是否过低 ②确认音量没有同时调数字和模拟两级（见「功能七」）③功放 IO42 是否低电平（低有效） |
| 播放声音尖锐、速度快一倍 | 服务端下发的是单声道，设备 I2S 是立体声，漏了逐帧复制 |
| **播报说到一半突然停了** | 等结果的超时被当成总时长超时；应为 idle 超时（见「功能十」） |
| 播放断断续续 | 服务端是否按实时节奏下发；I2S DMA 缓冲是否够深（见「功能五」） |
| 录音回放杂音大 | WiFi 射频耦合（不是麦克风），见「功能六」的 A/B 实测记录 |
| 设备频繁掉线 | 接收路径把"慢"当成"断"了，检查 `recv_exact()` 的超时窗口 |
| 反复重启 | 检查是否误开了 PSRAM 配置（`sdkconfig.defaults` 中相关项默认注释）；或某个诊断开关没关 |
| 移植到其他板后 LED 现象相反 | 该板 LED 为高电平驱动，把 `led_status.c` 的 `LED_ACTIVE_LEVEL` 改为 1（本板为低电平点亮） |

## 许可证

[MIT License](LICENSE)，可自由使用、修改与分发，保留版权声明即可。

