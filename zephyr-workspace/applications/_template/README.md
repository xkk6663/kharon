# applications\_template — 新建工程的骨架

模板只保留 **APP 自己的东西**；板级真相不在 APP 里。

```text
applications\_template\
├── CMakeLists.txt        ← 改 project() 名字
├── prj.conf              ← 应用级 Kconfig
├── app.yaml              ← APP 契约（kind / board_scope / requires）
└── src\main.c            ← 最小心跳，不依赖任何板级节点
```

## 新建一个 APP（3 步）

1. 复制模板到 `applications\<family>\<app>`；
2. 改 `CMakeLists.txt` 的 `project(<app>)` 和 `app.yaml` 的 `name`；
3. 在 `kharon-manifest/products/kharon/` 加产品 yaml，`root` 指向新 APP。

```powershell
Set-Location <repo-root>\kharon-ide
.\kharon.cmd run -p <product> --steps doctor --dry-run   # 先确认 target
.\kharon.cmd build -p <product>                          # 需要时才编译
```

## 加板 / 加外设的边界

- 板子上已有的 LED、按键、console、Flash/RAM、存储分区：写进
  `zephyr-workspace/kharon-boards/boards/<vendor>/<board>/`，**不要复制进 APP**。
- APP 独有的外设（例如某个实验台的 PWM 灯、CAN 回环、BLE HCI）才放在
  `applications/<family>/<app>/boards/<target>.overlay`。
- APP 不出现 `board.yml`、完整板级 DTS、`CMakePresets.json`。
- 需要多块板：同一个 APP 只写一份，产品 yaml 用 `targets[]` 绑定多个 `chip`。

## 命名规则

`boards/<target>.overlay` 的文件名 = 板目标下划线化：

```text
korvo1/esp32s31/hpcore          -> korvo1_esp32s31_hpcore.overlay
esp32s3_korvo/esp32s3/procpu   -> esp32s3_korvo_esp32s3_procpu.overlay
```

Zephyr 按 `west build -b <target>` 自动挑文件，不需要命令行再传
`-DDTC_OVERLAY_FILE`。

## 不要做的事

- 不要把 `CMakePresets.json` 从旧课程/旧工程抄进来；构建入口是 `kharon run`。
- 不要从 `applications/common` 或别的 APP 目录 `#include` 板级 dtsi；公共 C 代码走
  `elab-app-common` module。
- 不要在 `src/**` 写 `GPIOx_BASE`、`sys_read32`、固定 `.pin = <数字>`；那是
  `kind: lab` 的板级诊断才允许的内容。
