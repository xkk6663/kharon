# Kharon 仓库与项目分层架构

> 这份文档回答一个问题：**再往这个仓库里加第 22、第 30 个项目时，它应该长在哪、归谁管、
> 怎么发布、怎么被别人接手**——而不是"这次把 f411_rtt 拆出去"。
>
> 结论先写在这里：**Kharon 的源码只有 2 个仓**——
> `kharon`（固件仓：应用 + 板级 + 共享层 + 文档 + west 清单）与
> `kharon-ide`（工具仓：CLI / 驾驶舱 / 烧录 runner）。
> 分层仍然存在（L0~L6），但它现在是**仓内的目录分层**，不是"每层一个仓库"。
> 2026-12-03 试过更多仓的两种极端（8 个项目仓、6 层各一仓），都因入口和维护成本回滚，见 §12。

---

## 0. 五条不变量（任何改动都不能破）

| # | 不变量 | 破了会怎样 |
|---|---|---|
| I1 | **一个单元（应用目录）= 一个可独立交付/验收的东西** | 变成"文件堆"，没人说得清哪个 commit 是能用的 |
| I2 | **依赖只能单向**：产品 → 共享层 → 板级 → 平台 | 出现环，任何一处改动都要全仓联编 |
| I3 | **组合可复现**：入口仓用 revision 钉住"这组 commit 能一起跑" | 换机器/换人拉到的版本漂移，文档里的数字全部失效 |
| I4 | **平台只钉一份**：Zephyr 的版本事实只有一处（manifest） | 每个项目各写一份版本，半年后互相编不过 |
| I5 | **产物不进 git**：build / modules / 抓包 / 临时脚本 | 仓库从"源码"退化成"网盘" |

---

## 1. 分层：六层 + 一个入口

```text
┌──────────────────────────────────────────────────────────────┐
│ L0 入口/清单  zephyr-workspace/kharon-manifest  west.yml（约 30 行）│
├──────────────────────────────────────────────────────────────┤
│ L1 平台层     zephyr @ 25851fa + modules/（west 管理，不入仓）  │
├──────────────────────────────────────────────────────────────┤
│ L2 板级层     zephyr-workspace/kharon-boards   DTS/defconfig    │
├──────────────────────────────────────────────────────────────┤
│ L3 共享层     zephyr-workspace/elab-app-common OTA/存储/呼吸灯  │
├──────────────────────────────────────────────────────────────┤
│ L4 应用层     zephyr-workspace/applications/<family>/<name>     │
├──────────────────────────────────────────────────────────────┤
│ L6 文档层     zephyr-workspace/docs            教程 + 证据      │
├──────────────────────────────────────────────────────────────┤
│ L5 工具层     kharon-ide/                      —— 唯一独立仓   │
└──────────────────────────────────────────────────────────────┘
```

**仓的归属**：L0、L2、L3、L4、L6 全在 `kharon` 这一个仓里；L5（`kharon-ide`）单独一仓，
因为它带 Python venv / 前端产物 / 独立发布节奏，且改动不影响固件构建。

各层的**唯一职责**与**禁止事项**：

| 层 | 只放什么 | 绝对不放什么 |
|---|---|---|
| L0 入口 | `west.yml`、精简清单、`README`（怎么进来）、迁移记录 | 任何源码、任何二进制 |
| L1 平台 | 上游 Zephyr（fork 只在必须打补丁时）+ 模块闭包 | 业务代码、板级 overlay、产品配置 |
| L2 板级 | 自研板的 `board.yml` / DTS / defconfig / 板级文档 | 应用逻辑、产品 `prj.conf` |
| L3 共享 | 跨产品复用的**能力**（带 Kconfig + 公共 API + 单测） | 任何"只有某个产品会用"的东西 |
| L4 产品 | 该产品的 `CMakeLists.txt` / `prj.conf` / `src/` / `boards/*.overlay` / `VERSION` / README | 复制来的板级、复制来的公共层、别人的产品代码 |
| L5 工具 | 构建/烧录/串口/调试/驾驶舱的实现 | 产品源码；不得反向依赖 L4 |
| L6 文档 | 教程、验收判据、实测证据、抓包 | 可执行源码（脚本放 L5 或应用目录） |

---

## 2. 依赖规则（唯一硬约束）

```text
L4 产品 ──► L3 共享 ──► L2 板级 ──► L1 平台
   │            │
   └────────────┴──► L5 工具（只作为"使用方"，工具不反向依赖产品）

L6 文档  ──► 所有层（只读引用，不改代码）
```

