# Laya 工业决策回路（laya-industrial-bench）

在 [Laya](https://github.com/NandhaKishorM/laya)（非自回归 System 1 决策模型）之上构建并压测一条
**语音/文本工业决策回路**。本仓库 = 上游 Laya 引擎 + 本项目新增的回路、基准、教师与部署（下表已标注）。

Agent 开发、真机安全、测试、OTA 与运维入口：[`agent.md`](agent.md)。

## 架构

```
语音/文本 -> ASR(SenseVoice int8) -> 规则归一化 -> Laya 结构化决策(:8000)
          -> 确定性校验器 -> (LLM 旁路: 仅校验拒绝时) -> PLC 下发
```

物理执行侧 (分拣线): 语音/文本回路的 yard 域 actions → `sort_mqtt.py` MQTT 网关
(白名单校验 + 顺序执行 + 统计分发) → **3 分拣器 + 1 传送带** (MQTT,
协议契约 [`docs/sort-mqtt.md`](docs/sort-mqtt.md)); 视觉传感器
(`vision_input.py`, HSV 像素层识别; 或实体 HuskyLens 2) 发物料事件到同一网关,
网关按**语音指令路由**（指令需求台账, FIFO 与固件 divert 命令队列同序）下发;
无指令时回退 `config/material_map.json`（遗留 `vision_dispatch=True` 自动分拣）。
无硬件时 `sim_devices.py`
模拟器闭环; 实体硬件用 **EDGE 101 固件** (`edge101/`, 与模拟器行为等价,
对网关零改动; RMT 硬件脉冲 + 推杆前侧光门时序触发 (未接线走虚拟光门预测)
见 `edge101/README.md`)。实体控制器日常固件更新使用**以太网 HTTP OTA**，
无需 USB（首次烧录与故障恢复除外），见 [`edge101/OTA.md`](edge101/OTA.md)。
E2E 见 `tests/test_sort_mqtt.py`, 固件单测
`edge101/tests/host/run_tests.sh`。

三条设计原则（完整论证见 [`VOICE_DECISION_BENCH.md`](VOICE_DECISION_BENCH.md)）：

1. **实时路径不含 LLM**。规则层做确定性抽取（颜色/数量/否定，ms 级），Laya 做单次前向的结构化
   决策（~120 ms/提及，白名单选项），校验器做白名单 + 数量范围 + 交叉检查。
2. **LLM（qwen3.5:4b，Ollama :11434）仅旁路/分配**。只有校验器拒绝时，或料场域结构模糊的
   分配指令（`EXPAND`，需总量对账）才调用；输出必须过同一个
   校验器；LLM 不可用或输出不可信时，安全降级为 **暂停 + 人工确认**（PAUSE+HUMAN），绝不放行。
3. **LLM 的离线贡献**。新增领域时由离线教师（`teacher_*.py`）生成语料、交叉标注、审计规则层、
   产出 Laya 微调数据——全程离线，不进实时路径。

## 支持的领域

| 领域 | 输入例 | 输出 | 回路 |
|---|---|---|---|
| 水果 | "来两个红苹果和一把香蕉" | `[{action: red_apple, qty: 2}, {action: banana, qty: 1}]` | `bench_industrial.py` |
| 彩色方块 | "10个红色方块，5个绿色方块，7个黄色方块" | `[{color: red, qty: 10}, {color: green, qty: 5}, {color: yellow, qty: 7}]` | `bench_block.py` |
| 混合 | "两个红苹果和10个红色方块" | 两条规则层并行、各抽各的，动作合并 | `loop_ui.py` `mixed` 模式 |
| 料场分拣 | "给1号料场送两个角度传感器，3号料场送10个温湿度传感器" | `[{yard: 1, material: angle_sensor, qty: 2}, {yard: 3, material: temp_humidity_sensor, qty: 10}]` | `bench_yard.py` |
| 料场·分配 | "九十九个角度传感器平均分到三个仓库里去" | `[{yard:1,qty:33},{yard:2,qty:33},{yard:3,qty:33}]`（见下「分配指令」） | `bench_yard.py` |

领域可插拔：每条回路都是 `normalize()`（词表/正则）+ `laya_decide()` + `validate()` 三件套，
换词表即新领域。视觉侧另有 `bench_colorblock.py`：Laya 看不到像素，颜色块识别由像素层
HSV 阈值完成（mean 3.6 ms / p95 4.6 ms），Laya 只在下游做决策与交叉校验。

### 分配指令（料场域）

「把 N 个 X 平均/平分到 M 个仓库」这类指令分两层处理，**任何 LLM 输出都过校验器**：

1. **Tier-1 确定性展开**（毫秒级，无 LLM，路径 `FAST`）：规则层直接做除法，
   整除均分；除不尽时**余数给小号料场**（如 `100 个角度传感器 → 1号 34 / 2号 33 / 3号 33`）。
   目标解析：`M 个仓库`（M=1..3 → 前 M 号）或点名 `1号和3号`。
2. **Tier-2 LLM 展开**（路径 `EXPAND`）：结构模糊（未指明哪几个料场等）时，LLM 只判断
   **料场集合**；数量由规则层按「余数给小号料场」**确定性重算**（实测 4b 模型不遵守
   prompt 里的余数规则——LLM 的 qty 只当参考值）。校验器做 **总量对账（容差 0）**：
   展开总量必须精确等于指令里的 N，物料必须与规则层听到的物料一致；对不上即
   **PAUSE+HUMAN**，提案展示给人工。

### ASR 噪声容忍（料场域，SenseVoice 探针实测）

语音转写的常见噪声由**规则层**吸收，无需人工纠字：

| 噪声 | 例 | 处理 |
|---|---|---|
| 同音 仓→舱 | 「进三号**舱**」 | 料场标记后缀可选，「三号」是锚点 |
| 词内增字 温湿度→**温度湿度** | 「**温度湿度**传感器」 | 词表收变体（ASR 高频误识） |
| 同音/乱码 进→**接**/g | 「三个**接**二号仓库」「三个 **g** 二号仓库」 | 物料按位置归属料场，动词噪声不影响 |
| 倒序黏附裸 去/往 | 「另外3个超声波**去**3号」「三个超声波**往**2号」 | 正序分域 + 倒序黏附（物料尾与下一料场标记间只夹短运送动词 送/给/放/进/到/来/去/往 时归下一标记）；2026-11-20 动词表补裸 去/往（此前「去」被误归前一料场） |
| 对称后置数量 | 「角度传感器**五个**红外传感器**三个**」 | 相邻两项都带后置数量时各自归位（ASR 语序，数量在物料后） |
| 逗号丢失 | 「两个角度十个温湿度」 | 子句切分/抽取不依赖标点 |
| **无料场标记** | 「两个角度，十个温湿度」 | 不静默丢弃 → 报「料场未指定，不下发 (×N，需人工确认)」挂起；LLM 旁路救不了（幻觉防护只放行规则层听过的 (料场,物料)），**跳过旁路**不白等 |

即：**能算的不让 LLM 算, 算不了/说得模糊的才让 LLM 算, 且 LLM 永远过校验器。**
无数量的分配句（"把角度传感器平均分到仓库里"）不触发 LLM, 照旧 PAUSE+HUMAN 等人工。

旁路 prompt（`bench_yard.BYPASS_PROMPT`）内置 4 条 few-shot 示例，覆盖上述噪声结构
（同音动词 / **双物料双料场** / 双物料共享料场 / 否定句），只教格式不教取值（示例值与
待解析句无关且明示勿照抄）。实测：4b 在无示例 prompt 下探针集本身较稳（8 干净句 7/8，
唯一失败=规则层料场号识别错「…超声波去3号」被幻觉防护拦下, 安全回落 PAUSE+HUMAN——
2026-11-20 已修: 根因是规则层倒序黏附动词表缺裸 去/往, 补表后该句 FAST 直出）；示例的价值在于锚定噪声模式、防结构漂移——早期实验里缺「双物料各自
带不同料场」结构的示例集会让 4b 对该结构系统性混淆料场归属（A/B 同句 3 次: 0/3），
补上该结构示例后恢复 3/3。教训: few-shot 示例必须覆盖目标句结构, 不是加了就好。

### 超纲料场与部分下发（料场域）

只有 1/2/3 号在纲, 超纲的 4号/5号/七号… 由 规则层参与分域归属 + 校验器路由:

- **混合订单混入超纲项**（路径 `PARTIAL`, 橙色徽标）: 在纲项照发（按原话数量, 不重算）,
  超纲项挂起并附「超纲料场 N 号不下发 (物料 xN, 需人工确认)」。
  例: 「一号料场放三个角度传感器, 2号料场放4个超声波传感器, 5号料场放6个红外传感器」
  → 1号×3 + 2号×4 下发, 5号×6 挂起。页面「📤 下发分拣线」按钮对 PARTIAL 同样可用（只含在纲指令）;
- **传感器未说类型**（同走 PARTIAL 挂起通道）: 「一号库径三个传感器, 2号库径4个角度传感器,
  3号库径5个温湿度传感器」→ 2号×4 + 3号×5 照发, 1号×3 挂起「1号 物料未定, 不下发
  (x3, 需人工确认类型)」— 白名单 4 类传感器无法定夺, 规则层与 LLM 都不猜类型;
  纯未定单仍整条 PAUSE+HUMAN;
- **纯超纲单 / 分配指令目标含超纲**: 整条暂停 PAUSE+HUMAN — 分配句的数量是除出来的,
  目标集合少一个在纲项就会分多, 规则层不重算, 也不让 LLM 重算（Tier-1/Tier-2 均拒展开）;
- 归属保证: 超纲号占自己的域, 「5号放6个红外传感器」不会并入邻近 2号 域。

### 简单问答（料场页面, `local_qa.py`）

问句而非分拣指令时（路径 `QA`），纯规则层（零 LLM, 毫秒级）直答：

- **类别**: 时间/日期（"现在几点了"）、服务状态（"8002还在跑吗" → 本机 TCP 端口探测
  8002/8000/8123/11434）、资源占用（"CPU占用多少" → /proc/loadavg + meminfo + disk）、
  料场库存（"1号料场有多少件" → 最近一次分拣指令, loop_ui 每次 /run 后注入）、
  累计库存（"现在各个仓库分别有多少内容" / "仓库库存多少" → SQLite 出入库台账
  `yard_ledger`, 分拣下发自动记入, 入-出; 门 `_STOCK_RE` 各/分别/库存/总共, 空库答「暂无库存」）;
- **硬约束**: 答案 ≤ 30 字（超出截断）; 全程 3 s 超时预算（端口探测 0.4 s/个）,
  查不到/超时不编造——该句回落普通分拣路径（空订单 → PAUSE+HUMAN）;
- **防误抢**: 句中含物料词（角度/超声波/红外/温湿度/传感器）视为分拣指令, 不进问答。

**LLM 兜底层（默认关）**: 规则层认不出的长尾问句（组合/措辞差异）可交给 LLM 基于
**注入事实**（当前时间/服务端口实测/资源/料场白名单/最近分拣指令/仓库库存/
**分拣线运行态**——带子状态·故障·队列等待·逐件核对进度, 取自网关 :8123 `/health`
loopback 探测, 取不到时静默省略该行不影响其余事实）作答：
- **页面开关**: 输入行「☑ LLM 兜底」复选框（运行时切换, 无需重启服务, 状态存浏览器
  localStorage, 每次 /run 请求携带 `qa_llm`）; 或启动默认: `QA_LLM=1 python3 loop_ui.py`
  （模型跟随 `LLM_MODEL` (systemd drop-in 统一切换, 现 dsv4-qwen35:4b), `QA_LLM_MODEL` 可单独覆盖）; 请求未带 `qa_llm` 时以环境变量为准;
- 纪律: 只转述注入事实, 事实外答「不知道」; 答案只展示、QA 路径无 PLC 输出;
  超时(20s)/失败/空答案 → 回落分拣路径（PAUSE+HUMAN）; 页面徽标 `💬 简单回答 · LLM 兜底`。
  默认关的原因: 本机 4b 实测 10~16s/请求, 规则层能确定性回答的问题绝不绕道 LLM。

## 快速开始

```bash
# 1) 环境 + checkpoint（models/, gitignored, ~2.3 GB）
./setup_laya.sh

# 2) Laya 推理 API（Jev 兼容, :8000）与 LLM 旁路（:11434）
.venv/bin/python jev_api.py    # 或 systemctl --user start laya-jev-api
ollama serve                   # 或 systemctl --user start ollama-serve

# 3) Web 数字孪生控制台（:8002）— 置顶常开分拣线运行示意 (数字孪生:
#    模拟/真实数据源, 真实源在 HuskyLens 上方显示摄像头实时画面)、
#    3 推杆 + 传送带起/停手动控制按钮 (→ 网关 → 固件, 网页/真机同步)、
#    语音/文本指令、麦克风弹出授权 + 按住说话/录音识别 (唤醒词可选)、全链路 trace
.venv/bin/python loop_ui.py    # 或 systemctl --user start laya-loop-ui

# 4) 基准
.venv/bin/python bench_industrial.py 3       # 水果域, 语音全流程 (test_audio/tts_*.wav)
.venv/bin/python bench_industrial.py 3 text  # 水果域, 文本模式
.venv/bin/python bench_block.py 3            # 彩色方块域
.venv/bin/python bench_yard.py 3 text        # 料场分拣域 (1/2/3 号料场 × 4 传感器)
.venv/bin/python bench_oob.py                # 超纲验收 (PAUSE+HUMAN)

# 5) 分拣线闭环 (MQTT: 1 传送带 + 3 分拣器, 模拟设备)
.venv/bin/python broker_local.py             # 终端 1: MQTT broker (:1883)
.venv/bin/python sim_devices.py              # 终端 2: 模拟传送带 + 3 分拣器
.venv/bin/python sort_mqtt.py                # 终端 3: 分拣网关 (HTTP :8123, 统计分发)
.venv/bin/python vision_input.py --gen      # 可选: 视觉传感器 (合成帧, 摄像头 --camera N)
# Web 控制台 (loop_ui) 「📤 下发分拣线」按钮: Laya 分类结果 → 网关 → MQTT → 设备
# E2E 测试 (自包含, 不依赖上面进程): .venv/bin/python tests/test_sort_mqtt.py

# 6) 实体 EDGE101 日常固件更新（以太网 HTTP OTA，无需 USB）
.venv/bin/python edge101/tools/ota_upload.py
```

实体 EDGE101 使用 16MB `app0/app1` 双应用分区。OTA 仅接受**传送带停止、队列为空且推杆空闲**
的固件更新；错误口令拒绝写入，更新前强制停带并清空设备 FIFO。脚本会等待设备校验、重启
及 OTA 接口恢复。旧固件首次升级和设备故障恢复仍需 USB，完整说明见
[`edge101/OTA.md`](edge101/OTA.md)。

**开机自启**（本机已装好，`deploy/` 可在别的机器复现）：三个 systemd 用户服务
`ollama-serve` → `laya-jev-api` → `laya-loop-ui`（均 `Restart=on-failure`），
外加 XDG autostart 条目在桌面会话启动时等服务就绪（≤60 s）后自动开 Chromium 窗口。
安装与日志方法见 `deploy/*.service` 头部注释：

```bash
systemctl --user status ollama-serve laya-jev-api laya-loop-ui
journalctl --user -u laya-loop-ui -f
```

## 实测性能（8 核 CPU + iGPU；SenseVoice int8 常驻 + Laya CPU）

| 指标 | 数值 |
|---|---|
| ASR（SenseVoice small int8） | ~100–250 ms |
| Laya 决策（每提及一次 HTTP 请求） | mean ~115–134 ms |
| 水果域语音全流程 E2E | mean 334 ms / p95 488 ms，快路径 12/12 |
| 方块域 E2E（快路径） | ~230–360 ms |
| 混合域 E2E（warm） | ~200 ms |
| 料场域 E2E（text 5 轮） | mean ~243 ms / p95 ~832 ms（2026-11-13，含 Laya 终审） |
| 水果域留出集准确率 | base 89.2% → 微调 `laya-fruits-teacher` **100%**（裸词"苹果"漂移 35/50 → 50/50） |
| 方块域规则层交叉校验 | 95.9%（qwen4b 教师可信度 96.8%；修复盲区前 75.3%） |
| 超纲句 | 一律 PAUSE+HUMAN（安全降级，不产出动作） |
| 交互方式 | PTT（按住说话）对比 唤醒词+自动断句：每句省 ~1.2 s 句尾静音等待 + 唤醒词往返，实测响应快很多（论证见 `VOICE_DECISION_BENCH.md` §4「交互方式经验」） |

完整数据与结论：[`VOICE_DECISION_BENCH.md`](VOICE_DECISION_BENCH.md)、[`TEACHER_REPORT.md`](TEACHER_REPORT.md)、
[`BENCHMARKS.md`](BENCHMARKS.md)、[`DEPLOY_SENSEVOICE.md`](DEPLOY_SENSEVOICE.md)。

## 仓库结构

**本项目新增**：

| 路径 | 说明 |
|---|---|
| `bench_industrial.py` | 水果域工业回路基准（语音/文本；含 LLM 旁路与 PAUSE+HUMAN 安全降级） |
| `bench_block.py` | 彩色方块域回路（颜色×数量；简繁/同音/省略/后置数量/混水果） |
| `bench_yard.py` | 料场分拣域回路（1/2/3 号料场 × 4 传感器；料场号规则层决定+校验、物料 Laya 终审、倒序/同音/否定、超纲暂停、ASR 噪声容忍见上表、无料场挂起） |
| `bench_colorblock.py` | 颜色块像素层识别基准（HSV 阈值 + 可选 Laya 交叉校验；`--camera/--file`） |
| `bench_fruit.py` | 纯 Laya 水果描述分类（延迟分位 + 分类准确率） |
| `bench_pipeline.py` | LLM 意图整理 → Laya 终审 对比管线（`llm_json`/`http_post` 工具函数） |
| `bench_jev.py` / `bench_split.py` / `bench_oob.py` / `bench_voice.py` | API 基准 / 单请求多问 vs 拆分 A/B / 超纲验收 / 全语音管线 |
| `jev_api.py` | Jev 兼容 HTTP API（`:8000`，`POST /v1/systemone`；模型含 `jev-fruits` 微调模型） |
| `loop_ui.py` | Web 数字孪生控制台（`:8002`）：置顶常开分拣线运行示意（数字孪生: 模拟/真实数据源, 真实源在 HuskyLens 上方显示摄像头实时画面, `/cam/stream` 代理 :8125 MJPEG, **3 推杆 + 传送带起/停手动控制按钮** 走 `/api/{push,belt}` 代理网关→固件、网页/真机同步、手动 jog 不误触发 IR T0/相机）、领域切换（水果/方块/混合/仓库分拣）、预设、麦克风弹出菜单授权+按住说话/录音识别（唤醒词可选开关）、全链路 trace；两段式语音（`/asr` 先出识别文字, `/run` 复用不重复识别, 失败回落单发）；纯转发不载模型 |
| `teacher_offline.py` | 水果域离线教师：qwen4b 造语料 + 交叉标注 + Laya 微调 |
| `teacher_blocks.py` | 方块域离线教师：生成 + 交叉标注 + 规则层审计 → `teacher/blocks_corpus.jsonl` |
| `teacher/` | 语料与训练/评测数据（jsonl） |
| `models/` | checkpoint 与微调模型（`laya-fruits-teacher` 等，gitignored） |
| `test_audio/` | 基准用 TTS 音频与录音 |
| `deploy/` | 开机自启：systemd 用户服务 ×3 + 浏览器 autostart |
| `scripts/open_loop_ui.sh` | 开机时等服务就绪后开浏览器 |
| `VOICE_DECISION_BENCH.md` / `TEACHER_REPORT.md` / `DEPLOY_SENSEVOICE.md` | 链路设计报告 / 教师报告 / 部署记录 |
| `sort_mqtt.py` | MQTT 分拣网关: 入站 (loop_ui /dispatch · SCADA `sort/inbound/command` · 视觉 `sort/inbound/vision`) → 白名单校验 → 顺序执行 → 统计分发 (JSONL 台账 + `sort/stats/summary`); 命令超时重试 → 故障锁存 → 人工清除; HTTP :8123 (`/health` `/stats` `/motion` `/dispatch` `/fault/clear`) |
| `yard_ledger.py` | 料场出入库台账 (SQLite, `data/yard_ledger.db`): 分拣下发自动记入, 页面手动记出, 库存=入-出; `record_in/record_out/stock/recent` |
| `sim_devices.py` | 设备模拟器: 传送带 + 3 分拣器状态机 (按件计时, 真实时序), 2Hz 遥测, 故障注入 (`--fault-rate` `--no-ack`), 光门模式 (`--photo-wait/--photo-timeout/--photo-dead-sorter`), 运动事件带逐件件号 item/of (`sort/line1/motion`, 与固件契约一致); 真实 PLC 接入时的行为参照 |
| `broker_local.py` | 本地 MQTT broker (amqtt, 纯 Python, :1883); 生产建议 mosquitto (topic 约定不变) |
| `vision_input.py` | 视觉传感器接入: 帧 (合成/图片/`--camera N`) → HSV 像素层识别 4 色方块 (ms 级) → 发 `sort/inbound/vision`; 外部带模型传感器可直发同 topic 跳过本模块 |
| `edge101/` | **物理控制器固件** (EDGE 101 / DFR1283, ESP32): 板载 RJ45 + HuskyLens 2 (UART) + 步进 (MKS SERVO42C 闭环, RMT 硬件脉冲, EN 走 MCP23017) + PCA9685 I2C 3 舵机 + 3 路光门 (推杆推出时序触发, MCP23017 PB0/1/2; 未接线时虚拟光门按带面位置预测); 与 sim_devices 行为等价, 直接实现 `docs/sort-mqtt.md`; 主机单测 `tests/host/run_tests.sh` (209 项), 接线 `docs/wiring.md`, 构建/首次 USB 烧录见 `edge101/README.md`; 日常以太网 HTTP OTA 用 `tools/ota_upload.py`，说明见 `OTA.md` |
| `config/sort_gateway.json` / `config/material_map.json` | 网关配置 / 物料→分拣器映射 (**占位, 内容为测试用**, 待现场确认, 见 `OPEN_QUESTIONS.md`) |
| `tests/test_sort_mqtt.py` | 分拣网关 E2E 77 项 (进程内 broker + 模拟设备 + 网关): 下发/故障恢复/视觉/指令路由 (按指令需求优先于映射表)/SCADA/白名单/统计/divert 时序回归/光门触发 (trigger=photo + 坐标透传)/运动事件时间线 (sort/line1/motion + GET /motion + pos_mm 透传) |
| `docs/sort-mqtt.md` | MQTT 分拣协议契约 (命令/应答/遥测 topic, 状态机, 白名单, 安全降级, PLC 接入清单) |
| `edge101/docs/gate_layout_anim.svg` | 分拣线运行示意（俯视 · 动画版 · 数字孪生双模式 · 网页可手动控制）：3 路推杆 + 相机在带首（光门/料道视觉已精简, 仓库标识用「仓 N · IR→推杆=dN」）；内嵌 rAF 循环双模式 — 离线=循环演示（带速 1.0 m/s、时间 2:1 放慢、推杆 400ms、每轮随机 3 种物料），在线=按网关 `sort/line1/motion` 时间线实时还原（事件带 `src` 来源 + 逐件件号, 页面可按 模拟/真实 数据源过滤；任务下发后逐件回放 带首→相机→光门→拨入 全旅程；模拟源无指令时环境供血: 随机物料直通 (过光门不推, 带尾离场), 收到指令才拨入指定仓库, 不 /dispatch 不记台账）；物品 9 种内嵌矢量物料图标（4 传感器 + 旧 5 兼容 sim 供血）+ 任务/供血料道标签（`__gla.setJob`/`__gla.setSrc` 注入）；`loop_ui` 光门折叠区优先加载此版, 缺失回落静态版 `gate_layout.svg` |
| `OPEN_QUESTIONS.md` | 未决问题清单 (物料映射/水果视觉/防重复/PLC 细节…), 待讨论 |

**上游 Laya 引擎**（原样保留，文档见 [`LOCAL_SETUP.md`](LOCAL_SETUP.md)）：
`laya/`（Python 包）、`sdk/`、`docs/`、`research/`、`benchmarks/`、`notebooks/`、
`laya-dotnet/` `laya-java/` `laya-ts/`、`tests/`、`verify/`、`docker/`。

## 仓库台账（SQLite 出入库统计）

统计「放入了各仓库多少内容」：

- **入库（自动）**：分拣回路每次产生可执行下发（FAST / EXPAND / PARTIAL）时，
  按每条 action 记一行入 `data/yard_ledger.db`（`moves` 表）；PAUSE / QA / 空订单无动作不记账；
  超纲挂起项（PARTIAL 的 oob）不下发、不记账。
- **出库（手动）**：页面「📦 仓库台账」面板内的出库表单
  （`POST /ledger/out`，料场 1-3 + 4 传感器白名单 + 数量 1~999，越界 422）。
- **库存**：按 料场×物料 维度 累计入 − 累计出；`GET /ledger` 返回库存 + 最近 20 笔流水。
- **页面**：「📦 仓库台账」按钮展开面板——三料场库存卡（净件数 + 物料明细）+ 最近流水
  （入=绿/出=橙 + 路径标记）+ 出库表单；面板开着时每次成功下发自动刷新。
  负库存如实显示（出大于入，提示人工核对）。
- **常驻库存**：仓库信息（三料场卡）上方常驻一行卡片
  （`GET /stock`，每仓一个卡: 净件数 + 物料明细, 与「仓库信息」同风格, 外加总库存卡），
  页面加载即显示、每次运行后刷新, 不用点台账面板就能看到库存；
  台账面板仍是全量明细（流水 + 出库表单 + 清空）。
- 台账是统计旁路：记账失败只打日志，绝不影响分拣下发主路径。
- **问答联动**：「现在各个仓库分别有多少内容」等累计库存问句由规则层（`local_qa`）
  读本台账毫秒级直答（QA 路径）；LLM 兜底开启时，当前库存也作为注入事实的一部分。
- **清空**：页面面板内「🗑 清空台账」按钮（二次确认, `POST /ledger/reset`）,
  或命令行（服务运行中均可, 无需停止）:
  `python3 -c "import sqlite3; c=sqlite3.connect('data/yard_ledger.db'); c.execute('DELETE FROM moves'); c.commit(); c.execute('VACUUM')"`
  两者都等价于重建空库；删文件方式（`rm data/yard_ledger.db`）必须先停服务再重启, 不推荐。

## 分拣线运行示意（动画版 · 数字孪生双模式 · 网页可手动控制）

`edge101/docs/gate_layout_anim.svg`（静态参考版 `gate_layout.svg` 仍在）：

- **布局**：俯视 3 路分拣器，相机在带首；推杆在推料点，物料过红外 T0 后按带速外推
  到仓、到点瞬停推杆拨入。**视觉已精简 (2026-11-11)**：光门 ×3（虚线光束/传感器方块/
  到仓停推区标注）与 45° 料道线/箭头/「N号料道」标注已从网页移除（仓库标识改由
  尺寸线区「仓 N · IR→推杆=dN」提供）；传送带两端滚轮辐条随带面线速度旋转。
  触发逻辑（光门落沿 / beltT 时间轴 / 全旅程回放）内部不变。
- **网页手动控制（2026-11-11）**：`loop_ui` 提供 **3 推杆 + 传送带起/停** 按钮，走
  `/api/{push,belt}` 代理网关 `:8123` → 固件。手动推杆 = 固件按仓独立 jog 状态机
  （纯伺服展开→收回, 不碰带子/队列, 3 推杆可同时动）, 手动 jog 单独行程定时器
  （展开 400ms + 收回 600ms ≈ 1.0s, 真机自动推杆仍 600/900）。`/twin` motion 事件
  带 `job_id="manual"` 标记 → 网页**只动画推杆**（不亮 IR T0 / 不建 journey /
  不显相机识别 / 不点光门）, 真分拣 (job≠manual, via=ir_due) 行为不变。
- **双模式**（同一 SVG 内嵌脚本，按 `window.__gla` 钩子切换）：
  - **循环演示**（默认/离线）：rAF 循环按固件口径取真实值再整体 2:1 放慢：
    带速 1.0 m/s（1px≈3.3mm）、光门落沿（物品前沿触光束）→ 推杆 400ms 伸出 →
    物品中心到达推料点（D = 带速 × 500ms 对到）→ 45° 滑入料道（料道高亮）；
    相机扇形在物品过相机 0.5s 内闪烁；底部状态行随最近事件滚动；循环播放（周期 ≈14.2s）。
  - **数字孪生同步**（网关在线）：页面轮询 `GET /twin`（`loop_ui` 代理解析网关
    `:8123` 的 `/health`+`/motion`+`/stats`+`/vision`）→ `__gla.setTwin()` 切实时模式：
    每分拣器按 `sort/line1/motion` 时间线最近事件还原状态
    （armed=推杆推出中 450ms / busy=蓄能+推出拨入 ≈900ms / fault=光门红告警 /
    ready=静止）；状态行显示最后事件 + 时间。
    **真实场景按"实际看到的"显示**：网关 `GET /vision` 记账 HuskyLens 2 实际看到的
    视觉识别事件（白名单+置信度校验通过才记，未知/低置信不记——不显示误检；
    记账在故障/队列检查之前，故障锁存不改变相机看到的事实）→ 真实源下相机识别
    标签（`物料 → 去向 · 置信度%`）与对应道物品物料都按**实际识别**显示，优先于
    页面下发清单里的期望物料（下发清单与实际识别并存时按道合并）。
    **实际看到的就上带**：视觉识别事件驱动物品出现——物品在相机处（HuskyLens 2
    视场）现身并随带面走；真实推杆事件（armed/busy）到达时该道转任务模式，到推
    料点停带拨入料道；若始终没有推杆事件（这件没被拨出），物品直通到带尾离场
    ——看到什么出什么，不虚构上游行程也不虚构拨出。
    **动画物理（与固件 `BeltHold` 同口径）**：任一旅程处于 armed/busy（推杆推入中）
    即全带停止——SVG 用「带面时间轴 beltT」（只在带子实际转时累加），物品位置/带纹/
    轮辐全由 beltT 导出 → 推料时三者同步冻结、恢复不跳帧、物品永远贴带面走（无相对
    滑动/加速感）；任务物品匀速走到推料点才停带，推杆行程 450ms + 滑入 900ms，
    推完带子自动恢复。真实源另按网关 `/health` 的 `conveyor` 字段还原带子实际态。
  - **带健康监测（固件 `BeltWatch`，异常报 fault）**：带速估计 + 皮带打滑/卡滞检测。
    全部行程换算到「带面时间」（只在带子实际转时累加，推料停带窗口不计，与 BeltHold
    同口径）：① 视觉锚点偏差——HL2 检测 (p0,t0) 预测物品过各光门时刻，实际过门偏差采样；
    ② 门门区间——同件物品过相邻光门的带面时间差 → 实测带速。实测慢于指令 20%+ 持续
    3 样本 → **打滑**；物品过门后带面时间超 3× 期望仍未到下一门（该件未被拨出）→
    **卡滞**。触发即锁存 conveyor `fault`（需人工 reset）+ motion 事件
    （`via: belt-slip|belt-jam`）+ 遥测 `note` 带原因（如 `belt slip: measured 0.78 vs
    commanded 1.00 m/s`）→ 网关锁存故障（拒绝新批次，页头 ⚠ 横幅 + 状态芯片「⚠ 带故障」），
    `POST /fault/clear` 清除时网关尽力向设备下发 reset。依赖**物理光门**（虚拟光门
    模式无物理沿，不采样，避免模型自证恒真）。纯逻辑在 `lib/SortLogic/src/BeltWatch.h`
    （主机单测 16 项：正常/打滑/卡滞/拨出免期望/停带窗口不计/带停滞留/陈旧锚点丢弃/
    锁存+clear/变速）；sim `--belt-fault slip|jam` 镜像故障上报链路（E2E 第 11 节）。
  离线（网关不可达）：模拟源回落本地循环演示；**真实源不播虚拟演示**（孪生视图
    冻结: 带停、不上虚拟物品，状态行「数字孪生离线 · 真实源: 无虚拟演示, 等设备栈
    恢复」）——真实源画面里不出现没发生的事。页头状态条 `#gla-mode` 显示当前模式。
- **数据源选项（模拟/真实）**：光门区右上角 `#gla-src` 下拉，记忆到 localStorage。
  运动事件带来源标记（`sim_devices` 发 `src:"sim"`，物理设备/网关默认 `src:"device"`），
  页面按所选数据源**过滤** `/twin` 事件——「模拟」只看本地孪生模拟器的时间线
  （开环境供血、全旅程回放），「真实」只看物理设备事件（**事件驱动**：切过来即清空
  带面一切物品, 只有真实事件才让物品出现——armed 事件→物品出现在光门处,
  busy 事件（含旧固件 `via:immediate` 只发 busy 的情况）→物品直接出现在**推料点**
  随推杆动作, 不虚构上游行程；无事件时只有皮带按实际带态转动, 不出现任何物品）。
  局域网内真机与 sim 同时挂 broker 时, 该选项可分开呈现两路事件, 互不串线。
- **语音指令自动驱动**：`/run` 出可执行下发（FAST/EXPAND/PARTIAL）后, 页面**自动**
  `POST /dispatch` 到网关（不再手点「📤 下发分拣线」按钮, 该按钮保留作手动重下发）,
  动画随即演示该指令的对应操作；下发同时经 `__gla.setJob()` 把任务物料注入 SVG。
- **物料图标**：每路 1 件物品 9 个内嵌矢量变体（4 传感器: 角度圆弧 / 超声波换能器+声波 /
  人体红外人形+热波 / 温湿度温度计+水滴, 加旧 5 兼容 sim 供血; 内嵌不挂外链, SVG 离线可开）；
  armed/busy 时切到本任务物料并显示料道标签（如「角度传感器 × 2」, 颜色与物料一致）,
  ready/fault 隐藏。循环演示模式固定展示 4 种传感器形态。
- **全旅程回放（模拟数据源）**：任务下发后不止还原推杆状态, 而是逐件回放
  「物品从带首出现 → 缓行过 HuskyLens 2 → 光门落沿触发推杆 → 拨入料道」的
  完整动作序列：每分拣器一个 `journey` 状态机（travel→armed→busy→wait）,
  行走时长按固件口径 `TRAV=(光门−带首)/1.0m/s`（分拣器 1≈2.6s / 2≈4.4s /
  3≈6.3s, 与数字孪生 303px/m 等比）；多件任务按件连续回放（件间 0.7s 等
  下一件），传送带在回放期间保持运行；boot 时记事件基线, 只回放启动后的新
  事件, 避免重放旧事件。
- **逐件件号（item/of）**：规则层「三个香蕉进一号仓库」展开为 **3 条 qty=1
  动作**（不合并）——与物理一致：每件 = 一次光门落沿 + 一次推杆扫掠。固件
  `Sorter::stepOne` 逐件执行, 运动事件带件号（`busy`=正在处理的第几件,
  `next/done`=刚完成的那件, 件数即 job 的 qty）；sim 镜像同口径（photo 模式
  逐件：等光门→拨出→回 armed 等下一件, 全部完成才 ok）。指令层仍按
  料场+物料 合并为一条 PLC 命令（qty=N）——同 job_id 连发多条命令会被设备
  busy-ack 折叠, 合并才物理正确；页面事件行显示「第 k/N 件」, 动画逐件还原。
  详见 `docs/sort-mqtt.md`（motion 事件契约）。
- **环境供血（模拟数据源, 无指令时）**：选择「模拟」数据源后, 传送带持续
  运行, 孪生画面**不用发指令也能动**——每 2.5s~4s 从带首放一件随机物料
  (全量 8 种), 走**直通**路线: 缓行过 HuskyLens 2（相机扇形闪烁 + 识别中）
  → 依次经过三路光门（光门亮灯, 推杆**全程不动作**）→ 不截留任何仓库 →
  到带尾「下游·出口」淡出离场。**收到指令后**, 对应物料才按视觉识别结果
  在指定仓库拨入（任务物品在光门处截断直通, 推杆动作）; 任务期间其余道的
  直通物料继续行走。纯客户端时间线: 不 `/dispatch`、不进网关、不记台账;
  选「真实」数据源时不启用（不在物理设备事件上虚构物品）。
  供电间隔 1.5~5.5s 随机（带面件距不均匀）；物品过 HuskyLens 2 视场时**相机处显示
  识别内容**（物料名 + 去向, `gla-visiong`）；过光门时光门虚线随物品亮（带面时间窗
  门前 200ms→门后 900ms, 掉帧不丢; **多物品在带时按"任一物品在过门窗内即亮" OR 聚合**
  — 后出现的上游物品不会抹除先过门物品的亮灯, 且推料中的门保持点亮、故障门红色告警）；直通物品**不停在推料点**（推杆绝不动作）,
  任务物品才在推料点停带拨入。
- **采样节奏**：在线时按数据源轮询 — 模拟源 250ms（sim 的 armed 窗口仅 350ms,
  轮询必须更密才不漏首件全旅程; 漏掉时 busy 兜底把物品直接放推料点, 物理仍正确）,
  真实源 600ms, 离线 1500ms。`ts:""` 的事件（真机未实现时间戳时）不驱动时间线动画。
- **尊重偏好**：`prefers-reduced-motion: reduce` 时停止动画，静态布局与文案有效。
- **双合法**：同一文件既要是合法 XML（独立打开），也要能 HTML 内联进 `loop_ui`
  折叠区——因此内嵌脚本不用 CDATA、不写裸 `<`（比较一律反向 `x>=t`）、
  不写 `&`（逻辑与用嵌套 if）、注释内不出现 `--`。
- **验证链**：`xml.etree.ElementTree` 解析 → 提取脚本 `node --check` →
  行为桩（`tests/gate_anim_dom_test.js`：DOM 打桩驱动内嵌脚本, 逐事件断言
  带首全旅程/推时停带/beltT 冻结/推料点 busy 兜底/第 2 件带首装料/切真实源清带/
  无指令推杆绝不动作/相机识别/光门随物品亮/多物品光门 OR 聚合（后物品不抹除先过门
  亮灯, 对旧实现可复现失败））
  → 真浏览器 CDP 采样 DOM 确认动画在动（离线循环 + 在线孪生两态 + 真实下发全链路）。
- **注意**：若局域网真机（edge101）与 sim 同时连在同一 broker, 同一 job 会出两条
  运动时间线（真机虚拟光门无视觉锚点时回退 `via:immediate`, 紧凑 JSON）——动画取
  每分拣器最近事件, 状态不受影响, 但 busy 窗口可能双重表现。
- 固件时序若调整（另一工作线），按本节口径同步更新本 SVG 的常量（`V/G/P/DT/TPU/CHV/CHL`）。

## 新增一个领域（LLM 离线贡献流程）

1. 照 `bench_block.py` 抄三件套：`normalize()`（新词表/正则）+ `laya_decide()`（白名单选项）
   + `validate()`（范围/交叉检查）；
2. 照 `teacher_blocks.py` 跑离线教师：qwen4b 生成口语新句（含 ASR 噪声、混入、否定）→ 逐句交叉
   标注 → 与规则层对拍，mismatch 报告直接定位正则盲区；
3. 语料存 `teacher/*.jsonl`；精确度不够时按 `teacher_offline.py` 的路子微调 Laya
   （base 89.2% → 100% 的做法）。

## 上游 Laya

决策引擎本身（模型、安装、SDK/API 参考、51 语言基准、微调教程）属于上游项目，本 README 不复述，
直接看仓库 <https://github.com/NandhaKishorM/laya> 与其文档站
<https://nandhakishorm.github.io/laya/>。本项目对引擎的全部用法是：
`Router().predict(state, questions)` 单次前向回答全部问题，由 `jev_api.py` 包成
Jev 兼容 HTTP API 供回路调用。

## License

Apache 2.0（沿用上游 Laya 许可；上游由 Convai Innovations 开发）。
