---
name: local-tasker
description: 使用 local-tasker 管理 Linux 计算任务，包括任务提交、CPU slot 分配、队列查询、任务控制、资源监测和 work-tree 工作域隔离。当需要提交计算任务、查询任务状态、暂停或恢复任务、清理任务队列时使用此 Skill。
---

# local-tasker 调度器使用规范

## 1. 基本概念

`local-tasker` 是用于管理 Linux 计算任务的调度器。

**Slot（槽位）** 对应一个 CPU 核（core）。任务申请几个 slot，就占用几个核并行运行。

- 默认申请 **1 个 slot**。
- 对于 MPI + OpenMP 混合并行任务，申请的 slot 数量应满足：

  \[
  N_{\mathrm{slot}}=N_{\mathrm{MPI}}\times N_{\mathrm{OpenMP}}
  \]

- 提交任务时，应根据实际并行配置指定 slot 数量，避免资源申请与实际使用不一致。

## 2. 提交任务

基本命令：

```bash
local-tasker -N <slot> -L <label> <CMD>
```

| 参数 | 说明 |
|---|---|
| `-N <slot>` | 任务申请的总 CPU slot 数量，默认 1 |
| `-L <label>` | 任务名称，用于在队列中辨认 |
| `<CMD>` | 实际执行的计算命令 |

例如：

```bash
local-tasker sleep 10
```

或者：

```bash
local-tasker -N 32 -L graphene ./openmx graphene.dat
```

提交成功后，调度器返回一个 `jobid`（任务编号）。

后续查询、暂停、恢复、删除和终止任务时，均使用该 `jobid`。

## 3. Shell 提交约定

**不要直接将 shell 作为 local-tasker 的任务提交。**

按照当前站点的使用约定，不要直接提交 `sh`、`bash`、`zsh` 等 shell 作为计算任务。

需要明确的是：

```bash
local-tasker bash -c '...'
```

实际测试可以正常运行。因此，这属于站点使用约定，而不是调度器本身的技术限制。

### 需要加载外部环境时

如果计算任务依赖特定的外部环境，例如 Intel oneAPI 编译器，应先在提交脚本中加载环境，再提交真正的计算命令。

例如：

```bash
#!/bin/bash
# submit.sh

source /opt/intel2026/oneapi/setvars.sh --force

local-tasker -N 32 -L graphene ./openmx graphene.dat
```

然后在当前 shell 中执行：

```bash
bash submit.sh
```

执行流程为：

1. 在当前 shell 中运行提交脚本。
2. 加载所需的编译器和运行环境。
3. 调用 `local-tasker` 提交实际计算命令。
4. 真正的计算任务进入调度队列。

**不要把环境初始化脚本本身作为计算任务提交。**

## 4. 工作域隔离（work-tree）

### 4.1 基本原则

当同一个 Linux 账号下运行多个 LLM Agent 或多个独立工作实例时，必须使用 `--work-tree <标签>` 隔离各自提交的任务。

例如：

```bash
local-tasker --work-tree llm-a -N 4 -L train ./run.sh
```

这里 `llm-a` 是该实例的工作域标签。

**每个 LLM 实例必须固定使用自己的 work-tree 标签。**

工作域隔离的基本规则：

- 提交任务时必须指定自己的 `--work-tree`。
- 查询任务时使用自己的 `--work-tree`。
- 暂停、恢复、删除、终止任务时必须使用匹配的 `--work-tree`。
- 清理任务时只能清理自己工作域下的已完成任务。
- 不要随意更换标签，也不要在没有必要时解除标签。

### 4.2 查询工作域

```bash
local-tasker
```

默认显示当前用户的任务，包括全部工作域的任务。

```bash
local-tasker --work-tree llm-a
```

只显示 `llm-a` 工作域下的任务。

如果配置文件 `config.ini` 为当前用户设置了默认 `work_tree`，则任务列表会受到该默认过滤条件的限制；未设置默认工作域过滤时，列表显示全部任务。

列表中 jobid 后面的 `#` 表示该任务带有 work-tree 隔离标签，例如：

```text
1001#
1002
1003#
```

其中 `1001` 和 `1003` 是带标签的任务，但列表不会直接显示标签内容。

### 4.3 操作工作域任务

对于带有 work-tree 标签的任务，所有操作都必须指定匹配的工作域标签。

例如：

```bash
local-tasker --pause 1001 --work-tree llm-a
local-tasker --cont  1001 --work-tree llm-a
local-tasker -k      1001 --work-tree llm-a
local-tasker -r      1001 --work-tree llm-a
```

不带标签或标签不匹配的操作会被拒绝。

### 4.4 清理工作域

使用 `-C` 清理自己工作域下已经完成的任务：

```bash
local-tasker -C --work-tree llm-a
```

注意：

- 带 `--work-tree llm-a`：清理 `llm-a` 工作域下已完成的任务。
- 不带 `--work-tree`：只清理未打标签的已完成任务，不会清理带标签的任务。

因此，**LLM Agent 应始终带上自己的 work-tree 标签执行清理操作**。

### 4.5 解除工作域标签（特殊情况）

`--unlock-tag` 是最后的兜底手段，不是日常操作。

仅在以下情况使用：

- 忘记了任务所属的工作域标签。
- 标签记录丢失。
- 确实需要接管一个无法确认归属的历史任务。

命令：

```bash
local-tasker --unlock-tag 1001
```

Root 用户可以直接执行。

普通用户需要提供 credential：

```bash
local-tasker --unlock-tag=<credential> 1001
```

