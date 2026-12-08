// EDGE 101 (DFR1283, ESP32 原版) PCB 分拣执行器 — 新方案 (2026-11-10)
//
// 架构定案: 网关 = 指令源 (物料,仓,数量), ESP32 = 执行器 (只做物理动作, 不选仓).
//   PC 语音 -> laya 决策模型 -> (物料,仓,数量) -> loop_ui -> 网关 /dispatch
//          -> MQTT sort/sorter{n}/cmd (divert) -> 本执行器.
//   逐件执行: 单点红外 (IR, GPIO34)=T0 -> 带速外推预测到目标仓推杆时刻
//          -> 到点瞬停 -> 推杆展开 (-80°, hold=0) -> 收回 (270°) -> 恢复带.
//   HuskyLens 2 (I2C) 识别物料, 发 sort/inbound/vision 喂数字孪生"真实侧"
//          (不选仓; 与命令物料的对照由网关/网页做).
//   原子指令 (串口, 各自独立可单独下发): belt stop / belt start <mps> /
//          belt resume / push <n>; 诊断与在线调参 ir/irset/spset/hold/confmin.
//
// 引脚/网络/参数全部在 include/config.h. 纯逻辑 (Conveyor/BeltHold/Track/Proto)
// 在 lib/SortLogic (主机可单测). HuskyLens I2C 用 DFRobot 官方库 lib/HuskylensV2.
#include <Arduino.h>
#include <Wire.h>
#include <ETH.h>
#include <WiFi.h>
#include <NetworkClient.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <NetworkServer.h>
#include <Update.h>
#include <nvs.h>
#include <esp_netif.h>
#include "driver/rmt_tx.h"
#include "driver/rmt_encoder.h"
#include "driver/rmt_common.h"

#include "config.h"
#include "Conveyor.h"
#include "BeltHold.h"
#include "Track.h"
#include "Proto.h"
#include "McpEn.h"
#if HL_I2C_ON
#include "DFRobot_HuskylensV2.h"
#endif

// ================= 全局 =================
static sort::Conveyor conv;
static sort::BeltHold beltHold;   // 推料期间停带 (扫掠中 hold, 结束自动恢复)
static sort::Track track;         // 带面位置跟踪 (保留; 本方案触发源为 IR)

// 步进 EN (MCP23017 PA0; 未接线时浮空=使能, 此处保留探活, 无害).
// TwoWire 实现 I2cReg 传输.
struct WireMcpBus : public sort::I2cReg {
    bool alive() override {
        Wire.beginTransmission(sort::McpEn::kAddr);
        Wire.write(sort::McpEn::kIodirA);
        Wire.write(0x00);
        return Wire.endTransmission() == 0;
    }
    void writeReg(uint8_t reg, uint8_t val) override {
        Wire.beginTransmission(sort::McpEn::kAddr);
        Wire.write(reg); Wire.write(val);
        Wire.endTransmission();
    }
    uint8_t readReg(uint8_t reg) override {
        Wire.beginTransmission(sort::McpEn::kAddr);
        Wire.write(reg);
        if (Wire.endTransmission(false) != 0 ||
            Wire.requestFrom(sort::McpEn::kAddr, 1) < 1)
            return 0xFF;
        return (uint8_t)Wire.read();
    }
};
static WireMcpBus mcpBus;
static sort::McpEn mcpEn;

static NetworkClient ethClient;
static PubSubClient mqtt(ethClient);
static NetworkServer otaHttpServer(OTA_PORT);
static volatile bool ethUp = false;
static bool netifReady = false;
static esp_netif_t* findEthNetif();

// ================= 网关指令 (物料,仓,数量): 队列 + 皮带位置 P 到仓 =================
// 连续物料 (件间距 <~50mm): 旧"单指令+wall-clock 外推"会吞掉后续件的 IR 沿.
// 现改: 每件过 IR 时绑到"队列下一件"(FIFO), 按皮带累计位移 P (=steps/SPM, RMT 硬件
// 累计, 停带时冻结) 预测到仓点 p_mm = P(T0)+d_bin. 停带时长被 P 天然吸收 -> 不累积
// 误差. pend 按 p_mm 升序瞬停推 (3->1 跳仓等非单调序列也正确: 每件到仓时恰在其仓).
struct QItem {            // 待过 IR 的件 (网关下发, FIFO; 每 IR 沿消费一条)
    int bin;              // 目标仓 1..3
    bool last;            // 该 job 的最后一件 (推完 ack ok)
    char job[24];
    char mat[16];
};
static const int MAX_Q = 24;
static QItem g_items[MAX_Q];
static int g_head = 0, g_count = 0;

struct Pend {             // 已过 IR, 待按皮带 P 到仓 (按 p_mm 升序处理)
    double p_mm;          // 到仓时的皮带累计位置 (mm) = P(T0)+d_bin
    int bin;
    bool last;
    char job[24];
    char mat[16];
};
static Pend g_pend[MAX_Q];
static int g_pendN = 0;

static uint32_t g_prog_ms = 0;            // 最近进展 (IR 沿/推件) 时刻, 无进展提示用
static uint32_t IR_WAIT_TIMEOUT_MS = 15000;

// 在线可调参数 (默认取 config.h, 可被串口命令改).
static double  g_ir_d1_mm   = IR_DIST1_MM;    // IR -> 1号仓推杆
static double  g_ir_spacing = IR_SPACING_MM;  // 推杆间距
static bool    g_ir_low     = IR_ACTIVE_LOW;  // 接近=低电平 (默认 NPN)
static uint32_t g_hold_ms   = 0;             // hold=0 定案 (在线 hold 可调)
static double  g_confmin    = HL_CONFMIN;    // HuskyLens 置信度门槛
// 各仓到 IR 触点的实际距离 (标定定案; 2026-11-20 用户尺量: 等距 53/53mm).
// 带速已标定=准(52.49mm/s, 过冲系数1.000), 故落点=精确等于 d.
// 下标=仓号(1/2/3), [0] 占位. 取代原等间距 d1+(bin-1)*spacing.
// 2026-11-20 起运行时可调: MQTT sort/line1/config/cmd set_bin_dist / 串口 binset
// -> RAM + NVS 持久化, 启动时从 NVS 加载 (无记录回退 config.h). 免编译/烧录改仓距.
static double  g_bin_dist_mm[4] = { 0.0, BIN_DIST_MM_1, BIN_DIST_MM_2, BIN_DIST_MM_3 };
static bool    g_bindist_custom = false;     // 启动值来源 (banner 报告; true=NVS/运行时, false=config.h 默认)

// ---- bin_dist NVS 持久化 (namespace "sortcfg", 裸 C API) ----
// 注意: 本 framework 的 nvs.h 是裁剪版 (仅 blob/open/commit/erase), 无
// nvs_set_float — 三个值打包成一个 12 字节 blob 原子写入.
struct BinDistNvs { float d1, d2, d3; };

