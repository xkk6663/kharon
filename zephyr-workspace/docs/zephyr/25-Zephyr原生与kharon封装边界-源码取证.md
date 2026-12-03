# 25 · Zephyr 原生 vs kharon 封装：边界对照（源码取证版）

> 目的：一张能拿去回答「这层东西到底是 Zephyr 的还是我们自己的」的对照表。
> 所有结论都在源码里指到了行号；升级 Zephyr 后行号会漂，按 §10 的命令重新 grep 一遍即可。

| 项 | 值 |
|---|---|
| 取证时间 | 2026-11-26 |
| Zephyr | 4.5.99 @ `25851fa15`（`zephyr/VERSION`） |
| west | v1.5.0（`kharon-ide/.deps/venv`） |
| kharon 侧 | `kharon-ide/services/*`、`kharon-manifest`、`kharon-boards` |
| 取证方式 | 逐文件读 + grep，见 §10；未在真机上验证的行为会明确标注 |

---

## 0. 判定三问（比背表有用）

拿到任何一个文件/概念，按顺序问：

| # | 问法 | 判为「原生」 | 判为「壳」 |
|---|---|---|---|
| 1 | 删掉它，`west build` 还能过吗？ | 过不了，且报错来自 `zephyr/` 内的代码 | 照样过 |
| 2 | Zephyr 官方文档站（west / Kconfig / devicetree / module / twister 五章）能搜到同名概念吗？ | 搜得到 | 搜不到 |
| 3 | 它改的是「**选什么、怎么拉、怎么排步骤**」还是「**语义与实现**」？ | 后者（驱动、协议、调度、配置语义） | 前者（板、清单、步骤、产物命名） |

> 第三问是红线：**壳只做编排，一旦开始定义语义就越界。** 本仓唯一的越界点在 §5。

---

## 1. 三层结构（一句话版）

| 层 | 内容 | 一句话判据 |
|---|---|---|
| **L1 Zephyr/west 原生** | workspace、CMake、Kconfig、devicetree、module 机制、twister 元数据 | 把 kharon 全套删掉，只留 `zephyr/` + 一个 app，照样能编能烧 |
| **L2 机制原生 + 用法自研** | 用 `module.yml` 的 `board_root/soc_root/dts_root` 接管 esp32s31；用 patch 重放升级 | 机制在官方文档里，**怎么用**是我们定的 |
| **L3 kharon 自研** | 清单双角色、pinned 闭包、`bootstrap`、`products`、`app.yaml`、CLI、私有工具链 | 官方没有任何对应物，删掉只是失去便利，不失去能力 |

---

## 2. 表 A · Zephyr / west 原生（跟着官方文档走就行）

