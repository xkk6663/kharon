# kharon 文档仓

两个主题目录，各自维护自己的索引，互不干扰。

| 目录 | 装什么 | 规模 |
|---|---|---|
| [`zephyr/`](zephyr/README.md) | Zephyr 侧教程与开发手册：00–26 篇、`zephyr-cli-guide.md`、`assets/`（含 6 张 DAP SVG） | 84 个文件 |
| [`ide/`](ide/README.md) | kharon-ide 的整套文档：IDE 操作教程、`zephyr-learn/` 学习区、`design/` 设计、`current/` ADR 与迁移记录 | 272 个文件 / 28.6 MB |

## 两个目录的性质不同，改的时候要分清

- **`zephyr/` 是本仓原创**。直接在这里写、在这里改，版本历史就在本仓。
- **`ide/` 是 `kharon-ide` 仓库 `docs/` 的镜像快照**（2026-11-27 导入，源 `kharon-ide@25bc1dd`）。
  单一事实源仍在 kharon-ide 仓；本目录只读，改内容请回源头改，再同步过来，否则两份会漂移。
  已知限制：`ide/design/` 里部分链接指向 kharon-ide 的源码（`../../cockpit/...`、`../../packages/...`），
  在本仓解析不到，属预期。详见 [`ide/SNAPSHOT.md`](ide/SNAPSHOT.md)。

## 怎么用

- 查 Zephyr 教程与命令 → 进 `zephyr/README.md`
- 查 IDE 怎么操作、架构决策怎么来的 → 进 `ide/README.md`

## 拉取

在 kharon 工作区里，本仓被登记为 `kharon-docs` project（`kharon-manifest/west.yml`，落点 `docs/`）：

```powershell
west update kharon-docs     # 只更新文档，不碰 zephyr 树
```
