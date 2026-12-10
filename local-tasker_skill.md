# local-tasker 调度器使用速查

**slot（槽位）**对应一个 CPU 核（core）：任务申请几个 slot，就占用几个核并行运行。
**默认只申请 1 个 slot。**

## 提交任务

```bash
local-tasker -N <slot> -L <label> <CMD>
```

| 参数 | 说明 |
|---|---|
| `-N <slot>` | 该任务占用的总核数，按 `n_slot = n_mpi × n_openmp` 计算（默认 1） |
| `-L <label>` | 任务名，便于在队列里辨认 |
| `<CMD>` | 要执行的命令 |

例如：

```bash
local-tasker sleep 10
```

提交成功后，命令会返回一个 **jobid**（任务编号），后续的查询和操作都用它。

## 约定：不要在 local-tasker 里直接提交 shell

按站点约定，不要直接把 `sh`、`bash`、`zsh` 这类 shell 作为任务提交。
需要说明的是，`local-tasker bash -c '...'` 实测是能跑通的，所以这是一条
**使用约定，而不是技术限制**。

如果任务需要特定的外部环境（比如加载 Intel 编译器），请把它写进脚本文件：

```bash
#!/bin/bash
# xxx.sh
source /opt/intel2026/oneapi/setvars.sh --force
local-tasker -N <slot> -L <label> <CMD>
```

然后在当前 shell 里执行 `bash xxx.sh` 提交任务。环境在脚本中准备好之后，
真正的计算命令才进入队列。

## 工作域隔离（work-tree）

同一个 Linux 账号下运行多个 LLM 实例时，用 `--work-tree <标签>` 给任务打隔离标签：

```bash
local-tasker --work-tree llm-a -N 4 -L train ./run.sh
```

- 任务列表**默认显示全部任务**；`local-tasker --work-tree llm-a` 只显示该标签的任务。
- 列表里 jobid 后面的 `#` 表示该任务带隔离标签（例如 `1001#`），不会显示标签内容。
- 暂停、恢复、重新排队、删除、杀死任务时，必须带上匹配的标签：

```bash
local-tasker --pause 1001 --work-tree llm-a
local-tasker --cont  1001 --work-tree llm-a
local-tasker -k      1001 --work-tree llm-a
```

- **记住自己的标签**：每个 LLM 实例固定使用一个标签，提交、查询和操作都带上它。
  不要频繁更换标签，也不要在没必要时清标签。
- 任务用完后，用 `-C` 只清理**自己 work-tree 下已完成**的任务：

```bash
local-tasker -C --work-tree llm-a
```

  注意：不带 `--work-tree` 的 `-C` 只会清理未打标签的完成任务，不会清理你的
  tagged 任务；带上标签才能清掉自己的历史记录。
- 不带标签或标签不匹配的操作会被拒绝。
- `--unlock-tag` 是**最后的兜底手段**，不是日常操作。只有忘记自己的标签、
  标签记录丢失，或确实需要接管一个无法确认归属的历史任务时才使用。
  它会**永久删除该任务的 work-tree 标签**，之后该任务就按普通任务处理；
  这一步不能和其他命令一起用：

```bash
local-tasker --unlock-tag 1001                    # root
local-tasker --unlock-tag=<credential> 1001       # 普通用户
```

  普通用户用 `local-tasker --show-credential` 查看自己的 credential。
  用完兜底后，后续任务仍应继续使用自己的标签。
- 没有设置 `--work-tree` 的历史任务不受限制，原有用法不变。

## 查看任务

```bash
local-tasker              # 查看当前用户的任务（默认显示全部工作域）
local-tasker --work-tree llm-a   # 只看 llm-a 工作域的任务
local-tasker -A           # 查看所有用户的任务
local-tasker -i <JOBID>   # 查看某个任务的详细信息（含 CPU / 内存占用）
```

## 操作任务

```bash
local-tasker -C --work-tree llm-a   # 清理自己工作域下已完成的任务
local-tasker -r <JOBID>        # 移除任务
local-tasker -k <JOBID>        # 杀死任务
local-tasker --pause <JOBID>   # 暂停任务
local-tasker --cont <JOBID>    # 继续（恢复）该任务
```

> **注意：恢复单个任务请用 `--cont`，不要用 `--resume`。**
> `--resume` 的参数是**用户名**，作用是“解锁该账户并恢复其全部任务”，
> 与 `--suspend` 配对使用；它对单个 jobid 不起作用。

> 列表里带 `#` 的任务受 work-tree 保护，操作时要同时给匹配的
> `--work-tree`（或 `--unlock-tag`），否则会被拒绝。

## 使用范围

只使用上面列出的选项，不要使用文中未提到的其他选项。
