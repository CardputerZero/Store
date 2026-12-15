# 自动化测试规则
在重构，或者修改 AppStore 代码时，需要完成下面的使用体验测试。

## sdl 测试
- 测试软件打开关闭要正常，不能出现段错误，卡顿。
- 打开后有网络情况下，网络检查要正常

## 设备上测试
- 安装正在运行、postinst 执行 `systemctl --user restart APPLaunch.service` 时，安装继续完成；重启 APPLaunch 后安装助手仍在独立 system scope，重开 Store 自动收尾并清掉 pending。
- 进度页按 Back/Esc（短按）取消：helper 和 dpkg 停止，状态符合取消结果，不残留后台安装。
- 进度页长按 Esc 退出 Store：安装助手启动后退出，安装继续在后台完成，重开 Store 自动刷新并显示已安装；准备/下载阶段退出则取消下载。
- 老设备半配置 pending 在新 Store 里点 Repair：Repair 在 APPLaunch cgroup 外完成 `dpkg --configure` 或回滚，pending 清理。
- 安装中/安装后检查 `systemctl list-units --all 'run-*'` 无残留临时 scope，`free -m`、zram、RSS、CPU 和 `dmesg` 无 OOM，完成后内存回落。