允许 / 禁止矩阵：

| 从 ↓ 依赖 → | 平台 | 板级 | 共享 | 产品 A | 产品 B | 工具 |
|---|---|---|---|---|---|---|
| **产品 A** | ✅ 必须 | ✅ 按需 | ✅ 按需 | — | ❌ | ✅ 构建期 |
| **板级** | ✅ 必须 | — | ❌ | ❌ | ❌ | ❌ |
| **共享** | ✅ 必须 | ✅ 按需 | — | ❌ | ❌ | ❌ |
| **工具** | ✅ 只读 | ✅ 只读 | ❌ | ✅ 只读/驱动构建 | ✅ 只读/驱动构建 | — |

三条由此推出的操作规则：

1. **产品之间零引用**。`f411_rtt` 要用的能力，要么抽到 L3，要么承认它是产品私有代码并复制（复制后两边各自维护，不共享头文件）。
2. **共享层不接受"只有一个用户"的抽象**。第二个产品用上了，才允许从产品上提（两次法则）。
3. **板级只描述硬件**。任何"这块板上的产品要这样跑"的配置属于 L4 的 `boards/*.overlay`，不属于 L2。

---

## 3. 粒度：一个应用 = 一个目录，仓库只有一层（根仓）

这里的"应用"有严格定义，不是"随便放个 demo"：

> **应用 = 一块（或一组）硬件 + 一个能演示、能验收的完整交付**：
> 固件 + 主机侧代码（若有）+ 文档 + 实测证据，四样齐全，且**打开它的 README 第一屏就能看懂做了什么**。

**归宿只有一处：`applications/<family>/<name>/`，由根仓跟踪。** 不为它建仓、不写进 `west.yml`。

按交付成熟度分两档（只影响 README 厚度与 CI 预算，不影响放哪）：

| 档 | 判据 | 现状 |
|---|---|---|
| **项目** | 有独立演示/验收、有对外可展示的结果（数字、截图、可烧的固件） | 8 个：f411_rtt、sysmon_bridge、s3_wifi_portal、kharon_lcd、korvo_apps、android_monitor、ct117e_board_test，加诊断件 kharon_probe |
| **实验/脚手架** | 没有独立交付价值：点灯、外设试验、模板 | 其余 15 个（`korvo_*` 六个试验、`f411_*` 四个试验、`blinky_s3`、`input_btn`、`f103_breath`、`app_sim`、`_template`） |

判断一个目录是"项目"还是"实验"，看四条：

| 判据 | 含义 | 反例 |
|---|---|---|
| **P1 可演示** | 能一句话说清"它做了什么"，并有截图/视频/实测数字 | `blinky_s3` 点灯没有演示价值 |
| **P2 独立验收** | 有自己的通过标准和证据（AC 表、镜像尺寸、耗时） | `_template` 没有验收 |
| **P3 有版本号** | `VERSION` + `CHANGELOG` 记录过实测变化 | 每次改完不记录 |
| **P4 有人想单独拿** | 别人会问"这个项目能单独给我吗" | 只用于内部拼装 |

四条都满足 → 按项目档写 README（§5 完整版）；否则按实验档写"这是什么 + 怎么烧 + 已知边界"。

现有目录映射（**清单可调整，规则不动**）：

| 目录 | 档 | 为什么 |
|---|---|---|
| `stm32f4/f411_rtt` | 项目 | 单线 USB 烧录/调试闭环，有 AC-0~AC-9 与全部实测数字 |
| `nrf52/sysmon_bridge` | 项目 | 成品固件 `sysmon_hid`，有 UF2 尺寸、GATT 协议、pcap 与 HID 实机证据 |
| `nrf52/kharon_probe` | 项目（诊断件） | 是 sysmon 的排障工具；README 首行必须写"不是产品" |
| `esp32s3/s3_wifi_portal` | 项目 | APSTA 配网门户，教程主线，可演示 |
| `esp32s3/kharon_lcd` | 项目 | 整机：LCD / LED / OTA / MQTT / portal，有可视结果 |
| `esp32s31/korvo_apps` | 项目 | RGB + 四键 + 功放，唯一有整机演示价值的一个 |
| `android_monitor` | 项目 | 非 Zephyr、Gradle 独立构建，有 APK 产物 |
| `stm32g4/ct117e_board_test` | 项目 | 竞赛板 + CAN 节点验收；文档随代码放在同目录 `docs/` |
| `esp32s3/{blinky_s3,input_btn,korvo_wifi}`、`esp32s31/korvo_{shell,lab,sys,nvs,periph}`、`stm32f1/f103_breath`、`stm32f4/f411_{breath,dac_adc,hwpwm,modbus}`、`app_sim`、`_template` | 实验 | 单板外设试验/教程例程，没有独立释放意义 |

