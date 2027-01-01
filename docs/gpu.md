# GPU 资源管理与调度

本文档说明 LocalTasker 对 NVIDIA GPU 的资源管理、调度、显存限制、监控、故障恢复
以及 cgroup 设备访问隔离的实现。设计依据见仓库根目录的 `gpu_schedule.md`。

## 1. 构建开关与自动识别

GPU 支持由专用编译宏 `LT_GPU` 控制，与 CPU 版本完全隔离：

```bash
make GPU=1                                 # 启用 GPU 功能（-DLT_GPU + -DLT_GPU_VARIANT=on）
make GPU=0                                 # 纯 CPU 版本，不编译 GPU 源文件、不依赖 GPU 库
make GPU=1 CGROUP_V2=1 LT_CPU_BIND=1       # 可与其他开关组合
```

GPU 版本额外编译以下源文件（CPU 版本不会链接）：

- `src/gpu.c`、`src/gpu.h`：通用 GPU 接口层（设备表、请求解析、配额、放置算法、生命周期记账、展示）。
- `src/gpu_nvidia.c`、`src/gpu_internal.h`：NVIDIA 专用后端（`nvidia-smi` 设备发现与计算进程查询、共享 MPS 服务管理、Bus ID 映射）。通用层只依赖内部 `GpuVendorOps` 接口，后续可增加 AMD/Intel 后端而不改通用调度逻辑。
- `src/gpu_monitor.c`：独立 pthread 显存监控线程与主线程合并/超额策略。
- `src/gpu_cgroups.c`：基于 cgroups 的 GPU 设备访问隔离（v2 BPF / v1 devices 控制器）。
- `src/gpu_db.c`：独立的 SQLite `GpuJobs` 表持久化与恢复。

`./make.py` 会自动运行 `nvidia-smi --query-gpu=...` 检测 NVIDIA GPU：

- 检测到可用 GPU：交互式运行 `./make.py` 会询问是否启用 GPU 版本，默认 `yes`（回车或 `--yes` 均启用），并写入 `LT_DEFAULT_GPU := 1` 到 `build-config.mk`，之后普通的 `make` / `make install` 都使用 GPU 版本。回答 `n` 则写入 `0` 并使用纯 CPU 版本。
- 未检测到 GPU：直接使用 CPU 版本，不询问。
- `--gpu` / `--no-gpu` 强制指定并跳过该询问。

`local-tasker -V`、`local-taskerhub -V` 以及服务端诊断横幅会报告 `gpu on/off`：

```
Build: cgroups v2, cpu-bind off, gpu on, release
```

NVIDIA 后端通过 `nvidia-smi` CLI 获取设备信息（类型、物理总显存、UUID、Bus ID）和
计算进程信息，无需 NVML/CUDA 开发头文件或额外链接库；MPS 服务通过
`nvidia-cuda-mps-control` 管理。设备节点映射在初始化阶段建立 `GPU ID ↔ Bus ID`
表，监控线程按 Bus ID 关联设备，不依赖 `nvidia-smi` 的输出顺序。

## 2. 配置

`config.ini` 新增可选 `[GPU.config]` 段以及用户显存配额 `gpu_memory`：

```ini
[GPU.config]
GPU_ID = "0,1,2,3"          # 可选；省略时自动识别全部可用 GPU
GPU_MEMORY_POLICY = increase # increase | kill（别名 GPU_OVERUSE_POLICY）
GPU_MONITOR_INTERVAL = 20   # 显存监控采样间隔（秒，默认 20）

[user:root]
slots = 10
max_wall_time = 604800
gpu_memory = "0=8G,1=12G,2=4G"   # 可选；格式同 CUDA_MPS_PINNED_DEVICE_MEM_LIMIT
```

规则：

- `GPU_ID` 为 GPU 编号列表，编号必须存在；省略表示全部设备。`GPU_TYPE`、总显存、UUID、Bus ID 均自动获取。
- 用户 `gpu_memory` 以 GPU ID 为索引，单位支持 `G`（GiB）和 `M`（MiB）；未在 `[user:NAME]` 中配置时从 `[user:root]` 继承；未配置任何配额时默认允许使用设备物理总显存。
- `[GPU.config]` 属于全局类配置，`local-tasker -X` 热加载只刷新用户 `gpu_memory`，不会改变运行中的策略/监控间隔。
- CPU 版本也会接受并校验这些配置段，方便 CPU/GPU 构建共用同一份 `config.ini`。

