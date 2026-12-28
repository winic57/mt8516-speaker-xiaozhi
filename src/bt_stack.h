// bt_stack.h —— 叮咚基础 BLE 代理使用的最小原厂 RPC 后端（仅被动广播扫描）
//
// 2019 btservice 独占 /dev/stpbt，不能停它，也不能在本进程再次 c_btm_*base_init。
// 这里只调用 libmtk_bt_service_client 的 a_mtkapi_* RPC，把广播回调表交给原厂服务。
// 不实现主动连接/GATT；上层 ble_gatt 仍由 esphome_ble_stub.cpp 明确拒绝。
#pragma once

#include <cstddef>
#include <cstdint>

namespace bt_stack {

using AdvSink = void (*)(const uint8_t mac[6], int32_t rssi, uint8_t addr_type,
                         const uint8_t *data, size_t len);

enum FailStage {
  kFailNone = 0,
  kFailDlopen,
  kFailServiceInit,
  kFailGattcInit,
  kFailRegisterApp,
};

void set_adv_sink(AdvSink fn);
bool ensure_ready();
int scan_start();
int scan_stop();
int scan_set_params(int interval_ms, int window_ms);
FailStage fail_stage();
const char *fail_reason();
uint32_t skipped_vendor_gap_callbacks();

}  // namespace bt_stack
