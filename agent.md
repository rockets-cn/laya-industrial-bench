# agent.md — 工业分拣项目 Agent 操作手册

> 本文件面向在本仓库工作的开发/运维 Agent，重点覆盖**本项目新增的语音分拣线、真实硬件与部署**。上游 Laya 引擎的通用开发规则见 [`AGENTS.md`](AGENTS.md)。
>
> 状态会变化：本文的“已验证”是测试快照，不是当前实时状态。操作前先读 `git status`、相关源码和 [`OPEN_QUESTIONS.md`](OPEN_QUESTIONS.md)，需要设备状态时实际查询 `/health`，不要凭本文猜。

## 1. 工作目录与任务边界

- 仓库：`/home/rockets/laya-industrial-bench`
- Python 环境：`.venv/bin/python`；涉及 OpenCV、串口、MQTT、PlatformIO 时优先使用它。
- 实体控制器：DFRobot EDGE101 / ESP32，静态地址 `192.168.2.2`；电脑工业网口 `192.168.2.1`。
- 真实线只使用四类传感器物料；水果和彩色方块仅用于基准或模拟演示。
- 修改前先确认是在做**纯软件测试、模拟闭环还是实机操作**。实机动作必须遵守第 3 节，不得把生产网关当测试入口。

## 2. 架构与代码入口

```text
语音/文本
  → SenseVoice ASR
  → bench_yard 规则归一化 / 受限领域拼音纠错
  → Laya 结构化决策
  → 确定性校验器（LLM 仅旁路，仍须校验）
  → loop_ui /dispatch
  → sort_mqtt 网关
  → MQTT
  → EDGE101（传送带 + 3 推杆 + IR + HuskyLens2）
```

| 文件 | 职责 |
|---|---|
| `bench_yard.py` | 仓库域解析、数量/仓号、ASR 变体与 `pypinyin` 白名单纠错、校验和基准 |
| `loop_ui.py` | `:8002` Web 控制台、ASR、数字孪生、下发与人工控制代理 |
| `sort_mqtt.py` | `:8123` 分拣网关、verified 需求、物理完成对账、故障锁存与超时 |
| `config/sort_gateway.json` | 生产网关配置；修改后需重启网关 |
| `edge101/src/main.cpp` | 实体执行器、MQTT、IR/FIFO、HuskyLens2、HTTP OTA |
| `edge101/include/config.h` | 引脚、网络、模型、物料名称映射、OTA 配置 |
| `edge101/lib/SortLogic/src/` | 可主机测试的纯 C++ 状态机与协议逻辑 |
| `edge101/tools/ota_upload.py` | 一键编译、网络上传、等待重启及就绪 |
| `docs/sort-mqtt.md` | MQTT 协议契约 |
| `OPEN_QUESTIONS.md` | 历史故障、已验证修复、实机经验和未决问题的详细记录 |

## 3. 真实硬件安全约束（最高优先级）

1. **电机暴走或人员处于危险时，先停设备，不继续调试。**软件停带无效时立即断开步进驱动器电源。
2. 停带可经 UI 代理：

   ```bash
   curl -X POST http://127.0.0.1:8002/api/belt \
     -H 'Content-Type: application/json' -d '{"action":"stop"}'
   ```

   需要同时清设备 FIFO 时，发送 conveyor `reset`；直接 MQTT 示例：

   ```bash
   mosquitto_pub -h 127.0.0.1 -t sort/line1/conveyor/cmd \
     -m '{"job_id":"manual-safety-reset","action":"reset"}'
   ```

3. **网关 `/health` 的 `queue=0`、`verified=[]` 只说明网关内存状态，不证明设备 `g_count/g_pendN` 已清空。**只有确认设备 reset ACK/串口状态或重新上电后的状态，才能声称设备 FIFO 已清。
4. 故障、实物位置不明或旧 FIFO 未确认清理前，不自动重试、不补推、不擅自起带。先人工清场并确认物料位置。
5. 不向生产网关注入假视觉、假 IR 或模拟 motion 来“验证”实机；单元/E2E 测试使用隔离 broker、临时目录或纯状态机实例。
6. OTA、USB 烧录和重启前必须确认无活动任务、带已停止；更新后连续读取健康状态，不能只信上传命令退出码。
7. 打开 `/dev/ttyACM0` 串口监视可能触发复位；不要在电机运行时随意打开串口。

## 4. 当前生产语义

### verified 下发

生产配置为 `dispatch_mode="verified"`、`vision_dispatch=false`：