## 3. Client 命令行

```bash
local-tasker -g "8G,12G"      sleep 10   # 自动选择两张 GPU，分别申请 8G / 12G
local-tasker -g "0=8G,1=12G"  sleep 10   # 指定 GPU 0 和 GPU 1
local-tasker -g "0=8G"        sleep 10   # 只使用 GPU 0
local-tasker -l                          # 顶部显示 GPU: [x%][y%]...
local-tasker -l --gpu-detail             # 每张 GPU 单独一行：ID、类型、总显存、使用量、比例
```

提交时服务端会严格拒绝不合法的请求：

- 申请 GPU 数量超过系统实际 GPU 数量；
- 指定了不存在的 GPU ID，或同一 GPU ID 重复申请；
- 单张 GPU 申请显存超过物理总显存；
- 请求超过用户在该 GPU 上的显存配额上限；
- 格式错误、空项、非正显存等。

`--gpu-detail` 显示示例：

```
[gpu_root] GPU: [1%]
ID    State     Proc.  User    Label         Time  Command               Log [run=1/4 25.00%]
GPU 0: NVIDIA GeForce RTX 4060 Laptop GPU | Total: 8188 MiB | Used: 64 MiB | Usage: 1%
```

显存使用比例上限为 `99%`；非零使用量至少显示 `1%`，避免小任务显示成 `0%` 与空闲混
淆。JSON 输出（`-M json -J <id>`）为 GPU 任务增加 `gpu_ids`、`gpu_req_mb`、
`gpu_alloc_mb`、`gpu_max_mb`、`gpu_over` 字段。

## 4. 调度与生命周期

- GPU 任务仍占用普通 CPU slots 并受用户 slots 限制，但调度器在 `next_run_job()` 中先运行 GPU 优先阶段，按队列顺序满足 GPU 任务；已分配 GPU 的 GPU 任务不会进入 CPU 普通调度分支。
- 一个 GPU 任务启动必须同时满足：每张申请的 GPU 剩余显存足够、用户在该 GPU 上的剩余配额足够、多 GPU 申请的所有 GPU 同时满足。
- 自动分配（未指定 GPU ID）会按显存需求降序尽量选择最合适的不同 GPU；一个 Job 可以同时申请并使用多张 GPU，分配与回滚是原子的。
- 启动时扣减用户配额与设备剩余显存，记录 Job 的 GPU ID 与每卡申请显存；通过 `RUNJOB` 环境载荷下发：
  - `CUDA_VISIBLE_DEVICES`
  - `CUDA_MPS_PINNED_DEVICE_MEM_LIMIT=<id>=<mem>,...`
  - MPS 服务运行时还会下发 `CUDA_MPS_PIPE_DIRECTORY` / `CUDA_MPS_LOG_DIRECTORY`
- GPU 任务暂停（`--pause`）只释放 CPU slots，不释放 GPU 显存配额；恢复后继续持有原 GPU 分配。
- GPU 任务不参与自动暂停/超时 requeue，不受默认 7 天 wall-time 限制；纯 CPU 任务保持原有超时行为。手动 `--requeue` 对 GPU 任务被拒绝；`--cont` 时 CPU slots 不足则保持 PAUSE 并提示稍后重试。
- 提交、启动、暂停、恢复、完成、异常退出、断开清理和重启恢复都会同步更新 GPU 记账和 SQLite。

## 5. 共享 MPS 服务