> **关键**："散"不是由目录数量决定的，是由**入口数量**决定的。
> 所有应用共用一份 `west.yml`、一套构建约定、一个根 README 索引——
> 所以 23 个目录仍然只有一个入口；而拆成 8 个仓会多出 8 套 CI、8 份 tag、8 个要维护的门面。

---

## 4. 入口与版本：manifest 是锁文件

### 4.1 一个总入口

```powershell
git clone --recursive https://github.com/xkk6663/kharon.git kharon
cd kharon/zephyr-workspace
west init -l kharon-manifest     # manifest 现在在根仓里，是普通目录
west update
```

`west.yml` 只做两件事：钉 Zephyr commit、钉模块闭包（`import: true`，不抄 68 条 revision）。
板级 / 共享 / 文档 / 应用都在根仓里，因此**不需要**用 project 记录去拉它们——
这一点很重要：如果把它们写成 project，`west update` 会在"该路径的 git 根已经被父仓接管"
的位置跑 reset，会毁掉未提交改动。实测已知：`west` 允许 manifest 是父仓里的普通目录
（topdir / `west manifest --path` / `west list` / `west build` 配置阶段都正常）。

### 4.2 一个产品一个精简清单

```powershell
# 在已 clone 的根仓里，临时把 .west/config 的 file 指向窄清单；或做一份新工作区：
#   cat zephyr-workspace/kharon-manifest/f411-usb.yml > /tmp/... （见 §9）
```

`f411-usb.yml` / `sysmon.yml` 只含 `zephyr` + 该产品真正引用的模块（allowlist），
省掉 1 G+ 的无关 `modules/`。它们**只筛平台模块**，不再列任何项目仓。

### 4.3 版本策略（决定"可复现"还是"跟手"）

| 场景 | 写什么 | 后果 |
|---|---|---|
| 发布 / 交付 / 给人接手 | **根仓整体 tag**（`vX.Y.Z`） | 可复现；应用 `VERSION` 与之对应 |
| 平台（zephyr）与第三方模块 | **commit 哈希** | 唯一正确写法；分支会在你不知情时变 |
| 自己天天改 | 工作区分支 | 只影响本机；对外交付必须打 tag |

**升级流程（唯一允许的改法）**：

```text
1. 应用：改代码 → 改 VERSION / CHANGELOG → 提交 → 根仓整体 tag vX.Y.Z → push
2. 平台升级：改 west.yml 的 zephyr revision（一处）→ west update → 重编所有项目档应用
3. 记录：docs 里写清"这次动了哪几层、旧版本号、新版本号"
```

禁止：在 `west.yml` 里写 `revision: HEAD`、在 `prj.conf` 里写死别人的绝对路径、
把 `zephyr` 换成"最新 main"却不改文档里的实测数字。

---

## 5. 应用目录门面：打开目录 30 秒内看懂"做了什么"

仓不再按项目拆，**门面责任就落到每个应用目录的 `README.md` 上**——这是硬要求，不是建议。

### 5.1 README 首屏四件事（顺序不许变）

| # | 内容 | 通过标准 |
|---|---|---|
| 1 | **一句话产品定义** | 外行读完知道"这块板替你做了什么"（不是"Zephyr demo"） |
| 2 | **一张能看的图**：演示截图 / 接线图 / 架构图 | 首屏内出现，图有 caption |
| 3 | **一组实测数字**：镜像尺寸、内存、关键耗时、验收结果 | 每个数字带测量条件（板/档位/工具/日期） |
| 4 | **30 秒上手**：3~5 条命令，从 clone 到跑起来 | 别人照敲能出结果；不是"详见文档" |

其后才是：硬件清单、架构、构建、烧录、命令/协议、验收判据、排障、边界。

### 5.2 必备文件