| 概念 | 在本仓的落点 | 源码/文件证据 | 一句话 |
|---|---|---|---|
| west workspace | `.west/config`（`manifest.path = zephyr`） | — | 官方唯一的工程组织方式 |
| `build.dir-fmt` | `.west/config` 的 `{west_topdir}/build/_cli/{app}` | west 自身配置项 | 产物目录命名规则，west 原生支持，**格式是我们挑的** |
| `find_package(Zephyr ...)` | 各 app 的 `CMakeLists.txt:2` | `zephyr/share/zephyr-package/cmake/ZephyrConfig.cmake` 存在 | 这行之所以生效，是因为 Zephyr 提供了这个 CMake package |
| Kconfig 合并顺序 | `prj.conf` | `zephyr/cmake/modules/kconfig.cmake:358-368`（`BOARD_DEFCONFIG` → `CONF_FILE_AS_LIST` → `EXTRA_CONF_FILE_AS_LIST` …）；`:377` 相对名按 `APPLICATION_CONFIG_DIR` 解析 | `prj.conf` 只是「一堆 .conf 里的一个」，不是特殊文件 |
| 板级描述 | `boards/<vendor>/<board>/board.yml` | `zephyr/boards/others/promicro_nrf52840/board.yml`：`board.name / full_name / vendor / socs[].variants[]` | Zephyr 4.x 的板卡清单格式，`west boards` 靠它列板 |
| devicetree | `.dts/.dtsi`、`dts/bindings/*.yaml` | `zephyr/cmake/modules/dts.cmake:223-224`（按 `DTS_ROOT` 找 bindings） | 硬件描述语言，和 Kconfig 分工：**结构在 dts，开关在 Kconfig** |
| module 机制 | `kharon-boards/zephyr/module.yml` | `zephyr/cmake/modules/zephyr_module.cmake:76-86`（把 settings 读成 `<key>:<value>` 再 `list(APPEND ${key} ${value})`） | `board_root/soc_root/dts_root` 三个键由此变成 CMake 变量 |
| `EXTRA_ZEPHYR_MODULES` | `providers/official/zephyr/west/provider.yaml` 注入口 | `zephyr/cmake/modules/zephyr_module.cmake:39-41` | 官方提供的「不写进 west 清单也能加载 module」的通道 |
| module 板根并入扫描 | `kharon-boards` 的 `boards/` | `zephyr/scripts/west_commands/boards.py:82`（`'board_root': [ZEPHYR_BASE]`）、`:93`（`args.board_roots += module_settings['board_root']`） | `west boards` 会扫 module 的板根，所以自研板列得出来 |
| board_root 消费点 | — | `zephyr/cmake/modules/boards.cmake:191`（`--board-root=` 传给列表脚本）、`kconfig.cmake:75-78` | 板根同时喂给「板列表」和「Kconfig 默认值」两处 |
| twister 元数据 | 对应我们的 `app.yaml` | `zephyr/samples/basic/blinky/tests.yaml`：`sample.name` + `tests.<id>.{tags,filter,depends_on,harness,integration_platforms}` | 官方也有一套「这个 app 怎么测」的元数据，**但语义不同**（见 §4） |

---

## 3. 表 B · kharon 自研（官方没有对应物）

| 东西 | 代码证据 | Zephyr 有没有 | 代价 / 注意 |
|---|---|---|---|
| **清单双角色**（`manifest:` 给 west，顶层 `zephyr:`/`projects:` 给 kharon） | 读：`services/kharon/bootstrap.py:75`（`_yaml.load_file(MANIFEST)`）、`:190/:232/:237/:311`（`manifest.get("projects")`）、`:217`（`manifest.get("zephyr")`）；可行性：`west/manifest.py:560-566` 只从 `as_dict['manifest']` 取值 | 无。官方清单只有 `manifest` 一个键 | **可行但非官方**：`west manifest --validate` 走 JSON Schema（`west/manifest-schema.yml`，根级未见 `additionalProperties: false`），所以严格校验也不报错；**但这是我们的技巧，不要对外说成 west 特性** |
| **pinned 通道 = 7 个模块闭包**（`hal_nordic` 于 2026-11-27 补入） | `kharon-manifest/west.yml:66-73`（`pinned_modules`：`hal_espressif / hal_stm32 / hal_nordic / cmsis_6 / mbedtls / tf-psa-crypto / mcuboot`）；选择逻辑 `bootstrap.py:183-204`（`:193` pinned 走 `_pinned_modules`，`:200` learning 走 `west list`） | 无。官方是 `west update` 全量 | 好处：CI 快、可复现；坏处：**新芯片族不会自动具备**（nRF52840 的 `hal_nordic` 就是这么缺的，已于 11-27 显式补入，见 §9.1） |
| **补丁重放** | `bootstrap.py:241-252`（`git apply --check --reverse` 判「已应用」）、`:255-262`（`_apply_patches` 幂等重放） | 无（官方没有「升级时重放本地补丁」这件事） | 幂等做得对（已应用则跳过）；冲突时不动手是对的。**代价见 §5** |
| **状态快照** `.kharon/bootstrap.json` | `bootstrap.py:44-46` | 无 | 只是缓存，删掉可重建 |
| **`app.yaml`**（`name/kind/board_scope/requires/optional`） | `applications/_template/app.yaml` | 语义最接近 `tests.yaml`，但字段完全不同 | 别和 twister 的 `tests.yaml` 混用；我们这套是给 `products` 用的 |
| **`products/*.yaml`**（产品登记：app + 板 + target + 步骤 + 判据） | `services/elab/architecture_edit.py:55`（`kharon-manifest/products`）、`services/elab/core/config.py:140`、`services/elab/platform/project_admin.py:22`（递归发现）、`services/elab/topology.py:7` | 无 | 这是**整套外壳里最有价值的部分**：把「哪个 app 配哪块板、跑哪些步骤、判据是什么」固化成数据 |
| **`kharon.cmd` CLI**（`bootstrap / deps / ws / run / cockpit`） | `kharon.cmd`（设 `PYTHONPATH=services`，`python -m kharon`） | 无（官方是裸 `west` + 手写脚本） | 入口薄，逻辑都在 `services/`，这点是对的 |
| **私有工具链 `.deps`** | `kharon.cmd` 用 `%ELAB_PYTHON%` / `python`；`west/cmake/ninja` 由 PATH 解析到 `.deps` | 官方推荐 Zephyr SDK 安装器 + 系统 Python | 环境自足、可带走；代价是与外部环境脱钩，新人第一次要 clone 两个仓（README 已写） |
| **`tools/`**（`zdev.ps1`、`gen-zephyr-ide-json.py`、`openocd/ota/rtt`） | `tools/` | 无 | 纯便利脚本 |

