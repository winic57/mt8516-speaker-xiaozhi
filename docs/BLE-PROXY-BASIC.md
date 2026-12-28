# 基础 BLE 广播代理（仅被动扫描）— 2026-12-26

## 范围

用户授权在叮咚真机测试蓝牙，并明确“GATT 不用着急，先做基础代理”。本版交付的是 ESPHome `bluetooth_proxy` 的**被动扫描 + 原始广播转发**，供 HA 发现/消费 BLE 广播；不实现主动 GATT 连接、服务发现、读写、Notify、配对或远端缓存。

版本：核心 `0.11.0-dingdong.1`，stripped 2,355,920 B，SHA-256 `77FAB9F8A9C6B2BD639862F98598C0DBD438B6192AAEFF840D12527037DC655F`。WebUI 未改，仍 `0.2.3-dingdong.6`。

## 配置与回滚

- 新配置项 `/data/xiaozhi/xiaozhi.conf`：`bt_proxy=1` 开启，默认 `0`；要求 `esphome=1`，否则配置校验会关闭代理。关闭并重启核心即不宣告、不注册 RPC、不扫描。
- 设备启用前备份：`/data/xiaozhi/xiaozhi.conf.bak-pre-bt-proxy`；回滚可恢复备份，或把 `bt_proxy` 改0后重启。本次仅设备 `/data` 配置新增1行，未动 rootfs/内核/固件分区。
- 运行条件：保留原厂 `btservice` 和 `/dev/stpbt`，不调用直连 `c_btm_*` 上电/初始化，不停止任何原厂服务。

## 实现

- `src/bt_stack_rpc.cpp` / `src/bt_stack.h`：只通过 `libmtk_bt_service_client.so` 的 `a_mtkapi_*` RPC，`service_init → gattc_base_init(128槽回调表) → register_app → scan`。RPC槽2/15接原始广播，校验MAC与AD TLV后交给环形缓冲；其余槽为空操作。
- `src/ble_proxy.cpp`：移植X1已验证的订阅状态机、1024条无锁环形缓冲、批量poll和30秒计数。`feature_flags()` 仅返回 `BLE_FEATURE_PASSIVE_SCAN | BLE_FEATURE_RAW_ADVERTISEMENTS`（0x21）；**不宣告** `ACTIVE_CONNECTIONS`/`REMOTE_CACHING`，避免HA发V3连接请求。
- `src/esphome_ble_stub.cpp`：只保留 `ble_gatt` 拒绝桩，所有主动连接/读写请求返回失败，不伪造设备。
- `src/esphome_backend.cpp`：初始化配置；主循环在启用时调用 `ble_proxy::tick_retry()` 与 `api_server.flush_ble_advertisements()`。原 `api_server/messages` 已有的ESPHome广播订阅/上报协议不改。
- `src/xz_config.*`：新增持久开关 `bt_proxy`。

### 原厂RPC缺陷与最小规避

独立探针证明 RPC 能初始化并收到真实广播，但原厂 `libmtk_bt_service_client.so` 的经典蓝牙 GAP inquiry-response 包装器（文件偏移约0xc254）把第三个参数当函数指针调用，实测跳到未映射低地址 `0x44f6cc` 导致客户端SIGSEGV；BLE原始广播回调在崩溃前已完整返回。

`bt_stack_rpc.cpp` 安装严格限定的 SIGSEGV 处理器：仅当 LR 低12位为0x274且 PC < 0x10000000 时，将PC恢复到LR并令返回值为-3，等价于跳过这个未使用的经典蓝牙可选回调；其他任何SIGSEGV恢复默认并重新抛出，不吞掉真实程序错误。跳过次数有原子计数。此规避依赖2019原厂库的已测版本布局，升级固件后必须重验。

风险：RPC注册后原厂 btservice 持有客户端进程内静态回调表。测试探针异常退出时 btservice 未崩溃但回调失效；每次探针崩溃后都重启清理。正式核心运行期间必须保持进程常驻；若核心崩溃/被强杀，建议重启设备后再依赖BLE代理，不能把热重启后的代理稳定性视为已验收。

