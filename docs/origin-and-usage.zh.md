# LocalTasker：来源、改名缘由与使用指南

这份文档回答三个问题：代码从哪里来（fork 自 Task Spooler）、为什么要改名叫
LocalTasker、以及在一台多人共用的工作站上怎么把它编译、配置、用起来。英文版
是同目录下的 `origin-and-usage.md`。

## 1. 代码从哪里来

LocalTasker fork 自 **Lluís Batlle i Rossell** 的 **Task Spooler**（命令名叫
`ts`）——一个单用户的 Unix 任务队列：

> https://vicerveza.homeunix.net/~viric/soft/ts/

Task Spooler 的模型刻意做得很小：`ts cmd` 把命令追加到一个按用户隔离的队列
里，后台进程一次只消费一个任务。这个工具很成熟，被主流发行版广泛打包。

后来这个 fork 朝另一个方向发展。中间有段时间它叫 **“Task Spooler PLUS 2.x”**
（README 的迁移一节现在还在用这个名字指代旧版本），再后来仓库统一改成了
**LocalTasker**。改名对应一次明确的提交：

```
8cb6f20 feat: split into client/server binaries and rebrand to LocalTasker
```

看仓库历史需要注意两点：仓库的起点是一个叫 `init` 的提交（这是 fork 自己的
历史，不是上游的完整历史）；GPL v2 许可证和上游版权行原样保留（见第 8 节）。

## 2. 为什么要改名

改名不是换个皮肤，它跟着一次架构调整走：原来单一的 `ts` 二进制被拆成
**两个独立链接的二进制**——`local-tasker`（客户端命令行）和 `local-taskerhub`
（服务端守护进程）。一个用单一二进制命名的项目（`ts`/`tsd`）已经描述不了这
个程序了，所以那次提交把整个对外命名面一致地改掉：

| 旧（Task Spooler / PLUS） | 新（LocalTasker） |
|---|---|
| `ts` / `tsd` 二进制 | `local-tasker` / `local-taskerhub` |
| `TS_*` 环境变量 | `LT_*`（服务端设置后来挪进了 `config.ini`） |
| `TASK_SPOOLER_*` cgroup 前缀 | `LOCALTASKER_*` |
| `socket-ts` | `socket-lt` |
| `ts_out.*` 输出文件 | `lt_out.*` |
| `--lock-ts` / `--unlock-ts` | `--lock-lt` / `--unlock-lt` |
| `ts.1` 手册页 | `local-tasker.1` |
| `task-spooler.service` systemd 单元 | `local-tasker.service` |
| `ts-guardian.*` 工具 | `lt-guardian.*` |

抛开改动清单本身，改名站得住脚的理由有三条：

1. **语义变了。** Task Spooler 是“给一个用户用的任务排队器”；LocalTasker 是
   “给一台多人共用机器的任务调度器”——中央队列、按用户分配 slot、崩溃恢复、
   cgroups 资源控制。继续叫 `ts`，用户会以为它还是原来那个单用户工具。
2. **重名是真实的运维问题，不是杞人忧天。** `ts` 成熟且被广泛打包，共用主机
   上很可能早就装着上游的正牌 `ts`：二进制同名、`TS_*` 环境变量同名、
   `socket-ts` 路径相同、`ts_out` 文件相同——两个工具会处处打架。
3. **客户端/服务端的拆分应该从名字上看出来。** 一个是你敲的命令，一个是
   root 跑的守护进程。

结果就是：这次改名让两个工具能装在同一台机器上共存（见第 7 节）。

## 3. 概念上变了什么

从“每个用户一条队列”变成“每台机器一个调度器”：

```
local-tasker (client)  ──Unix socket──▶  local-taskerhub (server daemon, root)
   │                                        │
   fork() + exec(cmd)                       manages queue, slots, users
   │                                        persists to SQLite3 (WAL)
   waitpid() → reports result               never runs user commands
```

- `local-tasker` 是客户端 CLI。它 fork 并 exec 真正的任务，任务因此跑在用户
  自己的环境、ulimit 和工作目录里——它**不是**调度器。
- `local-taskerhub` 是服务端守护进程。它以 **root** 运行，通过 Unix socket
  （默认 `/tmp/socket-lt.root`）上的 `SO_PEERCRED` 认证对端，跑一个单线程的
  `select()` 循环。它从不执行用户命令——只负责排队、调度、记账。

