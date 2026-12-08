# edge101 — 分拣控制器固件 (EDGE 101 / DFR1283)

EDGE 101 (DFRobot, **ESP32 原版** — 非 S3; 板载 RJ45 以太网 + 4G CAT1)
实现的物理分拣控制器, 行为与 `sim_devices.py` 等价, 直接实现
`docs/sort-mqtt.md` 协议 → 对网关 `sort_mqtt.py` 零改动。

```
HuskyLens 2 (UART, GPIO5/12 @38400) ─┐
                                     ▼
              EDGE 101  ◄── 步进 (传送带, STEP=14 DIR=15, EN=MCP23017 PA0, RMT 硬件脉冲)
                     │      3 舵机 (PCA9685 I2C @0x40, SDA=18 SCL=23)
                     │      MCP23017 I2C @0x27 (步进 EN + PB0/1/2 光门×3, 余 13 路预留)
                     │  MQTT: sort/line1/conveyor/*  sort/sorter{1,2,3}/*
                     │        sort/inbound/vision   (板载 RJ45, 静态 192.168.2.2)
                     ▼
            broker (192.168.2.1:1883)
```

## 目录

```
edge101/
├── platformio.ini            # 构建配置 (env: edge101, ESP32 原版, 16MB flash)
├── include/config.h          # 引脚/网络/参数 (依据 DFRobot wiki DFR1283)
├── src/main.cpp              # 固件主程序
├── tools/ota_upload.py       # 一键编译 + 以太网 HTTP OTA (日常更新无需 USB)
├── OTA.md                    # OTA 使用、安全约束与 USB 恢复方法
├── lib/SortLogic/src/
│   ├── Conveyor.h            # 传送带状态机 (纯 C++, 无 Arduino 依赖)
│   ├── Sorter.h              # 分拣器状态机 (纯 C++)
│   ├── HuskyLens.h           # HL2 UART 帧解析 + 进画面去重 (纯 C++)
│   ├── Proto.h               # 协议 JSON 构造 (纯 C++)
│   ├── Gate.h                # 光门去抖/沿检测 (纯 C++)
│   ├── Track.h               # 带面位置跟踪/虚拟光门预测 (纯 C++)
│   ├── BeltHold.h            # 推料期间停带引用计数 (纯 C++)
│   ├── BeltWatch.h           # 带速估计 + 打滑/卡滞监测 (纯 C++)
│   ├── McpEn.h               # MCP23017 步进 EN (纯 C++, I2C 传输可注入)
│   └── McpGate.h             # MCP23017 光门 ×3 (纯 C++, I2C 传输可注入)
├── lib/ServoI2C/src/
│   └── ServoI2C.h            # PCA9685 16ch I2C 舵机驱动 (50Hz PWM)
├── tests/host/
│   ├── test_logic.cpp        # 主机单测 (状态机对拍/帧解析/去重/JSON)
│   └── run_tests.sh          # g++ 一键编译+运行
└── docs/wiring.md            # 接线图 (引脚依据 wiki 实测规格)
```

## 构建与主机测试

```bash
# ESP32 固件 (首次自动下载 espressif32 平台 + xtensa 工具链, ~500MB)
pio run -e edge101
pio run -e edge101 -t upload  # 仅首次烧录/故障恢复: Type-C USB
pio device monitor           # 115200 串口监视; 打开串口可能触发复位

# 主机单测 (验证纯逻辑, 无需硬件/无需 PIO)
./tests/host/run_tests.sh    # 209 项: 状态机、HL2 帧与 TrackGate、协议 JSON、
                             # MCP23017 EN、光门、Track、BeltWatch 等
```

构建与测试已复验 (2026-12-08): `pio run -e edge101` SUCCESS，主机测试 **209/209**；
显式使用 `default_16MB.csv` 双应用分区，每个 OTA 应用槽 6.4MB，构建报告 Flash 11.6%、RAM 12.4%。

## 日常固件更新（以太网 HTTP OTA，无需 USB）