| 文件 | 项目档 | 说明 |
|---|---|---|
| `README.md` | ✅ | 上面 5.1 的结构 |
| `VERSION` | ✅ | 版本唯一来源；构件的版本宏、镜像头、横幅都从这里取 |
| `CHANGELOG.md` | ✅ | 按版本记录"改了什么、实测变了什么"（给接手人看趋势） |
| `docs/` | ✅ | 验收记录、抓包、截图、方案；**证据跟着应用走**，`kharon-docs` 只留索引与教程 |
| `assets/` | ✅ | README 首屏用的图（png/gif），与 `docs/` 的原始证据分开 |
| `src/` `prj.conf` `boards/*.overlay` | ✅ | 构建入口 |
| `sysbuild/` `prj_<variant>.conf` | 按需 | 有 bootloader / 多档位时 |
| `.gitignore` `.gitattributes` | ✅ | 挡产物与真实配置；统一换行 |
| `LICENSE` | 建议 | 私仓也建议写"All rights reserved"或明确许可 |
| CI | 由根仓统一 | 根 `.github/workflows` 里按应用路径做 matrix，不在每个目录建 workflow |

### 5.3 GitHub 上的门面（仓级别）

因为应用不单独建仓，仓库级别门面落在**根仓 + 每次发版**：

| 位置 | 要求 |
|---|---|
| 根 README「应用目录索引」 | 每个项目档一行：目录 / 版本 / 一句话说明；两跳内能找到它的 README |
| **Release** | 每次整体 tag 发 Release，按应用附 `zephyr.hex` / `*.uf2` / `*.signed.bin` / `*.apk` + 首屏截图 |
| 根仓 About / Topics | 一句话总述 + `zephyr` + 芯片族 + 领域；单个应用不重复建仓，也就不用重复维护 About |
| 每个应用 README 顶部 | 指回根 README 索引，说明"本应用属于 kharon 的哪条产品线" |

### 5.4 README 骨架（直接抄）

```markdown
# <项目名> — <一句话：这块板替你做了什么>

![演示](assets/demo.png)

| 项 | 值 |
|---|---|
| 硬件 | <板 / 芯片 / 外设> |
| 固件尺寸 | flash <x> B（<y>%）、RAM <z> B |
| 关键指标 | <耗时 / 速率 / 精度，带条件> |
| 验收 | <AC 条数，全 PASS / 部分> |
| 版本 | `VERSION` = x.y.z（对应根仓整体 tag `vx.y.z`） |

## 30 秒上手
```powershell
<3~5 条命令>
```

## 它做了什么（架构 / 数据流）
## 构建与烧录
## 命令与协议
## 验收（判据 + 实测）
## 排障
## 边界（明确没做的）
```

> 反例（现在就在犯）：README 从"环境变量怎么设"开始写；首屏全是目录树；
> 数字写在正文里但没说哪块板、哪个档位、哪天测的。

---

## 6. 新应用接入：固定 6 步

以后每加一个应用（不管 STM32、ESP32、nRF 还是 Android），照这个顺序，**不许跳步**：

| # | 动作 | 产物 | 通过标准 |
|---|---|---|---|
| 1 | 在 `applications/<family>/<name>` 从 `_template` 复制骨架 | 一个新目录 + 根仓提交 | `west build` 能在空 `main()` 上过 |
| 2 | 写 `README.md`（按 §5 模板） | 接手文档 | 一个没参与过的人照 README 能编出镜像 |
| 3 | 判定档位（项目 / 实验），补齐 `VERSION`（项目档还要 `CHANGELOG`） | 版本来源 | 镜像横幅里的版本与 `VERSION` 一致 |
| 4 | 在根 README「应用目录索引」加一行 | 索引 | 从根 README 两跳内能找到它的 README |
| 5 | 在根 CI 的 matrix 里加一条（板 + 应用路径 + 尺寸预算） | CI 条目 | 超预算会红，能挡住合并 |
| 6 | 需要单产品精简清单时，在 `kharon-manifest` 加一份 `--mf <product>.yml` | 单产品入口 | 干净目录 `west init -m ... --mf` 能拉全 |

**反例**：先写代码、后想文档；先上板、后补 `VERSION`；**为一个目录建一个新仓**（多一套 CI 和门面，收益为零）。

---

## 7. 跨层变更的影响面

改哪一层，必须同时改什么（这是"两次提交"的真正含义）：