为什么拆成两个二进制：服务端必须以 root 运行（要管 cgroups、要取
`SO_PEERCRED` 凭据），而且要在客户端来来去去的过程中一直活着；任务进程的
属主是客户端——这正是任务能熬过服务端重启的原因：客户端一直 `waitpid()` 等
着它的子进程，服务端回来后它重连，并通过 `RECONNECT` 协议把结果补报上去。

持久化用 WAL 模式的 SQLite3：任务、状态、计时在崩溃和重启后都在。客户端和
服务端之间的协议版本是 **735**，两边必须是同一次编译的产物，升级时成对
替换。资源控制：cgroups v1/v2 CPU 配额、freezer 冻结/恢复、可选的 NUMA 感知
CPU 绑定（编译期功能，`LT_CPU_BIND=1`）。

把丑话说在前面，方便快速判断合不合适：服务端需要 root；它面向的是**一台
机器**，不是集群——要管真正的集群请直接用 Slurm；全部“基础设施”就是一个
SQLite 文件加一个 ini 文件，这正是它在工作站上跑起来便宜的原因。

## 4. 编译

新机器上第一次编译，跑 `./make.py`。它会探测主机——CPU/NUMA 拓扑（hwloc 或
sysfs）、内核到底提供的是 cgroups v1 还是 v2、工具链、已有的 `config.ini`
——给出构建模式和服务端配置的提案，逐项让你确认或修改（直接回车接受），然后
写 `config.ini`（服务端运行时配置）和 `build-config.mk`（确认下来的
`DEBUG` / `CGROUP_V2` / `LT_CPU_BIND` 默认值），再执行 `make`。

之后直接 `make` 就够了，它不会重新探测。手动开关依然有效，会覆盖生成的
默认值：

```bash
make DEBUG=1            # 免 root 测试通道，见下文
make CGROUP_V2=1        # cgroups v2 后端
make LT_CPU_BIND=1      # NUMA 感知 CPU 绑定
```

两条不变量值得记住：`make.py` 从不改写 Makefile（它只生成被 gitignore 的
`build-config.mk`，Makefile 把它 include 进来取默认值，命令行变量永远优先）；
每个变体都链接到同名的 `./local-tasker` 和 `./local-taskerhub`——所以编译完
要确认自己产出的是什么：

```bash
./local-tasker -V
# LocalTasker ... - Build: cgroups v1, cpu-bind off, release
```

作者机器上部署的构建是 **cgroups v1、不绑 CPU**。`make DEBUG=1` 是一条独立
的免 root 测试通道：产出 `local-tasker-debug` / `local-taskerhub-debug`，有
自己的 socket（`/tmp/socket-lt.debug`）、自己的数据库（在
`/tmp/localtasker-debug/` 下），cgroups 全部编译为空操作——为了让自动化
测试不碰 root。它**不是**发布版本，不要拿去部署。

## 5. 配置

所有**服务端**设置都在 `config.ini` 里，hub 启动时读取——默认取
`local-taskerhub` 二进制所在目录下的那份，或者用 `--config PATH` 指定。服务端
设置**不再**读环境变量——一个文件，一种行为。

```ini
[global]
LT_SLOTS = 16              # 全局并发 slot 数
LT_MAX_WALL_TIME = 604800  # 单个任务的墙钟时间上限，秒（604800 = 7 天）
LT_FIRST_JOBID = 1000      # 全新数据库上的第一个任务 ID
LT_LOGFILE_PATH = ./lt_log.txt   # 审计日志文件：每启动一个任务追加一行（不能是目录）
LT_SQLITE_PATH = ./local-tasker.db   # 存队列和已完成任务的 SQLite 数据库
LT_MAXFINISHED = 1000      # 已完成列表保留多少条
LT_MAXCONN = 1000          # 最大并发客户端连接数
LT_RSS_INTERVAL = 5        # RSS 采样间隔，秒（0 关闭；可选）

[user:root]                # 必需；root 自己的限额
slots = 10
max_wall_time = 604800

[user:alice]               # 只有列在此处的用户才能连接
slots = 8                  # max_wall_time 继承 [user:root]
```

规则在启动时强制执行：

- 上面的 `[global]` 键一个都不能少，`[user:root]` 也必须有——它只定义 root
  自己的限额。
- 只有 `config.ini` 中以 `[user:NAME]` 列出的用户（以及 root）才能连接；未列出的
  UID 会在 accept 时被拒绝。
- `[user:NAME]` 里缺的键从 `[user:root]` 继承；用户的值超过对应的全局上限
  会被压回（并打印提示）。
