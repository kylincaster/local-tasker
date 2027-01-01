# LocalTasker GPU 资源管理与调度

## 1. 总体设计

为 LocalTasker 增加 GPU 资源管理功能。

采用通用接口与厂商专用接口分离的设计：

- **通用 GPU 接口层**：负责 GPU 设备管理、资源调度、显存配额、使用量统计和任务管理。
- **NVIDIA 专用接口层**：通过 NVML、CUDA MPS、nvidia-smi 等实现 NVIDIA GPU 的具体操作。
- 保留其他 GPU 厂商的扩展接口，未来增加 AMD、Intel 等 GPU 后端时，不需要修改通用调度逻辑。

## 2. GPU 初始化与 MPS 服务

所有 GPU Job 必须通过统一的 MPS 服务运行。

- LocalTasker 启动时检查 NVIDIA MPS 服务是否运行。
- 如果没有运行，则自动启动专属于 LocalTasker 的 MPS 服务。
- 所有 GPU Job 共用同一个 MPS 服务，不允许每个 Job 单独启动 MPS 服务。
- MPS 服务由 LocalTasker 统一管理。

## 3. GPU 配置

在 `config.ini` 中增加 GPU 配置：

```
[GPU.config]
GPU_ID = "0,1,2,3"
```

只需要配置 GPU ID，其余设备信息全部通过 NVML 自动获取，包括：

- GPU 类型（GPU_TYPE）
- GPU 物理总显存（gpu_memory）
- GPU UUID（GPU_uid）
- GPU Bus ID（GPU_bus_id）

GPU_ID 允许省略，省略时自动识别全部可用 GPU。

### 用户显存配额

通过用户配置设置每个用户在各 GPU 上允许使用的显存额度：

```
[user:root]
gpu_memory = "0=8G,1=12G,2=4G"
```

- 使用 GPU ID 作为索引。
- 单位支持 G 和 M。
- 格式与 `CUDA_MPS_PINNED_DEVICE_MEM_LIMIT` 保持一致。
- 不同用户可以配置不同的 GPU 显存配额。

## 4. Client 命令行接口

增加 GPU 资源申请参数：

`-g` 或 `--gpu`

支持以下格式：

**格式一：自动选择 GPU**

```
-g "8G,12G"
```

申请两张 GPU，分别需要 8G 和 12G 显存，具体 GPU 由 LocalTasker 调度器分配。

**格式二：指定 GPU**

```
-g "0=8G,1=12G"
```

指定使用 GPU 0 和 GPU 1，分别申请 8G 和 12G 显存。

**格式三：指定单张 GPU**

```
-g "0=8G"
```

只使用指定的 GPU 0，申请 8G 显存。

对于不符合配置的任务，必须拒绝，例如：

- 申请的 GPU 数量超过系统实际 GPU 数量。
- 指定的 GPU ID 不存在。
- 申请的显存超过对应 GPU 的物理总显存。
- 用户没有足够的显存配额。

## 5. GPU 状态显示

在 `list` 命令顶部增加 GPU 使用状态，例如：

```
[XXX service] GPU: [10%][10%][10%][10%]
```

显示每张 GPU 的显存使用比例，显示上限为 99%。

增加参数：

```
--gpu-detail
```

详细显示每张 GPU 的状态，每张 GPU 单独一行，包括：

- GPU ID
- GPU 类型
- 总显存
- 当前显存使用量
- 当前显存使用比例

## 6. GPU Job 调度

GPU Job 采用独立的资源调度逻辑。

每次进行任务调度时，优先遍历等待队列中的 GPU Job。GPU Job 通常对 CPU Slots 的需求较少，应尽可能优先满足其 GPU 资源需求。

一个 GPU Job 只有同时满足以下条件才能启动：

1. 所申请的每张 GPU 都有足够的剩余显存。
2. 对应用户在每张 GPU 上的剩余显存配额足够。
3. 多 GPU 申请必须同时满足所有 GPU 的资源条件。

任务启动后：

- 扣减对应用户在各 GPU 上的显存配额。
- 记录 Job 对应的 GPU ID 和申请显存。
- 通过 `CUDA_MPS_PINNED_DEVICE_MEM_LIMIT` 设置相应的显存限制。

注意：该环境变量不能限制 CUDA 进程的全部实际显存占用。现阶段先采用该机制，同时通过显存监控发现和处理超额使用。

