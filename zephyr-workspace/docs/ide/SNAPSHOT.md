# ide/ 目录的来源与同步规则

## 来源

| 项目 | 值 |
|---|---|
| 源仓库 | `https://github.com/xkk6663/kharon-ide` |
| 源路径 | `kharon-ide/docs/` |
| 快照 commit | `25bc1dd` |
| 快照日期 | 2026-11-27 |
| 文件数 | 272（其中 263 个在 kharon-ide 仓已跟踪，9 个为当时未提交的改动/新增） |

导入方式：整棵树原样镜像（`assets/ current/ design/ tutorials/ zephyr-learn/ README.md`），
目录结构、内部相对链接保持不变。

## 同步规则

1. **单一事实源是 kharon-ide 仓**。本目录是只读快照，不在这里直接编辑。
2. 需要更新时，从源头重新镜像一次，并在本文件记录新的 commit 与日期：

```powershell
$src = "C:\Users\xiao1\Desktop\ELAB\kharon\kharon-ide\docs"
$dst = "C:\Users\xiao1\Desktop\ELAB\kharon\zephyr-workspace\docs\ide"
robocopy $src $dst /MIR /XD .git
```

3. 提交信息按 `docs(ide): sync from kharon-ide@<sha>` 写，便于回溯。

## 已知限制

- `design/` 下有若干链接指向 kharon-ide 的源码（如 `../../cockpit/web/vite.config.ts`、
  `../../packages/dsh-elab-cockpit/...`、`../../AGENTS.md`）。这些路径只在 kharon-ide 仓内有效，
  在本仓预览时点不开，属预期行为，不必逐条修。
- `zephyr-learn/` 与 `zephyr/` 主题相近但来源不同：前者是 IDE 项目内的 Zephyr 学习笔记，
  后者是本仓原创的 Zephyr 教程。两份内容不重叠，检索时按来源区分。
