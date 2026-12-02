# Kharon Monitor — PC 仿真

三页桌面仿真器，用来在 Android 版之前验证 MQTT / BLE / 灯光协议。

## 运行

```powershell
cd <repo-root>\zephyr-workspace\applications\app_sim
.\run_pc_sim.ps1
```

没有真实 PC 帧时可看演示：

```powershell
.\run_pc_sim.ps1 -Demo
```

只验证 UI 并截图：

```powershell
.\run_pc_sim.ps1 -Demo -SmokeTest -Tab pc -Screenshot ..\..\.work\app\pc.png
```

## 三页

- **灯光**：原生色轮、HEX、总开关、亮度、8 个预设、P1–P8。命令走 `d/s3-0001/down`，状态读 retained `d/s3-0001/up`。
- **PC**：优先 BLE（3 s 内新帧），其次 MQTT（5 s 内），都过期则离线。`cpu=0xFF` 会提示“PC agent 未运行”。点“扫描 BLE”会调用 `bleak` 扫 `6E400001-...` 服务。
- **云端**：同一套 96 B 帧，读 `sysmon/vps/<host>/frame`；`sysmon/vps/<host>/online` 的 LWT 用于离线判定。

## 依赖

- Python 3.12（`<python>`）
- `pillow`、`paho-mqtt`、`bleak`、`psutil`、`pyserial`
- 首次使用把 `monitor_config.example.json` 复制为 `monitor_config.json`，填 broker 和密码；`monitor_config.json` 不入库。`hub_ca.pem` 是公开 CA 证书，可入库。

## 数据源

- PC agent：`..\nrf52\sysmon_bridge\host\sysmon_agent.py --mqtt --no-serial --config ..\nrf52\sysmon_bridge\host\sysmon_mqtt_pc.json`
- VPS agent：同一脚本，`--role vps --host-id vps-main`，配置 `sysmon_mqtt_vps.json`
- BLE 透传：nice!nano `sysmon_bridge` 固件，NUS 服务，96 B 帧分片

## 已知限制

- BLE 代码按现有 GATT/分片实现，尚未接真实 nRF 板联调；Windows BLE 需要 `bleak`。
- Tk 仿真器只是协议/交互验证，不是最终 Android UI。
- App 账号 `kharon-monitor` 的密码在本机 `monitor_config.json`，不要外发。