static void binDistPersist() {
    nvs_handle_t h;
    if (nvs_open("sortcfg", NVS_READWRITE, &h) != ESP_OK) {
        Serial.println("[cfg] NVS 打开失败 (bin_dist 未持久化)");
        return;
    }
    BinDistNvs v{ (float)g_bin_dist_mm[1], (float)g_bin_dist_mm[2], (float)g_bin_dist_mm[3] };
    esp_err_t e = nvs_set_blob(h, "bd", &v, sizeof(v));
    if (e == ESP_OK) e = nvs_commit(h);
    nvs_close(h);
    if (e != ESP_OK)
        Serial.printf("[cfg] NVS 写入失败 err=%d (bin_dist 未持久化)\n", e);
}
// 运行时改仓距 (MQTT/串口共用): 校验 -> 写 RAM -> 落 NVS. 返回 true=成功.
static bool binDistSet(double d1, double d2, double d3, std::string& err) {
    err = sort::binDistValidate(d1, d2, d3);
    if (!err.empty()) return false;
    g_bin_dist_mm[1] = d1; g_bin_dist_mm[2] = d2; g_bin_dist_mm[3] = d3;
    g_bindist_custom = true;   // 已脱离 config.h 默认值
    binDistPersist();
    return true;
}
// 启动加载: NVS 有合法值则用 (掉电保持; 固件重烧不擦 NVS 分区, 故
// 重烧后仍沿用上次运行时值), 否则回退 config.h 默认.
static void binDistLoad() {
    nvs_handle_t h;
    if (nvs_open("sortcfg", NVS_READONLY, &h) != ESP_OK) return;   // 无命名空间 = 用默认
    BinDistNvs v{};
    size_t len = sizeof(v);
    esp_err_t e = nvs_get_blob(h, "bd", &v, &len);
    nvs_close(h);
    if (e == ESP_OK && sort::binDistValidate(v.d1, v.d2, v.d3).empty()) {
        g_bin_dist_mm[1] = v.d1; g_bin_dist_mm[2] = v.d2; g_bin_dist_mm[3] = v.d3;
        g_bindist_custom = true;
        Serial.printf("[cfg] NVS bin_dist 载入: %.0f/%.0f/%.0fmm\n", v.d1, v.d2, v.d3);
    }
}

// 红外 (GPIO34, 位置基准 T0).
static uint32_t g_ir_count = 0;              // 累计过 IR 物品数 (遥测/顺序对账)
static bool     g_ir_prev  = false;          // 上一拍"物品在 IR" 状态 (沿判)

// 执行中的推件 (P 到仓: 停带->展开->hold->收回->恢复). job/mat/last 随推件带走,
// 推完据此 ack + motion.
struct Push {
    bool active = false;      // 正在执行 (停带 + 推杆行程)
    int  bin   = 0;
    int  phase = 0;           // 0=展开行程 1=hold 2=收回行程
    uint32_t phase_at = 0;
    bool last = false;
    char job[24];
    char mat[16];
};
static Push push;
static int g_push_seq = 0;    // 推件序号 (motion 事件 item 号)

// 手动推杆 jog (网页按钮 / MQTT "push"): 纯伺服 展开->收回, 不控带子/不动队列.
// 非阻塞状态机 (jogTick 每 loop 推进一步), motion busy/ready 供数字孪生同步.
struct Jog {
    bool active = false;
    int  seq   = 0;           // 该推杆运动序号 (motion 事件 item 号)
    int  phase = 0;           // 0=展开行程 2=收回行程
    uint32_t phase_at = 0;
};
static Jog jogs[4];           // index=bin(1..3); 按仓独立, 3 推杆可同时动 (各自伺服)
static int g_jog_seq = 0;     // 手动推杆全局序号
static inline bool jogAnyActive() { return jogs[1].active || jogs[2].active || jogs[3].active; }

// 遥测计数.
static uint32_t g_diverted[3] = {0, 0, 0};   // 各仓累计推件

// ================= 步进: RMT 硬件脉冲 (主循环旧路径作回退) =================
// 主循环 digitalWrite 打 STEP 只能出 ~3kHz, 名义带速打不出来 -> RMT TX 通道
// 无限循环 [pulse,gap] 硬件出 50% 占空比脉冲串; 主循环只在离 running 时 disable.
static rmt_channel_handle_t stepChan = nullptr;
static rmt_encoder_handle_t stepEnc = nullptr;
static bool stepRmtReady = false;
static bool stepRmtFailed = false;
static bool stepRmtActive = false;
static uint32_t stepRmtStartMs = 0;
static double stepRmtPps = 0.0;

static uint32_t nextStepUs = 0;
static void steerStepperLegacy() {
    if (conv.st != sort::DevState::kRunning) return;
    if (beltHold.hold > 0) return;   // 推料期间停带
    double stepsPerSec = conv.speed_mps * 1000.0 * STEPS_PER_MM;
    if (stepsPerSec < 1.0) stepsPerSec = 1.0;
    uint32_t interval = (uint32_t)(1000000.0 / stepsPerSec);
    uint32_t now = micros();
    if (now >= nextStepUs) {
        nextStepUs = now + interval;
        digitalWrite(STEPPER_STEP_PIN, HIGH);
        delayMicroseconds(2);
        digitalWrite(STEPPER_STEP_PIN, LOW);
        conv.steps_total++;
    }
}
static void stopStepRmt() {
    if (!stepRmtActive || !stepChan) return;
    stepRmtActive = false;
    conv.steps_total +=
        (uint64_t)(stepRmtPps * (millis() - stepRmtStartMs) / 1000.0);
    rmt_disable(stepChan);
    delay(20);   // 排空无限循环残留 ISR (防后续复用通道时崩溃)
}
static bool startStepRmt() {
    double pps = conv.speed_mps * 1000.0 * STEPS_PER_MM;
    if (pps < 1000.0) return false;
    uint32_t period = (uint32_t)(80000000.0 / pps);
    if (period < 10 || period > 32766) return false;
    stopStepRmt();
    rmt_symbol_word_t sym = {};
    sym.duration0 = period / 2;
    sym.level0 = 1;
    sym.duration1 = period - period / 2;
    sym.level1 = 0;
    rmt_transmit_config_t tc = {};
    tc.loop_count = -1;
    if (rmt_enable(stepChan) != ESP_OK) {
        stepRmtFailed = true;
        return false;
    }
    if (rmt_transmit(stepChan, stepEnc, &sym, sizeof(sym), &tc) != ESP_OK) {
        rmt_disable(stepChan);
        stepRmtFailed = true;
        return false;
    }
    stepRmtStartMs = millis();
    stepRmtPps = pps;
    stepRmtActive = true;
    return true;
}
static void steerStepper() {
    if (stepRmtReady && !stepRmtFailed) {
        if (conv.st != sort::DevState::kRunning && stepRmtActive) stopStepRmt();
        return;
    }
    steerStepperLegacy();
}
static uint64_t stepsLive() {
    uint64_t s = conv.steps_total;
    if (stepRmtActive)
        s += (uint64_t)(stepRmtPps * (millis() - stepRmtStartMs) / 1000.0);
    return s;
}

// ================= 舵机 (LEDC 硬件 PWM 直连; 夹值修到 -120..280) =================
// 50Hz/15bit, 标准映射 0°=1000µs. 宽量程推杆: 收回=270°(2500µs), 展开=-80°(556µs).
// 2026-11-10 用户实机确认 (早期把方向定义反了). 夹值上限 240->280 才能到 270° 收回位.
static uint32_t servoDutyRaw(int deg) {
    if (deg < -120) deg = -120;
    if (deg > 280) deg = 280;
    int64_t us = 1000 + (1000LL * (int64_t)deg) / 180LL;
    if (us < 500) us = 500;
    return (uint32_t)(us * ((1UL << 15)) / 20000UL);
}
static void servoWrite(int n, int deg) {
    ledcWrite(SERVO_PIN[n - 1], servoDutyRaw(deg));
}
static void servoRestAll() {
    for (int i = 1; i <= 3; i++) servoWrite(i, SERVO_REST_DEG);
}

// ================= MQTT ack / motion 辅助 =================
static void publishSorterAck(int n, const char* job_id, const char* action,
                             const char* result, const char* note) {
    mqtt.publish(sort::sorterAckTopic(n, job_id).c_str(),
                 sort::ackJson(job_id, action, result, note).c_str(), true);
}
static void publishConveyorAck(const char* job_id, const char* action,
                               const char* result, const char* note) {
    mqtt.publish(sort::conveyorAckTopic(job_id).c_str(),
                 sort::ackJson(job_id, action, result, note).c_str(), true);
}
// 配置应答 (2026-11-20): 不 retain — job_id 每次唯一, retain 只会留垃圾
// (conveyor/ack 的 retain 是历史保留行为, 新通道不再继承).
static void publishConfigAck(const char* job_id, const char* action,
                             const char* result, const char* note) {
    mqtt.publish(sort::configAckTopic(job_id).c_str(),
                 sort::ackJson(job_id, action, result, note).c_str(), false);
}
// 运动事件: 每次状态迁移广播一条 (sort/line1/motion, QoS0), 供孪生还原"实际情况".
// via = 迁移原因 (cmd/ir_due/next/done/timeout/cancel/reset...).
static void publishMotion(int n, const char* state, const char* via,
                          int item = 0, int of = 0, const char* job = "") {
    mqtt.publish(sort::motionTopic().c_str(),
                 sort::motionJson(n, state, via, job ? job : "", "",
                                  item, of).c_str(),
                 false);
}