从本目录执行：

```bash
../.venv/bin/python tools/ota_upload.py
```

或从仓库根目录执行 `.venv/bin/python edge101/tools/ota_upload.py`。脚本构建后直接上传到
`http://192.168.2.2/ota`，等待设备校验、写入另一应用槽、自动重启和 OTA 接口恢复。
仅 stopped 且无设备队列/推杆动作时接受更新；更新前强制停止状态机和 RMT、拉低 STEP 并清 FIFO。
协议、安全约束、手工 curl 和 USB 恢复方法见 [`OTA.md`](OTA.md)。

**实机验证 (2026-12-08)**：连续两次 HTTP OTA 均返回 `{"ok":true,"reboot":true}`，
上传 782560 字节，重启后 OTA 接口和 MQTT/网关健康检查恢复；错误口令返回 HTTP 403。

实机以太网踩坑记录 (2026-10-29, 全部已修):

| 现象 | 根因 | 修复 |
|---|---|---|
| boot 后 `192.168.2.2` 不响应 | 此版本 arduino-esp32 3.x 默认 eth 的 netif if_key 是 **`ETH_DEF`** (非 `eth0`), `esp_netif_get_handle_from_ifkey("eth0")` 永远查不到, 静态 IP 从未配上 | `findEthNetif()` 先查 `ETH_DEF` 再回退 `eth0`; `tryStaticIp()` 幂等, setup 等 15s + loop 每 2s 重试 |
| ping 通但 MQTT 连不上 | PC 侧 UFW `policy drop` 默认拒入站, 1883/tcp 未放行 (ICMP 有默认限速放行所以 ping 能通) | `sudo ufw allow 1883/tcp` |
| PC 静态 IP 反复丢失 | NetworkManager 接管 enp2s0 做 DHCP, 插拔网线即清掉手加地址 | `nmcli con modify "Wired connection 1" ipv4.method manual ipv4.addresses 192.168.2.1/24` (持久) |

物理全链路验证 (2026-10-29): 直连网线 PC↔EDGE101, `POST /dispatch`
(yard=1, red_block, qty=2) → 网关批次 done, 13/13 命令 ack 0 超时;
板端 `state` → `diverted=2/0/0, steps=6212` (步进脉冲真实产生),
`eth` 命令确认 `up=1 ip=192.168.2.2`。串口诊断命令: `eth` / `mqtt`。

> `pio` 不在 PATH 时: 项目 venv 里已装 PlatformIO 6.2.0,
> 用 `<repo>/.venv/bin/pio` 代替。

## 浏览器仿真 (ESP-EMU)

