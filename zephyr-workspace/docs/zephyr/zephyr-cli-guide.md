# Zephyr 命令行完全指南（kharon 工作区）

> 适用工作区：`C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace`
> 文中所有命令都在本机实测过（west v1.5.0 / Zephyr SDK 1.0.1 / Python 3.12.4）；标了「未实测」的条目是照 `--help` 或 runner 源码写的。
> 维护提示：改 `.vscode/zephyr-ide.json`、`launch.json` 这类 JSON 一律用 UTF-8 **无 BOM** 写，PowerShell 的 `Set-Content -Encoding UTF8` 会加 BOM，插件 `JSON.parse` 直接失效。
>
> **配套教程（同一个 `docs\` 目录）**：`README.md`（目录 + 三条阅读顺序）→ `18-现状校准-2026-11-20.md`（路径 / 分支 / 环境入口的现状总表，**先读**）→ `01`–`05`（版本、环境、取码、编译、烧录）→ `15-Zephyr跨芯片\`（换板四件套）。
> 图示：`assets/workspace-topology.svg`（一份源码、三处入口、一处产物）、`assets/branch-reality.svg`（main 与 pr-s31 的差别）、`assets/build-flash-flow.svg`（构建到烧录的数据流）。

---

## 0. 30 秒上手

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace
. .\tools\zdev.ps1 f411_dac_adc      # 激活 venv + 切到该 app 目录

west build -b blackpill_f411ce -d "C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\build\stm32f4\f411_dac_adc\pwm_adc" .
west flash -d "C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\build\stm32f4\f411_dac_adc\pwm_adc" `
           -r openocd --config "C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\tools\openocd\stm32f4-dap.cfg"
```

三件事必须记住，否则一定踩：

1. **`-d` 指构建目录**，本仓库习惯是 `build/<族>/<app>/<变体>`；不写 `-d` 会落到 `build\_cli\<app>`（见 §4）。
2. **`west flash` 必须带 `-r openocd --config <你的 dap.cfg>`**；不带会用板级默认配置（F411 板级的默认 runner 甚至不是 openocd，见 §8）。
3. **`west debug` / `debugserver` 同理**，不带 `--config` 会加载板级 ST-Link 配置，DAP-Link 必然 `Error: open failed`。

---

## 1. 环境地图

| 角色 | 路径 | 说明 |
|---|---|---|
| 工作区根 | `C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace` | `west topdir` 的输出；`.west/config` 在这里 |
| Zephyr 源码 | `...\zephyr-workspace\zephyr` | `ZEPHYR_BASE` |
| 自研板 module | `...\zephyr-workspace\kharon-boards` | `EXTRA_ZEPHYR_MODULES` 指向它，含 `boards/`、`zephyr/module.yml` |
| 应用 | `...\zephyr-workspace\applications\` | `stm32f4` / `stm32f1` / `esp32s3` / `esp32s31` / `_template` |
| 构建产物 | `...\zephyr-workspace\build\` | `build/<族>/<app>/<变体>`；CLI 默认目录是 `build\_cli\<app>` |
| Python 虚拟环境 | `...\kharon-ide\.deps\venv` | west / esptool / pyocd / pyserial 都在这里 |
| cmake / ninja / ccache | `...\kharon-ide\.deps\tools\{cmake,ninja,ccache}` | 已在用户级 PATH |
| SDK | `C:\Users\xiao1\zephyr-sdk-1.0.1` | `ZEPHYR_SDK_INSTALL_DIR`；ARM / Xtensa-S3 / RISC-V 三套工具链 |
| openocd | `C:\Users\xiao1\zephyr-sdk-1.0.1\hosttools\openocd\bin\openocd.exe` | 0.12.0-g91bd278 |
| 调试器配置 | `...\zephyr-workspace\tools\openocd\stm32f4-dap.cfg`、`stm32f1-dap.cfg` | CMSIS-DAP + SWD，替代板级 ST-Link 配置 |
| 环境切换脚本 | `...\zephyr-workspace\tools\zdev.ps1` | 见 §2 |

用户级环境变量（HKCU，已指向 kharon）：

```
ZEPHYR_BASE               = ...\kharon\zephyr-workspace\zephyr
ZEPHYR_SDK_INSTALL_DIR    = C:/Users/xiao1/zephyr-sdk-1.0.1
ZEPHYR_TOOLCHAIN_VARIANT  = zephyr
EXTRA_ZEPHYR_MODULES      = ...\kharon\zephyr-workspace\kharon-boards
CCACHE_DIR                = ...\kharon-ide\.deps\ccache
```

PATH 头部已含 `venv\Scripts`、cmake、ninja、ccache、arm gcc。**因此任何新开的终端都能直接用 `west`**，不必先激活 venv。

---

## 2. 进入开发环境

### 2.1 方式 A：什么都不做（推荐日常）

新开 PowerShell，直接：

```powershell
west --version        # West version: v1.5.0
west topdir           # C:/Users/xiao1/Desktop/ELAB/kharon/zephyr-workspace
```

west 会从当前目录向上找 `.west`，所以**在 `applications\...\<app>` 里跑也一样能找到工作区**。

### 2.2 方式 B：激活 venv（想要 `(.venv)` 前缀、要跑 pip/esptool）

```powershell
. C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts\Activate.ps1
```

注意是「点 + 空格 + 路径」。激活后 `python`、`esptool`、`pyocd`、`pyserial-miniterm` 都指向 venv 内的版本。

### 2.3 方式 C：一键脚本 `tools\zdev.ps1`

```powershell
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace

