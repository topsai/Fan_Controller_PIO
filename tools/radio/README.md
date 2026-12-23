# ESP-NOW V3 本地配钥与重建

每套接收器、C3 和 S3 共用一个随机 PMK。两条链路各用独立的 16 字节 LMK 和 32 字节 HMAC 密钥。不同套设备不要共用此文件。

## 首次配钥

仅在可信、非同步的私有工作目录中执行。以下 PowerShell 示例使用本机路径：

```powershell
$root = 'C:/Users/John/Desktop/Code/Fan_Controller_PIO'
git -C $root check-ignore -v include/radio_keys_local.h
```

确认输出匹配仓库的忽略规则后再运行：

```powershell
python "$root/tools/radio/provision.py"
$LASTEXITCODE
```

返回 0 表示已创建，已有文件时返回 1 且不覆盖。脚本不打印密钥。Windows 下检查并限制文件 ACL，仅允许构建用户、系统和管理员访问。加密离线备份 `include/radio_keys_local.h`，不要强制添加到 Git。不要分享预处理输出、构建缓存、ELF、固件或包含该文件的目录压缩包。该头文件包含两对密钥，应将构建产物按整套密钥保密。

## 重建与轮换

- 同一套设备重建：在构建前恢复原密钥文件，清理旧构建缓存，使用同一份文件分别重建接收器、C3 和实际使用的 S3 版本。不要为每台设备分别生成。
- 丢失、泄露或更换设备：断开动力，在新的私有工作目录生成新密钥，清理并重建整套固件，全部更新。旧固件不能继续使用。先在无动力台架验证双向通信、错配拒收和失联保护。
- 缺少头文件时三个接口都返回 false；保留本地 HIL 路径，不回退到明文、默认密钥或旧协议。带密钥的 HIL 产物同样需要保密。

## 调用约定

`s3=false` 选 C3，`true` 选 S3。接收端按已绑定的来源 MAC 选对，不信任包内身份。ESP-NOW 初始化后、添加每个 peer 前调用 `configureRadioPeer(peer, s3)`，失败则停止该无线链路。

V3 包使用紧凑布局，最后是 `uint8_t tag[16]`。发送端先填好所有字段和 CRC，再调用 `radioSign(p, s3)`，失败禁止发送。接收端先检查来源和精确长度，再用 `radioVerify(p, s3)` 校验。认证覆盖除 tag 外的完整字节（含 CRC），取 HMAC-SHA256 前 16 字节。验证失败不得更新状态或续期。认证不防重放，调用方仍须检查会话、序号和时效。

离线测试使用临时密钥、主机 g++ 和 ESP-NOW / mbedTLS 测试替身，不读取真实密钥，不验证硬件：

```powershell
python -m unittest discover -s "$root/hil/tests" -p test_radio_keys.py -v
```