// "sort/sorter{n}/cmd" -> n (1..3); 其它 topic 返回 0.
static int parseSorterN(const std::string& t) {
    const std::string pre = "sort/sorter";
    if (t.compare(0, pre.size(), pre) != 0) return 0;
    int n = 0;
    for (size_t i = pre.size(); t[i] >= '0' && t[i] <= '9'; i++)
        n = n * 10 + (t[i] - '0');
    return n;
}

// 非阻塞状态机, 每 loop 推进一步. 停带窗口内带子物理停, 物品停在目标仓被拨入料道.
static void removePend(int i) {
    for (int k = i; k < g_pendN - 1; k++) g_pend[k] = g_pend[k + 1];
    g_pendN--;
}
// 皮带位置 P 到仓监控 + 执行: 找 p_mm 最小且已到达 (P>=p_mm, 未明显越过) 的 pend ->
// 瞬停推. P=stepsLive()/SPM (RMT 累计, 停带时冻结). 按 p_mm 升序推 -> 3->1 跳仓也正确.
static void pushTick() {
    if (!push.active && !jogAnyActive() && g_pendN > 0) {
        double P = (double)stepsLive() / STEPS_PER_MM;
        int best = -1;
        for (int i = 0; i < g_pendN; i++)
            if (g_pend[i].p_mm <= P &&
                (best < 0 || g_pend[i].p_mm < g_pend[best].p_mm))
                best = i;
        if (best >= 0) {
            double over = P - g_pend[best].p_mm;
            if (over > 30.0) {           // 明显越过 -> 漏推, 丢弃不阻塞后续
                Serial.printf("[push] %d 号仓件越过 %.0fmm(>30) 漏推 job=%s\n",
                              g_pend[best].bin, over, g_pend[best].job);
                removePend(best);
                return;
            }
            int bin = g_pend[best].bin;
            push.active = true;
            push.bin = bin;
            push.phase = 0;
            push.phase_at = millis();
            push.last = g_pend[best].last;
            strncpy(push.job, g_pend[best].job, sizeof(push.job) - 1);
            push.job[sizeof(push.job) - 1] = 0;
            strncpy(push.mat, g_pend[best].mat, sizeof(push.mat) - 1);
            push.mat[sizeof(push.mat) - 1] = 0;
            removePend(best);
            beltHold.sweepStart();       // 停带
            stopStepRmt();
            servoWrite(bin, SERVO_EJECT_DEG[bin - 1]);   // 展开 -80°
            g_push_seq++;
            g_prog_ms = millis();
            publishMotion(bin, "busy", "ir_due", g_push_seq, 0, push.job);
            Serial.printf("[push] %d 号仓 到点瞬停(P=%.0fmm), 展开推杆 job=%s\n",
                          bin, P, push.job);
        }
    }
    if (!push.active) return;
    uint32_t now = millis();
    if (push.phase == 0) {          // 展开行程: 270 -> -80
        if (now - push.phase_at >= SERVO_EJECT_MOVE_MS) {
            push.phase = (g_hold_ms > 0) ? 1 : 2;
            push.phase_at = now;
            if (push.phase == 2)
                servoWrite(push.bin, SERVO_REST_DEG);   // hold=0: 展开到位立即收回
        }
    } else if (push.phase == 1) {   // hold 驻留 (默认 0)
        if (now - push.phase_at >= g_hold_ms) {
            push.phase = 2;
            push.phase_at = now;
            servoWrite(push.bin, SERVO_REST_DEG);       // 收回 270°
        }
    } else {                        // 收回行程: -80 -> 270
        if (now - push.phase_at >= SERVO_RETRACT_MOVE_MS) {
            push.active = false;
            if (beltHold.sweepEnd()) startStepRmt();   // 恢复带 (重启 RMT, 连续流必需)
            g_diverted[push.bin - 1]++;
            g_prog_ms = now;
            if (push.last)
                publishSorterAck(push.bin, push.job, "divert", "ok", push.mat);
            publishMotion(push.bin, "ready", "done", g_push_seq, 0, push.job);
            Serial.printf("[cmd] %s 完成: %d 号仓 (%s)\n",
                          push.job, push.bin, push.mat);
        }
    }
}

// 手动推杆 jog 状态机 (非阻塞): 展开 -80° -> 收回 270°. 不控带子/不动队列,
// 仅供网页/串口手动测试推杆行程. motion busy(展开)/ready(收回完) 供数字孪生同步.
static void jogTick() {
    for (int n = 1; n <= 3; n++) {
        if (!jogs[n].active) continue;
        uint32_t now = millis();
        if (jogs[n].phase == 0) {          // 展开行程: 270 -> -80
            if (now - jogs[n].phase_at >= SERVO_JOG_EJECT_MS) {
                jogs[n].phase = 2;
                jogs[n].phase_at = now;
                servoWrite(n, SERVO_REST_DEG);   // 到位即收回
            }
        } else {                           // 收回行程: -80 -> 270
            if (now - jogs[n].phase_at >= SERVO_JOG_RETRACT_MS) {
                jogs[n].active = false;
                publishMotion(n, "ready", "cmd", jogs[n].seq, 0, "manual");
                Serial.printf("[jog] %d 号仓 手动推杆完成\n", n);
            }
        }
    }
}

// IR 沿 (物品前缘到 IR = T0): 绑到队列下一件, 按皮带位置 P 排程到仓点 p_mm.
// 连续物料关键: 即便前一件推件在途, 也照常消费队列 + 记 P(T0), 不被 push 挡住
// (旧 onIrEdge 的 push.pend/active guard 正是吞掉后续件 IR 沿的根源).
static void onIrEdge() {
    if (g_count == 0) return;              // 无待分拣件: 只计数 (g_ir_count 已 +1)
    if (conv.st != sort::DevState::kRunning || conv.speed_mps <= 0.0) {
        Serial.printf("[ir] T0 但带子未运行, 件保留排队 (待分 %d)\n", g_count);
        return;
    }
    QItem it = g_items[g_head];
    g_head = (g_head + 1) % MAX_Q;
    g_count--;
    int bin = (it.bin >= 1 && it.bin <= 3) ? it.bin : 1;
    double P = (double)stepsLive() / STEPS_PER_MM;
    double d_bin = g_bin_dist_mm[bin];
    double p_mm = P + d_bin;
    if (g_pendN >= MAX_Q) {
        Serial.printf("[ir] 推队列满, 丢弃 %d 号仓件 job=%s\n", bin, it.job);
        return;
    }
    g_pend[g_pendN].p_mm = p_mm;
    g_pend[g_pendN].bin = bin;
    g_pend[g_pendN].last = it.last;
    strncpy(g_pend[g_pendN].job, it.job, sizeof(g_pend[g_pendN].job) - 1);
    g_pend[g_pendN].job[sizeof(g_pend[g_pendN].job) - 1] = 0;
    strncpy(g_pend[g_pendN].mat, it.mat, sizeof(g_pend[g_pendN].mat) - 1);
    g_pend[g_pendN].mat[sizeof(g_pend[g_pendN].mat) - 1] = 0;
    g_pendN++;
    g_prog_ms = millis();
    Serial.printf("[ir] T0 -> %d 号仓 P=%.0fmm p_mm=%.0fmm (待推 %d, 待分 %d)\n",
                  bin, P, p_mm, g_pendN, g_count);
}