---

## 4. 表 C · 机制原生、用法自研（最容易混淆的一类）

| 机制 | 官方怎么说 | 我们怎么用 | 混在哪 |
|---|---|---|---|
| `module.yml` 的三个 `*_root` | Zephyr 用它让 out-of-tree module 提供板/SoC/DTS（`zephyr_module.cmake:76-86` → `boards.cmake:191` / `dts.cmake:223`） | 用同一个机制**补一颗上游没有的 SoC**（`kharon-boards/soc/espressif/esp32s31`、`dts/riscv/espressif/esp32s31`） | 机制合规、用法激进：上游一旦合入 esp32s31，这套要退化成薄壳 |
| `EXTRA_ZEPHYR_MODULES` | 官方：不写清单也能挂 module | 曾经用它注入 `kharon-boards`，2026-11-22 起改成清单里正经列 project | 两种都合法，但**同时存在两条注入路径**要防漂（README 里已标注只保留一处） |
| 板目录布局 `boards/<vendor>/<board>/` | 官方硬要求（`module.yml` 注释里引的是 `boards.py` 行为） | 照做 | 这条其实**已经算 L1 了**，不是我们的发明 |
| `app.yaml` vs `tests.yaml` | 官方元数据是 `tests.yaml`（`sample.name` + `tests.<id>` + `harness`） | 我们用 `app.yaml` 描述产品归属（`kind/board_scope/requires`） | 同名不同物：**面试被问「app.yaml 是 Zephyr 的吗」，答「不是，是我们的产品登记元数据；Zephyr 的对应物是 tests.yaml，给 twister 用」** |
| 构建目录 `build/_cli/{app}` | west 的 `build.dir-fmt` 是官方配置项 | 我们把格式定成 `_cli/{app}` | 机制原生、格式自定，无风险 |

### 4.1 两张元数据表的字段对照（防止答错）

| 我们的 `app.yaml` | Zephyr 的 `tests.yaml` |
|---|---|
| `name` | `sample.name` |
| `kind: sample` | `tests.<id>:` 这一段（`sample.basic.blinky`） |
| `board_scope: portable` | `integration_platforms: [frdm_k64f]`（近似物） |
| `requires: []` / `optional: []` | `depends_on: gpio`（近似物，但语义是「构建依赖」） |
| —— | `tags` / `filter`（dts 表达式）/ `harness: led` |

> 结论：**能类比，不能等同**。`app.yaml` 管「产品配置」，`tests.yaml` 管「怎么跑 CI」。