[ESP-EMU](https://espressif.github.io/esp-emulator/) (v0.51) 只仿真
C3/C5/C6/H2 (RV32)、P4、S3 — **不支持原版 ESP32 (LX6)**, 所以 `edge101`
环境的 `firmware.bin` 装不进去。本工程另备 `s3emu` 环境 (ESP32-S3 目标,
以太网段 `#ifdef CONFIG_IDF_TARGET_ESP32` 跳过), 用于无硬件时验证
启动流程 / 串口控制台 / 状态机 / 步进脉冲:

```bash
pio run -e s3emu        # 产物 .pio/build/s3emu/firmware.bin
```

步骤:
1. 新标签页打开 https://espressif.github.io/esp-emulator/
2. 顶部 **Firmware** 载入 `edge101/.pio/build/s3emu/firmware.bin`
3. 右侧 **Speed** 调到 50~100 MIPS (或 live)
4. **UART0 console** 输入 (每行回车), 预期:
   - boot 日志: `[edge101] boot` … `[servo]` … `[mcp] MCP23017 未检测到…`
     `[hl2] UART2 @38400` … `[eth] 非 ESP32 原版目标…` `[edge101] ready`
   - `help` → 5 命令列表
   - `state` → `conveyor=stopped s1=ready s2=ready s3=ready diverted=0/0/0 steps=0`
   - `stepper 100` → `stepper 100 done` (GPIO 面板可见 STEP=GPIO14 翻转)
   - `sweep 1` → `sweep 1 done` (PCA9685 未接, I2C 写 NAK 不崩)
   - `vision 红色` → `vision 红色 published` (无 broker, publish 静默)
5. MQTT/以太网不参与仿真 (无网络硬件); 网关侧 E2E 与真机验证已覆盖该部分。

## 引脚分配 (板子只有 6 路可用输出)

| 信号 | 引脚 | 备注 |
|---|---|---|
| 舵机 1/2/3 | GPIO12 / GPIO15 / GPIO33 | LEDC PWM 直连 50Hz/15bit (标准映射 0°=1000µs / 90°=1500µs), 上电即归位 |
| 步进 STEP | GPIO14 | RMT 硬件脉冲 (320k pps 级带速); 串口 `stepper <n>` 手动脉冲也走 RMT |
| 步进 DIR | GPIO5 | LOW=正向 (物品向分拣器); 反了则换接线 |
| 步进 EN | 不接线 | SERVO42C 低电平使能 (2026-11-03 实测: 浮空=使能, 高=禁能); 固件不控 EN, MCP23017 PA0 预留接管 |
| I2C SDA/SCL | GPIO18 / GPIO23 | HL2 预留 (现未接, `HL2_ON=0`; 串口 `vision` 注入可用) |
| 以太网 | 板载 RJ45 | MDIO PHY 自动识别, 静态 IP |

P34/P37/P38/P39 只能输入 (P38=板载按钮); P33 原 4G U1TXD 复用为舵机 3
(4G 不用, 无影响); P15 与板载 LED 复用 (LED 放弃)。

## 行为要点 (与 sim_devices 对拍)

- **传送带**: `start/resume/pause/stop/reset` **幂等目标态**状态机
  (已处于目标态回 `ok` 不回 busy — 网关把 busy 当"正在执行"会延长等待);
  步进脉冲由 **RMT TX 通道硬件产生** (1 个 [pulse,gap] 符号 × 无限循环,
  APB 80MHz 分辨率 → 320k pps 级带速; 主循环只在 start/stop 时
  `rmt_transmit`/`rmt_disable`), RMT 初始化失败自动回退主循环打脉冲 (~3kHz)。
  注意 ESP32 经典要求 `mem_block_symbols` 为偶数且 **>=64** (传 4 会
  ESP_ERR_INVALID_ARG 静默回退); 失败原因见 boot 日志 `[step] RMT 初始化
  失败 (channel=X encoder=Y)`, 运行时可用 `stepstat`/`stepinit` 诊断恢复。
  真机已验证: 1.0 m/s 下 320000 pps 硬件脉冲, 步数账实一致。
- **分拣器**: `divert` 进 busy, LEDC 直连每次完成一件 `stepOne()`, N 件拨完才回
  `ok` ack; `reset` 清 fault; fault 时任何 divert 回 `fault` ack。
  **job_id 去重**: 完成窗 (60s) 内同 job_id 的 divert 重发/重投只补 `ok` 应答
  不重新拨料 (防网关重发/QoS1 重投导致双拨)。
  **光门触发** (`trigger=photo`): divert 先进 `armed` 预置, 推杆**前侧 (上游)**
  光门 (MCP23017 PB0/1/2, 透过式 NPN 开集 + 内部上拉, 每 loop 轮询, 10ms 去抖)
  被物品通过 (落沿) 才推; qty>1 每件推完回 `armed` 各等一次光门;
  5s 无物品 → fault "photo timeout" + 对 job_id 回 fault ack。
  **光门解析顺序**: 物理光门 → **虚拟光门** (光门未接线时: HL2 检测锚点 +
  带速匀速外推预测物品过光门线时刻, 到点推, `lib/SortLogic/src/Track.h`;
  预测基于检测时刻, 网络延迟不影响; 标定项 `GATE_DIST_MM/VIEW_WIDTH_MM/
  ITEM_PITCH_MM` 见 config.h) → 回退 immediate (串口日志说明原因)。
  安装公式:
  光门 = 推杆推料点 − 带速×(推出动作时间+余量); 布局示意图
  `docs/gate_layout.svg`; 详见 `docs/wiring.md` 光门节与 `docs/sort-mqtt.md`「光门时序」。
- **视觉**: HL2 对象帧 (type=0x01) 解析 → `{object_type, ID} → material`
  映射表 (config.h `MATERIAL_MAP`, 可换) → 进画面去重 (同物料 500ms 滑动窗,
  离屏后重入才再报) → 发 `sort/inbound/vision` (含 `pos_mm` 带面位置,
  像素换算 `Track::pixelToMm`; 同时记位置锚点供虚拟光门)。
- **运动事件**: 分拣器每次状态迁移发 `sort/line1/motion`
  `{sorter, state, via: immediate|photo|virtual|timeout|reset|done|next|cancel, job_id}`
  (QoS0) — 网关 `GET /motion` / relay `sort/event/motion`, 供动画还原
  「推杆何时推出 / 光门何时触发」。
- **遥测**: 2Hz 发 conveyor + 3×sorter 状态 (网关 5s 无遥测判离线)。
- **步进 EN**: 不接线 (SERVO42C 低电平使能, 2026-11-03 实测: 浮空=使能,
  高电平=禁能; 固件不控 EN)。MCP23017 PA0 预留未来接管: running=使能 (EN 低),
  stopped/paused/fault=禁能 (EN 高, 停带断线圈电)。

## 串口控制台 (115200, 换行结尾)

```
help                 # 列出命令
state                # 打印 conveyor/sorters/diverted_total/steps
gates                # 3 路光门: ok (MCP 在线) + s1/s2/s3 (1=通光, 0=挡光)
track                # 虚拟光门: 带速 + 检测锚点 (物料/p0/时效) + 标定值
stepstat             # RMT 状态: ready/failed/active/pps/steps_live
stepinit             # boot 时 RMT 创建失败后, 运行时重试并恢复
reboot               # 软重启 (esp_restart)
stepper <n>          # 手动 n 步 (验证转向)
sweep <n>            # 手动扫掠 n 号舵机一次 (驱动 n 号推杆推出)
vision <material>    # 手动注入一条视觉事件 (联调用)
```

## 物料映射 (MATERIAL_MAP)

`{object_type, ID, material}` — 当前占位:
1..4 号色块=red/green/blue/yellow_block, 自定义模型 ID10=banana。
水果/新物料: HuskyLens 2 训练或导入自定义模型 (YOLO/基础分类),
新模型输出的 (type, ID) 加一行即可, 协议层不动。
物料名必须与网关白名单 (`config/sort_gateway.json`) 一致。

## 与 DFRobot 官方 SDK 的关系

wiki 提供 Arduino IDE 板包 (package_Edge101_index.json, 板名
"Edge101 IOT Controller")。本固件用 PlatformIO 的通用 `esp32dev`
+ 16MB flash 构建, 与官方 SDK 的差异已对齐:

- **PHY 参数**: 官方 SDK 实测 PHY=IP101 (TLK110 驱动), 地址 1,
  MDC=GPIO4, MDIO=GPIO13, PWR=GPIO2, 50MHz 参考时钟=GPIO0 —
  全部板内走线, 固件按此 6 参 `ETH.begin()` 启动, 不用 W5500 SPI 模块。
- **静态 IP**: 该版本 arduino-esp32 无静态 IP begin() 重载, 固件在
  `ETH.begin()` 后取 `eth0` netif, `esp_netif_dhcpc_stop` +
  `esp_netif_set_ip_info` 设 192.168.2.2/24 (config.h 可改)。
- 依赖库与官方一致: `ETH.h` (框架) + PubSubClient + ArduinoJson
  (本地 vendored: 注册表 nickpurdal/PubSubClient 已 404)。
