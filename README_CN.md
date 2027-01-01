# LocalTasker

**多用户任务调度器**——可以把它当成共享工作站的轻量级 Slurm。两个二进制就够了：`local-tasker`（客户端命令行）和 `local-taskerhub`（以 root 运行的守护进程）。不用搭集群、不用配数据库，也不依赖任何守护进程框架。

LocalTasker 源自 Task Spooler 这一系的任务排队工具，但早已不是“换了个名字的排队器”。在一轮轮扩展之后，它变成了另一种形态的工具：中心化的多用户队列、崩溃恢复、cgroups 资源管控、NUMA 感知的 CPU 绑定、墙上时间调度，以及一套庞大得多的命令行。今天这个名字反映的是项目发展至此的样子，而不是一次简单的改名。

[English](README.md) · [上游 Task Spooler](https://github.com/justanhduc/task-spooler) · [更新日志](CHANGELOG.md)

## 现在能做什么

- **多用户中心队列**——一个 root 守护进程服务所有用户；按用户分配槽位预算，通过 `SO_PEERCRED` 鉴权，配置可运行时热加载（`local-tasker -X`）。
- **崩溃安全**——SQLite3 以 WAL 模式保存任务、状态和耗时数据，跨崩溃与重启不丢；服务端重启后客户端自动重连，把正在跑的任务重新挂上。
- **资源管控**——cgroups v1/v2 的 CPU 配额和 freezer 冻结/恢复；可选的 NUMA 感知 CPU 绑定，带 cpuset 和自动碎片整理。
- **调度能力**——任务依赖（`-D` / `-W`）、墙上时间限制与超时自动暂停/重新排队（`--wtime`、`--add-wtime`）、定时启动（`--at`）、标签和优先级。
- **可观测性**——`-l` / `-A`、`-i`、`-s`、`-M json|tab|default`、`-t`、`-c`、`-o`、`--find-by-pid`。
- **带状态通知的等待**——`--wait-time` 在提交或等待已有任务时有界等待，服务端通过 Unix socket 推送状态变化（不轮询），任务结束或超时后返回与 `-i` 相同的详细信息；超时不会取消或杀死任务。
- **资源监测**——`-i` 显示整个任务的 CPU user/system/total、CPU 效率（MPI 多核可超过 100%），以及采样得到的 RSS 平均/峰值/当前值。CPU 数据来自任务 cgroup，覆盖所有 rank/子进程/线程；RSS 以可配置的低频轮询采集；VIRT 为主 PID 的虚拟内存大小。
- **GPU 调度与隔离**——独立 GPU 构建（`GPU=1`，`./make.py` 自动探测）、`-g/--gpu` 多卡显存申请、按用户 GPU 显存配额、统一共享 MPS 服务、异步显存监控与 `increase`/`kill` 超额策略、`--gpu-detail` 状态展示，以及 cgroup 设备访问隔离（纯 CPU 任务无法访问 GPU，GPU 任务只能访问分配到的卡）。详见 [`docs/gpu.md`](docs/gpu.md)。
- **自动化**——带占位符的 `--on-finish` 回调、`--n-retry`、卡死任务健康检查、服务端环境变量标记。
- **运维简单**——服务端配置全在 `config.ini`，`./make.py` 负责探测主机，`--daemon` / `--start-service` / `--only-daemon`，以及单实例保护。

## 相比原版 Task Spooler 新增的能力

上游项目在 [justanhduc/task-spooler](https://github.com/justanhduc/task-spooler)。它面向单用户排队 CPU/GPU 任务，提供 GPU 自动分配、并发任务数限制、标签、依赖，以及前台/后台运行。LocalTasker 保留了熟悉的命令形态，但下面这些能力和参数是本项目后续新增的，**原版并不具备**：

| 能力 | LocalTasker 参数 | 新增了什么 |
|---|---|---|
| 中心化多用户调度 | `-A`、`-X`、`--suspend`、`--resume`、`config.ini` 的 `[user:NAME]` | 一个由 root 管理的队列、对端鉴权、按用户限制槽位 |
| 崩溃恢复 | SQLite3 WAL + 客户端自动重连 | 任务、状态和耗时跨重启保留；运行中的任务无缝续接 |
| cgroups 资源隔离 | `--pause`、`--cont`、`make CGROUP_V2=1` | 真正的 CPU 配额与 freezer 冻结/恢复（原版没有） |
| 墙上时间管理 | `--wtime`、`--add-wtime`、`--requeue` | 超时任务被暂停、挪到队尾，并进入冷却期 |
| 定时执行 | `--at` | 支持 `+5m`、`14:00` 或 ISO 风格时间戳 |
| CPU / NUMA 绑定 | `LT_CPU_BIND=1`、`--no-bind`、`--no-bind-defrag` | 拓扑感知分配、cpuset、保持 NUMA 亲和性的碎片整理 |
| GPU 调度与配额 | `GPU=1`、`-g/--gpu`、`--gpu-detail` | 多卡显存申请、用户 GPU 配额、统一 MPS、异步监控、cgroup 设备访问隔离（详见 `docs/gpu.md`） |
| PID 反查 | `--find-by-pid` | 查出某个 PID（含其子进程）属于哪个任务 |
| 丰富的任务回调 | `--on-finish`、`LT_ONFINISH` | 占位符覆盖退出码、各项耗时、标签、槽位、输出路径 |
| 任务健康检查 | 自动执行 | 卡住的 RUNNING 任务转为 `ABNORMAL` 并释放槽位 |
| stderr 分离 | `-e` | 写入 `<output>.err`（原版的 `-E` 写的是 `.e` 文件） |
| 服务端配置文件 | `config.ini` | 配置确定且经过校验，不再依赖 `TS_*` 环境变量 |
| 环境感知的初始化 | `./make.py` | 编译前先探测拓扑、cgroups 版本和工具链 |
| 免 root 测试通道 | `make DEBUG=1` | 独立的 socket、数据库和二进制，cgroups 编译为空操作 |
| 失败重试 | `--n-retry` | 任务在 15 秒内失败时自动重跑 |
| 服务端锁 | `--lock-lt`、`--unlock-lt` | 维护期间锁定队列 |
| 服务管理 | `--start-service`、`--only-daemon` | 客户端按需拉起服务端、强制单实例 |
| 严格的槽位申请 | `-N`（最小为 1） | 客户端在联系服务端前就拒绝 `-N 0` |
| 带实时状态的限时等待 | `--wait-time` | 提交或等待已有任务，通过 socket 状态通知等待到超时，并输出完整 `-i` 信息；超时后任务继续运行 |

从 Task Spooler 继承且仍在的参数：`-l`、`-t`、`-c`、`-p`、`-o`、`-i`、`-s`、`-r`、`-w`、`-k`、`-T`、`-u`、`-U`、`-S`、`-C`、`-K`、`-D`、`-W`、`-L`、`-N`、`-d`、`-B`、`-n`、`-z`、`-O`、`-f`、`-M`、`-a`、`-F`、`-R`、`-q`。上游的 GPU 参数（`-G`、`TS_VISIBLE_DEVICES`）和邮件通知（`-m`、`TS_MAILTO`）不属于 LocalTasker；这里的 `-g/--gpu` 是 LocalTasker 新增的多卡显存申请接口，详见 `docs/gpu.md`。

## 快速开始

```bash
./make.py                          # 首次运行：探测主机、确认配置、编译
sudo ./local-taskerhub --daemon    # 启动服务端（需要 root）
./local-tasker -l                  # 看队列
./local-tasker sleep 30            # 扔一个任务进去
./local-tasker -r <id>             # 删掉一个任务
./local-tasker -k <id>             # 干掉一个在跑的任务
./local-tasker --wait-time 300 sleep 30   # 提交并最多等待 300 秒（推荐）
./local-tasker -J <id> --wait-time 300    # 等待已有任务最多 300 秒
```

**需要等待任务时，优先使用 `--wait-time`，不要用 `-w` 或轮询。**
它提供有界等待，通过服务端状态通知获知变化，并在任务结束或超时后输出完整任务状态。

没有服务端在监听、且客户端以 root 运行时，`local-tasker` 会按需拉起 `local-taskerhub`。

### 使用 `--wait-time` 等待任务

```bash
./local-tasker --wait-time 300 ./run.sh        # 选项放在命令前
./local-tasker ./run.sh --wait-time 300        # ……或放在命令后
./local-tasker -J 1001 --wait-time 300         # 等待已有任务
```

- 任务完成、失败、被杀死或等待超时后，返回与 `-i <id>` 相同的详细信息。
- 超时后一定会返回当前状态（排队中、运行中、暂停、已完成等），不同状态下的信息内容会相应不同。超时不会取消或杀死任务。
- 已完成的任务会立即返回；已不存在的任务会报错并以非零状态退出。
- 状态变化由服务端通过 Unix socket 通知，客户端不轮询。多个客户端可以各自建立连接、设置独立超时同时等待同一个任务；单个客户端断开不影响其他等待者。
- 时间参数可以是纯数字（默认按秒，如 `300`），也可以带单位后缀：`s`、`m`、`h`、`d`、`w`；支持小数和组合写法，如 `0.5m`、`1m30s`。
- `--wait-time` 同样支持 Debug 通道（`make DEBUG=1`），无需 root 即可调试和测试。

### 回调示例

```bash
./local-tasker --on-finish "cat > job-{jobid}.info << 'EOF'
 pid={pid}  label={label}  exitcode={exitcode}
 realtime={realtime} usertime={usertime} systime={systime} pausetime={pausetime}
 start_time={start_time} enque_time={enque_time} end_time={end_time}
 slots={slots}
EOF" -L test_job sleep 10
```

任务结束后，`job-<id>.info` 里就是解析好的全部值——记日志、发通知、串联工作流都很方便。

## 编译

### 首次编译：`./make.py`

`./make.py` 只支持 **Python 3**（使用 Python 2.7 运行会被明确拒绝并报错）。它会检查 CPU/NUMA 拓扑（有 hwloc 就用 hwloc，否则读 sysfs）、内核实际提供的 cgroups 版本，以及编译工具链。它给出编译模式和服务端配置的提案，逐项让你确认或修改（回车＝接受推荐值），然后写入 `config.ini` 和 `build-config.mk`，最后先执行 `make clean` 再执行 `make`（可用 `--no-clean` 跳过清理）。本机跑不了的模式下会直接标为不可用并说明原因。

它还会询问是否编译可选的 **MPI PID Cleaner**，**默认不启用**；非交互场景可用 `--pid-clean` / `--no-pid-clean` 指定，选择会记录在 `build-config.mk` 的 `LT_DEFAULT_PID_CLEANER` 中。

`topology.h` 是 CPU 绑定编译唯一无法缺失的产物，它由现场探测生成、不进仓库。所以生成脚本在**第一个提问之前**就先试跑一次：如果 `gen_topology.py` 在这台机器上生不出头文件（没装 hwloc/`lstopo`、拓扑读不出来），绑定模式会带着这个原因直接被标为不可用，而不是等你把问题全答完才失败。选定绑定模式后，`make.py` 会问核心如何分组——`by_l2`、`by_core`、`by_l1`、`by_l3` 或 `by_numa`，并显示每种分组得到的组数与 CPU 数；答案记进 `build-config.mk`，重跑时沿用同一套 CPU 布局。`LT_SLOTS` 也按该拓扑实际的 CPU 数给出。

它从不改写 Makefile：`build-config.mk` 只提供默认值，命令行变量始终优先。重复运行是原地更新：保留你的注释，并把旧 `config.ini` 备份为 `config.ini.bak`。

`config.ini` 里有真实系统用户名，已被 gitignore；仓库里跟踪的是模板 `config.ini.example`：

```bash
cp config.ini.example config.ini    # 也可以让 ./make.py 生成
```

### 编译产物

执行 `make` 后会在仓库根目录生成且只生成两个二进制：

| 二进制 | 作用 |
|---|---|
| `local-tasker` | 客户端命令行——你敲的那个命令 |
| `local-taskerhub` | 服务端守护进程——以 root 运行 |

没有 configure 步骤，也不需要 autotools。

### 编译模式

```bash
make                            # 使用 ./make.py 确认过的默认配置
make DEBUG=1                    # 免 root 测试通道（local-tasker-debug / local-taskerhub-debug）
make DEBUG=0                    # 强制 release
make CGROUP_V2=1                # cgroups v2 后端
make CGROUP_V2=0                # 强制 cgroups v1
make LT_CPU_BIND=1              # CPU 绑定（需要 hwloc 生成的 topology.h）
make PID_CLEANER=1              # 同时编译 MPI PID Cleaner
make GPU=1                      # 启用 GPU 支持（./make.py 会自动识别）
make GPU=0                      # 强制纯 CPU 构建
make CGROUP_V2=1 LT_CPU_BIND=1 GPU=1  # 组合
make clean                      # 清理对象文件和所有二进制
./tools/install_make            # 装到 /usr/local（需要 root）
```

这些开关（DEBUG / CGROUP_V2 / LT_CPU_BIND / PID_CLEANER / GPU）都是布尔值：`1/true/yes/on` 开启，`0/false/no/off` 关闭。`./make.py` 会通过 `nvidia-smi` 自动检测 NVIDIA GPU：检测到时会询问是否启用 GPU 版本，默认 `yes`，确认后记录 `LT_DEFAULT_GPU := 1`；未检测到或回答 `n` 则使用 CPU 版本。`--gpu` / `--no-gpu` 可跳过询问直接指定。所有变体都链接成同名二进制，所以编译完要确认产物：

```bash
./local-tasker -V    # 例如 "Build: cgroups v2, cpu-bind off, gpu on, release"
```

`make install` 会把两个二进制装进 `$(PREFIX)/bin`，手册页 `local-tasker.1` 装进 `$(PREFIX)/share/man/man1`。仓库附带 systemd 单元 `local-tasker.service`，运行的是 `local-taskerhub --daemon`。

`DEBUG=1` 通道只用于自动化测试：它有独立的 socket（`/tmp/socket-lt.debug`）、独立的数据库（位于 `/tmp/localtasker-debug/`），cgroups 全部编译为空操作。它不是发布版本。

## 配置

所有**服务端**设置都在 `config.ini` 里，启动时从 `local-taskerhub` 所在目录读取（可用 `--config PATH` 覆盖）。服务端设置不读环境变量。

```ini
[global]
LT_SERVICE_NAME = intel_laptop   # 必填且非空；显示在任务列表头部
LT_SLOTS = 16                    # 系统级并发槽位数
LT_MAX_WALL_TIME = 604800        # 单任务墙上时间上限（秒）
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./lt_log.txt   # 每任务审计日志文件，任务启动时追加一行（必须是文件）
LT_SQLITE_PATH = ./local-tasker.db
LT_MAXFINISHED = 1000            # 保留的已完成任务数
LT_MAXCONN = 1000
LT_RSS_INTERVAL = 5              # RSS 采样间隔（秒），0 表示关闭

[user:root]                      # 必需；root 自己的限额
slots = 10
max_wall_time = 604800

[user:john]                      # 只有列出的用户才能连接
slots = 4                        # max_wall_time 继承自 [user:root]
gpu_memory = "0=8G,1=12G"        # 可选：每张 GPU 的显存配额（G/M，从 root 继承）

[GPU.config]                     # 可选 GPU 调度配置
GPU_ID = "0,1"                   # 省略时自动识别全部可用 NVIDIA GPU
GPU_MEMORY_POLICY = increase     # 超额策略：increase | kill
GPU_MONITOR_INTERVAL = 20        # 显存监控采样间隔（秒，默认 20）

[pidclean.mpi]                   # 可选的 MPI PID Cleaner
select = "mpiexec|mpirun"        # 按进程名匹配的 pgrep 正则
timeout = 300                    # 不属于任何 Job 的进程 tolerated 秒数后清理
group = students                 # 只管理该 Linux 组用户的进程
path =                           # 可执行文件白名单；为空则完全不启动
    /opt/intel2026/oneapi/mpi/2021.18/bin/mpiexec.hydra
    /opt/intel/oneapi/mpi/2021.6.0/bin/mpiexec.hydra
```

可选的 `[pidclean.mpi]` 段会启动后台 MPI PID Cleaner 线程（每 60 秒扫描一次）。该功能**默认关闭**，需要在编译时显式启用：`./make.py` 会询问（默认否），也可以用 `--pid-clean` 或 `make PID_CLEANER=1` 启用；`make PID_CLEANER=0` 会将其完全编译掉。它用 `pgrep` 按 `select` 初筛，校验 Linux 组归属与 `/proc/PID/exe` 白名单，然后直接枚举 LocalTasker 作业的 `LOCALTASKER_*` cgroup 目录并读取 `cgroup.procs` 判断该进程（或其子进程）是否属于活动 Job。不属于任何 Job 的进程按 `timeout` 秒倒计时清理，清理时先子进程后父进程（先 SIGTERM 再 SIGKILL）终止整棵进程树，缓存用 `/proc/PID/stat` 的 starttime 防 PID 复用。`path` 为空时即使编译了功能也不会创建扫描线程。

> **已验证：** cgroups v2 与 MPI PID Cleaner 已由
> `tools/cgroups-v2-selftest.sh`（无需 root 的伪 cgroup v2 树测试）和
> `tools/cgroups-v2-root-selftest.sh`（真实 cgroups v2 主机上以 root 运行，
> 覆盖 PID 归属与清理、CPU 配额、cpuset 绑定、PID 获取、暂停/恢复以及崩溃重启
> 恢复）覆盖验证。运行 root 测试前请停止生产 hub。debug 构建没有 cgroup，
> 因此会禁用该清理线程。

GPU 功能有独立的 root 测试 `sudo ./tools/gpu-root-selftest.sh`，覆盖私有 GPU
构建、真实 CUDA 驱动探针 `tools/gpu_probe.c`、cgroup 设备访问隔离、多卡申请、
暂停保留配额、SQLite 崩溃恢复，以及驱动返回数值显存时的超额策略。配置、调度
规则、cgroup v2/v1 隔离和 WSL 限制详见 `docs/gpu.md`。

规则在启动时强制执行：

- `[global]` 和 `[user:root]` 必需，`[global]` 的必填项必须存在。`LT_RSS_INTERVAL` 为可选项（默认 5 秒；0 表示关闭 RSS 采样）。
- 用户设置的值超过对应全局上限时会被截断到上限，并打印提示。
- `[user:NAME]` 里没写的项从 `[user:root]` 继承；没有配置段的用户在连接时会被拒绝（只有 `config.ini` 里列出的用户才能提交任务）。
- 未知段/未知键、格式错误的行、非正整数都是致命错误：服务端宁可拒绝启动，也不替你猜。
- 文件里的相对路径按 config 文件所在目录解析。
- 用户名通过 `getpwnam()` 解析为 UID，文件里不需要写 UID。

生效的配置会在启动时打印，所以每次运行都可复现、可断言。`local-tasker -X`（需要 root）在运行时重新读取 `config.ini`：用户段可以调整顺序、新增或修改，但不能删除已有用户，全局设置保持启动时的值不变。`local-taskerhub -X` / `--refresh-config` 可以直接做同样的事；`local-taskerhub -k` / `--shutdown` 则请求正在运行的服务器退出；`local-taskerhub --reset-slots N`（仅 root，`N >= 0`）可在运行时重设服务总槽位数，若运行中任务占用的槽位超过新上限，会按“运行时间短优先、单任务槽位多优先”的规则尽可能少地暂停并重新排队任务（优先选择单个即可满足限制的方案）。这些 hub 操作都仅限 root，且服务器未运行时不会启动新进程。

客户端侧的环境变量仍然存在：

| 变量 | 默认值 | 用途 |
|---|---|---|
| `LT_SOCKET` | `$TMPDIR/socket-lt.root` | Unix 套接字路径 |
| `LT_SERVER_BIN` | *（未设置）* | 按需拉起 `local-taskerhub` 时使用的路径 |
| `LT_SAVELIST` | *（未设置）* | 崩溃时转储任务列表的文件 |
| `LT_ONFINISH` | *（未设置）* | 默认的 on-finish 回调命令 |
| `LT_ENV` | *（未设置）* | 入队时收集任务信息的命令 |
| `TMPDIR` | `/tmp` | 输出文件的兜底目录 |

从更早的“Task Spooler PLUS 2.x”迁移的用户，可以参考 `docs/origin-and-usage.zh.md`：里面有环境变量对照表、数据库和 socket 路径变更、cgroup 前缀，以及协议配对说明（客户端和服务端必须成对替换，协议版本为 737）。

## 工作原理

```
local-tasker (客户端)  ──Unix socket──▶  local-taskerhub (服务端守护进程，root)
   │                                        │
   fork() + exec(cmd)                       │  管队列、槽位、用户
   │                                        │  持久化到 SQLite3（WAL）
   waitpid() → 上报结果                     │  从不执行用户命令
```

守护进程通过 `SO_PEERCRED` 鉴权对端，跑一个单线程 `select()` 循环。客户端 fork 并执行真正的任务，因此任务保留用户原本的环境变量、ulimits 和工作目录。崩溃后客户端用 `RECONNECT` 重连，任务结束时用 `ENDJOB` 补报结果；机器重启后队列从 SQLite 恢复。

### cgroups 与 CPU 绑定

- `make` —— cgroups v1（`cpu.cfs_quota_us` + `freezer.state`）
- `make CGROUP_V2=1` —— cgroups v2（`cpu.max` + `cgroup.freeze`）

两者都提供 CPU 配额和 freezer 冻结/恢复。用 `mount | grep cgroup` 可以确认本机是 v1 还是 v2。

编译时加上 `LT_CPU_BIND=1`，拓扑会自动探测，任务被绑到最优 CPU 组。默认排除超线程，想带上就给拓扑生成脚本传 `--ht`。任务结束后会自动做碎片整理，尽量保持 NUMA 亲和性。运行中任务的 cpuset 只允许扩大、不允许缩小，这样 MPI 作业看到的核心视图始终一致。

### 两个二进制

`local-tasker` 是命令行客户端，`local-taskerhub` 是服务端守护进程。客户端按下面的顺序找服务端：

1. 环境变量 `LT_SERVER_BIN`
2. 客户端自身二进制同目录下的 `local-taskerhub`（由 `/proc/self/exe` 推出来）
3. `PATH` 里的 `local-taskerhub`

`--daemon` / `--only-daemon` 直接原地 exec 服务端；`--start-service` 按需拉起。守护进程启动时会扫 `/proc`，发现已有 root 实例就拒绝启动。

### 常见问题

- **服务端卡死**：删掉 socket 文件（`/tmp/socket-lt.root`），重开即可。
- **被 SIGKILL 了**：`.db-wal` 和 `.db-shm` 文件还在，SQLite 下次打开会自动恢复。
- **崩溃之后**：正在跑的任务会丢失退出码和信号信息，但任务记录还在。

## 命令参考

看仓库自带的 `local-tasker.1` 手册页，或运行 `local-tasker -h`。帮助信息节选：

```
usage: ./local-tasker [action] [-nfd] [-L <lab>] [-D <id>] [cmd...]

环境变量：
  LT_SOCKET        Unix socket 路径（默认 $TMPDIR/socket-lt.root）
  LT_SERVER_BIN    按需拉起 local-taskerhub 时使用的路径
  LT_ENV           入队时收集任务信息的命令
  LT_ONFINISH      默认的 on-finish 回调命令（会被 --on-finish 覆盖）
  LT_SAVELIST      任务列表的崩溃恢复文件
  TMPDIR           临时输出文件目录
  服务端设置来自 config.ini，不来自环境变量。

长选项动作：
  --getenv / --setenv / --unsetenv [var]   管理服务端环境变量标记
  --get-label, -a [id]       显示任务标签
  --full-cmd, -F [id]        显示完整命令
  --check-daemon             检查守护进程状态
  --count-running, -R        统计运行中的任务
  --last-queue-id, -q        显示最后入队的任务 ID
  --serialize, -M [fmt]      导出列表（default/json/tab）；-M json -J <id> 看单个任务
  --tmp                      把日志写到临时目录
  --pause / --cont / --requeue [id]      暂停 / 恢复 / 重新排队
  --suspend / --resume [user] 挂起或恢复某用户的任务
  --lock-lt / --unlock-lt    锁定 / 解锁服务端
  --wtime [time]             墙上时间限制（30s、3.4m、1.5H、2d）
  --find-by-pid [pid]        查出 PID 属于哪个任务（含子进程）
  --on-finish [tmpl]         任务结束后执行的命令
                             占位符：{jobid} {output} {exitcode} {pid}
                             {label} {command} {realtime} {slots} ...
  --at [time]                定时：+5m、14:00、2025-06-01T14:00
  --no-bind / --no-bind-defrag           关闭 CPU 绑定 / 碎片整理
  --n-retry [N]              任务 15 秒内失败时的最大重试次数
  --add-wtime [time]         增减墙上时间（root，可用负值）
  --jobid, -J [id]           指定任务 ID
  --wait-time [time]         等待提交的任务或 -J 指定任务最多这么久，
                             然后输出其 -i 详情（等待任务推荐使用）
  --clear-finished-jobs      清理已完成任务（普通用户清理自己名下的任务，
                             带 tag 的会先询问；root 直接全部清理）
  --daemon / --start-service / --only-daemon   服务端管理（root）

动作：
  -A    列出所有用户的任务   -X    重载用户配置（root）
  -K    停止服务端（root）   -C    清空已完成任务
  hub:  -k / --shutdown     停止正在运行的服务器（root）
        -X / --refresh-config  重载用户配置段（root）
        --reset-slots N        重设服务总槽位数为 N（root，N >= 0）
  -l    列出任务（默认）     -S [n] 查看/设置最大槽位数（root）
  -t/-c/-p/-o/-i/-s [id]      末尾日志 / 完整输出 / PID / 输出路径 / 信息+资源 / 状态
  -r/-w/-k [id]               删除 / 等待 / 发送 SIGTERM
  -T    给所有任务发 SIGTERM（root）  -u/-U 提前 / 交换任务顺序
  -h    帮助                  -V    版本

提交任务的选项：
  -B    队列满时直接退出     -n    丢弃输出
  -O [name] 指定输出文件名   -z    压缩输出
  -e    stderr 单独写到 <output>.err
  -f    前台运行             -d    排在最后入队的任务之后
  -D [ids] / -W [ids]        在指定任务完成 / 成功完成后运行
  -L [label] 给任务打标签    -N [n] 申请槽位（默认 1，最小 1）
```

## 致谢与许可证

LocalTasker 使用 **GNU GPL v2** 许可证（见 `COPYING`）。它是 Task Spooler 的衍生作品，因此保留上游版权声明：

```
LocalTasker - a multi-user job scheduler like slurm.
Copyright (C) 2007-2026 Kylin JIANG - Lluís Batlle i Rossell
```

**Lluís Batlle i Rossell** 是原版 Task Spooler 的作者；**Kylin JIANG** 是 LocalTasker 现在的主要作者和维护者。上游的 Duc Nguyen 贡献了 GPU 支持，项目历史中也记录了各位打包维护者（Andrew Pantyukhin、Alessandro Öhler、Alexander V. Inyukhin、Pascal Bleser、Gnomeye、Eric Keller）的贡献。