## 真机证据

### 独立探针（ignored artifacts/raw/bt_probe）

- 首轮未导出符号/未规避：RPC初始化与scan ret=0，收到真实广播后在原厂GAP包装器崩溃；btservice仍存活。
- 第五版只读探针加精确跳过：运行约7分钟至设备重启，持续收到真实广播，跳过计数递增，btservice/核心/WebUI保持存活。日志 `run5.log`。
- 早期探测确认只读原始广播包含真实厂商数据（Minew/iBeacon类、RSSI变化），不是伪造数据。

### 正式核心冷启动

设备由ADB重启清除全部探针回调后，核心PID637、WebUI624、btservice258。核心日志：

```text
[I] esphome: 基础蓝牙代理已启用（仅被动扫描/原始广播；GATT主动连接不支持）
[I] esphome: API 就绪 ... version=0.11.0-dingdong.1
[api] client connected: <lan-ip> (total=1)
[api] device_info request
[api] subscribe ble advertisements flags=0x1
[ble] 订阅者 1 个
[bt] rpc service_init ret=0
[bt] rpc gattc_base_init ret=0
[bt] rpc register_app ret=0 client_if=4
[bt] rpc scan ret=0
[ble] HA 订阅 → scan ret=0
[bt] skipped vendor GAP inquiry callback
[ble] 30s 广播：收到 81 条，交给 HA 81 条（累计 81/81）
[ble] 30s 广播：收到 69 条，交给 HA 69 条（累计 150/150）
[ble] 30s 广播：收到 70 条，交给 HA 70 条（累计 220/220）
[ble] 30s 广播：收到 82 条，交给 HA 82 条（累计 302/302）
[ble] 30s 广播：收到 67 条，交给 HA 67 条（累计 369/369）
[ble] 30s 广播：收到 100 条，交给 HA 100 条（累计 469/469）
```

连续约5分钟六个统计窗口共469条入队/交给HA，无丢弃。日志副本 ignored `artifacts/raw/bt-product-stdout*.log`。

### 真实HA侧

- `/api/config/config_entries/entry`：`domain=bluetooth,title=dingdong-mini2-00a4ab (<device-mac>),state=loaded,source=integration_discovery,entry_id=01MAS16RFF228M91MSEAPXZ8MB`。ESPhome集成条目仍loaded。
- HA WebSocket `bluetooth/subscribe_scanner_details(config_entry_id=...)` 返回：
  ```json
  {"source":"<device-mac>","connectable":false,"name":"dingdong-mini2-00a4ab (<device-mac>)","adapter":"dingdong-mini2-00a4ab","scanner_type":"remote"}
  ```
- `bluetooth/subscribe_scanner_state` 返回 `source=<device-mac>,current_mode=null,requested_mode=null`；HA仍正常消费被动广播，本期未实现主动模式切换。
- 12秒 `bluetooth/subscribe_advertisements` 原始订阅中，实际收到 `source=<device-mac>` 的解析广播：`address=<mac>,rssi=-88,connectable=false,manufacturer_data={'911':...},service_data={'0000fdaa-...':...}`。同一时段另一台X1代理事件更多，未混算为叮咚业绩。

### 共存与未验部分

- 启用后核心PID637保持运行；真实HA `connected/subscribed=true`，Sendspin随后重连并完成时钟同步；btservice保持原PID258。`/data`可用约2.8MiB，未增加持久大文件。
- 本次未重新做“BLE持续扫描同时真实AirPlay/双讲”的听感/实时性测试；只确认核心/HA/Sendspin控制面保持在线。
- 未测试：HA退订/重载后停扫与重扫、核心崩溃自愈后重新注册RPC、长时间（小时级）内存/稳定性、主动扫描模式、GATT主动连接/读写/通知/配对。
- 用户要求先完成基础代理，以上主动GATT能力仍未实现，不能宣称完整ESPHome蓝牙代理全部功能。