- 语音指令登记物料需求并起带，**不盲推**。
- HuskyLens2 识别到匹配物料后才逐件 `divert qty=1 trigger=photo`。
- 不匹配或无指令物料直通带尾。
- `queued` 仅表示命令进入设备 FIFO，**不是推杆完成，也不是实物入仓**。
- 只有最终 `ok` ACK 或 motion `ready/done` 才能幂等推进 `pushed` 和物理完成状态。
- 网页区分“已核对”和“实推”；不得恢复定时器伪成功兜底。

### 两类超时不能混淆

| 场景 | 当前配置 | 动作 |
|---|---:|---|
| 尚未等到匹配视觉件 | `verified_timeout_s=90s` | 故障并 pause；没有已进入设备 FIFO 的在途件 |
| 相机已确认、命令已 queued，但无最终推完 | `verified_physical_timeout_s=15s` | 故障并 conveyor reset，停带且清设备 FIFO |

漏 IR 的软件超时只能防止旧命令被后续物料消耗，**不能让漏检件正常入仓**，也不能替代 IR 安装/灵敏度修复。

### 关键参数快照

- 带速：`0.0525 m/s`
- IR 到 1/2/3 号推杆距离：`[105,158,211] mm`
- 正常完成且空闲后：`10s` 自动停带
- HuskyLens2：用户指定 **模型 130**；不得擅自回退 129 或交换角度/温湿度名称
- `HL2_RAW_DUMP=0`；临时诊断后必须关闭

## 5. 物料白名单与语音注意事项

| 规范物料 | 常见叫法 |
|---|---|
| `angle_sensor` | 角度传感器、旋钮、旋转传感器 |
| `ultrasonic_sensor` | 超声波传感器、超声传感器 |
| `pir_sensor` | 人体红外、热释电、红外传感器 |
| `temp_humidity_sensor` | 温湿度、温度湿度传感器 |

- ASR 使用 SenseVoice；当前优先 `sensevoice-small-fp32`。领域同音纠错只在**现有物料别名的等长中文窗口内做精确拼音匹配**，不得对开放文本做无约束模糊替换。
- 规则纠错不会改写页面显示的 ASR 原始文本；语义测试通过不等于原始识别字全部正确。
- 多物料、多仓订单应为每组明确说仓号。当前规则中后续组省略仓号可能沿用上一条仓号，曾出现“所有组都进 1 号仓”；不要未经用户确认就改变继承语义。
- 2026-12-08 现场出现过口述热释电 3 件、最终动作仅 2 条，仍需用原始 ASR 文本和规则分组复现，不能声称数量识别已完全解决。

## 6. 固件构建、测试与 OTA

### 构建和纯逻辑测试（不驱动硬件）

```bash
cd /home/rockets/laya-industrial-bench
.venv/bin/python -m platformio run -e edge101 --project-dir edge101
edge101/tests/host/run_tests.sh
```

### 日常网络 OTA（不需要 USB）

在仓库根目录：

```bash
.venv/bin/python edge101/tools/ota_upload.py
```

脚本会构建固件并直接 POST 到 `http://192.168.2.2/ota`，不依赖设备反连电脑随机端口。详细协议和手工命令见 [`edge101/OTA.md`](edge101/OTA.md)。

OTA 验收必须同时看到：

1. 设备返回 `{"ok":true,"reboot":true}`；
2. 重启后 `GET http://192.168.2.2/` 返回 OTA ready；
3. `GET http://127.0.0.1:8123/health` 恢复 `broker_connected=true`，且没有非预期活动任务或故障；
4. 连续遥测 `conveyor=stopped`，不能只依据网页文字判断。

安全实现位于 `otaSafeStop()` / `handleOtaHttp()`：仅 stopped 且空闲时接受；开始写入前停止 conveyor 状态机、禁用 RMT、拉低 STEP、取消推杆并清 FIFO。使用 16MB `default_16MB.csv` 双应用槽。

**2026-12-08 实机验证：连续两次 HTTP OTA 上传、设备校验、切换应用槽、重启和接口恢复成功；上传大小 782560 字节。**这只证明 OTA 链路，不代表全部分拣物理问题已验收。

### USB 仅作首次烧录和故障恢复

```bash
cd /home/rockets/laya-industrial-bench/edge101
../.venv/bin/python -m platformio run -e edge101 -t upload --upload-port /dev/ttyACM0
```