. .\tools\zdev.ps1                          # 只激活，留在当前目录
. .\tools\zdev.ps1 f411_dac_adc             # 激活 + cd 到 applications\stm32f4\f411_dac_adc
. .\tools\zdev.ps1 stm32f4/f411_dac_adc     # 族名/应用名精确指定（重名时用）
```

输出示例（实测）：

```
venv        : C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv
ZEPHYR_BASE : C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\zephyr
west        : ...\.deps\venv\Scripts\west.exe
west topdir : C:/Users/xiao1/Desktop/ELAB/kharon/zephyr-workspace
cwd         : ...\zephyr-workspace\applications\stm32f4\f411_dac_adc
```

> 必须是点调用（`. .\tools\zdev.ps1`），否则激活和 `cd` 不会留在你的终端里。
> 脚本刻意写成纯 ASCII —— Windows PowerShell 5.1 按 ANSI 读无 BOM 的 UTF-8 脚本，中文会把引号解析崩。

### 2.4 VS Code 集成终端

`.vscode/settings.json` 里已配好：

```json
"terminal.integrated.profiles.windows": {
  "Zephyr (kharon venv)": { "source": "PowerShell", "args": ["-NoExit", "-ExecutionPolicy", "Bypass", "-Command", ". '<venv>\\Scripts\\Activate.ps1'"] }
},
"terminal.integrated.defaultProfile.windows": "Zephyr (kharon venv)"
```

开终端即已激活，提示符前带 `(.venv)`。
**在对应 app 里开终端**：资源管理器右键 `applications\...\<app>` → 「在集成终端中打开」，cwd 就是该 app。

> 插件自带的 "Zephyr IDE Terminal" 是个空 profile（源码 `new TerminalProfile({name:"Zephyr IDE Terminal"})`，不带 shell、不带 env），不会激活 venv，别指望它。

---

## 3. 一个工程的完整生命周期（f411 实测）

```powershell
# 0) 进环境并定位到 app
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace
. .\tools\zdev.ps1 f411_dac_adc
$BD = "C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\build\stm32f4\f411_dac_adc\pwm_adc"

# 1) 首次配置 + 编译
west build -b blackpill_f411ce -d $BD .
#    产物：$BD\zephyr\zephyr.elf / .hex / .bin / .stat

# 2) 改代码后增量编译
west build -d $BD .
#    → ninja: no work to do.（没改动）或只重编改动的文件

# 3) 全量重编（改了 Kconfig/设备树/新增文件、或构建目录状态可疑时）
west build -p always -d $BD .

# 4) 烧录（DAP-Link + SWD）
west flash -d $BD -r openocd --config C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\tools\openocd\stm32f4-dap.cfg
#    → wrote 32768 bytes in 1.544009s（实测）

# 5) 调试：起 GDB 服务端
west debugserver -d $BD -r openocd --config C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\tools\openocd\stm32f4-dap.cfg
#    → OpenOCD GDB server running on port 3333；Listening on 3333/4444/6333

# 6) 另开一个终端，用 SDK 里的 gdb 连上去
C:\Users\xiao1\zephyr-sdk-1.0.1\gnu\arm-zephyr-eabi\bin\arm-zephyr-eabi-gdb-py.exe $BD\zephyr\zephyr.elf `
  -ex "target remote :3333" -ex "monitor reset halt" -ex "load" -ex "tbreak main" -ex "continue"
```

一步到位的调试（自动起服务 + 自动挂 gdb）：

```powershell
west debug -d $BD -r openocd --config ...\tools\openocd\stm32f4-dap.cfg
```

只连不复位、不烧写（板子已经在跑）：

```powershell
west attach -d $BD -r openocd --config ...\tools\openocd\stm32f4-dap.cfg
```

---

## 4. 构建目录约定

`.west/config` 当前内容：

```ini
[manifest]
path = zephyr
file = west.yml

[zephyr]
base = zephyr

[build]
dir-fmt = {west_topdir}/build/_cli/{app}
```

| 用法 | 落点 | 谁在用 |
|---|---|---|
| 显式 `-d build/stm32f4/<app>/<变体>` | 工作区内，按族分层 | VS Code 插件（Zephyr IDE）与此前所有构建 |
| 不写 `-d` | `build\_cli\<app>` | 纯命令行临时构建 |

