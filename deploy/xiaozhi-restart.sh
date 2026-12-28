#!/bin/sh
# 手动重启小智。用法：sh /data/xiaozhi/xiaozhi-restart.sh
sh /data/xiaozhi/xiaozhi-stop.sh
exec sh /data/xiaozhi/xiaozhi-start.sh