---

## 5. 唯一的越界点：21 个树内补丁

**证据**

```
git -C zephyr status --porcelain → 21 个 M
drivers/clock_control/{CMakeLists.txt,Kconfig.esp32,clock_control_esp32*.c}
drivers/{counter,gpio,hwinfo,pinctrl,serial,spi,timer,usb,watchdog}/*esp32*
include/zephyr/drivers/clock_control/esp32_clock_control.h
modules/mbedtls/legacy_support.cmake
```

对应 `patches/esp32s31-drivers-from-pr-s31.patch`，由 `bootstrap.py:255-262` 幂等重放。

**为什么说这是越界**

- SoC/DTS 走 module 是**干净**的（L2）；但驱动直接改了 `zephyr/` 源码树，等于**壳侵入了内核树**。
- 后果有三：① 升级 Zephyr 必须重放补丁，冲突就得人工解（`:250-252` 的 `conflict` 状态就是给这个用的）；② 任何人 `west update` 一把梭都会把它冲掉；③ `git log` 里看不出「这是我们改的」，交接时容易当成上游行为。
- **它不是错误，是已知技术债**：当时为了最快跑通 esp32s31 走的这条路。本文的作用就是把它**写进台账**，而不是留在口头。

**三条出路（按成本排序）**

| 方案 | 做法 | 成本 | 何时选 |
|---|---|---|---|
| ① 现状 | patch 留档 + 幂等重放 + 本文登记 | 每次升级一次人工 | 短期（现在） |
| ② 降级为 module | 驱动搬进 `kharon-boards/drivers/` + `dts/bindings/`，用 `module.yml` 挂上去 | 1–2 周（要处理 Kconfig/CMake 接入） | 这块板还要做半年以上 |
| ③ 上游化 | 推 PR 或跟随上游 esp32s31 支持 | 不可控 | 上游开始收的时候 |

---

## 6. 三条自测命令（随时验证边界）

```powershell
# ① 壳有没有越界进内核树？（期望：0 行输出）
git -C zephyr status --porcelain

# ② 清单视角：某个模块在不在清单里（在 ≠ 已拉到）
west list | Select-String "hal_nordic"

# ③ 绕开壳能不能编（这条最能证明 L1 是干净的）
west build -b promicro_nrf52840/nrf52840/uf2 zephyr/samples/basic/blinky
```

三条都通过时，你的表述可以是：**「壳只做编排，Zephyr 侧保持可独立构建」**。

---

## 7. 术语卡（十个词，各一句话）

| 词 | 一句话 | 在哪 |
|---|---|---|
| west | Zephyr 的多仓管理工具（克隆/更新/构建/烧录的统一入口） | `.west/config` |
| manifest | 描述「这个工作区由哪些仓、哪些 revision 组成」的 YAML | `zephyr/west.yml`（上游）／`kharon-manifest/west.yml`（我们的） |
| module | 不在 `zephyr/` 树内、但能被 Zephyr 加载的代码包（板/SoC/DTS/驱动/库） | `kharon-boards/zephyr/module.yml` |
| `module.yml` | module 的身份证：名字 + `build.settings`（`board_root` 等） + 可选的 CMake/Kconfig 接入 | 同上 |
| `board.yml` | 4.x 板卡清单：`name/full_name/vendor/socs/variants` | `zephyr/boards/others/promicro_nrf52840/board.yml` |
| devicetree | 描述硬件「有什么、接在哪」的树，编译期生成宏 | `dts/`、`*.dtsi` |
| Kconfig | 描述「开不开、开多少」的配置系统，与 dts 分工 | `Kconfig*`、`prj.conf` |
| `prj.conf` | app 的 Kconfig 片段，只是众多 `.conf` 之一 | `kconfig.cmake:358-368` |
| `tests.yaml` | twister 的测试元数据（官方） | `zephyr/samples/basic/blinky/tests.yaml` |
| `app.yaml` | 我们的产品登记元数据（**非官方**） | `applications/_template/app.yaml` |

