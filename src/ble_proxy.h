// ble_proxy.h —— 蓝牙代理（ESPHome bluetooth_proxy）的代理侧
//
// 分工（2026-11-13 改）：栈的加载/上电/回调表全部在 bt_stack（直连 libbt-mw）。
// 本模块只剩「扫描开关 + 环形缓冲 + 批量上报」，不再碰 dlopen / on_off / 固件版本判断。
// 历史：2026-11-08 ~ 11-12 曾用 RPC（libmtk_bt_service_client + btservice + x1bt_env），
// 因 B 期 GATT 要独占 /dev/stpbt，整条 RPC 路线已废弃（见 bt_stack.h 顶部说明）。
//
// 目标：把 MTK 回调拿到的 BLE 广播（MAC/RSSI/raw AD）交给 api_server 打包成
//       BluetoothLERawAdvertisementsResponse(93) 发给 HA。
#ifndef X1VA_BLE_PROXY_H
#define X1VA_BLE_PROXY_H

#include <cstdint>
#include <string>
#include <vector>

#include "messages.h"

namespace ble_proxy {

struct Config {
  bool enabled = false;    // 开机默认值；实际由 /data/x1va/bt_proxy_enabled 决定
  int scan_mode = 0;       // 0=passive 1=active
  int batch_ms = 200;      // 批量上报间隔
  int max_batch = 10;      // 单包最多几条
  int max_per_sec = 100;   // 限流
  int dedup_sec = 0;       // 同 MAC 去重窗口（0=不去重）
  // 扫描窗口/间隔（毫秒）。**默认 0 = 不设，用协议栈默认**。
  // 2026-11-19 实测：默认占空比本来就低；改成 100/30 反而把广播量从 16 行/秒
  // 提到 49 行/秒、CPU 升高 ⇒ 默认保持不改，需要时再用配置项调。
  int scan_interval_ms = 0;
  int scan_window_ms = 0;
  bool fake_source = false;  // A1 阶段：用内置假数据，不碰 MTK
};

void set_config(const Config &c);
const Config &config();

// 开关（HA switch 控制）。关闭时只停扫描，不下电（芯片保持上电，便于下次秒开）
void set_enabled(bool on);
bool enabled();

// HA 订阅状态（MSG_SUBSCRIBE_BLE_ADVERTISEMENTS_REQUEST / Unsubscribe）
void set_subscribed(bool on);
bool subscribed();

// 确保栈就绪（内部调 bt_stack::ensure_ready，首次会阻塞约 3 秒）。
// 失败返回 false，原因用 bt_stack::fail_reason() 取。
bool start_agent();
void stop_agent();

// MTK 回调线程调用：把一条广播塞进环形缓冲（SPSC，无锁，只 memcpy）
void on_adv(const uint8_t mac[6], int32_t rssi, uint8_t addr_type, const uint8_t *data,
            size_t len);

// 主循环调用：取出最多 max_batch 条。返回 false = 没有数据。
bool poll(std::vector<api::BleRawAdv> *out);
// 退订/关闭/停止代理时丢弃尚未上报的旧广播，防止重订阅收到上一轮残留。
void clear_pending();

// A1 假数据：订阅且开启时，每个 batch_ms 产生一组固定广播（用于协议层联调）
void tick_fake();

// 主循环调用：开机竞态重试（register_app 失败 → 每 5s 一次，最多 6 次）
void tick_retry();

// 状态
uint32_t scanner_state();     // api::BleScannerState
uint32_t feature_flags();     // 未启用时返回 0（HA 就不会当它是蓝牙代理）
std::string mac_string();     // 本机 BT MAC（能力应答里要带；拿不到就空串）
uint64_t dropped();           // 环形缓冲溢出计数

}  // namespace ble_proxy

#endif  // X1VA_BLE_PROXY_H