两条线互不干扰：插件点 Build 走前者，命令行随手 `west build .` 走后者，不会互相踩坏 `CMakeCache`。
`build\` 已在 `.vscode/settings.json` 的 `files.watcherExclude` / `search.exclude` 里排除，不会拖慢搜索。

清理：

```powershell
Remove-Item -Recurse -Force <构建目录>     # 彻底重来
west build -d <目录> -t pristine           # 等价于让下次构建自己清干净
```

---

## 5. west 命令大全

下面按用途分五组。命令清单取自本机 `west help` 的真实输出（built-in + manifest 里 `zephyr` project 的扩展命令 + `hal_espressif` 的扩展命令）。

### 5.1 工作区管理（west 内置）

| 命令 | 作用 | 本仓库常见用法 |
|---|---|---|
| `west topdir` | 打印工作区根目录 | 确认当前目录在哪个工作区下 |
| `west list` | 列出清单里的所有 project（名字 / 路径 / revision / URL） | `west list` 核对模块来源是否都在新仓 |
| `west list -f '{name} {path}'` | 自定义输出格式 | 快速看模块清单 |
| `west manifest --path` | 打印 `west.yml` 路径 | 排查清单指向 |
| `west manifest --validate` | 校验清单语法 | 改过 `west.yml` 后必跑 |
| `west manifest --freeze` | 输出带固定 revision 的清单 | 需要复现环境时 |
| `west config -l` | 列出所有配置项 | 查 `build.dir-fmt` 等 |
| `west config build.dir-fmt <fmt>` | 改构建目录格式 | 需临时换落点时 |
| `west update` | 按清单拉取 / 更新所有模块 | **慎用**：会覆盖树内本地改动（见 §12.7） |
| `west update <project>` | 只更新某个 project | 例：`west update hal_espressif` |
| `west status` | 对每个 project 执行 `git status` | 盘点哪些模块有本地改动 |
| `west diff` | 对每个 project 执行 `git diff` | 同上，看具体差异 |
| `west compare` | 比较工作区与清单的差异 | 升级/回滚前确认漂移 |
| `west forall -c "<cmd>"` | 在每个 project 里执行命令 | 例：`west forall -c "git log -1 --oneline"` |
| `west grep "<pat>"` | 跨 project 全文搜索 | 找某个符号定义在哪个模块 |
| `west help` / `west help <cmd>` | 命令总览 / 单命令帮助 | 忘了参数先 `west build -h` |
| `west init` | 新建工作区 | 本仓库已初始化，不用 |
| `west completion powershell` | 输出 shell 补全脚本 | 想给 PS 加补全时 |

### 5.2 构建（`zephyr` 扩展）

| 命令 | 作用 | 常见用法 |
|---|---|---|
| `west build` | 配置 + 编译一个 app | 见 §6 参数表 |
| `west build -t <target>` | 跑单个构建 target | `-t menuconfig`、`-t ram_report`（§7） |
| `west build -c` / `--cmake-only` | 只跑 cmake 配置，不编译 | 验证板/设备树/Kconfig 是否配通 |
| `west build -p always` | 从空目录重建 | 状态可疑、改了 Kconfig 后 |
| `west build -n` | 只打印将执行的编译命令（dry-run） | 查某个文件用什么参数编译 |
| `west build -- -D<var>=<val>` | 把 cmake 变量透传 | `-- -DCONFIG_LOG_MODE_IMMEDIATE=y` |
| `west build --cmake-opt "-D..."` | 同上，另一种写法 | 可多次给，顺序保留 |
| `west build --extra-conf extra.conf` | 追加 Kconfig 片段（不改 `prj.conf`） | 临时开某功能 |
| `west build --extra-dtc-overlay x.overlay` | 追加设备树 overlay | 临时改引脚/加节点 |
| `west build -S <snippet>` | 应用 snippet | `-S` 可多次 |
| `west build --shield <shield>` | 应用 shield 定义 | 扩展板 |
| `west build -o -j8` / `--build-opt=-j8` | 给 ninja 传参数 | 控制并行度 |
| `west build --sysbuild` | 多镜像构建（如 MCUboot + app） | 需要 bootloader 链式启动时 |
| `west build --domain <d>` | 只构建某个 domain | sysbuild 场景 |
| `west build -T <test>` | 按 testcase.yaml 条目构建 | twister 单条复现 |
| `west build -f` | 忽略错误尽量继续 | 少见 |

### 5.3 烧录与调试（`zephyr` 扩展）

| 命令 | 作用 | 关键参数 |
|---|---|---|
| `west flash` | 烧写镜像到板子 | `-r <runner>`、`--config <cfg>`、`--erase`、`--verify` |
| `west flash --context` | 打印本构建目录支持的 runner 列表与默认 runner | **排查烧录问题的第一步** |
| `west flash --context -r <runner>` | 打印该 runner 的全部专属参数 | 查 `--esp-*` / `--cmd-*` 等 |
| `west flash --erase` | 先整片擦除再写 | 换固件/救砖 |
| `west flash --verify` | 写完回读校验 | 量产/怀疑写坏时 |
| `west flash -i <dev_id>` | 多探针时按序列号选 | openocd / pyocd 都支持 |
| `west debug` | 起 GDB 服务端 + 挂 gdb，并先烧写 | 日常调试 |
| `west debug --no-load` | 起服务与挂 gdb，但不烧写 | 板内已有固件时 |
| `west debugserver` | 只起 GDB 服务端（阻塞在服务端） | 配合自己的 gdb / IDE |
| `west attach` | 连到已在运行的板子调试 | 不复位、不烧写 |
| `west reset` | 复位板子 | **openocd runner 不支持**（`--context` 里 `reset=False`）；改用 gdb/telnet 的 `monitor reset run` |
| `west rtt` | 打开 RTT shell（J-Link / openocd 支持） | 需要 `--rtt-server` 配套 |
| `west debug --tui` | gdb 带 TUI 界面 | 命令行看源码 |

### 5.4 板卡与硬件信息

| 命令 | 作用 | 备注 |
|---|---|---|
| `west boards` | 列出所有支持的板 | 本仓库**当前**会因 korvo1 报错，见 §11 |
| `west boards --board <name>` | 只查一块板（不扫全表） | 绕开上面的报错，实测可用 |
| `west boards -f '{name} {dir}'` | 自定义输出（可用 `{name}` `{full_name}` `{dir}` `{soc}` 等） | 定位板定义目录 |
| `west boards -a` | 展开所有 `board/soc/qualifier` 组合 | 多核板（如 `esp32s3_korvo/esp32s3/procpu`）需要 |
| `west boards --fuzzy-match <name>` | 模糊找板名 | 记不清板名时 |
| `west shields` | 列出 shield | 扩展板 |
| `west snippets` | 列出 snippet | `-S` 用 |
| `west simulate` | 在模拟器上跑（native_sim 等） | 无硬件验证逻辑 |

### 5.5 其他扩展命令

| 命令 | 作用 | 备注 |
|---|---|---|
| `west espressif monitor` | ESP-IDF 风格的串口监视器（唯一子命令） | 必须在构建目录里跑（要读 `runners.yaml`）：`-p COM7 -b 115200 -e <elf>` |
| `west sign` | 给镜像签名（MCUboot imgtool） | 需 `imgtool` 在 PATH（当前 venv 未装，未实测） |
| `west spdx` | 生成 SPDX 物料清单（许可证合规） | 发版/交付审计用 |
| `west sdk` | 管理 Zephyr SDK（安装/版本） | 本机 SDK 已手动装好，一般不用 |
| `west packages` | 安装工具链之外的依赖包（如 bossac、openocd） | 缺 runner 工具时 |
| `west patch` | 管理给模块打的补丁 | 需要长期改第三方模块时 |
| `west blobs` | 拉取二进制 blob（WiFi/BT 库等） | ESP/其它 SoC 缺库时 |
| `west bindesc` | 处理 Binary Descriptors 段 | 高级特性 |
| `west gtags` | 生成 GNU global 索引 | 老式代码跳转 |
| `west zephyr-export` | 把 Zephyr 注册为 cmake package | 让外部 cmake 工程 `find_package(Zephyr)` |
| `west twister` | 跑测试套件 | 需要 pytest（本机启动器坏了，见 §12.2） |
| `west robot` | 跑 RobotFramework 用例 | 硬件在环测试 |

---

## 6. `west build` 参数全表

来自本机 `west build -h`：

| 参数 | 作用 |
|---|---|
| `[source_dir]` | 应用源码目录；省略则用当前目录 |
| `-b BOARD[@REV]` | 目标板，可带 revision，如 `blackpill_f411ce@1.0.0` |
| `-d BUILD_DIR` | 构建目录（强烈建议显式给） |
| `-p {auto,always,never}` | 是否先清空构建目录；裸 `-p` = `always` |
| `-c` / `--cmake` | 强制重新跑 cmake |
| `--cmake-only` | 只配置不编译（隐含 `-c`） |
| `-t TARGET` | 跑指定 target（`-t help` 可列出全部） |
| `-n` / `--dry-run` | 只打印编译命令 |
| `-o BUILD_OPT` | 传给 ninja/make 的参数，可多次 |
| `-S SNIPPET` | 追加 snippet，可多次 |
| `--shield SHIELD` | 追加 shield，可多次 |
| `--extra-conf FILE.conf` | 追加 Kconfig 片段，可多次 |
| `--extra-dtc-overlay FILE.overlay` | 追加设备树 overlay，可多次 |
| `--sysbuild` / `--no-sysbuild` | 多镜像构建开关（默认关） |
| `--domain DOMAIN` | 只构建指定 domain |
| `-f` / `--force` | 忽略错误继续 |
| `--cmake-opt OPT` | 透传 cmake 参数（等价于 `--` 之后的写法） |
| `-- ...` | 之后的所有内容原样交给 cmake |
| `-T TEST_ITEM` | 按 testcase 定义构建 |
| `-h` | 帮助 |

常用 cmake 变量（写在 `--` 之后）：

```powershell
west build -d $BD . -- -DCONFIG_LOG_MODE_IMMEDIATE=y      # 日志立即输出
west build -d $BD . -- -DEXTRA_CONF_FILE=debug.conf
west build -d $BD . -- -DCMAKE_EXPORT_COMPILE_COMMANDS=ON # 生成 compile_commands.json
west build -d $BD . -- -DCONFIG_ASSERT=y
west build -d $BD . -- -DZEPHYR_EXTRA_MODULES=...          # 临时再加个 module
```

---

## 7. 常用构建 target

`west build -d <目录> -t <target>`。以下都在 `build\stm32f4\f411_dac_adc\pwm_adc` 的 `-t help` 输出里确认存在：

| target | 作用 |
|---|---|
| `menuconfig` | 终端里的 Kconfig 图形菜单，改完直接写入 `build/.../zephyr/.config` |
| `guiconfig` | 图形界面版 Kconfig（需要 Python tkinter） |
| `hardenconfig` | 检查配置是否符合安全加固要求（生产前跑） |
| `traceconfig` | 追踪哪些 Kconfig 符号被谁改过（排查配置冲突） |
| `pristine` | 清空构建目录 |
| `ram_report` | 生成 RAM 占用报表（按符号/文件） |
| `rom_report` | 生成 Flash 占用报表 |
| `footprint` | 汇总 footprint（含 ram/rom） |
| `all` | 默认全量构建 |
| `clean` | 清掉编译产物（保留配置） |
| `kernel` | 只编内核 |
| `devicetree_target` | 只重生设备树（`.dts` → `zephyr.dts`） |
| `boards` / `shields` / `snippets` | 打印本构建可用的板/shield/snippet 信息 |
| `config-twister` | twister 用的配置 dump |
| `help` | 列出所有 target |

示例：

```powershell
west build -d $BD -t menuconfig        # 改配置
west build -d $BD -t ram_report        # 看 RAM 去哪了
west build -d $BD -t rom_report        # 看 Flash 去哪了
west build -d $BD -t pristine          # 清目录
```

---

## 8. 烧录

### 8.1 runner 机制（必须先懂这一条）

烧录命令本身不写"用哪个下载器"，而是从 **构建目录里的 `zephyr\runners.yaml`** 读默认 runner。

F411 这块板的实测结果（`west flash --context`）：

```
available runners in runners.yaml:  dfu-util, stm32cubeprogrammer, openocd, jlink, blackmagicprobe
default runner in runners.yaml:     dfu-util        ← 就是它导致 "FileNotFoundError: dfu-util"
```

所以：

- **裸 `west flash` 会走 dfu-util**，多数人机器上没装 → 报错；这不是工程坏了。
- DAP-Link 场景固定写成 `-r openocd --config <你的 *.cfg>`。
- 想知道当前构建支持什么，先 `west flash --context`；想知道某 runner 的全部参数，`west flash --context -r openocd`。

### 8.2 openocd runner 参数（实测 `--context -r openocd` 输出）

| 参数 | 作用 |
|---|---|
| `--config FILE` | **覆盖默认 openocd 配置**（可多次）。DAP-Link 必须给 |
| `-i, --dev-id DEV_ID` | 多探针时按序列号选（写进 `_ZEPHYR_BOARD_SERIAL`） |
| `--openocd PATH` | 指定 openocd 可执行文件 |
| `--openocd-search DIR` | 追加脚本搜索路径（默认含 SDK 的 scripts 与板级 support） |
| `-f, --file FILE` | 指定要烧的二进制文件 |
| `-t, --file-type {hex,bin,elf}` | 文件类型；不给则按构建产物自动选 |
| `--erase` / `--no-erase` | 烧前是否整片擦除 |
| `--verify` / `--verify-only` | 烧后校验 / 只校验 |
| `--load` / `--no-load` | 调试前是否先烧写 |
| `--cmd-pre-init` | `init` 之前执行的 openocd 命令（可多次） |
| `--cmd-pre-init-flash` | 仅烧录时的 pre-init（给了就忽略 `--cmd-pre-init`） |
| `--cmd-reset-halt` | 复位并停核的命令，默认 `reset init` |
| `--cmd-pre-load` / `--cmd-erase` / `--cmd-load` / `--cmd-verify` | 各阶段自定义命令 |
| `--gdb-init` | 给 gdb 追加执行命令 |
| `--gdb-port` | GDB 端口，默认 3333 |
| `--tcl-port` | TCL 端口，默认 6333 |
| `--telnet-port` | telnet 端口，默认 4444 |
| `--rtt-port` / `--rtt-server` | RTT 端口（默认 5555）/ 调试时启 RTT 服务 |
| `--log-file` | openocd 日志输出文件 |
| `--no-halt` / `--no-init` / `--no-targets` | 分别不给 halt / init / targets 命令 |
| `--tui` | gdb 用 `-tui` |

### 8.3 esp32 runner 参数（据 `zephyr/scripts/west_commands/runners/esp32.py`）

| 参数 | 默认 | 作用 |
|---|---|---|
| `--esp-device` | `$env:ESPTOOL_PORT` | 串口，如 `COM7` |
| `--esp-baud-rate` | `921600` | 烧写波特率 |
| `--esp-monitor-baud` | `115200` | 监视器波特率 |
| `--esp-flash-size` | `detect` | Flash 容量 |
| `--esp-flash-freq` | `40m` | Flash 频率 |
| `--esp-flash-mode` | `dio` | Flash 模式 |
| `--esp-boot-address` | `0x1000` | bootloader 地址 |
| `--esp-partition-table-address` | `0x8000` | 分区表地址 |
| `--esp-app-address` | `0x10000` | 应用地址 |
| `--esp-idf-path` | 必填（板级 `board.cmake` 自动传） | ESP-IDF 路径，一般不用手写 |
| `--esp-encrypt` | 关 | 加密烧写（需正确 efuse） |
| `--esp-no-stub` | 关 | 不用 flasher stub，直连 ROM |
| `--esp-skip-flashed` | 关 | 设备上 MD5 一致就跳过 |
| `--esp-diff` | 关 | 只烧差异区域 |
| `--esp-no-progress` | 关 | 关掉进度条 |

ESP 烧录示例：

```powershell
$BD_S3 = "C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\build\esp32s3\blinky_s3\default"
west flash -d $BD_S3 -r esp32 --esp-device COM7
# 或先 $env:ESPTOOL_PORT="COM7" 再省掉 --esp-device
```

### 8.4 三族烧录命令

```powershell
# STM32F4（DAP-Link / SWD）
west flash -d $BD -r openocd --config ...\tools\openocd\stm32f4-dap.cfg