// 队列件等待过久 (带未运行/无物品到 IR) -> 提示 (不 fault: 带起/放料即自动继续).
static uint32_t g_last_wait_warn = 0;
static void cmdTimeoutTick() {
    if (g_count == 0) return;               // 无待分拣件
    if (millis() - g_prog_ms < IR_WAIT_TIMEOUT_MS) return;
    if (millis() - g_last_wait_warn < IR_WAIT_TIMEOUT_MS) return;  // 15s 内只提一次
    g_last_wait_warn = millis();
    Serial.printf("[warn] %d 件待分但 >%lums 无 IR 沿 (带子 running? 已放料?)\n",
                  g_count, (unsigned long)IR_WAIT_TIMEOUT_MS);
}

// ================= HuskyLens 2 (I2C): 识别物料 -> 发真实侧视觉事件 ===========
// 不选仓 (选仓权在 PC laya 模型). 轮询 getResult -> 按 confmin 过滤 -> 发
// sort/inbound/vision. 与命令物料的 match/mismatch 对照由网关/网页做.
static const char* hlMaterialName(int algo, int id) {
    for (int i = 0; i < MATERIAL_MAP_LEN; i++)
        if ((int)MATERIAL_MAP[i].obj_type == algo &&
            (int)MATERIAL_MAP[i].id == id)
            return MATERIAL_MAP[i].material;
    return nullptr;
}
#if HL_I2C_ON
static HuskylensV2 hl;
static uint32_t lastHlPollMs = 0;
static uint32_t g_hl_ok = 0, g_hl_fail = 0;
// 在视野去重门: HL2 每轮询(300ms)对同一件都报一次, 单件视野停留 ~5.7s
// -> 不门控时一件产生 ~19 条识别事件 ("看到一个产生好多个", 2026-11-19).
// 门控后: 同一物料持续在视野只在首见上报一次; 出视野 >= HL2_ABSENCE_MS (1.5s)
// 后再出现才视为新件再报 — 1.5s 内的丢跟踪/闪烁复现并回同一件
// (原 500ms 阈值下 HL2 丢跟踪间隙 >=500ms 即重报 -> "还是出现重复多余的传感器").
// 网关侧 vision_dispatch_absence_s=0.8s 存在性去重与此配套 (下发侧双保险).
static sort::RetrigGate hlGate;
static sort::TrackGate hlTrackGate;
static void hlTick() {
    uint32_t now = millis();
    if (now - lastHlPollMs < HL_POLL_MS) return;
    lastHlPollMs = now;
    hl.timeOutDuration = HL_TIMEOUT_MS;        // 限单次 getResult 阻塞 (防卡主循环)
    int8_t n = hl.getResult((eAlgorithm_t)HL_ALGO);
    if (n < 0) { g_hl_fail++; return; }        // I2C 无应答, 下轮再试
    g_hl_ok++;
    // 结果存储槽位: LARGE_MEMORY 未定义时 getResult 存 result[0]; 定义时存 result[toRealID(HL_ALGO)].
    // (直接读 result[HL_ALGO] 会越界/读残留 —— 已安装定制模型 129 的 I2C 结果实际在 result[0].)
#ifdef LARGE_MEMORY
    eAlgorithm_t hlSlot = hl.toRealID((uint8_t)HL_ALGO);
#else
    eAlgorithm_t hlSlot = 0;
#endif
#if HL2_RAW_DUMP
    // 标定旁路 (config.h HL2_RAW_DUMP): 每次轮询把全部目标原样发
    // sort/line1/hl2/raw — 不过门控, QoS0 非 retained. 单件 ~5.7s 视野停留
    // -> ~19 个 (t,x,y,w,h) 点位, 供 px_per_mm/方向轨迹拟合. 标定完回 0.
    {
        char rj[1024];
        int off = snprintf(rj, sizeof(rj),
                           "{\"t\":%lu,\"belt\":\"%s\",\"objs\":[",
                           (unsigned long)now, conv.state());
        for (int i = 0; i < n && off < (int)sizeof(rj) - 160; i++) {
            Result* r = hl.result[hlSlot][i];
            if (!r) continue;
            char one[170];
            int o2 = snprintf(one, sizeof(one),
                              "%s{\"id\":%d,\"x\":%d,\"y\":%d,\"w\":%d,\"h\":%d,\"nm\":\"%.12s\"}",
                              (i == 0 ? "" : ","),
                              (int)r->ID, (int)r->xCenter, (int)r->yCenter,
                              (int)r->width, (int)r->height,
                              r->name.length() > 0 ? r->name.c_str() : "");
            if (off + o2 >= (int)sizeof(rj)) break;
            memcpy(rj + off, one, (size_t)o2);
            off += o2;
        }
        off += snprintf(rj + off, sizeof(rj) - (size_t)off, "]}");
        mqtt.publish("sort/line1/hl2/raw", rj, false);
    }
#endif
    for (int i = 0; i < n; i++) {
        Result* r = hl.result[hlSlot][i];
        if (!r) continue;
        float conf = r->conf;
        int id = (int)r->ID;
        // 定制模型 (algo>=128): ID 统一为 0, 靠名字区分传感器; 同一物料的全名/简称统一映射
        const char* mat = nullptr;
        if (HL_ALGO >= 128 && r->name.length() > 0) {
            const String& nm = r->name;
            if (nm.indexOf("角度传感器") >= 0 || nm.indexOf("旋钮") >= 0 ||
                nm.indexOf("旋转传感器") >= 0)
                mat = "angle_sensor";
            else if (nm.indexOf("超声波") >= 0 || nm.indexOf("超声传感器") >= 0)
                mat = "ultrasonic_sensor";
            else if (nm.indexOf("人体红外") >= 0 || nm.indexOf("热释电") >= 0 ||
                     nm.indexOf("红外传感器") >= 0)
                mat = "pir_sensor";
            else if (nm.indexOf("温湿度传感器") >= 0 || nm.indexOf("温度湿度传感器") >= 0)
                mat = "temp_humidity_sensor";
        }
        if (!mat) mat = hlMaterialName(HL_ALGO, id);
        if (!mat) {
            Serial.printf("[hl] 未映射 id=%d name=%s (type=%d) conf=%.2f\n",
                          id, (const char*)r->name.c_str(), HL_ALGO, conf);
            continue;
        }
        // 定制模型 (algo>=128) 不上报真实 conf (RETURN_BLOCKS conf 是保留槽位, 实测≈0/垃圾),
        // 有检测即通过; 内置算法仍按 confmin 过滤
        bool confOk = (HL_ALGO >= 128) || (conf >= g_confmin);
        if (!confOk) {
            Serial.printf("[hl] %s conf=%.2f < confmin %.2f, 丢弃\n",
                          mat, conf, g_confmin);
            continue;
        }
        // 在视野去重: 同一物料持续在视野 -> 只报首次 (一件 = 一条识别)
#if HL2_TRACK_CALIBRATED
        // 位置式: "上次位置 + 带速×间隙" 预测匹配; 闪烁复现=同一件, 入射边新件=报
        // 带速 m/s → 带面漂移像素速率 px/ms: px/mm × (m/s ≡ mm/ms, 数值相等)
        // 52.5mm/s × 4px/mm = 0.21 px/ms. (2026-11-19 实机 bug: 曾误 ×1000 →
        // 210 px/ms, 带跑时每帧预测漂移 63000px 远超 tol → 每帧报"新件")
        double rate = (conv.st == sort::DevState::kRunning)
                         ? HL2_PX_PER_MM * conv.speed_mps
                         : 0.0;                                    // 带停: 原地
        bool pass = hlTrackGate.tick(mat, r->xCenter, r->yCenter, now,
                                     rate, HL2_DIR_X, HL2_DIR_Y,
                                     HL2_TOL_PX, HL2_TRACK_ABSENCE_MS);
#else
        bool pass = hlGate.tick(mat, now, HL2_ABSENCE_MS);
#endif
        if (!pass)
            continue;
        char fid[32];
        snprintf(fid, sizeof(fid), "hl-%lu-%d", now, id);
        std::string p = sort::visionJson(mat, conf, fid, r->xCenter, r->yCenter,
                                         r->width, r->height, -1.0);
        mqtt.publish(sort::visionTopic().c_str(), p.c_str(), true);
        Serial.printf("[hl] %s id=%d conf=%.2f bbox=(%d,%d,%d,%d) name=%s -> vision\n",
                      mat, id, conf, r->xCenter, r->yCenter, r->width, r->height,
                      (const char*)r->name.c_str());
    }
}
#endif

