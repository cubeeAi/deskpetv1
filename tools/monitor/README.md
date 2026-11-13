# 串口日志监视

在项目根目录的 PowerShell 中运行，默认 COM5、115200 baud。脚本实时显示日志，自动保存无颜色的 UTF-8 文本到 `build/logs/deskbuddy-COM5-时间.log`，按 Ctrl+C 停止并释放串口。普通监视不主动重启设备。

```powershell
.\tools\monitor\monitor.ps1
```

终端按 ESP-IDF 等级着色：ERROR 红、WARN 黄、INFO 绿、DEBUG 青、VERBOSE 灰。默认自动检测终端，输出被重定向时不加颜色；用 `-Color always` 强制启用，`-Color never` 关闭。文件始终是纯文本。

重启抓取启动日志，或只记录指定秒数：

```powershell
.\tools\monitor\monitor.ps1 -Port COM5 -Reset
.\tools\monitor\monitor.ps1 -Port COM5 -DurationSeconds 60
.\tools\monitor\monitor.ps1 -Port COM5 -LogPath .\build\logs\ota-test.log
```

显式日志路径已存在时拒绝覆盖，请换一个文件名。监视期间串口被独占；烧录前先按 Ctrl+C 停止。串口被其他程序占用或设备断开时，脚本报告错误并保留已保存的日志。

入口自动寻找 ESP-IDF Python、项目烧录包共享运行时或系统 Python，要求已有 pyserial；`-Reset` 另需 esptool。可用 `-Python` 指定解释器，不会自动安装软件或修改全局环境。

此工具采集串口文本，ESP-IDF 的异常地址解析仍使用 `idf.py -p COM5 monitor` 和匹配的 ELF。

## 连续挂测

设备连接到采集电脑后，先关闭网页串口监视器和其他占用串口的程序。将下面的 `COM5` 改成实际端口，在项目根目录运行。示例持续采集三天；省略时长则运行到 Ctrl+C。

```powershell
.\tools\monitor\monitor.ps1 -Port COM5 -Soak -DurationSeconds 259200
```

挂测模式逐行添加带时区的电脑接收时间，保留设备原始的启动后毫秒数，便于和服务器日志对齐。`# COLLECTOR` 表示电脑端采集事件，包括连接、串口错误、重试和停止；Wi-Fi、MQTT 和复位原因仍来自固件自身日志。它不会额外请求设备遥测或下发业务指令。

普通监听和挂测默认都不主动重启设备。只有明确指定 `-Reset` 才在首次成功打开串口后复位一次；串口断开重连时不会再次主动复位。设备进入 AP 后应保持采集窗口打开，再完成配网，以记录恢复过程。

串口掉线或暂时被占用时，每三秒尝试重新打开同一端口，等待时间计入总采集时长。设备重新枚举成其他 COM 号时，需要停止并用新端口重新启动。文件创建或写入失败会停止采集并报错；已保存日志保留。整个采集期间均未成功打开串口时，结束返回失败。

每次运行在 `build/logs/soak-COM5-时间/` 下创建独立目录。跨日或文件达到约 16 MiB 时自动分卷，默认最多保留本次会话的 32 个文件，容量约 512 MiB；超限只删除本次会话创建的最旧分卷，其他会话保留。停止后需自行归档或清理整个会话目录。可按实际日志量调整目录和保留容量：

```powershell
.\tools\monitor\monitor.ps1 -Port COM5 -Soak -LogDirectory D:\CubeeLogs -MaxLogMiB 16 -MaxLogFiles 64
```

`-LogPath` 用于普通单文件监听，与 `-Soak` 不兼容。`-ReconnectDelaySeconds` 可调整重连间隔，须为正数。

挂测期间保持电脑供电、关闭自动睡眠，并记录设备编号、实际运行固件版本、网络环境和人为操作时间。USB 供电中断仍会影响设备运行；采集脚本只能在串口恢复后续采。每次复现命令超时，保留操作前后的日志，并与平台的命令时间、reqId 和上下线记录对照；仅有静置日志不足以验证命令链路稳定性。

脚本回归测试不打开真实串口，可用带 pyserial 的 Python 执行：

```powershell
python -m unittest discover -s tools/monitor -p 'test_*.py'
```