- 配置缺失或写错是**致命错误**——服务端宁可拒绝启动，也不替你猜。

`config.ini` 被 gitignore，因为它写着真实的系统用户名；仓库里带的是模板
`config.ini.example`——真实配置用 `./make.py` 生成，或直接复制模板。改完
用户小节后，用 `local-tasker -X` 在运行时重载（仅 root；用户段可调整顺序、新增或修改，但不能删除，全局设置不变）。同样的重载可以直接用 `local-taskerhub -X` / `--refresh-config` 完成；`local-taskerhub -k` / `--shutdown` 则关闭正在运行的服务器。这两个 hub 操作都仅限 root，服务器未运行时也不会启动新进程。

还认的环境变量只剩客户端和崩溃处理在用：

| 变量 | 用途 |
|---|---|
| `LT_SOCKET` | Unix socket 路径（默认 `$TMPDIR/socket-lt.root`） |
| `LT_SERVER_BIN` | 自动拉起 hub 时用的 `local-taskerhub` 路径 |
| `LT_SAVELIST` | 任务列表的崩溃恢复文件 |
| `LT_ONFINISH` | 默认的 on-finish 命令 |
| `LT_ENV` | 入队时收集任务信息用的命令 |
| `TMPDIR` | 输出文件的兜底目录 |

## 6. 使用

### 启动和停止服务端

```bash
sudo ./local-tasker --start-service   # 自动拉起 hub 并等 socket 就绪
sudo ./local-taskerhub --daemon       # 或者直接启动 hub
sudo ./local-tasker -K                # 停止服务端
```

### 选项速查表

| 要做的事 | 命令 |
|---|---|
| 提交任务 | `local-tasker sleep 30`、`local-tasker make -j8` |
| 看我的任务 | `local-tasker -l` |
| 看所有用户的任务 | `local-tasker -A` |
| 信息 / 状态 / pid / 输出路径 | `local-tasker -i [id]`、`-s [id]`、`-p [id]`、`-o [id]` |
| 看输出最后 10 行 | `local-tasker -t [id]` |
| 看完整输出 | `local-tasker -c [id]` |
| 删除 / 杀掉任务 | `local-tasker -r [id]`、`-k [id]`（SIGTERM） |
| 等待任务（推荐） | `local-tasker --wait-time 300 cmd`、`local-tasker -J [id] --wait-time 300` |
| 清掉已完成列表 | `local-tasker -C` |
| 申请 slot | `local-tasker -N 8 make -j8` |
| 查看/设置全局 slot 上限 | `local-tasker -S`、`local-tasker -S 20`（root） |
| 打标签 | `local-tasker -L train sleep 30`；读回用 `-a [id]` |
| 依赖别的任务 | `local-tasker -D 1001 tar czf out.tgz out/` |
| 墙钟时间限制 | `local-tasker --wtime 30s cmd`（也支持 `3.4m`、`1.5H`、`2d`） |
| 加/减墙钟时间 | `local-tasker --add-wtime 1h -J 1000`（root，可传负值） |
| 暂停 / 恢复 / 重新排队 | `--pause [id]`、`--cont [id]`、`--requeue [id]` |
| 定时启动 | `local-tasker --at +5m cmd`（也支持 `14:00`、`2025-06-01T14:00`） |
| 结束回调 | `local-tasker --on-finish 'echo {jobid} {exitcode}' cmd` |
| 导出任务列表 | `local-tasker -M json`、`-M tab`、`-M default` |
| 重载用户配置 | `local-tasker -X`（root） |
| 挂起 / 恢复某个用户 | `local-tasker --suspend bob`、`--resume bob`（root） |
| 按 PID 找任务 | `local-tasker --find-by-pid 12345` |

需要等待任务时，优先使用 `--wait-time`，不要使用 `-w` 或轮询：它支持有界超时，
通过服务端状态通知获知变化，并在任务结束或超时后输出当前状态的完整 `-i` 详情。
超时不会取消或杀死任务。纯数字默认按秒；也支持单位后缀 `s`、`m`、`h`、`d`、`w`
及组合写法。提交新任务时，该选项可以放在命令前或命令后。旧参数 `-w [id]` 只能
阻塞等待任务结束，不支持超时，也不输出详细状态信息。