// ================= MQTT =================
static void ethEvent(arduino_event_id_t event, arduino_event_info_t) {
    if (event == ARDUINO_EVENT_ETH_GOT_IP) ethUp = true;
    if (event == ARDUINO_EVENT_ETH_LOST_IP) ethUp = false;
}

static void onMqttMessage(char* topic, byte* payload, unsigned int len) {
    std::string t(topic);
    JsonDocument doc;
    if (deserializeJson(doc, payload, len)) return;
    const char* job_id = doc["job_id"] | "";
    const char* action = doc["action"] | "";
    if (t == sort::conveyorCmdTopic()) {
        double speed = doc["speed_mps"] | 0.0;
        auto r = conv.handleCmd(action, speed);
        if (r.handled)
            publishConveyorAck(job_id, action, r.ok ? "ok" : "busy",
                               r.note.c_str());
        if (r.handled && r.ok) {
            if (!strcmp(action, "start") || !strcmp(action, "resume")) {
                if (beltHold.conveyorStart()) startStepRmt();
            } else if (!strcmp(action, "stop") || !strcmp(action, "pause")) {
                beltHold.conveyorStop();
                stopStepRmt();
            } else if (!strcmp(action, "reset")) {
                beltHold.conveyorStop();
                stopStepRmt();
                g_head = 0; g_count = 0; g_pendN = 0;
                push.active = false;
                servoRestAll();
            }
        }
    } else if (t == sort::configCmdTopic()) {
        // 配置通道 (2026-11-20): 目前仅 set_bin_dist (仓距运行时可调, NVS 持久化).
        if (!action || !strcmp(action, "set_bin_dist")) {
            const JsonArray arr = doc["bin_dist"];
            if (arr.size() != 3) {
                publishConfigAck(job_id, "set_bin_dist", "fault",
                                 "bin_dist 需 [d1,d2,d3] 三个值");
                return;
            }
            double d1 = (double)arr[0], d2 = (double)arr[1], d3 = (double)arr[2];
            std::string err;
            if (binDistSet(d1, d2, d3, err)) {
                char note[64];
                snprintf(note, sizeof(note), "%.0f/%.0f/%.0fmm 已落 NVS", d1, d2, d3);
                Serial.printf("[cfg] bin_dist 更新: %s (job=%s)\n", note, job_id);
                publishConfigAck(job_id, "set_bin_dist", "ok", note);
            } else {
                Serial.printf("[cfg] bin_dist 拒绝: %s (job=%s)\n", err.c_str(), job_id);
                publishConfigAck(job_id, "set_bin_dist", "fault", err.c_str());
            }
        } else {
            publishConfigAck(job_id, action, "fault", "未知 action (仅 set_bin_dist)");
        }
        return;
    } else {
        int n = parseSorterN(t);
        if (n < 1 || n > 3) return;
        if (action && !strcmp(action, "divert")) {
            const char* material = doc["material"] | "";
            int qty = doc["qty"] | 1;
            if (qty < 1 || qty > 100) {
                publishSorterAck(n, job_id, "divert", "fault", "qty 非法");
                return;
            }
            if (g_count + qty > MAX_Q) {
                publishSorterAck(n, job_id, "divert", "fault", "队列满 (<=24 件)");
                return;
            }
            for (int k = 0; k < qty; k++) {
                int idx = (g_head + g_count) % MAX_Q;
                g_items[idx].bin = n;
                g_items[idx].last = (k == qty - 1);   // 该 job 最后一件 (推完 ack ok)
                strncpy(g_items[idx].job, job_id, 23);
                g_items[idx].job[23] = 0;
                strncpy(g_items[idx].mat, material, 15);
                g_items[idx].mat[15] = 0;
            }
            g_count += qty;
            g_prog_ms = millis();
            publishMotion(n, "armed", "cmd", 0, 0, job_id);
            Serial.printf("[cmd] 入队: %d 号仓 %d 件 (%s) job=%s (待分 %d)\n",
                          n, qty, material, job_id, g_count);
            publishSorterAck(n, job_id, "divert", "queued",
                             "已入队; 过 IR 后按皮带位置 P 到仓 (最后件推完回 ok)");
        } else if (action && !strcmp(action, "push")) {
            // 手动推杆 (网页按钮 / 测试): 纯伺服 jog, 不碰带子/队列.
            // 立即回 ok (命令已接受), 实际 展开->收回 由 jogTick 驱动,
            // motion busy/ready 供数字孪生同步.
            if (jogs[n].active || push.active) {
                publishSorterAck(n, job_id, "push", "busy", "推杆忙");
                return;
            }
            jogs[n].active = true;
            jogs[n].seq = ++g_jog_seq;
            jogs[n].phase = 0;
            jogs[n].phase_at = millis();
            servoWrite(n, SERVO_EJECT_DEG[n - 1]);
            g_prog_ms = millis();
            publishMotion(n, "busy", "cmd", jogs[n].seq, 0, "manual");
            Serial.printf("[jog] %d 号仓 手动推杆 展开 job=%s\n", n, job_id);
            publishSorterAck(n, job_id, "push", "ok", "jog");
        } else if (action && !strcmp(action, "reset")) {
            bool had = (g_count > 0 || g_pendN > 0 || push.active || jogAnyActive());
            g_head = 0; g_count = 0; g_pendN = 0;
            push.active = false;
            for (int n = 1; n <= 3; n++) jogs[n].active = false;  // 取消在途手动推杆
            servoRestAll();
            publishSorterAck(n, job_id, "reset", "ok", had ? "cancelled" : "idle");
            if (had) publishMotion(n, "ready", "cancel", 0, 0, job_id);
        }
    }
}

static void mqttConnect() {
    char id[40];
    snprintf(id, sizeof(id), "%s-%04lX", MQTT_CLIENT_ID,
             (unsigned long)(ESP.getEfuseMac() & 0xFFFF));
    if (mqtt.connect(id, nullptr, nullptr)) {
        mqtt.subscribe(sort::conveyorCmdTopic().c_str(), 1);
        for (int n = 1; n <= 3; n++)
            mqtt.subscribe(sort::sorterCmdTopic(n).c_str(), 1);
        mqtt.subscribe(sort::configCmdTopic().c_str(), 1);
        Serial.println("[mqtt] connected, subscribed conveyor + 3 sorter cmd + config");
    } else {
        static uint32_t lastFailLog = 0;
        if (millis() - lastFailLog > 10000) {
            lastFailLog = millis();
            Serial.printf("[mqtt] connect 失败 (broker %s:%d)\n",
                          BROKER_IP.toString().c_str(), BROKER_PORT);
        }
    }
}

// ================= 红外 (GPIO34) =================
static bool irItemPresent() {
    bool lvl = digitalRead(IR_PIN);
    return g_ir_low ? !lvl : lvl;
}