# STM32F1（DAP-Link / SWD）—— 已配好 cfg，烧录/调试未实测
west flash -d $BD_F1 -r openocd --config ...\tools\openocd\stm32f1-dap.cfg

# ESP32-S3（USB 串口 + esptool）
west flash -d $BD_S3 -r esp32 --esp-device COM7
```

---

## 9. 调试

### 9.1 端口约定

| 端口 | 用途 |
|---|---|
| 3333 | GDB（gdb client 连这个） |
| 4444 | telnet（人肉输 openocd 命令） |
| 6333 | TCL（脚本控制 openocd） |

### 9.2 常用调试流程

```powershell
# A. 只要一个服务端，自己拿 gdb 连
west debugserver -d $BD -r openocd --config ...\tools\openocd\stm32f4-dap.cfg
# 另一个终端：
arm-zephyr-eabi-gdb-py.exe $BD\zephyr\zephyr.elf -ex "target remote :3333"

# B. 一步到胃：烧写 + 起服务 + 挂 gdb
west debug -d $BD -r openocd --config ...\tools\openocd\stm32f4-dap.cfg

# C. 只连不复位（板子已在跑，想抓现场）
west attach -d $BD -r openocd --config ...\tools\openocd\stm32f4-dap.cfg

# D. 复位重跑（openocd runner 不支持 `west reset`，用 telnet 或 gdb 下发）
#    telnet 127.0.0.1 4444  →  输入 reset run
#    或 gdb 里：monitor reset run
```

> `west reset` 这条在 openocd 上不可用：F411 构建目录的 runner caps 是 `reset=False`。
> 想复位就在调试会话里发 `monitor reset run`，或者干脆 `west debug --no-load` 重新挂一次。

### 9.3 gdb 里好用的命令

```
monitor reset halt          # 停核
load                        # 烧写（gdb 方式）
tbreak main                 # 一次性断点
break <file>:<line>
info registers              # 看寄存器
p/x $pc
x/10i $pc                   # 反汇编
bt                          # 调用栈
info threads
monitor reset run
```

---

## 10. 串口与日志

```powershell
# 列出所有串口（venv 内 pyserial）
pyserial-ports

