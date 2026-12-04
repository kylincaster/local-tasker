# LocalTasker

**两个小二进制搞定多用户任务调度**——你可以把它当成共享工作站的轻量级 Slurm。不用搭集群、不用配数据库、不需要任何集群基础设施，`localtasker`（客户端）+ `localtaskerhub`（服务端守护进程）就够了。

最初只是一个单用户的任务排队工具，**Kylin JIANG** 把它重构成了一个具备崩溃恢复、cgroups 资源隔离、NUMA 感知 CPU 绑定的多用户调度器，让小型共享机器也能享受 Slurm 级别的调度能力。

[English](README.md) · [来源、改名缘由与使用指南](docs/origin-and-usage.zh.md)

## 为什么选 LocalTasker？

### 相比原版 Task Spooler

| | 原版 | LocalTasker |
|---|---|---|
| **用户模型** | 各管各的，每人一个独立队列 | 一个中心服务端统一调度，支持按用户限制槽位 |
| **崩溃恢复** | 任务丢了就没了 | SQLite3 WAL 持久化，任务、状态、耗时数据跨崩溃和重启全保留 |
| **资源管控** | 没有 | cgroups v1/v2：CPU 配额、freezer 暂停/恢复、NUMA CPU 绑定 |
| **调度策略** | 只能先进先出 | 依赖链、超时自动暂停、`--at` 定时执行 |
| **用户管理** | 没有 | 配置文件热加载（`localtasker -X`），支持按用户暂停/恢复 |
| **容错能力** | 服务端一挂客户端全断 | 客户端自动重连，运行中的任务无缝恢复 |

### 相比 Slurm

| | Slurm | LocalTasker |
|---|---|---|
| **部署** | `slurmctld` + `slurmd` + `munge` + MySQL + 一堆配置文件 | 两个二进制，一个用户配置文件 |
| **定位** | 成百上千节点的集群 | 一两台工作站，几个人到几十个人用 |
| **多用户** | ✓ | ✓ |
| **任务恢复** | 靠外部数据库 | SQLite3 WAL，自带 |
| **CPU/NUMA 绑定** | `--cpu-bind` / `--mem-bind` | `LT_CPU_BIND=1` 编译即开，NUMA 感知分配 |
| **cgroups** | v1/v2（靠插件） | v1/v2（编译进二进制） |
| **时间限制** | ✓ | ✓（超时自动暂停，加时后重新排队） |
| **任务回调** | Epilog/Prolog 脚本 | `--on-finish` 搭配占位符，直接在用户态执行 |

如果你有一台共享工作站，几到几十个用户在上面跑仿真、炼丹、做实验，LocalTasker 能给你 Slurm 级别的调度体验，但运维成本几乎为零。

## 起源