- 服务端启动时检查专属于 LocalTasker 的统一 MPS 服务（目录 `/tmp/localtasker-mps`）。
- 若未运行且系统提供 `nvidia-cuda-mps-control`，自动启动一个共享 MPS 服务；所有 GPU Job 共用它，不会为每个 Job 单独启动 MPS。
- 服务端退出时仅在由本次服务启动 MPS 时发送 quit。
- 如果主机没有 `nvidia-cuda-mps-control`（例如默认 WSL 驱动环境），服务端打印告警并降级为直接运行 CUDA；此时不下发 `CUDA_MPS_PIPE_DIRECTORY`，避免原生 CUDA 客户端误连不存在的 MPS；`CUDA_MPS_PINNED_DEVICE_MEM_LIMIT` 仍随任务环境下发。

## 6. 显存监控与超额策略

- 独立 pthread 定期执行：

  ```bash
  nvidia-smi --query-compute-apps=pid,gpu_bus_id,used_memory --format=csv,noheader,nounits
  ```

- 按 `GPU_MONITOR_INTERVAL`（默认 **20 秒**）定期采样；线程只采集快照，不阻塞调度主循环。
- 通过 cgroups（`cgroups_collect_members()`）枚举每个 Job 的全部进程 PID（cgroup.procs，包含 Job 派生的所有子进程，例如 MPI 的多个 rank），将 nvidia-smi 的 PID 关联到 Job，并按 Bus ID 映射到 GPU ID。
- 按 `Job + GPU` 分别累计当前显存使用量：同一 Job 在同一张 GPU 上的**所有进程/MPI rank** 的 `used_memory` 相加，而不是只取其中一个进程；更新 Job 的 `cur_used` / `max_used`（不能跨 GPU 合并做配额判断）。
- 采样到的每个进程数值归属到其所在 cgroup 的 Job；共享 MPS 服务进程本身不在 Job cgroup 内，其少量公共开销不会被计入某个 Job（各 CUDA 客户端进程的显存按 PID 正常归属并累加）。
- 监控线程只采集并更新线程安全的快照；主线程在 server loop 的 `gpu_tick()` 中合并到 Job 结构体并执行策略，nvidia-smi 缓慢不会阻塞调度。
- `GPU_MEMORY_POLICY = increase`：允许继续运行，将实际超额部分追加到该 Job/用户在该 GPU 上的显存占用（减少后续可用配额），完成后按追加后的额度释放。
- `GPU_MEMORY_POLICY = kill`：直接 `SIGKILL` 终止超额 Job 的进程组，最终记录保留在 `GpuJobs` 中。
- 注意：WSL 的 `nvidia-smi --query-compute-apps ... used_memory` 返回 `[N/A]`，驱动不提供每进程数值，因此 WSL 上真实 GPU 超额监控会跳过；原生 Linux NVIDIA 驱动返回数值时正常生效。

## 7. cgroups GPU 设备访问隔离

每个 Job 创建 cgroup 时（PID 移入 `cgroup.procs` 之前）施加设备策略：

- **纯 CPU Job（未使用 `-g`）**：禁止访问所有 GPU 设备节点，包括 NVIDIA major `195`（`/dev/nvidia*`）、`nvidia-uvm*`、`nvidia-caps/*` 以及 WSL 的 `/dev/dxg`。因此纯 CPU 任务无法初始化 CUDA 或直接打开 GPU。
- **GPU Job**：仅允许访问分配给它的 GPU 节点（`/dev/nvidia<id>` 或 WSL `/dev/dxg`）及必要的共享控制节点（`nvidiactl`、`nvidia-uvm*`、`nvidia-modeset`、`nvidia-caps/*`）；打开未分配给它的其他 GPU 会被拒绝。

实现方式：

