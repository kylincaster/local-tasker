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

## 查看任务

```bash
local-tasker              # 查看当前用户的任务
local-tasker -A           # 查看所有用户的任务
local-tasker -i <JOBID>   # 查看某个任务的详细信息（含 CPU / 内存占用）
```

## 操作任务

```bash
local-tasker -r <JOBID>        # 移除任务
local-tasker -k <JOBID>        # 杀死任务
local-tasker --pause <JOBID>   # 暂停任务
local-tasker --cont <JOBID>    # 继续（恢复）该任务
```

> **注意：恢复单个任务请用 `--cont`，不要用 `--resume`。**
> `--resume` 的参数是**用户名**，作用是“解锁该账户并恢复其全部任务”，
> 与 `--suspend` 配对使用；它对单个 jobid 不起作用。

## 使用范围

只使用上面列出的选项，不要使用文中未提到的其他选项。