| 改动 | 必须同步 | 必须重跑 |
|---|---|---|
| 平台 commit 上移 | `west.yml` 两处（`manifest` 与快照段）、所有产品编译 | 每个产品的最小构建；记下尺寸变化 |
| 板级 DTS / defconfig | 用到该板的产品 `boards/*.overlay` | 该板所有产品冒烟 |
| 共享层 API | 所有引用它的产品（grep + 编译） | 共享层单测 + 受影响产品构建 |
| 产品 `prj.conf` | 该产品 README 的"实测数字" | 该产品 AC 清单 |
| 工具层 | 不要求产品改；但 runner 的板目标表要同步 | 一条 build/flash 闭环 |

---

## 8. CI 与质量门

仓只有根仓一层，所以 CI 也在一处，按应用路径做 matrix：

| 级别 | 在哪跑 | 跑什么 | 什么时候 |
|---|---|---|---|
| **单应用门** | 根仓 CI 的一个 matrix 条目 | 编译 + 尺寸/内存预算 + 静态检查 | 每次 push / PR（改到该应用或公共层时） |
| **全量门** | 根仓 CI 的夜间任务 | 用**钉住的平台**把所有项目档应用各编一遍 | 每晚 / 平台升级时 / 发版前 |

单应用门保证"这个应用没坏"；全量门保证"这一组 commit 还能一起工作"。
两者在同一个 workflow 文件里，改预算只改一处。

尺寸预算举例（写进 CI，超了就红）：

```text
boot  < 128 KB 且 < 62%     # F411 当前 60.41%
app   < 384 KB 且 < 32%     # 单槽上限
RAM   < 131,008 B（含 64 B retained）
```

---

## 9. 什么不进 git

| 类别 | 位置 | 现在的问题 |
|---|---|---|
| `zephyr/`、`modules/`、`bootloader/` | 工作区内，`west update` 重建 | 1.3 GB / 7 万文件，已 ignore，正确 |
| `build/` | 工作区内，可删 | 1.0 GB，已 ignore，正确 |
| `.work/`（抓包、临时脚本、验证输出） | **应移到仓库树外**，如 `C:\Users\xiao1\kharon-work` | 现 6.2 GB 在树内，备份/换机器时最痛 |
| 固件产物（`.hex` `.bin` `.uf2` `.apk`） | Release 附件，不进源码仓 | 根目录还躺着一个 170 KB 的 APK |
| 真实配置（口令、`cmd_key`） | 本机，模板入库 | 已按模板处理，保持 |

`docs/` 里的截图和 pcap 属于"证据"，可以入库，但要**按文档分目录**（现在根 `docs/` 混着 CT117E 的
临时裁图脚本和方案文档，应随 CT117E 仓一起迁走）。

---

## 10. 命名与权限

| 类别 | 约定 | 说明 |
|---|---|---|
| 固件仓 | `kharon`（含 `zephyr-workspace/{applications,kharon-boards,elab-app-common,docs,kharon-manifest}`） | 唯一一个装源码的仓 |
| 工具仓 | `kharon-ide` | 唯一子模块；带 venv / 前端产物，独立发布 |
| 平台 fork | `kharon-zephyr`（若将来必须 fork） | 现在直接用上游，由 `west.yml` 钉 commit |
| 应用 | `applications/<family>/<name>`（一个应用一个目录，不建仓、不写进 `west.yml`） | `_template`、`app_sim`、`kharon_probe` 是特例，README 里要写明定位 |
| 板级 / 共享 | `kharon-boards` / `elab-app-common`（目录名保留，已在固件仓内） | 不单独建仓 |
| 发布 | 固件仓整体 tag `vX.Y.Z`；IDE 自己一套 tag | `VERSION` 是应用级版本，不必与整体 tag 号相同 |

权限：根仓与 IDE 已公开；新增仓默认 private，接手人加 collaborator；CI 用 deploy key；**不要**把 PAT 写进 `west.yml`
（用 `west update` 的 git credential 或 SSH url）。

---

## 11. 反模式（见到就拒绝）

1. **monorepo 收编**：把 5 个子仓 `subtree` 进大仓，历史/CI/权限全绑一起，回到"一个大仓库 git"。
2. **产品引用产品**：`f411_rtt` 里 include `sysmon_bridge` 的头文件。
3. **板级逻辑写进产品**：在 `boards/*.overlay` 里定义引脚复用算法——那是 L2 的事。
4. **共享层提前抽象**：只有一个用户就上提到 L3。
5. **为一个应用目录建仓**：多一套 CI、多一个 tag、多一个要维护的 About/Release——收益是零，成本是长期的。2026-12-03 试过 8 个，当天回滚。
6. **应用之间复制公共代码**：第三个应用要复用第二遍时，抽到 `elab-app-common`，不要复制第三份。
7. **`revision: main` 当交付基线**：文档里的数字第二天就不成立。
8. **实验目录也写完整门面**：`blinky_s3` 不需要 AC 表，写"这是什么 + 怎么烧"就够。
9. **把 `.work`、build 产物、APK 提交**：仓库变成网盘。