---

## 8. 对外表述模板（简历/面试直接用）

> 「这套是 Zephyr 4.5.99 的 west 工作区。我在官方工具链之上做了两层：**① out-of-tree module** 提供自研板级/SoC/DTS 支持，走的是 Zephyr 原生 module 机制（`module.yml` 的 `board_root/soc_root/dts_root`）；**② 一层产品化编排**，负责清单钉版本、模块闭包、构建步骤和产物登记——壳不碰驱动与协议语义。」

被追问时的两个标准答案：

| 追问 | 答 |
|---|---|
| 「为什么有补丁直接改 Zephyr 树？」 | 「短期为了跑通 esp32s31 驱动，走的是 patch 重放；这是已知技术债，台账在 docs/25，出路是把驱动降级为 module。」 |
| 「pinned 只拉 7 个模块，会不会漏？」 | 「会。它是**为当前产品族定的闭包**，换芯片族要显式扩；`learning` 通道走全量 `west update`，就是给这种情况留的。」 |

---

## 9. 和 nRF52840 复刻的关系（落地建议）

| 事项 | 建议 | 原因 |
|---|---|---|
| 复刻 app 放哪 | `applications/wdap-radio/`，照 `_template` 抄 | 目录约定一致，新人一眼懂 |
| 要不要登记 `products/*.yaml` | **先不登记**，直接 `west build` | 先证明能脱离壳跑通；登记是最后一步 |
| 板级从哪来 | 上游 `promicro_nrf52840/nrf52840/uf2` | 别动 `kharon-boards`（那是团队资产，且它当前只覆盖 espressif/st） |
| `hal_nordic` | **已进 pinned 闭包（2026-11-27，revision `62de98d`）**；本机已就位，换机器按 `bootstrap --pinned` 自动拉 | 之前它在闭包外，是「nRF 编不过」的唯一原因；**永远不要裸 `west update`**（会冲掉 §5 那 21 个补丁） |
| 虚拟 U 盘（可选能力） | 需要**板级 dts 节点**（`zephyr,ram-disk` 或 flash 分区），不需要任何模块 | 实测 `usb/mass` 失败点是 `DT_HAS_ZEPHYR_RAM_DISK_ENABLED=n`，不是缺模块；FAT 走树内 `fatfs`，已在位 |
| 空口薄驱动 | 走 L1 写法（`IRQ_CONNECT` + `hal/nrf_radio.h`），**不要**为了「像 Zephyr」去写 devicetree binding | `hal_nordic/nrfx/hal/nrf_radio.h`、`nrf_usbd.h`、`nrf_gpio.h` 都已就位 |

### 9.1 上车记录（2026-11-27，本机实测）

| 步骤 | 命令 | 结果 |
|---|---|---|
| 拉模块 | `west update hal_nordic` | `HEAD=62de98d`，与清单 revision 一致 |
| 体检 | `kharon bootstrap --check` | 全绿：`modules 7/7`、`modules.pin 7/7 与清单一致`、`patches 2/2 已重放`、`zephyr.commit` 对齐 |
| 冒烟 | `west build -b promicro_nrf52840/nrf52840/uf2 zephyr/samples/basic/blinky` | FLASH 45,016 B（5.55%）/ RAM 14,776 B（5.64%）；UF2 90,112 B @ `0x26000` |
| USB 栈 | 同上，`zephyr/samples/subsys/usb/cdc_acm` | **通过**（证明树内 USB device 栈 + nrfx USBD 可用） |
| MSC（可选） | 同上，`-DCONFIG_DISK_DRIVER_RAM=y` + `usb/mass` | 失败于 `DT_HAS_ZEPHYR_RAM_DISK_ENABLED=n`（**缺 dts 节点，不是缺模块**） |

两个必须知道的坑：

