// ble_gatt.h —— BLE GATT 客户端状态机（对应 ESPHome bluetooth_proxy 的主动连接侧）
//
// 与 ble_proxy 的分工
// -------------------
//   ble_proxy：被动扫描 → 广播转发（A 期功能，接口不变）
//   ble_gatt ：主动连接 → 服务发现 → 读 → 订阅 → 收通知（B 期新增）
//   两者共用 bt_stack 提供的那一份直连栈和同一张 20 槽回调表。
//
// 三条硬约束（都是实测踩出来的，不靠自觉）
// ----------------------------------------
//   1. 命令队列严格串行。协议栈内部 `bta_gattc_enqueue` 一次只允许一条在飞，
//      上一条没响应时新请求只会排队；对端不回（例如需要绑定的特征值）会一直堵到
//      28 秒 ATT 超时并主动断链。所以这里维护一条队列，一条在飞，超时 25 秒强杀。
//   2. `open` 的 is_direct 必须传 1。传 0（后台连接模式）时 open 照样返回 0，
//      但控制器根本不发建链请求，且会污染后续所有尝试（2026-11-13 实测）。
//   3. 回调线程只做 memcpy 入队，重活全在主循环 poll 里做。
//
// 结构布局来源
// ------------
//   连接/读/通知三种结果结构是**实测确认**（_bt_rev/B期_API规格.md §3.3 §3.4）。
//   服务发现（槽 4）的字段偏移来自反汇编（0x18060 附近的搬运循环）+ 日志字段对照，
//   属于推断；首次上机会把原始字节打进日志，届时逐字段校正。
#ifndef X1VA_BLE_GATT_H
#define X1VA_BLE_GATT_H

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ble_gatt {

enum State {
  kIdle = 0,
  kConnecting,
  kDiscovering,
  kReady,
  kClosing,
};

const char *state_name(State s);

// ---- GATT 数据库（服务 → 特征值。描述符本期不上报，HA 侧不强制要求）----
struct Desc {
  uint16_t handle = 0;
  uint8_t uuid[16] = {0};
};
struct Char {
  uint16_t handle = 0;
  uint8_t uuid[16] = {0};  // 128 位，大端（UUID 字符串的十六进制逐字节）
  uint8_t properties = 0;
  // CCCD（0x2902）的句柄。服务发现时若找到就填，否则退回 handle+1（实测手机是 +1）
  uint16_t cccd_handle = 0;
  std::vector<Desc> descs;
};
struct Service {
  uint16_t handle = 0;
  uint8_t uuid[16] = {0};
  std::vector<Char> chars;
};

// ---- 主循环取出的事件 ----
enum EventKind {
  kEvConnected = 0,   // 69：connected=true
  kEvDisconnected,    // 69：connected=false
  kEvServices,        // 71 + 72（发完服务列表再发 done，由 api_server 分两帧发）
  kEvRead,            // 74
  kEvNotify,          // 79
  kEvSubscribed,      // 84
  kEvError,           // 82
};
struct Event {
  EventKind kind = kEvError;
  int error = 0;              // kEvError / kEvConnected 的错误码
  uint16_t handle = 0;        // kEvRead / kEvNotify / kEvSubscribed / kEvError
  uint16_t mtu = 0;
  std::vector<uint8_t> data;  // 读值 / 通知数据
  std::vector<Service> services;
};

// ---- HA 下发的请求（api_server 调用）----
// 返回值：true = 已入队；false = 立即拒绝（状态不对），err 给出原因
bool request_connect(const uint8_t mac[6], int addr_type, bool with_cache);
bool request_disconnect();
bool request_services();
bool request_read(uint16_t handle);
bool request_subscribe(uint16_t handle, bool enable);

State state();
int conn_id();
// 当前连接的对端 MAC（6 字节，未连接时全 0）。HA 用 uint64 表示地址
const uint8_t *peer_mac();
uint64_t peer_addr_u64();

// 主循环调用：推进队列/超时，取出一个事件。没有事件返回 false
bool poll(Event *out);
// 主循环调用：推进状态机（发下一条命令、检查超时）。poll 内部会调，无需单独调用
void tick();

// bt_stack 的 GATT sink 入口（协议栈线程调用）。
// a/b/c/d 是库给的四个寄存器参数，语义按槽不同（见 bt_stack.h）：
//   槽 0  a = 标量（1=已连接 / 2=已断开），不是指针 → conn_id 调 get_connect_result_info 取
//   槽 4  a = {int conn_id; int count; void *recs}
//   槽 9  a = 通知结构（636B）；槽 10 a = 读结果结构（620B）
void on_stack_event(int slot, void *a, void *b, void *c, void *d);

// 退出前主动断开，避免控制器停在"正在连接"状态污染后续尝试
void shutdown();

}  // namespace ble_gatt

#endif  // X1VA_BLE_GATT_H