# 打开串口看 Zephyr 日志（115200 是 Zephyr 默认）
pyserial-miniterm COM7 115200
# Ctrl+] 退出

# ESP 的监视器（`west espressif` 只有一个 monitor 子命令，且要在构建目录里跑）
Set-Location $BD_S3
west espressif monitor -p COM7 -b 115200 -e zephyr\zephyr.elf    # 未实测

# RTT（J-Link / openocd 支持时）
west rtt --rtt-server -d $BD -r openocd --config ...\tools\openocd\stm32f4-dap.cfg
```

日志级别的临时开关（不改 `prj.conf`）：

```powershell
west build -d $BD . -- -DCONFIG_LOG_MODE_IMMEDIATE=y
west build -d $BD . -- -DCONFIG_LOG_DEFAULT_LEVEL=4
```

---

## 11. 四族对照与当前状态

| 族 | 应用目录 | 板 target | 架构 / 工具链 | 烧录 runner | 状态 |
|---|---|---|---|---|---|
| STM32F4 | `applications\stm32f4`（f411_breath / f411_dac_adc / f411_hwpwm / f411_modbus） | `blackpill_f411ce`（soc `stm32f411xe`） | ARM Cortex-M4 / `arm-zephyr-eabi` | openocd + `stm32f4-dap.cfg` | **实测通过**：build / flash / debugserver 全绿 |
| STM32F1 | `applications\stm32f1`（f103_breath） | `stm32f103c8t6_bluepill/stm32f103x8` | ARM Cortex-M3 / `arm-zephyr-eabi` | openocd + `stm32f1-dap.cfg` | 构建通过；烧录/调试**未实测** |
| ESP32-S3 | `applications\esp32s3`（blinky_s3 / input_btn / korvo_wifi / s3_wifi_portal） | `esp32s3_korvo/esp32s3/procpu` | Xtensa / `xtensa-espressif_esp32s3_zephyr-elf` | `esp32`（串口 + esptool） | 构建实测通过（`Successfully created ESP32-S3 image`）；烧录需接板未实测 |
| ESP32-S31 | `applications\esp32s31`（korvo_apps / korvo_lab / korvo_nvs / korvo_periph / korvo_shell / korvo_sys） | `korvo1/esp32s31/hpcore` | RISC-V / `riscv64-zephyr-elf` | `esp32` | **当前不可用**，见下 |

### S31 为什么现在跑不了（重要）

```
CMake Error at zephyr/cmake/modules/boards.cmake:229 (message):
  Error finding board: korvo1
  ERROR: SoC 'esp32s31' is not found, please ensure that the SoC exists ...