查看自己的 credential：

```bash
local-tasker --show-credential
```

**重要注意事项：**

1. `--unlock-tag` 会永久删除指定任务的 work-tree 标签。
2. 标签解除后，该任务将按普通任务处理。
3. 该操作不能与其他命令组合使用。
4. 不要将 `--unlock-tag` 用作日常任务管理手段。
5. 解除标签后，后续新任务仍然必须使用自己的 work-tree。

没有设置 work-tree 的历史任务不受上述隔离限制，原有使用方式保持不变。

## 5. 查看任务

### 5.1 查看当前用户任务

```bash
local-tasker
```

默认显示当前用户的任务。

### 5.2 查看指定工作域

```bash
local-tasker --work-tree llm-a
```

只显示指定工作域的任务。

### 5.3 查看所有用户的任务

```bash
local-tasker -A
```

### 5.4 查看单个任务详情

```bash
local-tasker -i <JOBID>
```

显示指定任务的详细信息，包括：

- 任务状态
- CPU 使用情况
- 内存使用情况
- 其他任务运行信息

当需要判断任务是否正常运行、是否占用预期资源时，优先使用该命令。

### 5.5 等待任务（优先使用 `--wait-time`）

**需要等待任务完成，或需要等待一段时间后返回任务当前状态时，优先使用 `--wait-time`，不要使用轮询，也不要优先使用 `-w`。**

提交新任务并等待（`--wait-time` 可以放在命令前或命令后）：

```bash
local-tasker --work-tree llm-a --wait-time 300 -N 4 -L train ./run.sh
local-tasker --work-tree llm-a -N 4 -L train ./run.sh --wait-time 300
```

等待已有任务：

```bash
local-tasker -J <JOBID> --wait-time 300
```

说明：

- 任务完成、失败、被杀死或等待超时后，输出与 `local-tasker -i <JOBID>` 相同的详细信息。
- 超时后一定会返回当前任务状态（排队中、运行中、暂停、已完成等），不同状态下信息内容可能不同；**超时不会取消或杀死任务**。
- 已完成的任务会立即返回；不存在的任务会报错。
- 状态变化由服务端通过 Unix socket 通知，不需要客户端轮询；可以有多个客户端同时等待同一个任务。
- 时间参数可以是纯数字（默认按秒，例如 `300`），也可以带单位后缀：`s`、`m`、`h`、`d`、`w`，支持小数和组合写法（如 `0.5m`、`1m30s`）。
- Debug 模式下同样可用（`make DEBUG=1` 生成 `local-tasker-debug` / `local-taskerhub-debug`）。

## 6. 操作任务

常用操作如下：

| 操作 | 命令 | 说明 |
|---|---|---|
| 清理完成任务 | `-C` | 清理已完成的任务 |
| 移除任务 | `-r <JOBID>` | 从队列中移除任务 |
| 杀死任务 | `-k <JOBID>` | 终止指定任务 |
| 暂停任务 | `--pause <JOBID>` | 暂停指定任务 |
| 恢复任务 | `--cont <JOBID>` | 恢复指定任务 |

对于带 work-tree 标签的任务，必须在上述命令中追加匹配的：

```bash
--work-tree <标签>
```

例如：

```bash
local-tasker -C --work-tree llm-a
local-tasker -r 1001 --work-tree llm-a
local-tasker -k 1001 --work-tree llm-a
local-tasker --pause 1001 --work-tree llm-a
local-tasker --cont 1001 --work-tree llm-a
```

### 特别注意：--cont 与 --resume 的区别

恢复单个任务必须使用：

```bash
local-tasker --cont <JOBID>
```

**不要使用 `--resume <JOBID>` 恢复单个任务。**

两者用途不同：

- `--cont`：恢复指定的单个任务。
- `--resume <用户名>`：解锁指定用户账户，并恢复该用户的全部任务。

`--resume` 与 `--suspend` 配对使用，不是单个任务的恢复命令。

## 7. Agent 执行规范

LLM Agent 使用 local-tasker 时，必须遵循以下规则。

### 7.1 任务提交

1. 根据计算任务的 MPI 和 OpenMP 并行配置确定 slot 数量。
2. 为任务指定有辨识度的 `-L` 标签。
3. 使用当前 Agent 固定的 work-tree 标签提交任务。
4. 如果需要特定编译器或运行环境，先在提交脚本中加载环境。
5. 记录提交成功后返回的 jobid。

### 7.2 任务查询

1. 查询任务时使用自己的 work-tree 标签。
2. 需要查看资源使用情况时，使用 `-i <JOBID>`。
3. 需要等待任务完成或限时等待查看当前状态时，使用 `--wait-time`，不要轮询，也不要优先使用 `-w`。
4. 不要仅凭任务是否出现在全局列表中判断任务归属，应结合工作域进行确认。

### 7.3 任务操作

1. 操作前确认 jobid。
2. 对带标签的任务，必须提供匹配的 work-tree。
3. 恢复单个任务使用 `--cont`。
4. 不要使用 `--unlock-tag` 代替正常的工作域操作。

### 7.4 任务清理

任务结束后，使用：

```bash
local-tasker -C --work-tree <自己的标签>
```

只清理自己的已完成任务。

不要清理其他 Agent 工作域中的任务。

## 8. 命令使用范围

**严格限制：只使用本 Skill 中明确列出的命令和选项。**

不要自行猜测、推导或使用本文未介绍的 local-tasker 参数。

如果当前任务需要的功能无法通过上述命令完成，应先说明限制，不要擅自尝试其他选项。