// ================= 串口控制台 (原子指令 + 诊断 + 在线调参) =================
static String consoleBuf;
static void onSerialCmd(const String& line) {
    if (line == "help") {
        Serial.println("belt stop | belt start <mps> | belt resume | push <1-3>");
        Serial.println("state | ir | irset <d1mm> [spacingmm] | irset pol | spset <mm>");
        Serial.println("hold <ms> | confmin <0..1> | vision <material> | servo <n> <deg>");
        Serial.println("binset <d1> <d2> <d3>  (仓距 mm, 校验+落 NVS, 免烧录)");
        Serial.println("track | stepstat | mqtt | eth | reboot");
    } else if (line == "state") {
        Serial.printf("conveyor=%s v=%.3fm/s P=%.0fmm | 待分=%d 待推=%d | push=%s ir=%lu 已推=%lu/%lu/%lu\n",
                      conv.state(), conv.speed_mps,
                      (double)stepsLive() / STEPS_PER_MM,
                      g_count, g_pendN,
                      push.active ? "active" : "idle",
                      (unsigned long)g_ir_count,
                      (unsigned long)g_diverted[0], (unsigned long)g_diverted[1],
                      (unsigned long)g_diverted[2]);
    } else if (line == "belt stop") {
        conv.handleCmd("stop", 0.0);
        beltHold.conveyorStop();
        stopStepRmt();
        Serial.println("belt: stopped");
    } else if (line.startsWith("belt start")) {
        double mps = line.substring(11).toDouble();
        if (mps <= 0.0) {
            Serial.println("belt start: 必须带 speed_mps, 例 belt start 0.0525");
            return;
        }
        conv.handleCmd("start", mps);
        if (beltHold.conveyorStart()) startStepRmt();
        Serial.printf("belt: start @ %.3f m/s\n", conv.speed_mps);
    } else if (line == "belt resume") {
        conv.handleCmd("resume", conv.speed_mps);
        if (beltHold.conveyorStart()) startStepRmt();
        Serial.printf("belt: resume @ %.3f m/s\n", conv.speed_mps);
    } else if (line.startsWith("push ")) {
        int n = line.substring(5).toInt();
        if (n < 1 || n > 3) { Serial.println("push: 用法 push <1-3>"); return; }
        // 原子推件 (不碰带子): 展开 -80° -> hold -> 收回 270°. 带子由 belt 单独控制.
        servoWrite(n, SERVO_EJECT_DEG[n - 1]);
        delay(SERVO_EJECT_MOVE_MS);
        if (g_hold_ms > 0) delay(g_hold_ms);
        servoWrite(n, SERVO_REST_DEG);
        delay(SERVO_RETRACT_MOVE_MS);
        g_diverted[n - 1]++;
        Serial.printf("push %d done (manual; 带子未动)\n", n);
    } else if (line == "ir") {
        Serial.printf("ir: pin=GPIO%d count=%lu present=%d pol=接近%s | 仓距离 1=%.0f 2=%.0f 3=%.0f mm\n",
                      IR_PIN, (unsigned long)g_ir_count, irItemPresent() ? 1 : 0,
                      g_ir_low ? "low" : "high",
                      g_bin_dist_mm[1], g_bin_dist_mm[2], g_bin_dist_mm[3]);
    } else if (line.startsWith("irset pol")) {
        g_ir_low = !g_ir_low;
        Serial.printf("irset pol: 接近=%s\n", g_ir_low ? "low" : "high");
    } else if (line.startsWith("irset")) {
        int sp = line.indexOf(' ', 5);
        if (sp < 0) { Serial.println("irset: 用法 irset <d1mm> [spacingmm]"); return; }
        String s = line.substring(sp + 1);
        double d1 = s.toDouble();
        int sp2 = s.indexOf(' ');
        if (sp2 > 0) g_ir_spacing = s.substring(sp2 + 1).toDouble();
        if (d1 > 0.0) g_ir_d1_mm = d1;
        Serial.printf("irset: d1=%.0fmm spacing=%.0fmm\n", g_ir_d1_mm, g_ir_spacing);
    } else if (line.startsWith("spset")) {
        double mm = line.substring(5).toDouble();
        if (mm > 0.0) { g_ir_spacing = mm; Serial.printf("spset: spacing=%.0fmm\n", mm); }
        else Serial.println("spset: 用法 spset <mm>");
    } else if (line.startsWith("hold")) {
        g_hold_ms = line.substring(4).toInt();
        Serial.printf("hold: %lums\n", (unsigned long)g_hold_ms);
    } else if (line.startsWith("confmin")) {
        double v = line.substring(7).toDouble();
        if (v >= 0.0 && v <= 1.0) { g_confmin = v; Serial.printf("confmin: %.2f\n", v); }
        else Serial.println("confmin: 用法 confmin <0..1>");
    } else if (line.startsWith("binset")) {
        // binset <d1> <d2> <d3> — 仓距 (IR 触点->推杆, mm), 校验+落 NVS (MQTT config 同路径).
        int sp1 = line.indexOf(' ', 6);
        if (sp1 < 0) { Serial.println("binset: 用法 binset <d1mm> <d2mm> <d3mm>"); return; }
        String rest = line.substring(sp1 + 1);
        int sp2 = rest.indexOf(' ');
        if (sp2 < 0) { Serial.println("binset: 用法 binset <d1mm> <d2mm> <d3mm>"); return; }
        int sp3 = rest.indexOf(' ', sp2 + 1);
        double d1 = rest.substring(0, sp2).toDouble();
        double d2 = rest.substring(sp2 + 1, sp3 < 0 ? rest.length() : sp3).toDouble();
        double d3 = (sp3 < 0) ? 0.0 : rest.substring(sp3 + 1).toDouble();
        std::string err;
        if (binDistSet(d1, d2, d3, err))
            Serial.printf("binset: %.0f/%.0f/%.0fmm 已生效并落 NVS\n", d1, d2, d3);
        else
            Serial.printf("binset: %s (当前 %.0f/%.0f/%.0f)\n", err.c_str(),
                          g_bin_dist_mm[1], g_bin_dist_mm[2], g_bin_dist_mm[3]);
    } else if (line.startsWith("vision")) {
        String m = line.substring(6);
        m.trim();
        std::string p = sort::visionJson(m.c_str(), 1.0, "console", 0, 0, 0, 0, -1.0);
        mqtt.publish(sort::visionTopic().c_str(), p.c_str(), true);
        Serial.printf("vision %s injected (真实侧, 不选仓)\n", m.c_str());
    } else if (line.startsWith("servo")) {
        int sp = line.indexOf(' ', 5);
        int sp2 = sp > 0 ? line.indexOf(' ', sp + 1) : -1;
        int n = sp > 0 ? line.substring(sp + 1, sp2 < 0 ? line.length() : sp2).toInt() : 0;
        int deg = sp2 > 0 ? line.substring(sp2 + 1).toInt() : -1;
        if (n >= 1 && n <= 3 && deg >= -120 && deg <= 280) {
            servoWrite(n, deg);
            Serial.printf("servo %d -> %d deg\n", n, deg);
        } else {
            Serial.println("servo: 用法 servo <1-3> <-120..280>");
        }
    } else if (line == "track") {
        Serial.printf("track: v=%.3f m/s ir d1=%.0fmm spacing=%.0fmm count=%lu hold=%lums confmin=%.2f\n",
                      conv.speed_mps, g_ir_d1_mm, g_ir_spacing,
                      (unsigned long)g_ir_count, (unsigned long)g_hold_ms, g_confmin);
    } else if (line == "stepstat") {
        Serial.printf("stepstat: ready=%d failed=%d active=%d pps=%.0f steps=%llu\n",
                      stepRmtReady ? 1 : 0, stepRmtFailed ? 1 : 0,
                      stepRmtActive ? 1 : 0, stepRmtPps,
                      (unsigned long long)stepsLive());
    } else if (line == "mqtt") {
        Serial.printf("mqtt: connected=%d server=%s:%d\n", mqtt.connected() ? 1 : 0,
                      BROKER_IP.toString().c_str(), BROKER_PORT);
    } else if (line == "eth") {
#ifdef CONFIG_IDF_TARGET_ESP32
        esp_netif_t* nif = findEthNetif();
        if (!nif) {
            Serial.println("eth: netif 未找到");
        } else {
            esp_netif_ip_info_t ip;
            esp_netif_get_ip_info(nif, &ip);
            char ipstr[16];
            snprintf(ipstr, sizeof(ipstr), "%d.%d.%d.%d",
                     (int)((ip.ip.addr >> 24) & 0xFF), (int)((ip.ip.addr >> 16) & 0xFF),
                     (int)((ip.ip.addr >> 8) & 0xFF), (int)(ip.ip.addr & 0xFF));
            Serial.printf("eth: up=%d ip=%s\n",
                          esp_netif_is_netif_up(nif) ? 1 : 0, ipstr);
        }
#else
        Serial.println("eth: N/A");
#endif
    } else if (line == "reboot") {
        Serial.println("reboot in 0.5s");
        delay(500);
        esp_restart();
    } else {
        Serial.printf("未知命令: '%s' (help 查看)\n", line.c_str());
    }
}