- **cgroup v2**（当前宿主机）：为 Job cgroup 动态生成并附加 `BPF_PROG_TYPE_CGROUP_DEVICE` eBPF 程序（直接使用 `bpf()` syscall，无 libbpf 依赖），使用 `BPF_F_ALLOW_MULTI` 保证崩溃重启后重复挂载安全；删除 cgroup 时程序自动释放。崩溃重启后 `gpu_cgroups_restore_active()` 会为恢复的 RUNNING/PAUSE/ABNORMAL 任务重新挂载策略。
- **cgroup v1**：使用 `/sys/fs/cgroup/devices` 控制器和每 Job 的 `devices/LOCALTASKER_<jobid>_<pid>` 子 cgroup：
  - 在创建 CPU/accounting/freezer 子 cgroup 之前先把 Job PID 放入 devices 子 cgroup（此时子进程还在等待 freezer 文件，尚未 exec 用户命令），因此其他控制器创建失败也不会导致 Job 在无 GPU 限制下运行。
  - 按内核 v1 devices 控制器语义写**精确 deny 规则**（默认继承 allow-all 时，`devices.deny` 添加 deny 例外，而 `devices.allow` 只能删除 type/major/minor 完全相同的例外条目；因此 `c 195:* rwm` 通配 deny 无法再被 `c 195:0 rwm` 精确 allow 挖开，通配条目会一直保留）。实现改为：
    - 对 NVIDIA major `195` 的 minor `0..255` 逐个判断：GPU Job 跳过分配给它的 GPU minor 以及共享控制 minor `254`（`nvidia-modeset`）/`255`（`nvidiactl`），其余全部写 `devices.deny`；纯 CPU Job 全部拒绝。
    - 对扫描到的非 195 GPU 节点（`nvidia-uvm*`、`nvidia-caps/*`、`/dev/dxg` 等）写精确 deny，除非该 Job 的策略允许（GPU Job 的共享控制节点跳过拒绝）。
    - 不再依赖 `devices.allow` 写入；精确 deny 条目同样兼容父 cgroup 处于 default-deny 的情况（此时 `devices.deny` 删除匹配的继承 allow 条目）。
  - `nvidia-caps` 能力节点（`/dev/nvidia-caps/nvidia-capN`，basename 不是 `nvidia-caps*`）按完整路径识别为共享控制节点，GPU Job 不再误拒绝它们，CUDA 初始化可以使用 uvm/caps 节点。
  - 每次 attach 前重新扫描 `/dev`，使启动后新增的 `nvidia-uvm`、`nvidia-caps` 节点也能进入策略；attach 使用非 `O_APPEND` 的 cgroup 命令写入，并在写规则失败时拒绝继续、记录告警。
  - Job 完成后删除 devices 子 cgroup（EBUSY 重试并记录告警）；暂停/恢复保留 devices 子 cgroup 与规则；服务端崩溃重启时保留存活 PID 的子 cgroup，若该组已包含当前 PID 则保留原有规则（避免重写 deny 时短暂断开运行中的 GPU Job），否则按恢复后的 Job 分配重新写入规则；`gpu_cgroups_cleanup_all()` 清理 PID 已不存在的遗留 devices 子 cgroup。
  - 验证：`tools/gpu-v1-selftest.sh`（非 root，user namespace 内用真实 v1 二进制 + 模拟 cgroup 文件）验证 GPU 调度、CUDA 分配、deny 规则集合、暂停/恢复、崩溃恢复与清理；`tools/gpu-root-selftest.sh` 自动识别 v1/v2 并包含真实 root v1 devices 控制器端到端分支（真实内核拒绝 `/dev/nvidia*`、`/dev/dxg`、合成 `195:1` 等），在 v1 root 主机上运行 `sudo ./tools/gpu-root-selftest.sh` 完成内核强制语义验证。

## 8. SQLite 持久化与崩溃恢复

GPU 数据与 CPU 任务表分离，新增独立表 `GpuJobs`（不会在 `Jobs`/`Finished` 中混入 GPU 字段）：

```sql
CREATE TABLE IF NOT EXISTS GpuJobs(
  jobid INT PRIMARY KEY NOT NULL,
  state INT NOT NULL DEFAULT 0,
  spec TEXT NOT NULL DEFAULT '',        -- 原始 -g 请求
  gpu_ids TEXT NOT NULL DEFAULT '',     -- 已分配 GPU ID 列表（逗号分隔）
  gpu_req_mem TEXT NOT NULL DEFAULT '', -- 每卡申请显存（字节）
  gpu_alloc_mem TEXT NOT NULL DEFAULT '', -- 每卡当前记账显存（含 increase 追加）
  gpu_max_mem TEXT NOT NULL DEFAULT '', -- 每卡实际最大显存使用量
  over_flag INT NOT NULL DEFAULT 0      -- 是否超额
);
```