```

实测：`zephyr\soc\espressif\` 下有 esp32 / c2 / c3 / c5 / c6 / c61 / h2 / p4 / s2 / s3，**没有 `esp32s31`**；
`modules\hal\espressif\zephyr\esp32s31\` 只有 `include/ src/ CMakeLists.txt`，不是 SoC 定义（没有 `soc.yml`）。

后果有两条，都会撞上：

- `west build -b korvo1/esp32s31/hpcore` 配置阶段直接失败（`build\esp32s31\*\default` 里 11-20 14:08 的旧产物是更早一次配置留下的，现在增量重配就崩）；
- `west boards` 全表扫描会因为这个 SoC 解析失败而整体报错 → 想列板请用 `west boards --board <名字>`。

修法方向（需要你拍板，涉及改 Zephyr 树或被 `west update` 冲掉的风险）：
在树内补 `zephyr/soc/espressif/esp32s31/`（`soc.yml` + `Kconfig.soc` + defconfig），或在 `kharon-boards` 里做成独立 SoC 并给 module 声明 `soc_root`。
后者更稳（不会被 `west update` 清掉），但要做成 module 的 `soc_root` 形式。

---

## 12. 故障排查（都是本仓库真实踩过的）

### 12.1 `Error: open failed` / `west debugserver exited before announcing a port (code=1)`

现象：调试启动即失败，日志里 openocd 命令带的是 `-f ...\zephyr\boards\weact\blackpill_f411ce\support\openocd.cfg`。

原因：**没带 `--config`**，openocd 落到板级配置，而板级那份是 ST-Link 版（`interface/stlink-dap.cfg`），DAP-Link 打不开。

解法：所有 flash / debug / debugserver / attach 命令都加 `-r openocd --config ...\tools\openocd\stm32f4-dap.cfg`。
（VS Code 插件侧已用 `.vscode/launch.json` 的 `config` 数组解决，profile 的 `extraArgs` 在 debug 路径**不被转发**。）

### 12.2 命令静默失败、`exit 1` 且一行输出都没有（或 `Fatal error in launcher`）

原因：venv 是从别的项目整包复制来的，`Scripts\*.exe` 启动器内嵌的 shebang 还指向**已不存在**的解释器。
本机体检：109 个启动器里 **105 个是坏的**，指向 `Desktop\esp32\zephyr-learn\.venv` 或旧仓 `dsh-elab-flow\.deps\venv`。

其中 `esptool.exe` 坏掉会直接让 **ESP32 工程构建在最后 `elf2image` 一步失败**（链接都成功了，就差这一下）。

体检脚本（venv python 跑）：

```powershell
& 'C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts\python.exe' -c @"
import os
s = r'C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts'
bad = []
for n in sorted(os.listdir(s)):
    if not n.lower().endswith('.exe'): continue
    b = open(os.path.join(s, n), 'rb').read()
    if b'__main__.py' not in b: continue          # 真二进制，跳过
    i = b.rfind(b'#!')
    t = b[i:i+400].split(b'\n')[0].decode('utf-8','replace')[2:].strip()
    if t and not os.path.exists(t): bad.append(n)