几个值得知道的细节：提交成功会回一句 `New JobID: N`；带标签的任务输出文件
直接用标签命名（`train-resnet.1000`），没标签的用 `lt_out.<jobid>`；加 `-e`
时 stderr 单独写到 `<output>.err`。`--on-finish` 模板里可以用这些占位符：
`{jobid} {output} {exitcode} {pid} {label} {command} {realtime} {usertime}`
`{systime} {pausetime} {start_time} {enque_time} {end_time} {slots}`。

### 示例会话

一台工作站（服务名 `intel_laptop`），两个用户——`alice`（8 个 slot）和
`bob`（4 个）——全局 `LT_SLOTS = 16`。输出为可读性做了删减。

```console
# alice 排一个训练任务：8 个 slot、最多 4 小时、带标签
alice@ws:~$ local-tasker -N 8 --wtime 4h -L train-resnet python train.py --epochs 40
New JobID: 1000

# bob 排一个小编译
bob@ws:~$ local-tasker make -j4
New JobID: 1001

# 全机视角（-A 列出所有用户的任务；-l 只看自己）
alice@ws:~$ local-tasker -A
[intel_laptop]
ID   State     Proc.  User    Label         Time    Command              Log [run=9/16 56.25%]
1000 running   8      alice   train-...   15.00s   python train.py ...  | /home/alice/train-resnet.1000
1001 running   1      bob     (..)          2.00s   make -j4             | /home/bob/lt_out.1001

# 看训练日志的尾部
alice@ws:~$ local-tasker -t 1000
epoch 39/40 loss=0.60
epoch 40/40 loss=0.59

# bob 想让打包在自己的 make 结束后才跑
bob@ws:~$ local-tasker -D 1001 tar czf out.tgz out/
New JobID: 1002

# alice 最多等训练 5 分钟；超时会返回当前任务状态
alice@ws:~$ local-tasker -J 1000 --wait-time 5m

# root 管机器
root@ws:~# local-tasker --suspend bob    # 暂停 bob 的任务并锁他的账户
root@ws:~# local-tasker --resume bob
root@ws:~# local-tasker -X               # 改完 config.ini 后重载用户配置
```

列表头部 `[run=9/16 56.25%]` 是实时的全局 slot 占用（8 + 1，共 16）。任务
跑完后，退出码、计时和输出都还能查（`-i`、`-c`、`-M json -J <id>`），直到
该条被清掉或被 `LT_MAXFINISHED` 挤出列表。

## 7. 与上游 Task Spooler 共存

改名把两个工具可能共用的命名空间全部换了一遍，所以 LocalTasker 和正牌
Task Spooler 可以装在同一台机器上同时运行：

| 命名空间 | 上游 Task Spooler | LocalTasker |
|---|---|---|
| 二进制 | `ts`、`tsd` | `local-tasker`、`local-taskerhub` |
| 环境变量 | `TS_*` | `LT_*`（服务端设置在 `config.ini`） |
| socket | `socket-ts` | `socket-lt`（`/tmp/socket-lt.root`） |
| 输出文件 | `ts_out.*` | `lt_out.*` |
| 数据库 | `task-spooler.db` | `local-tasker.db` |
| cgroup 目录 | `TASK_SPOOLER_*` | `LOCALTASKER_*` |
| 手册页 | `ts(1)` | `local-tasker(1)` |
| systemd 单元 | `task-spooler.service` | `local-tasker.service` |

从“Task Spooler PLUS 2.x”迁移？README 有一份专门的清单：环境变量对照、
数据库改名（含 `tools/migrate_db.py` 处理 `uid` 列）、socket 路径、残留的
`TASK_SPOOLER_*` cgroup 目录、systemd 单元替换，以及协议配对——客户端和
服务端必须成对替换。

## 8. 许可证与致谢

LocalTasker 是 Task Spooler 的衍生作品，许可证为 **GNU GPL v2**（见仓库里的
`COPYING`）。两点实际影响：衍生作品仍然是 GPL v2——你可以继续 fork 和修改，
但分发时要遵守许可证和源码可得性的义务；上游的版权声明原样保留。源码头部
的写法是：

```
LocalTasker - a multi-user job scheduler like slurm.
Copyright (C) 2007-2026 Kylin JIANG - Lluís Batlle i Rossell
```

**Lluís Batlle i Rossell** 是原版 Task Spooler 的作者，持有其版权；
**Kylin JIANG** 是 LocalTasker 现在的主要作者和维护者。分发二进制时请把
许可证文本和版权声明一起带上——没有上游项目就没有这个项目，fork 保留它的
许可证和版权行，正是出于这个原因。