---

## 12. 结构演进记录（两次已回滚的尝试）

| 阶段 | 动作 | 结果 |
|---|---|---|
| **P0 文档化**（✅ 2026-12-03） | 本文档 + 根 README 指向它 | 任何人读一遍能说出"新应用该放哪" |
| **拆仓尝试**（❌ 2026-12-03 当天回滚） | 按"一个完整项目一个仓"在地拆出 8 个项目仓，各自 `git init` + tag | 仓数 6 → 14：多出 8 套 CI、8 份 tag、8 个门面；收益只有"打开一个目录进一个仓"。**过度拆分，全量回滚** |
| **六层各一仓**（原形态） | 平台 / 板级 / 共享 / 工具 / 文档 / 入口各一仓（+根仓 = 6 个） | 每次改一行 DTS 或一篇文档都要回根仓再提交一次指针；单机单人开发，这个税不值得 |
| **收成 2 仓**（✅ 2026-12-03） | `kharon-boards` / `elab-app-common` / `kharon-docs` / `kharon-manifest` 的 `.git` 移入备份目录，内容并入固件仓；`.gitmodules` 只留 `kharon-ide`；`west.yml` 删掉这四条 project（否则 `west update` 会 reset 父仓） | 仓数 6 → **2**；`west topdir` / `manifest --validate` / `west list` / `west boards` / `west build --cmake-only` 全部实测通过 |

### 12.1 当前仓清单（2 个）

| 仓 | 内容 |
|---|---|
| `kharon`（固件仓） | 应用（23 个目录）、`kharon-boards`、`elab-app-common`、`docs`、`kharon-manifest`（west 清单与精简清单）、根 README / ARCHITECTURE |
| `kharon-ide`（工具仓，子模块） | CLI、驾驶舱、烧录 runner、`.deps`（venv / ccache / 工具链缓存） |

### 12.2 并仓带来的两个已知约束

1. **板级 / 共享模块必须用 `EXTRA_ZEPHYR_MODULES` 挂进构建**——它们不再是 west project，
   Zephyr 的自动发现看不到；`ZEPHYR_EXTRA_MODULES` 也支持（`zephyr_module.cmake:39` 二者合并）。
   每个 shell 需设：
   `EXTRA_ZEPHYR_MODULES=<topdir>\kharon-boards;<topdir>\elab-app-common`，
   `kharon` CLI 的 provider 会自动设。
2. **`west update` 只碰 zephyr 与上游模块**；板级 / 共享 / 文档 / 应用随固件仓走，
   更新它们用普通 `git pull`，不用 west。

### 12.3 待做（都不改变上面的结构）

1. **CI 落到固件仓**：一个 workflow、按应用路径 matrix（现在还没有）；
2. **`.work`（6.2 GB）移出仓库树**，见 §9；
3. **CT117E 文档就近化**：工作区根 `docs/CT117E-*.md` 与截图应进 `applications/stm32g4/ct117e_board_test/docs/`；
4. **统一门面**：15 个实验目录缺 README 的补齐（只写"这是什么 / 怎么烧 / 边界"）；
5. **接手复现**：在干净目录跑一次 `git clone --recursive` + `west init -l` + `west update` + 一个应用构建（需网络，未做）。

**回退说明**：两次尝试的 `.git` 都在 `C:\Users\xiao1\Desktop\ELAB\_kharon-repo-backup-20261203\`
（`merge-2repo\` 下是本次四个仓），要恢复某个仓只需把对应 `.git` 移回原位。

---

## 13. 一句话总结

> **源码只有 2 个仓：`kharon` 装固件（应用 / 板级 / 共享 / 文档 / 清单），`kharon-ide` 装工具；依赖只许向下，入口只有一个，版本钉在清单里。**
> 打开任何一个应用目录的第一屏，都应该能看懂"这块板替你做了什么、现在到哪一步"——
> 这是 README 要达到的效果，不需要为它多建一个仓库。
> 做到这几条，第 30 个应用进来时不用再讨论"该放哪"——按 §6 六步走就行。