// ================= 板载以太网 (IP101 PHY, DFRobot 官方 SDK 参数) =============
static esp_netif_t* findEthNetif() {
    esp_netif_t* nif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    if (!nif) nif = esp_netif_get_handle_from_ifkey("eth0");
    return nif;
}
static bool tryStaticIp() {
    if (netifReady) return true;
    esp_netif_t* nif = findEthNetif();
    if (!nif) return false;
    esp_netif_dhcpc_stop(nif);
    esp_netif_ip_info_t info;
    esp_netif_set_ip4_addr(&info.ip,      EDGE_IP[0], EDGE_IP[1], EDGE_IP[2], EDGE_IP[3]);
    esp_netif_set_ip4_addr(&info.netmask, EDGE_MASK[0], EDGE_MASK[1], EDGE_MASK[2], EDGE_MASK[3]);
    esp_netif_set_ip4_addr(&info.gw,      EDGE_GW[0], EDGE_GW[1], EDGE_GW[2], EDGE_GW[3]);
    esp_netif_set_ip_info(nif, &info);
    netifReady = true;
    ethUp = true;
    Serial.printf("[eth] 静态 IP %s gw %s (broker %s:%d)\n",
                  EDGE_IP.toString().c_str(), EDGE_GW.toString().c_str(),
                  BROKER_IP.toString().c_str(), BROKER_PORT);
    return true;
}
static void applyStaticIp() {
    for (int i = 0; i < 30 && !tryStaticIp(); i++) delay(500);
    if (!netifReady)
        Serial.println("[eth] netif 未就绪, loop 中每 2s 重试");
}

// ================= HTTP OTA (PC -> ESP32 直传, 无反向连接) =================
static void otaSafeStop() {
    conv.handleCmd("stop", 0.0);  // 同步改指令态, 防 legacy 脉冲路径重新起转
    beltHold.conveyorStop();
    stopStepRmt();
    if (stepChan) rmt_disable(stepChan);  // 簿记失真也强制停硬件脉冲
    stepRmtActive = false;
    digitalWrite(STEPPER_STEP_PIN, LOW);
    g_head = 0; g_count = 0; g_pendN = 0;
    push.active = false;
    for (int n = 1; n <= 3; n++) jogs[n].active = false;
    servoRestAll();
}

static void otaHttpReply(NetworkClient& c, int code, const char* phrase,
                         const String& body) {
    c.printf("HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
             "Content-Length: %u\r\nConnection: close\r\n\r\n%s",
             code, phrase, (unsigned)body.length(), body.c_str());
}

static void handleOtaHttp() {
    NetworkClient client = otaHttpServer.accept();
    if (!client) return;
    String req;
    uint32_t begun = millis();
    while (!req.endsWith("\r\n\r\n") && req.length() < 4096 &&
           millis() - begun < 4000) {
        while (client.available() && !req.endsWith("\r\n\r\n") && req.length() < 4096)
            req += (char)client.read();
        if (!client.connected() && !client.available()) break;
        delay(1);
    }
    if (!req.endsWith("\r\n\r\n")) {
        otaHttpReply(client, 400, "Bad Request", "{\"error\":\"bad headers\"}");
        client.stop();
        return;
    }
    String lower = req;
    lower.toLowerCase();
    if (lower.startsWith("get / ")) {
        otaHttpReply(client, 200, "OK",
                     "{\"ota\":\"ready\",\"transport\":\"http-post\"}");
        client.stop();
        return;
    }
    if (!lower.startsWith("post /ota ")) {
        otaHttpReply(client, 404, "Not Found", "{\"error\":\"use POST /ota\"}");
        client.stop();
        return;
    }
    auto header = [&](const char* name) -> String {
        String key = String("\r\n") + name + ":";
        int p = lower.indexOf(key);
        if (p < 0) return String();
        int a = p + key.length();
        int b = lower.indexOf("\r\n", a);
        if (b < 0) return String();
        String v = req.substring(a, b);
        v.trim();
        return v;
    };
    if (header("x-ota-key") != OTA_PASSWORD) {
        otaHttpReply(client, 403, "Forbidden", "{\"error\":\"bad ota key\"}");
        client.stop();
        return;
    }
    long size = header("content-length").toInt();
    if (size <= 0 || size > 6 * 1024 * 1024L) {
        otaHttpReply(client, 400, "Bad Request", "{\"error\":\"bad content length\"}");
        client.stop();
        return;
    }
    bool idle = conv.st == sort::DevState::kStopped && g_count == 0 &&
                g_pendN == 0 && !push.active && !jogAnyActive();
    if (!idle) {
        otaHttpReply(client, 409, "Conflict", "{\"error\":\"stop belt and clear jobs first\"}");
        client.stop();
        return;
    }

    otaSafeStop();
    mqtt.publish("sort/line1/ota", "{\"state\":\"start\",\"transport\":\"http\"}", false);
    if (!Update.begin((size_t)size, U_FLASH)) {
        otaHttpReply(client, 500, "Internal Server Error", "{\"error\":\"update begin\"}");
        client.stop();
        return;
    }
    if (lower.indexOf("expect: 100-continue") >= 0)
        client.print("HTTP/1.1 100 Continue\r\n\r\n");

    uint8_t buf[1024];
    size_t left = (size_t)size;
    uint32_t lastRx = millis();
    bool failed = false;
    while (left > 0) {
        int avail = client.available();
        if (avail > 0) {
            int want = avail;
            if (want > (int)sizeof(buf)) want = sizeof(buf);
            if ((size_t)want > left) want = left;
            int n = client.read(buf, want);
            if (n <= 0 || Update.write(buf, (size_t)n) != (size_t)n) {
                failed = true;
                break;
            }
            left -= n;
            lastRx = millis();
        } else if (!client.connected() || millis() - lastRx > 10000) {
            failed = true;
            break;
        } else {
            delay(1);
        }
    }
    if (failed || !Update.end(true) || !Update.isFinished()) {
        Update.abort();
        mqtt.publish("sort/line1/ota", "{\"state\":\"error\",\"transport\":\"http\"}", false);
        otaHttpReply(client, 500, "Internal Server Error", "{\"error\":\"firmware write/verify\"}");
        client.stop();
        Serial.println("[ota] HTTP 写入/校验失败");
        return;
    }
    mqtt.publish("sort/line1/ota", "{\"state\":\"done\",\"transport\":\"http\"}", false);
    otaHttpReply(client, 200, "OK", "{\"ok\":true,\"reboot\":true}");
    Serial.println("[ota] HTTP 写入校验完成, 自动重启");
    delay(200);
    client.stop();
    delay(200);
    ESP.restart();
}