1. **用户级 `EXTRA_ZEPHYR_MODULES` 仍指向已删除的 `elab-wifi-portal`**（实际值 `kharon-boards;elab-app-common;elab-wifi-portal`），会让**每条** CMake 配置 FATAL ERROR（`zephyr/cmake/modules/zephyr_module.cmake:73`）。按 docs/19、20、17.12 的口径：**会话内覆盖，不改用户环境**：
   - 纯上游样例：`$env:EXTRA_ZEPHYR_MODULES = ""`
   - 团队 app：`$env:EXTRA_ZEPHYR_MODULES = "<ws>\kharon-boards;<ws>\elab-app-common"`
2. **`build.dir-fmt` 会复用旧构建目录**：默认落到 `build/_cli/{app}`，若里面已有旧缓存（可能残留失效模块路径），用 `-d build/_nrf_smoke/xxx` 或 `-p always` 规避。

复刻 DAP 的模块清单（实测结论）：

| 能力 | 依赖 | 状态 |
|---|---|---|
| 空口（RADIO / ESB） | `hal_nordic` 的 `nrfx/hal/nrf_radio.h` | ✅ 已就位 |
| SWD 位操作 | `nrfx/hal/nrf_gpio.h` + systick | ✅ 已就位 |
| USB Vendor / CDC | 树内 `subsys/usb` + nrfx USBD | ✅（cdc_acm 样例编译通过） |
| 虚拟盘（可选） | 树内 `fatfs` + dts 节点 | 模块在位，dts 待加 |
| 日志 / 线程 / 看门狗 | 树内 | ✅ |

> 结论：**除了 `hal_nordic`，没有第二个必须补的模块。** 其余缺口都在「板级 dts / 应用配置」层面。

---

## 10. 取证记录（可复现）

| 结论 | 证据位置 | 怎么查 |
|---|---|---|
| west 忽略顶层非 `manifest` 键 | `west/manifest.py:560-566` | `Select-String -Path west\manifest.py -Pattern "'manifest' not in"` |
| 根 schema 未禁止额外键 | `west/manifest-schema.yml`（只有字段级 `required`） | `Select-String -Pattern "additionalProperties"` |
| `EXTRA_ZEPHYR_MODULES` 注入 | `zephyr/cmake/modules/zephyr_module.cmake:39-41` | `Grep "EXTRA_ZEPHYR_MODULES" zephyr\cmake\modules` |
| module settings → CMake 变量 | 同上 `:76-86`（`list(APPEND ${key} ${value})`） | 读该文件 60–110 行 |
| board_root 两处消费 | `boards.cmake:191`、`kconfig.cmake:75-78` | `Grep "board_root" zephyr\cmake\modules` |
| dts 根找 bindings | `dts.cmake:223-224` | `Grep "DTS_ROOT" zephyr\cmake\modules\dts.cmake` |
| `west boards` 合并 module 板根 | `zephyr/scripts/west_commands/boards.py:82,93` | `Grep "board_root" zephyr\scripts\west_commands` |
| Kconfig 合并顺序 | `kconfig.cmake:358-368`、`:377` | 读该文件 355–392 行 |
| kharon 读清单顶层键 | `services/kharon/bootstrap.py:36-38,75,190,217,232-238,311` | `Grep "manifest.get" services\kharon\bootstrap.py` |
| pinned 闭包 = 7 模块 | `kharon-manifest/west.yml:66-73`；选择逻辑 `bootstrap.py:183-204` | 读清单 56–88 行 + `bootstrap.py` 180–205 行 |
| 补丁幂等重放 | `bootstrap.py:241-252,255-262` | 读 240–262 行 |
| products 递归发现 | `services/elab/platform/project_admin.py:22`、`architecture_edit.py:55`、`core/config.py:140` | `Grep "products\" services` |
| 树内 21 个改动 | `git -C zephyr status --porcelain` | 直接跑 |

> 版本漂移提醒：以上行号对应 `25851fa15`。升级后若行号对不上，用上表「怎么查」列的命令重新定位——**结论不会因行号变化而失效**，但引用前请复核一次。
