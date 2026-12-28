# 3.5mm AUX插入自动外放（仓库集成）

## 真机依据

依据外部只读报告《DINGDONG_AUX插入自动外放分析报告.md》与本项目真机测试：

- `/sys/class/switch/h2w/state`：`0`未插入，`1/2`为耳机/三段AUX线插入。
- `/sys/class/accdet/accdet/switch_attrs/switch_control`：写`0`切AUX外放通路并静音内置喇叭；写`1`恢复内置。内核dmesg分别记录`ear phone insert`/`ear phone plug out`。
- 只写这个accdet路由节点；不改mixer、功放增益、EQ、驱动或分区。原厂`dingdong`不运行也能工作。

不同个体/系统的`h2w`表现可能不同，部署前应只读观察实际插拔是否改变`h2w`与ACCDET中断，不能把某一台的现象外推到另一台。

## 仓库文件

- `deploy/aux_route/aux_auto.sh`：正式守护脚本，安装到`/data/xiaozhi/aux_auto.sh`。200ms轮询，只在目标路由变化时写一次；日志`/data/xiaozhi/aux_auto.log`，PID文件`/tmp/aux_auto.pid`。
- `deploy/boot/boot_init.sh`：完成自身`switch_control 0→1`初始化与7条路由校验之后启动AUX守护；启动失败只记日志，不影响语音/WebUI。脚本缺失时跳过。
- `deploy/deploy.ps1 -Mode boot`（或`-Mode all`）：安装脚本并设置可执行权限；同时处理原本没有原厂uart的新机，不再因缺少可备份文件而失败。

## 手动操作

```sh
# 启动（幂等，脚本自身也防重复）
start-stop-daemon -S -b -x /data/xiaozhi/aux_auto.sh
# 查看
cat /data/xiaozhi/aux_auto.log
cat /tmp/aux_auto.pid
cat /sys/class/switch/h2w/state
# 停止（停止后路由保持在最后一次状态；需要内置时手动写1）
kill "$(cat /tmp/aux_auto.pid)"
echo 1 > /sys/class/accdet/accdet/switch_attrs/switch_control
```

## 新机验收（2026-12-26 22:08–22:10）

新机（部署时ADB `JYZ24290`，重启后`JYZ4726`，MAC `<device-mac>`）两次实际插入/拔出：

```text
[12-26 22:08:37] ==== start pid=815 ====
[12-26 22:08:37] h2w=0 -> switch_control=1 ok
[12-26 22:08:44] h2w=2 -> switch_control=0 ok
[12-26 22:08:52] h2w=0 -> switch_control=1 ok
[12-26 22:09:00] h2w=2 -> switch_control=0 ok
[12-26 22:09:01] h2w=0 -> switch_control=1 ok
```

内核`ACCDET-eint`计数4，dmesg对应两次`plug in ++++`与两次`plug out ----`，脚本均跟随写入。当前未插线，`h2w=0`、路由为内置`1`。听感（仅外接响/内置静音）由用户在设备上确认。

## 仓库版冷启动验收（2026-12-26 22:24）

部署仓库版并整机重启后，开机日志：`AUX自动路由已启动 pid=681（日志=/data/xiaozhi/aux_auto.log）`；仓库版日志`[08-09 10:48:34] ==== start pid=681 ====`、`h2w=0 -> switch_control=1 ok`。核心PID721/WebUI PID703同时正常启动，证明自启链生效，不依赖手工临时脚本路径`/data/esphomevoice`。