// ================= 生命周期 =================
void setup() {
    Serial.begin(115200);
    delay(300);
    Serial.println("\n[edge101] boot - PCB sort EXECUTOR (IR trigger + HL2 I2C)");

    pinMode(STEPPER_STEP_PIN, OUTPUT);
    pinMode(STEPPER_DIR_PIN, OUTPUT);
    digitalWrite(STEPPER_DIR_PIN, LOW);
    pinMode(IR_PIN, INPUT);            // GPIO34 纯输入 (需外接 3.3V 上拉)

    // RMT 步进脉冲
    {
        rmt_tx_channel_config_t cc = {};
        cc.gpio_num = (gpio_num_t)STEPPER_STEP_PIN;
        cc.clk_src = RMT_CLK_SRC_APB;
        cc.resolution_hz = 80000000;
        cc.mem_block_symbols = 64;
        cc.trans_queue_depth = 2;
        cc.intr_priority = 0;
        rmt_copy_encoder_config_t ec = {};
        esp_err_t e1 = rmt_new_tx_channel(&cc, &stepChan);
        esp_err_t e2 = (e1 == ESP_OK) ? rmt_new_copy_encoder(&ec, &stepEnc) : ESP_FAIL;
        if (e1 == ESP_OK && e2 == ESP_OK) {
            stepRmtReady = true;
            Serial.printf("[step] RMT @GPIO%d 硬件脉冲就绪\n", STEPPER_STEP_PIN);
        } else {
            Serial.printf("[step] RMT 初始化失败 (ch=%d enc=%d), 回退主循环\n",
                          (int)e1, (int)e2);
        }
    }

    // 舵机 x3: LEDC 50Hz/15bit, 上电即归位 (收回 270°).
    for (int i = 0; i < 3; i++) {
        ledcAttach(SERVO_PIN[i], 50, 15);
        ledcWrite(SERVO_PIN[i], servoDutyRaw(SERVO_REST_DEG));
    }
    Serial.printf("[servo] LEDC @50Hz 15bit: GPIO%d/%d/%d 归位 %d° (夹值 -120..280)\n",
                  SERVO_PIN[0], SERVO_PIN[1], SERVO_PIN[2], SERVO_REST_DEG);

    if (mcpEn.begin(&mcpBus, conv.state()))
        Serial.printf("[mcp] MCP23017 @0x%02X 在线\n", sort::McpEn::kAddr);
    else
        Serial.println("[mcp] MCP23017 未检测到 (步进 EN 浮空=使能, 不影响)");

    // 仓距: NVS 有合法值则用 (掉电/重烧保持), 无则 config.h 默认.
    binDistLoad();
    Serial.printf("[cfg] bin_dist: %.0f/%.0f/%.0fmm (%s; 运行时可调: MQTT config cmd / 串口 binset)\n",
                  g_bin_dist_mm[1], g_bin_dist_mm[2], g_bin_dist_mm[3],
                  g_bindist_custom ? "NVS/运行时" : "config.h 默认");

    Serial.printf("[ir] 红外位置基准 GPIO%d: d1=%.0fmm spacing=%.0fmm 接近=%s (irset/spset 可调)\n",
                  IR_PIN, g_ir_d1_mm, g_ir_spacing, g_ir_low ? "low" : "high");

#if HL_I2C_ON
    Wire.begin(HL2_I2C_SDA_PIN, HL2_I2C_SCL_PIN);
    Wire.setClock(400000);            // 400kHz
    bool hlOk = hl.begin(Wire);
    Serial.printf("[hl2] I2C @0x50 SDA=GPIO%d SCL=GPIO%d 400kHz begin=%s algo=%d confmin=%.2f\n",
                  HL2_I2C_SDA_PIN, HL2_I2C_SCL_PIN, hlOk ? "ok" : "FAIL",
                  HL_ALGO, g_confmin);
    if (hlOk) {
        // 切到自学习分类 (App 训练的 PCB 模型) + 强制等 5s (wiki: 否则崩溃).
        bool sw = hl.switchAlgorithm((eAlgorithm_t)HL_ALGO);
        Serial.printf("[hl2] switchAlgorithm(algo=%d)=%s, 等待 %lums\n",
                      HL_ALGO, sw ? "ok" : "n/a",
                      (unsigned long)HL_SWITCH_WAIT_MS);
        delay(HL_SWITCH_WAIT_MS);
    }
#else
    Serial.println("[hl2] I2C 未启用 (HL_I2C_ON=0)");
#endif

#ifdef CONFIG_IDF_TARGET_ESP32
    bool phyOk = ETH.begin(ETH_PHY_TLK110, 1, 4, 13, 2, ETH_CLOCK_GPIO0_IN);
    Serial.println(phyOk ? "[eth] PHY/驱动初始化 OK"
                         : "[eth] ETH.begin 失败 (PHY 初始化?)");
    WiFi.onEvent(ethEvent);
    applyStaticIp();

    // HTTP OTA: PC 直接 POST 固件到 ESP32, 无设备反向连接。
    otaHttpServer.begin();
    Serial.printf("[ota] HTTP ready http://%s:%u/ota (仅停止且空闲时接受)\n",
                  EDGE_IP.toString().c_str(), OTA_PORT);
#else
    Serial.println("[eth] 非 ESP32 原版目标: 无板载以太网, MQTT 不可用");
#endif

    mqtt.setServer(BROKER_IP, BROKER_PORT);
    mqtt.setCallback(onMqttMessage);
    Serial.println("[edge101] ready (serial: help)");
}

static uint32_t lastTeleMs = 0;
static uint32_t lastMqttTryMs = 0;
static uint32_t lastEthTryMs = 0;

void loop() {
#ifdef CONFIG_IDF_TARGET_ESP32
    if (ethUp) handleOtaHttp();
#endif
    steerStepper();
    mcpEn.sync(conv.state());

    // 红外: 沿判 (物品前缘到 IR = T0).
    bool pres = irItemPresent();
    // 实时反馈: IR 态一变就立即发 ir_present (不等 500ms 遥测周期) — 数字孪生同步更快
    if (pres != g_ir_prev && mqtt.connected()) {
        mqtt.publish(sort::conveyorTeleTopic().c_str(),
                     sort::conveyorTele(conv.state(), conv.speed_mps,
                                        stepsLive(), "", "", pres ? 1 : 0,
                                        g_bin_dist_mm).c_str(), false);
    }
    if (pres && !g_ir_prev) {
        g_ir_prev = true;
        g_ir_count++;
        onIrEdge();
    } else if (!pres) {
        g_ir_prev = false;
    }

    pushTick();
    jogTick();
    cmdTimeoutTick();

    // 以太网/MQTT 重试 + 循环.
    if (!ethUp && millis() - lastEthTryMs > 2000) {
        lastEthTryMs = millis();
        tryStaticIp();
    }
    if (!mqtt.connected() && ethUp && millis() - lastMqttTryMs > 2000) {
        lastMqttTryMs = millis();
        mqttConnect();
    }
    mqtt.loop();

#if HL_I2C_ON
    hlTick();
#endif

    if (mqtt.connected() && millis() - lastTeleMs >= 500) {
        lastTeleMs = millis();
        mqtt.publish(sort::conveyorTeleTopic().c_str(),
                     sort::conveyorTele(conv.state(), conv.speed_mps,
                                        stepsLive(), "", "", pres ? 1 : 0,
                                        g_bin_dist_mm).c_str(), false);
        for (int n = 1; n <= 3; n++)
            mqtt.publish(sort::sorterTeleTopic(n).c_str(),
                         sort::sorterTele(push.active && push.bin == n ? "busy" : "ready",
                                          g_diverted[n - 1],
                                          push.active && push.bin == n
                                              ? push.mat : "").c_str(),
                         false);
    }

    while (Serial.available()) {
        char c = Serial.read();
        if (c == '\n') { onSerialCmd(consoleBuf); consoleBuf = ""; }
        else if (c != '\r') consoleBuf += c;
    }
}
