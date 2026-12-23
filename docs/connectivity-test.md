# V3 串口 HIL 连通性测试

仅使用刷有 V3 HIL 固件的接收端和遥控器，在无动力台架上运行。先断开动力负载，确认硬件输出已锁定，关闭占用串口的监视器。使用安装了 `hil/requirements.txt` 依赖的 Python，在仓库根目录执行。以下端口仅作示例。

## 默认 10 秒

单遥控器根据 HIL 角色自动识别 C3 或 S3：

```powershell
python tools/diagnostics/link_test.py --receiver-port COM4 --remote-port COM5
python tools/diagnostics/link_test.py --receiver-port COM4 --remote-port COM3
```

双遥控器要求 `--remote-a` 为 C3，`--remote-b` 为 S3：

```powershell
python tools/diagnostics/link_test.py --receiver-port COM4 --remote-a COM5 --remote-b COM3
```

## 显式运行 30 分钟

```powershell
python tools/diagnostics/link_test.py --receiver-port COM4 --remote-port COM5 --long
python tools/diagnostics/link_test.py --receiver-port COM4 --remote-a COM5 --remote-b COM3 --long
```

默认波特率 115200。可用 `--duration` 指定秒数，超过 10 秒需同时指定 `--allow-long`。`--interval` 指定采样周期，默认 1 秒，不是控制帧间隔。

## 每轮检查

1. 启动时对各设备发送 `OUTPUTS LOCK` 和 `RESET`，核对角色和锁定状态。全程不解锁硬件。每次读取 `STATUS` 都要求 `outputs_unlocked=false`，接收端 `actual_outputs.pwm=76`，遥控器 `actual_outputs.radio_send=false`。
2. 每轮重新建立软件授权。以 C3 为例，连续发送三次 `REMOTE CONTROL c3 0 1 0 8`（锁定、回中），再发送一次 `REMOTE CONTROL c3 0 1 0 0`（回中申请授权）。相邻帧间隔不得超过 80 ms。检查 `active_controller`、最后接受的序号、`connected=true`、`drive_enabled=true` 和 `source_locked=false`。这里的授权只针对模拟控制源，硬件仍锁定。
3. 双机从 C3 开始。另一来源先发一帧普通锁定回中包，原来源及已接受序号必须不变。随后挑战者连发三帧标志为 9 的锁定接管包，再发标志为 0 的回中包，核对新来源和授权。下一轮反向切换。
4. 电脑向每台遥控器独立发送 `STATUS FRAME <hex>`。按 `include/protocol.h` 打包 47 字节小端 V3 状态帧，含两个 32 位序号、非零模拟会话和 CRC-8。仅本地 HIL 注入忽略 16 字节认证标签，此处填零。检查 `connected=true` 和 `accepted_sequence` 回显。

## 结果边界

`PASS` 仅表示各轮 USB 串口注入及状态检查通过。默认采样间隔超过接收端 150 ms 控制超时，轮间允许进入失效保护，不代表连续持有授权。双机收到的是独立合成的状态，不是真实主备回传。测试不验证 ESP-NOW 射频连通性、无线认证、丢包率、实际 PWM 波形或负载响应。