提交时先写 `GpuJobs` 行再写 `Jobs` 行，启动时清理没有对应 `Jobs`/`Finished` 行的孤儿
GPU 记录。已验证 `SIGKILL` 服务端后，RUNNING / PAUSED / QUEUED 的 GPU 任务都能恢复：
客户端自动重连、GPU 配额恢复记账、暂停任务保持冻结、cgroup 设备策略重新应用、最终
状态与最大显存写回 `GpuJobs`，设备占用正确归零。

## 9. 测试

- `tools/gpu-root-selftest.sh`（需要 root/sudo，自动识别 cgroups v2 / v1）：
  - 私有构建 GPU release 二进制、编译 `tools/gpu_probe.c`、启动临时服务端（独立 socket/config/DB）；
  - 验证纯 CPU 任务被 cgroup 拒绝打开 GPU 设备且 CUDA 初始化失败；
  - 用真实 CUDA 驱动 API 运行 GPU 任务（分配显存、校验可见设备与 MPS pinned limit 环境变量）；
  - 验证 GPU 任务只能打开分配到的 GPU，无法打开 synthetic 其他 GPU 节点 `195:1`；
  - 验证多 GPU（双卡主机）或单卡拒绝双 GPU 申请；
  - 验证多进程（MPI-like）同一 Job 的多个 CUDA 进程显存累加记录；
  - 验证暂停保留配额、GPU 任务超时豁免；
  - 验证 `SIGKILL` 崩溃恢复及孤儿行清理；
  - 在 `nvidia-smi` 返回数值显存且未启用原生共享 MPS 时验证 `increase` / `kill` 实际超额策略（WSL 返回 `[N/A]`、或原生 MPS 的 pinned-memory limit 已阻止超额分配时明确 skip）。
- `tools/gpu-v1-selftest.sh`（非 root，user namespace + tmpfs `/sys/fs/cgroup` + cgroup 文件模拟器）：
  - 用 `CGROUP_V2=0 GPU=1` 构建真实 release 二进制，实际跑 GPU 调度与 CUDA 分配；
  - 检查 CPU/GPU Job 的 devices cgroup 创建、PID 归属、精确 deny 规则集合（含 195:0..255、uvm/caps/dxg）、无 allow 写入；
  - 验证多进程（MPI-like）同一 Job 的多个 CUDA 进程显存按 `Job + GPU` 累加（峰值约为单进程两倍），以及单进程实际峰值记录；
  - 验证暂停/恢复保留规则、清理删除 devices 子 cgroup、SIGKILL 崩溃恢复保留运行中规则并清理遗留死组；
  - 说明：模拟器不执行内核设备拒绝，真实内核强制由 `tools/gpu-root-selftest.sh` v1 分支验证。
- `tools/gpu_probe.c`：实际 CUDA 驱动探针（`dlopen("libcuda.so.1")`，无需 `nvcc`/CUDA 头文件）：
  `gpu_probe open <device>` 测试设备访问；`gpu_probe cuda <MiB> <seconds>` 实际分配并保持显存。
- 非 root 调试通道（`make DEBUG=1`）可用 `tools/debug-selftest.sh` 和
  `tools/config-selftest.sh` 验证 CPU 回归与配置解析（cgroups 在 debug 构建中为空操作）。

## 10. WSL/环境说明

- WSL 默认驱动通常没有 `nvidia-cuda-mps-control`，服务端会告警并降级，实际 CUDA 任务仍可运行。
- WSL `nvidia-smi` 的 `used_memory` 为 `[N/A]`，无法在 WSL 上验证真实显存超额策略；逻辑由独立测试桩覆盖，原生 Linux 驱动可由 root 测试脚本实测。
- 原生 NVIDIA 驱动启用共享 MPS 时，`CUDA_MPS_PINNED_DEVICE_MEM_LIMIT` 会真实限制每卡显存：过小的 pinned limit（例如 64M）可能不足以创建 CUDA 上下文（`cuCtxCreate` 失败），测试用 512M 的请求验证 CUDA 分配；同时 pinned limit 会阻止请求外超额分配，因此这类主机上 root 测试会跳过真实超额 increase/kill 段。