## 7. GPU Job 暂停与超时机制

GPU Job 与普通 CPU Job 的调度规则有所不同：

- GPU Job 暂停时，不释放 GPU 显存配额。
- GPU 显存资源仍然归该 Job 占用，不能分配给其他任务。
- CPU Slots 按照普通任务的规则处理。
- GPU Job 不参与自动暂停和重新排队（requeue）机制，不受默认 7 天运行时间限制。
- 纯 CPU Job 保持现有行为，默认运行超过 7 天后暂停并重新排队。

## 8. GPU 显存异步监控

显存监控采用独立线程，避免阻塞主线程的任务调度。

通过 cgroups 统一获取每个 Job 及其子进程对应的 PID。

使用独立线程定期执行：

```
nvidia-smi --query-compute-apps=pid,gpu_bus_id,used_memory --format=csv,noheader,nounits
```

监控逻辑：

1. 获取各个 GPU 计算进程的 PID、GPU Bus ID 和显存使用量。
2. 将 PID 与 cgroups 中记录的 Job 进行关联。
3. 按照 GPU ID 和 Job 分别统计显存占用。
4. 汇总同一个 Job 在多张 GPU 上的显存使用情况。
5. 计算每个 Job 实际使用的最大 GPU memory usage。
6. 将最新统计结果更新到对应的 Job 结构体中。

**线程与主线程的职责分离：**

- 监控线程负责采集和更新显存使用数据。
- 主线程负责读取 Job 结构体中的最新显存数据。
- 主线程根据实际显存使用情况执行 increase 或 kill 操作。

显存监控必须采用非阻塞设计，不能因为 nvidia-smi 执行缓慢而影响正常的任务调度。

Job 结构体中需要增加 GPU 相关信息，包括 GPU ID、申请显存、实际显存使用量以及超额状态等。

注意：多个 GPU 的显存必须分别统计，不能将不同 GPU 的显存简单合并后进行配额判断。

## 9. 显存超额处理策略

当发现某个 Job 实际使用的显存超过申请值时，根据 `config.ini` 中的配置执行相应策略。

提供两种策略：

**increase**

- 允许 Job 继续运行。
- 将实际超额部分计入该用户对应 GPU 的显存占用。
- 减少该用户后续可使用的显存配额。

**kill**

- 直接终止超额使用显存的 Job。

策略需要通过配置文件设置，不能写死在代码中。

## 10. SQLite 数据库

GPU 任务的数据管理与现有 CPU 任务分离。

在现有 SQLite 数据库中，为 GPU Job 单独建立 GPU 数据表，不要将 GPU 专用字段直接混入现有 CPU 任务数据表。

GPU 数据表负责保存 GPU Job 所需的资源信息，包括：

- Job ID
- GPU ID（支持多个 GPU）
- 每张 GPU 的申请显存
- 每张 GPU 的实际显存最大使用量

需要保证 GPU Job 的提交、启动、暂停、恢复、完成和异常退出等生命周期操作，都能够正确更新 SQLite 中的 GPU 资源记录。

具体表结构可以结合现有数据库设计确定，但必须保持 CPU 和 GPU 数据管理逻辑分离。

## 11. 实现要求

1. GPU 资源管理必须与现有 CPU Slots 调度机制兼容。
2. GPU 设备管理采用通用接口，NVIDIA 专用功能独立实现。
3. 所有资源统计和调度必须支持一个 Job 同时使用多张 GPU。
4. GPU 资源必须与 Job 生命周期关联，正确处理启动、暂停、恢复、完成和异常退出。
5. GPU Job 暂停时不能错误释放 GPU 显存配额。
6. 显存监控必须采用独立线程，不能阻塞主线程。
7. SQLite 中 GPU Job 使用独立的数据表，与现有 CPU 任务数据表分离。
8. 尽量复用现有 LocalTasker 的任务管理、cgroups 和配置机制，避免引入不必要的复杂度。

**另外有一个实现细节值得特别注意：** `nvidia-smi` 返回的是 GPU Bus ID，而配置中同时存在 GPU ID 和 UUID。因此需要在初始化阶段建立 GPU ID、UUID、Bus ID 之间的映射，监控线程应使用 Bus ID 正确关联设备，避免 GPU 编号变化造成显存记账错误。