print(len(bad)); print('\n'.join(bad))
"@
```

修法（离线可用，靠 pip 本地缓存重建启动器）：

```powershell
$py = 'C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\.deps\venv\Scripts\python.exe'
& $py -m pip install --force-reinstall --no-deps esptool pyserial pyocd pylink-square cmsis-pack-manager bincopy python-can spsdk lpc-checksum
```

已修复：esptool 全家（esptool / espefuse / espsecure / esp_rfc2217_server）+ pyserial + pyocd + pylink + cmsis-pack-manager + bincopy + python-can + spsdk + lpc-checksum。
**仍损坏 65 个**：pytest / pylint / mypy / coverage / sphinx-lint / yamllint 等测试与静态检查工具（不影响编译烧录；要用时按上面同一条命令换包名重跑，`ruff.exe` 是真二进制会被脚本误报，忽略）。

### 12.3 `CMSIS-DAP command mismatch` / `CMD_CONNECT failed`

原因：**同一个 DAP-Link 被两个 openocd 同时占用**（常见于上次调试没退干净）。

```powershell
Get-Process openocd,west -ErrorAction SilentlyContinue
Get-NetTCPConnection -LocalPort 3333,4444,6333 -ErrorAction SilentlyContinue
```

有残留就 `Stop-Process -Name openocd -Force`，再重试。

### 12.4 裸 `west flash` 报 `FileNotFoundError: dfu-util`

原因：`runners.yaml` 的默认 runner 是 `dfu-util`（见 §8.1）。

解法：显式 `-r openocd --config ...`。要一劳永逸，可在构建目录的 `runners.yaml` 里把 default 改掉，但每次 `-p` 重建都会复位，所以还是每条命令带参数最省心。

### 12.5 构建停在 `[1/165] Generating include/generated/zephyr/version.h` 看起来卡死

原因：**不是死锁**，是 ninja 输出被缓冲 + 首个 target 之后是串行准备。实测同一构建从 20:55:05 跑到 20:57:35 正常收尾，`.ninja_log` 有条目、`zephyr.elf` 666.5 KB 正常产出。

判断方法：

```powershell
Get-Process ninja,gcc,ccache -ErrorAction SilentlyContinue     # 有活动进程就是在编
Get-Item <BD>\zephyr\zephyr.elf | Select-Object Length,LastWriteTime
Get-Content <BD>\.ninja_log -Tail 3
```

真卡死的特征是：进程 CPU 长期 0、`.ninja_log` 不再增长超过几分钟。此时 `Stop-Process -Name ninja -Force` 后 `west build -p always` 重来。

### 12.6 首次 cmake 配置特别慢（1~3 分钟）

本机 `cmake` 配置一个 F411 工程实测 196s（其中 gen_kobject_list 等脚本在 Windows 上偏慢），增量构建则是秒级。
所以第一次 `west build` 别以为卡住，`-p always` 之后耐心等；日常只需 `west build -d $BD .` 增量。

ccache 已挂在编译命令上（`CCACHE_DIR` 指向 `...\.deps\ccache`），重复编译会越来越快。

### 12.7 `west update` 的坑

`west update` 会按 `zephyr/west.yml` 重拉所有模块，**会冲掉树内本地改动**（例如有人手工加进 `zephyr/soc/` 的目录、改过的 `module.yml`）。
本仓库历史上 S31 的 SoC 定义就是这类"树内新增"，一次 update 就没了。

- 只想更新单个模块：`west update <project>`；
- 更新前先看漂移：`west compare`、`west status`；
- 要长期保留的自研内容放 `kharon-boards`（它通过 `EXTRA_ZEPHYR_MODULES` 接入，不在 `west.yml` 里，update 不会动它）。

### 12.8 `.vscode/zephyr-ide.json` 一存就失效、插件报各种"找不到 runner profile"

原因：BOM。插件的读取只做 `JSON.parse`，文件头有 BOM 就整份解析失败。

自检：

```powershell
$p = '...\zephyr-workspace\.vscode\zephyr-ide.json'
$b = [IO.File]::ReadAllBytes($p); 'BOM=' + ($b[0] -eq 0xEF -and $b[1] -eq 0xBB -and $b[2] -eq 0xBF)
```

修法：用 Python 写（`io.open(p, 'w', encoding='utf-8', newline='\n')`），**不要**用 `Set-Content -Encoding UTF8`。

---

## 13. 日常维护

```powershell
# 工作区体检
west topdir
west list | Select-Object -First 3          # 模块来源是否都在 kharon
west config -l                              # 看 dir-fmt 等
west status                                 # 哪些模块有本地改动

