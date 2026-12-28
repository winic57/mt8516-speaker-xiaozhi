// esphome_ble_stub.cpp —— 叮咚主动 GATT 连接的明确拒绝边界
//
// 基础广播代理已在 ble_proxy.cpp + bt_stack_rpc.cpp 实现，只宣告被动扫描/原始广播。
// 主动连接、服务发现、读写和通知仍未实现：ble_gatt 的请求全部返回 false，
// api_server 对未实现的操作回错误，不伪造连接结果。
#include "ble_gatt.h"

namespace ble_gatt {
namespace {
uint8_t g_no_peer[6] = {0};
}
const char *state_name(State) { return "disabled"; }
bool request_connect(const uint8_t *, int, bool) { return false; }
bool request_disconnect() { return false; }
bool request_services() { return false; }
bool request_read(uint16_t) { return false; }
bool request_subscribe(uint16_t, bool) { return false; }
State state() { return kIdle; }
int conn_id() { return -1; }
const uint8_t *peer_mac() { return g_no_peer; }
uint64_t peer_addr_u64() { return 0; }
bool poll(Event *) { return false; }
void tick() {}
void on_stack_event(int, void *, void *, void *, void *) {}
void shutdown() {}
}  // namespace ble_gatt