LocalTasker 从 [Lluís Batlle i Rossell 的 Task Spooler](https://vicerveza.homeunix.net/~viric/soft/ts/) fork 而来。**Kylin JIANG** 主导了从单用户排队脚本到多用户调度器的全部改造，核心工作包括：

- **cgroups v1/v2 全支持**：CPU 配额限制、freezer 暂停/恢复、cpuset NUMA 绑定，编译时一键切换
- **SQLite3 崩溃恢复**：任务、状态、耗时全部持久化，重启不掉任何数据
- **NUMA 感知的 CPU 绑定分配器**：拓扑自动探测、best-fit 选组、自动碎片整理且不破坏 NUMA 亲和性
- **动态用户管理**：`vec_t` 承载 `struct User`，配置文件热加载，支持单用户一键暂停/恢复
- **超时自动处理**：超时任务自动暂停，加时后重新入队，不丢不挂
- **客户端自动重连**：服务端重启后客户端自动接上，运行中的任务不受影响

### 为什么改名

改名不是换个皮肤，它跟着一次架构调整走，对应一次明确的提交：`8cb6f20`（“feat: split into client/server binaries and rebrand to LocalTasker”）。原来单一的 `ts` 二进制被拆成两个独立链接的二进制——`localtasker`（客户端命令行）和 `localtaskerhub`（服务端守护进程），一个用单一二进制命名的项目已经描述不了这个程序了。抛开改动清单，改名站得住脚的理由有三条：

1. **语义变了。** Task Spooler 是“给一个用户用的任务排队器”；LocalTasker 是“给一台多人共用机器的任务调度器”——中央队列、按用户的槽位限制、崩溃恢复、cgroups 资源控制。继续叫 `ts`，用户会以为它还是原来那个单用户工具。
2. **重名是真实的运维问题。** `ts` 成熟且被广泛打包，共用主机上很可能早就装着上游的正牌 `ts`——二进制同名、`TS_*` 环境变量同名、`socket-ts` 路径相同、`ts_out.*` 文件相同，两个工具会处处打架。
3. **客户端/服务端的拆分应该从名字上看出来。** 一个是你敲的命令，一个是 root 跑的守护进程。

那次提交把整个对外命名面一致地改掉了：

| 旧（Task Spooler / PLUS） | 新（LocalTasker） |
|---|---|
| `ts` / `tsd` 二进制 | `localtasker` / `localtaskerhub` |
| `TS_*` 环境变量 | `LT_*`（服务端设置后来挪进了 `config.ini`） |
| `TASK_SPOOLER_*` cgroup 前缀 | `LOCALTASKER_*` |
| `socket-ts` | `socket-lt` |
| `ts_out.*` 输出文件 | `lt_out.*` |
| `--lock-ts` / `--unlock-ts` | `--lock-lt` / `--unlock-lt` |
| `ts.1` 手册页 | `localtasker.1` |
| `task-spooler.service` systemd 单元 | `localtasker.service` |
| `ts-guardian.*` 工具 | `lt-guardian.*` |

因为所有可能共用的命名空间如今完全不相交，LocalTasker 和上游 Task Spooler 可以装在同一台机器上同时运行。

### 更新日志

详见 [CHANGELOG](CHANGELOG.md)。

## 功能一览

- **跨平台**：GNU/Linux、Darwin、Cygwin、FreeBSD 都能跑
- **多用户**：每个用户独立配置最大槽位（CPU 核数）
- **崩溃恢复**：SQLite3 WAL 模式，重启后所有任务状态完整恢复
- **cgroups 集成**：CPU 配额限制 + freezer 暂停/恢复（v1/v2，编译时选）
- **超时管理**：任务超时自动冻结并排到队尾；`--add-wtime` 支持负值减少时间
- **健康检查**：自动检测卡住的 RUNNING 任务（日志为空 + 无子进程），转为 ABNORMAL 状态并释放槽位；每 10 秒扫描一次
- **用户级控制**：一键暂停/恢复某个用户的所有任务
- **多格式输出**：默认、JSON、Tab 分隔三种格式
- **构建简单**：`make` 一把梭，不用 autotools
- **PID 反查**（`--find-by-pid`）：给定一个 PID，查出它属于哪个任务（含子进程）
- **定时执行**（`--at`）：支持 `+5m`、`14:00`、`2025-06-01T14:00` 等格式
- **任务回调**（`--on-finish`）：任务完成后自动执行命令，通过占位符拿任务信息
- **CPU 绑定**（`LT_CPU_BIND`）：NUMA 感知的拓扑分配 + cgroups cpuset，支持 HT 排除

## 工具

- `tools/migrate_uid.py`：把 `localtasker.db` 里旧格式的 `uid` 迁移为 Linux UID
- `tools/clear_finished.py`：清空 / 重建 Finished 表
- `tools/gen_topology.py`：一键生成 CPU 拓扑头文件，自动跳过平凡/重复策略

## 快速开始

```bash
./make.py                           # 检测环境、确认编译配置、编译
sudo ./localtaskerhub --daemon      # 启动服务端（需要 root）
./localtasker -l                    # 看看队列
./localtasker sleep 30              # 扔个任务进去
./localtasker -r <id>               # 删掉一个任务
./localtasker -k <id>               # 干掉一个在跑的任务
./localtasker -w <id>               # 等任务跑完
```

服务端没起来时，如果以 root 运行，`localtasker` 客户端会自动拉起 `localtaskerhub`（见[两个二进制](#两个二进制)）。

### 回调示例

`--on-finish` 可以在任务结束后自动执行命令，通过占位符拿到任务的全部信息：

```bash
./localtasker --on-finish "cat > job-{jobid}.info << 'EOF'
 pid={pid}  label={label}  exitcode={exitcode}
 realtime={realtime} usertime={usertime} systime={systime} pausetime={pausetime}
 start_time={start_time}
 enque_time={enque_time}
 end_time={end_time}
 slots={slots}
EOF" -L test_job sleep 10
```

任务跑完后，`job-<id>.info` 里就是解析后的完整信息——用来记日志、发邮件（`--on-finish "sendmail {exitcode} ..."`）、串联工作流都很方便。

## 编译与安装

```bash
./make.py                 # 首次：检测环境、确认配置、写 config.ini、编译
make                      # 之后：按已确认的默认配置重新编译
make clean                # 清理对象文件和两个二进制
./install_make            # 装到 /usr/local（需要 root）
```

### 首次初始化：`make.py`

`./make.py` 会先摸清这台机器的实际能力，再给出能跑得起来的编译方案：

```
扫描环境  ->  CPU 拓扑、cgroups v1/v2、编译工具链、config.ini
          ->  打印检测报告 + 推荐配置（推荐项带标记）
          ->  逐项确认或调整（直接回车＝接受推荐值）
          ->  写入 config.ini 与 build-config.mk
          ->  执行 make
```

检测内容包括 CPU/NUMA 拓扑（装了 hwloc 就用 hwloc，否则读 sysfs）、内核实际提供的是 cgroups v1 还是 v2、以及编译器 / `sqlite3` 头文件 / `make` 是否可用。**本机跑不了的编译模式会直接标为 unavailable 并给出原因**，不会静默选中。

会生成三类文件：

| 文件 | 作用 |
|------|------|
| `config.ini` | 服务端运行配置（`[global]` + `[user:NAME]`），写入前先做完整校验 |
| `build-config.mk` | 已确认的编译模式，作为 Makefile 的默认值 |
| `topology.h` | 仅在启用 CPU 绑定时生成（调用 `gen_topology_reviewed.py`） |

**Makefile 本身永远不会被改写**——`build-config.mk` 只提供默认值，所以你对 Makefile 的手工修改会保留，编译过程也不会重新跑环境检测。重复执行 `./make.py` 是原地更新：保留你的注释和排版，并把旧 `config.ini` 备份为 `config.ini.bak`。

`config.ini` 含本机真实用户名，属于机器本地文件，已被 gitignore；仓库里跟踪的是模板 `config.ini.example`：

```bash
cp config.ini.example config.ini    # 手工复制，或者：
./make.py                           # 让 make.py 按本机情况生成
```

### 手工指定编译模式

原有开关全部保留，且始终覆盖 `build-config.mk` 里的默认值：

```bash
make                            # 使用 ./make.py 确认过的默认配置
make DEBUG=1                    # 非 root 测试通道（localtasker-debug）
make DEBUG=0                    # 强制 release
make CGROUP_V2=1                # cgroups v2 后端
make CGROUP_V2=0                # 强制 cgroups v1
make LT_CPU_BIND=1              # CPU 绑定（需要 hwloc 生成的 topology.h）
make CGROUP_V2=1 LT_CPU_BIND=1  # 组合
```

三个开关都是布尔值：`1/true/yes/on` 开启，`0/false/no/off` 关闭。所有变体都会在 `localtasker -V`、hub banner 和诊断日志里报告自己的类型——因为不同变体链接的是同名二进制。

`make install` 会把两个二进制装进 `$(PREFIX)/bin`，手册页 `localtasker.1` 装进 `$(PREFIX)/share/man/man1`。仓库里附带 systemd 单元 `localtasker.service`（`ExecStart` 为 `localtaskerhub --daemon`）。

### 配置：`config.ini`

服务端的全部配置都在 **`config.ini`** 里，启动时从 `localtaskerhub` 所在目录读取（可用 `--config PATH` 覆盖）。服务端配置**不读**环境变量——一个文件，一种行为。

```ini
[global]
LT_SLOTS = 16                    # 系统级并发槽位数
LT_MAX_WALL_TIME = 604800        # 任务墙上时间上限（秒）
LT_FIRST_JOBID = 1000
LT_LOGFILE_PATH = ./logs         # 目录（也可以是文件路径）
LT_SQLITE_PATH = ./localtasker.db
LT_MAXFINISHED = 1000            # 保留的已完成任务数
LT_MAXCONN = 128

[user:root]                      # 必需；同时也是默认模板
slots = 10
max_wall_time = 604800

[user:kylin]
slots = 10
max_wall_time = 324800

[user:test1]
slots = 10                       # max_wall_time 继承自 [user:root]
```

规则：

- `[global]` 和 `[user:root]` 必需，且 `[global]` 的每一项都必须存在。
- 用户设置的值超过对应全局上限时会被截断到上限（并打印提示）。
- `[user:NAME]` 里没写的项从 `[user:root]` 继承。
- 完全没有配置段的用户，连接时直接继承 `[user:root]`。
- 未知段/未知键、格式错误的行、非正整数都是致命错误：服务端宁可拒绝启动，也不替你猜。
- 文件里的相对路径按 config 文件所在目录解析。

生效的配置会在启动时打印（hub 的 `--help` 也会打印），所以每次运行都可复现、可在自动化测试中断言。

**客户端侧环境变量**仍然存在：

| 变量 | 默认值 | 说明 |
|------|--------|------|
| `LT_SOCKET` | `$TMPDIR/socket-lt.root` | Unix 套接字 |
| `LT_SERVER_BIN` | *（未设置）* | 客户端拉起服务端时使用的 `localtaskerhub` 路径 |
| `LT_SERVICE_NAME` | `intel_laptop` | 任务列表标题里显示的名字 |
| `LT_SAVELIST` | *（未设置）* | 崩溃时转储任务列表的文件路径 |
| `LT_ONFINISH` | *（未设置）* | 默认的 `--on-finish` 回调命令 |
| `LT_ENV` | *（未设置）* | 收集任务环境信息的命令 |
| `TMPDIR` | `/tmp` | 临时输出文件目录 |

## 从 Task Spooler PLUS 2.x 迁移

1. **环境变量**：所有 `TS_*` 改成 `LT_*`——`TS_SOCKET`→`LT_SOCKET`、`TS_SLOTS`→`LT_SLOTS`、`TS_USER_PATH`→`LT_USER_PATH`、`TS_LOGFILE_PATH`→`LT_LOGFILE_PATH`、`TS_SQLITE_PATH`→`LT_SQLITE_PATH`、`TS_MAXFINISHED`→`LT_MAXFINISHED`、`TS_MAX_WALL_TIME`→`LT_MAX_WALL_TIME`、`TS_SORTJOBS`→`LT_SORTJOBS`、`TS_SAVELIST`→`LT_SAVELIST`、`TS_ONFINISH`→`LT_ONFINISH`、`TS_ENV`→`LT_ENV`、`TS_MAXCONN`→`LT_MAXCONN`、`TS_FIRST_JOBID`→`LT_FIRST_JOBID`、`TS_NO_CPU_BIND`→`LT_NO_CPU_BIND`。另外新增了 `LT_SERVER_BIN` 用来指定服务端二进制。
2. **数据库文件**：默认从 `task-spooler.db` 改成 `localtasker.db`。停服后执行 `mv task-spooler.db* localtasker.db*`（或者用 `LT_SQLITE_PATH` 指向原文件）。表结构其余部分没变，但用户列现在叫 `uid`，老库需要跑一遍 `python3 migrate_db.py old.db new.db`（或手动 `ALTER TABLE ... RENAME COLUMN`）。
3. **套接字路径**：`/tmp/socket-ts.root` 改为 `/tmp/socket-lt.root`，对应的错误日志变成 `<socket>.error`。旧 socket 文件在停服后可以直接删掉。
4. **cgroup 前缀**：`TASK_SPOOLER_*` 目录改为 `LOCALTASKER_*`。升级前先停旧服务并清理残留目录（v1：`/sys/fs/cgroup/{cpu,freezer,cpuset}/TASK_SPOOLER_*`，v2：`/sys/fs/cgroup/TASK_SPOOLER_*`）。
5. **输出文件**：新任务写 `lt_out.*`，不再是 `ts_out.*`。旧文件保留可读。
6. **systemd**：先 `sudo systemctl disable --now task-spooler.service`，装上新的单元后 `sudo systemctl enable --now localtasker.service`（`ExecStart=/usr/local/bin/localtaskerhub --daemon`）。
7. **命令行**：`--lock-ts` / `--unlock-ts` 改成 `--lock-lt` / `--unlock-lt`。
8. **版本配套**：客户端和服务端必须成对同版本替换——协议版本是 733，版本不一致会被拒绝。

## 用户配置

每个用户的限制写成 `config.ini` 里的 `[user:NAME]` 段。用户名通过 `getpwnam()` 自动解析为系统 UID，不用自己查。

```ini
[user:root]     # 必需；同时是所有未配置用户的默认模板
slots = 10
max_wall_time = 604800

[user:john]
slots = 4
max_wall_time = 7200
```

用户设置的值不会超过对应的全局上限；没写的项从 `[user:root]` 继承；完全没有配置段的用户，连接时直接继承 `[user:root]`。

运行时用 `localtasker -X`（需要 root）可以热加载配置。注意：热加载只允许**新增**用户，已有的不能删也不能改槽位。

## 工作原理

**服务端**（`localtaskerhub`）以 root 身份跑，在内存里管理所有任务，同时通过 SQLite3 持久化到磁盘。**客户端**（`localtasker`）通过 Unix 套接字连上来。服务端自己不跑任何用户命令——客户端 fork 出来执行，保留用户原本的环境变量、ulimits 和工作目录。

```
localtasker (客户端)  ──Unix socket──▶  localtaskerhub (服务端)
   │                              │
   fork() + exec(cmd)             │  管队列、管槽位、管用户
   │                              │  SQLite3 WAL 持久化
   waitpid() → 通知服务端           │
```

服务端崩了？客户端会自动重连，把跑着的任务重新挂上去。机器重启了？SQLite 里什么都在，起来继续。

### 两个二进制

`localtasker` 是命令行客户端，`localtaskerhub` 是服务端守护进程。客户端按下面的顺序找服务端：

1. 环境变量 `LT_SERVER_BIN`
2. 客户端自身二进制同目录下的 `localtaskerhub`（由 `/proc/self/exe` 推出来）
3. `PATH` 里的 `localtaskerhub`

当没有任何服务端在监听、且客户端以 root 运行时，客户端会自动拉起 `localtaskerhub` 并等待套接字就绪；`--daemon` / `--only-daemon` 则直接原地 exec 服务端二进制。

### cgroups 支持

编译的时候选：
- `make` → cgroups v1（`cpu.cfs_quota_us` + `freezer.state`）
- `make CGROUP_V2=1` → cgroups v2（`cpu.max` + `cgroup.freeze`）

不管哪个版本，CPU 配额限制和 freezer 暂停/恢复都有。

要知道自己的系统是 v1 还是 v2：
```bash
mount | grep cgroup
# v1 会显示: cgroup on /sys/fs/cgroup/cpu, freezer, cpuset ...
# v2 会显示: cgroup2 on /sys/fs/cgroup type cgroup2
```

### CPU 绑定（LT_CPU_BIND）

编译时加上 `LT_CPU_BIND=1`，自动探测 NUMA 拓扑，把任务绑到最优的 CPU 组上。默认排除超线程，想带上就 `--ht`。每次任务结束后自动碎片整理，尽量保持 NUMA 亲和性。

### 单实例保护

`--daemon` 启动时会扫 `/proc`，发现同路径已经有 root 在跑了就直接拒绝，防止开了多个服务端把队列搞乱。

### 常见问题

- **服务端卡死了**：删掉 socket 文件（`/tmp/socket-lt.root`），重开就行
- **被 SIGKILL 了**：`.db-wal` 和 `.db-shm` 文件还在，SQLite 下次打开自动恢复
- **崩溃之后**：正在跑的任务会丢失退出码和信号信息（进程没了），但任务本身能从 SQLite 恢复

## 命令参考

跑 `localtasker -h` 看完整帮助。

```
LocalTasker 2.9.0+3+g2907104 - a multi-user job scheduler like slurm.
Build: cgroups v1, cpu-bind off, release
Copyright (C) 2007-2026  Kylin JIANG - Duc Nguyen - Lluis Batlle i Rossell


usage: ./localtasker [action] [-nfd] [-L <lab>] [-D <id>] [cmd...]

Environment Variables:
  LT_SOCKET        : Unix socket path (default: $TMPDIR/socket-lt.root)
  LT_SERVER_BIN    : Path to the localtaskerhub server binary (auto-launch)
  LT_SERVICE_NAME  : Service name (currently: intel_laptop)
  LT_ENV           : Command to gather job info during enqueue
  LT_ONFINISH      : Default on-finish command (overridden by --on-finish)
  LT_SAVELIST      : Crash recovery file for job list
  TMPDIR           : Temporary Output files directory
  Server settings are NOT environment variables -- they come from
  config.ini (LT_SLOTS, LT_MAX_WALL_TIME, LT_FIRST_JOBID,
  LT_LOGFILE_PATH, LT_SQLITE_PATH, LT_MAXFINISHED, LT_MAXCONN and the
  [user:NAME] limits). The hub reads it at startup; see ./config.ini.example.

Long option actions:
  --getenv [var]              Get server environment variable
  --setenv [var]              Set server environment flag
  --unsetenv [var]            Remove server environment flag
  --get-label, -a [id]        Show job label (last added if unspecified)
  --full-cmd, -F [id]         Show full command (last added if unspecified)
  --check-daemon              Verify daemon status
  --count-running, -R         Count running jobs
  --last-queue-id, -q         Show last added job ID
  --get-logdir                Display log directory path
  --set-logdir [path]         Configure log directory
  --serialize, -M [fmt]       Export job list (default/json/tab)
                              Use -M json -J <id> for single job JSON
  --tmp                       Store logs in tmp folder
  --pause [id]                Pause specified job
  --cont [id]                 Resume paused job
  --requeue [id]              Requeue a running/paused job (move to tail)
  --suspend [user]            Pause tasks and lock account
  --resume [user]             Resume tasks and unlock account
  --lock-lt                   Lock server (30 sec; root no timeout)
  --unlock-lt                 Release server lock
  --wtime [time]              Wall time limit (30s, 3.4m, 1.5H, 2d)
  --find-by-pid [pid]         Find job that owns a PID
  --on-finish [tmpl]          Run command after job finishes
                              Placeholders: {jobid} {output} {exitcode} {pid}
                              {label} {command} {realtime} {slots}
  --at [time]                 Schedule: +5m, 14:00, 2025-06-01T14:00
  --no-bind                   Disable CPU binding
  --no-bind-defrag            Disable CPU defrag (server start)
  --n-retry [N]               Max retries if job fails within 15 sec
  --add-wtime [time]          Add/subtract job wall time (root only, negative OK)
  --jobid, -J [id]            Specify job ID for command
  --daemon                    Run as daemon (root only)
  --start-service             Start server as system service (root only)
  --only-daemon               Run as sole daemon, kill competing root instances (root only)

Actions:
  -A              List all users' jobs
  -X              Reload user config (root only, max 100 users)
  -K              Stop server (root only)
  -C              Clear finished jobs
  -l              Show job list (default)
  -S [num]        Get/set max slots (root only)
  -t [id]         Tail last 10 lines
  -c [id]         Show complete output
  -p [id]         Show PID
  -o [id]         Show output file path
  -i [id]         Show job info
  -s [id]         Show job state
  -r [id]         Remove job
  -w [id]         Wait for job completion
  -k [id]         Send SIGTERM
  -T              SIGTERM all jobs (root only)
  -u [id]         Prioritize job
  -U [id-id]      Swap two jobs
  -h, --help      Show this help
  -V              Show version

Job options:
  -B              Exit if queue full
  -n              Discard output
  -O [name]       Set output filename
  -z              Gzip output
  -e              Separate stderr into <output>.err
  -f              Run in foreground
  -d              Run after last queued job
  -D [ids]        Run after specified job IDs complete
  -W [ids]        Run after successful (exit 0) job IDs
  -L [label]      Assign a label
  -N [num]        Request slots (default 1, minimum 1)
```

## 致谢

- Андрей Пантюхин (Andrew Pantyukhin) 维护 BSD 移植版
- Alessandro Öhler 提供原始 Gentoo ebuild
- Alexander V. Inyukhin 维护非官方 Debian 包
- Pascal Bleser 为 SuSE/openSuSE 打包
- Gnomeye 维护 AUR 包
- Eric Keller 为 task spooler 队列编写了 nodejs web 服务器
- Duc Nguyen 开发了 GPU 支持
- **Kylin JIANG** 将 Task Spooler 改造成 LocalTasker：多用户中心化架构、SQLite3 WAL 崩溃恢复、cgroups v1/v2（CPU 限制、freezer、cpuset NUMA 绑定）、NUMA 感知 CPU 绑定分配器与自动碎片整理、超时自动暂停、动态用户管理与热加载、客户端自动重连、定时执行（`--at`）、任务完成回调（`--on-finish`）、PID 反查，以及数百项稳定性修复

## 许可证

LocalTasker 是 Task Spooler 的衍生作品，许可证为 **GNU GPL v2**（见仓库里的 `COPYING`）。衍生作品因此仍然是 GPL v2——可以继续 fork 和修改，但分发时必须保留许可证并履行源码可得性的义务。上游版权原样保留，源码头部的写法是：

```
LocalTasker - a multi-user job scheduler like slurm.
Copyright (C) 2007-2026 Kylin JIANG - Lluís Batlle i Rossell
```

**Lluís Batlle i Rossell** 是原版 Task Spooler 的作者，持有其版权；**Kylin JIANG** 是 LocalTasker 现在的主要作者和维护者。分发二进制时请把许可证文本和版权声明一起带上。