# 只重建 venv 启动器（不动版本）
& $py -m pip install --force-reinstall --no-deps <包名>

# ccache 统计 / 清理
ccache -s
ccache -C

# 构建目录占用排查
Get-ChildItem ...\zephyr-workspace\build -Directory -Recurse -Depth 1 |
  ForEach-Object { [pscustomobject]@{ Dir=$_.FullName; MB=[math]::Round((Get-ChildItem $_.FullName -Recurse -File -ErrorAction SilentlyContinue | Measure-Object Length -Sum).Sum/1MB,1) } } |
  Sort-Object MB -Descending | Select-Object -First 10
```

---

## 14. 速查卡

```powershell
# 环境
cd C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace
. .\tools\zdev.ps1 <app>                     # 激活 + 切目录
$BD = "...\build\<族>\<app>\<变体>"

# 编译
west build -b <board> -d $BD .                # 首次 / 增量
west build -p always -d $BD .                 # 全量
west build -d $BD . -- -D<CMAKE_VAR>=<val>    # 带 cmake 变量
west build -d $BD -t menuconfig               # 改配置
west build -d $BD -t ram_report               # RAM 报表
west build -d $BD -t pristine                 # 清目录
west build -d $BD -t help                     # 所有 target

# 烧录
west flash -d $BD -r openocd --config ...\tools\openocd\stm32f4-dap.cfg
west flash -d $BD -r openocd --config <cfg> --erase --verify
west flash -d $BD -r esp32 --esp-device COM7
west flash --context                          # 本目录支持哪些 runner / 默认是谁

# 调试
west debugserver -d $BD -r openocd --config <cfg>
west debug       -d $BD -r openocd --config <cfg>
west attach      -d $BD -r openocd --config <cfg>
# 复位：openocd runner 不支持 west reset，用 gdb 里 monitor reset run

# 信息
west boards --board <board>                   # 单板（绕开 korvo1 报错）
west boards -f '{name} {dir}' --board <board>
west flash --context -r openocd               # openocd 全部参数
west help / west <cmd> -h

# 串口
pyserial-ports
pyserial-miniterm COM7 115200
```

---

## 附：本文验证清单

| 项目 | 结论 | 证据 |
|---|---|---|
| `west --version` / `west topdir` | 通过 | v1.5.0；topdir = kharon 工作区 |
| F411 增量构建 | 通过 | `ninja: no work to do.`，elf 666.5 KB |
| F411 烧录 | 通过 | `wrote 32768 bytes in 1.544009s` |
| F411 debugserver | 通过 | `Listening on port 3333/6333/4444`、`pc: 0x0800144c` |
| F1 构建 | 通过 | `build\stm32f1\f103_breath\default\zephyr\zephyr.elf` 存在 |
| S3 构建 | 通过（修 esptool 后） | `Successfully created ESP32-S3 image` |
| S31 构建 | **失败** | `SoC 'esp32s31' is not found` |
| `west boards` 全表 | **失败** | 同上，改用 `--board` |
| F1 烧录/调试 | 未实测 | cfg 已就绪 |
| S3 实际烧录 | 未实测 | 需接板与串口 |
| `west sign` / `west twister` / `west espressif monitor` | 未实测 | 依赖缺包或需硬件 |