USB-CDC 可能掉线；恢复后显式指定 `/dev/ttyACM0`，不要让烧录器自动选择 `/dev/ttyS*`。

## 7. 服务、端口与重载

| 服务/接口 | 地址或服务名 |
|---|---|
| Web 控制台 | `http://127.0.0.1:8002` / `laya-loop-ui` |
| 分拣网关 | `http://127.0.0.1:8123` / `laya-sort-gateway` |
| MQTT broker | `127.0.0.1:1883` / `laya-mqtt-broker` |
| Laya API | `:8000` / `laya-jev-api` |
| MJPEG | `:8125` / `laya-mjpeg` |
| Ollama | `:11434` / `ollama-serve` |

```bash
systemctl --user restart laya-sort-gateway
systemctl --user restart laya-loop-ui
systemctl --user status laya-mqtt-broker laya-sort-gateway laya-loop-ui
```

`laya-loop-ui` 不热重载：修改 `loop_ui.py`、`bench_yard.py` 或其内嵌页面后必须重启。只修改独立静态 HTML 文件时先确认它是否每次读盘，不要一概重启所有服务。

## 8. 测试纪律与最近验证快照

按改动范围执行，不用一个测试替代其他层：

```bash
.venv/bin/python tests/test_verified_physical.py
.venv/bin/python tests/test_sort_mqtt.py
.venv/bin/python bench_yard.py 1 text
edge101/tests/host/run_tests.sh
.venv/bin/python -m py_compile sort_mqtt.py loop_ui.py bench_yard.py \
  tests/test_verified_physical.py edge101/tools/ota_upload.py
git diff --check
```

2026-12-08 已实际运行：

- verified 物理状态机：`5/5`
- 模拟网关 E2E：`121/121`
- 固件主机测试：`209/209`
- 当轮仓库域文本回归：`51/51`
- OTA：两次真实网络更新成功，错误口令实测 HTTP 403

“模拟通过”“最终 ACK”“推杆 motion”“实物入仓”是不同验收层级，报告中必须分别表述。工具失败或无法实机验证时要明确写出，不得编造输出。

## 9. 尚未闭环的问题

1. **温湿度等薄/透光件漏 IR**：需现场调整传感器位置、高度、灵敏度、极性、接线或遮光，再做“相机→IR 新沿→推杆→入仓”单件验收。
2. **verified 新物理完成状态机**：模拟测试已过，仍需最终真实放料回归和实物对账。
3. **视觉间歇性错类**：模型 130 曾有持续错类窗口；受控单角度测试正确不能证明所有现场场景都正确。没有证据支持回退 129。
4. **密集件/叠件**：可能空推、串拨或同物料欠发；与位置式下发、件距和仓口占用检测有关，详见 `OPEN_QUESTIONS.md`。
5. **ASR 数量与仓号继承**：第 5 节列出的现场反馈仍需复现和修复。
6. **3 号仓偶发 ±3mm 等历史问题**：不要因软件测试通过而标记已解决。

## 10. 资源与 Git 纪律

- 本机约 8 核 / 15GB，避免额外浏览器和重负载并行任务。禁止 spawn 裸 headless Chromium；浏览器自动化使用内置 Playwright，结束即关闭。启动前检查现有 Chromium 进程。
- 临时文件放 `~/.hermes/cache/scratch`，不要写系统临时目录。
- 修改最小相关文件，不全仓格式化，不回滚用户改动。
- 提交前查看 `git diff` 和暂存清单。当前已知有用户/其他任务的本地改动：`deploy/README.md`、`sim_devices.py`、`LAYA_USER_QUESTIONS_TIMELINE.md`、`deploy/laya-sim-devices.service`；除非用户明确要求，不得混入提交。
- 推送后用远端哈希或 GitHub 读取结果验证，不把 `git push` 的本地成功提示当作唯一验收。

## 11. 文档索引

- 项目总览和快速开始：[`README.md`](README.md)
- Agent 通用上游规则：[`AGENTS.md`](AGENTS.md)
- 固件与接线：[`edge101/README.md`](edge101/README.md)、`edge101/docs/wiring.md`
- OTA：[`edge101/OTA.md`](edge101/OTA.md)
- ASR 部署：[`DEPLOY_SENSEVOICE.md`](DEPLOY_SENSEVOICE.md)
- MQTT 协议：[`docs/sort-mqtt.md`](docs/sort-mqtt.md)
- 详细故障与未决问题：[`OPEN_QUESTIONS.md`](OPEN_QUESTIONS.md)
