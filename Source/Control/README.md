<!-- SPDX-License-Identifier: AGPL-3.0-or-later -->

# 本机控制 API 的产品边界

本目录实现 OpenTune Standalone 的本机控制 API（OTCP v2，只监听 `127.0.0.1`）。它把产品已有的命令翻译成协议，
自身不定义产品行为：每条规则只在产品侧实现一次，GUI 与 API 调用同一个入口、读同一个结果。

## 一、产品只看到两个接口、两个工厂和一次判空

- `Source/Standalone/StandaloneProcessorControl.h`：processor 侧的四个调用 `scheduleStart()`、`stop()`、
  `wakeJobs()`、`setUiControl()`。
- `Source/Standalone/StandaloneUiControl.h`：editor 侧的状态与操作接口，由本目录之外的
  `Source/Standalone/ControlEditorBridge*` 实现。
- `Source/Standalone/StandaloneControlFactory.h`：`makeProcessorControl()` 与 `makeUiControl()`，产品只在这两处
  创建，返回值可以为空。

产品的创建点各一处：processor 构造函数末尾创建并 `scheduleStart()`；editor 构造函数末尾创建，
析构时先注销再销毁。产品代码不询问空指针的原因：构建里没有 API（`Source/Standalone/StandaloneControlStub.cpp`
顶替，两个工厂都返回 `nullptr`）与运行开关关闭（本目录的工厂自己返回 `nullptr`）是同一个空指针，
产品侧的事件钩子随空指针一起空转。

## 二、宏不进入任何产品翻译单元

`OPENTUNE_ENABLE_CONTROL_API` 是源文件级定义（`cmake/OpenTuneControl.cmake` 用
`set_property(SOURCE ... APPEND PROPERTY COMPILE_DEFINITIONS)` 逐个注入），只覆盖
`OPENTUNE_CONTROL_SOURCES` 列出的 API 源文件，不是目标级定义。因此产品文件在开、关两种构建下类布局一致、
调用点一致，产品头文件里没有任何与该开关相关的条件编译。

## 三、本目录只做四件事

1. **协议**：帧、请求 id、错误码与可重试性、`limits`、JSON（`ControlJson`、`ControlProtocol`、
   `ControlServer`、`ControlSocket`、`ControlDiscovery`、`ControlLogTail`）。
2. **方法表**：`ControlDispatcher` 是监听器的请求处理器，`Ops/OpsRegistry` 是方法表与共享的读取助手。
   参数在连接线程上按形状与范围校验；产品状态只在消息线程上访问，`ControlOpContext` 拒绝其他线程。
   参数约束只由本目录的解析器定义一次；`Integrations/opentune-mcp` 的工具 schema 只描述成员名、类型、必填与说明，不重复范围和组合约束。
3. **作业注册表**：`ControlJobs` 只保存 id、种类、状态、进度、结果、取消标记与保留期。
4. **适配**：`Ops/**` 与 `Edit/**` 把协议参数换成一个产品命令调用，再把返回值、撤销身份和写入信封
   转成 wire 结果。适配层调用产品共享规划器与命令，不排队、不重试。

本目录不实现：导入的解码与编排、轨道与容量规则、编排事务、工程写盘、撤销历史的维护。这些各属于
产品命令（见第六节）。

## 四、作业由创建、取消请求与产品事件推进

`ControlJobs` 没有 timer、没有专属线程、没有请求在等作业：

- 创建时排入第一步；`start()` 之后的每个后续步骤来自产品事件——`ControlService::wakeJobs()`（参考特征完成、
  内容结构变更、导出就绪与导出结束、UI 忙闲变化与编辑器解绑）与注册给产品的 `wakeCallback`（渲染状态变化、
  worker 与操作完成）——或来自 `job.cancel` 的取消请求（`ControlJobs::cancel()` 直接唤醒），随后 `tick()` 对
  每个非终态作业推进一次。
- 作业不在消息线程里跑长活：它把工作交给产品既有的线程（解码、F0 分析、渲染、保存 worker），自己的步骤
  读结果，并经产品命令提交状态（导入步骤、保存与打开的项目提交、偏好应用）。
- `job.get` 与 `job.cancel` 是消息线程上的普通方法，**立即返回**：前者返回作业快照，后者返回
  `cancelRequested` 与请求后的快照。客户端自己决定何时再读；同一 `jobId` 的结果在终态后不变。
- 终态（`succeeded` / `failed` / `cancelled`）不可再变。终态作业按 `limits.jobRetentionMs` 与
  `limits.jobRetentionCount` 保留，保留期用单调时钟计量；作业对象里的时间戳是墙上时间。
- `app.quit` 先只读检查退出能力、界面占用、不可取消的活跃作业和未保存的更改；拒绝时不取消作业。
  预检通过即接受退出，主动取消可取消作业，并在消息线程同步推进每个已请求取消的作业一步。
  回复后关闭控制服务，回收仍在收尾的作业并等待其线程退出。

## 五、撤销身份来自产品 `UndoManager`

- wire 身份的形状是 `u:<instanceShort>:<entryId>`，`entryId` 就是产品 `UndoManager` 在入栈时分配给条目的 id
  （`Source/Utils/UndoManager.h` 的 `entryIdAt()` / `entryIdOf()`）。本目录只负责格式化与校验
  （`Edit/ControlUndoId`）。
- `edit.getHistory` 的 `undoTop.undoId` / `redoTop.undoId`、写入结果的 `undo.undoId`、`edit.undo` /
  `edit.redo` 的 `expectedUndoId` 全部取自产品栈：编排命令返回 `undoEntryId`，内容编辑读
  `undoManager.entryIdOf(action)`，撤销/重做按 `entryIdAt(index)` 取条目。
- 因此本目录不保存撤销历史的副本，也不观察产品栈的容量；`edit.undo` / `edit.redo` 只调用产品
  `UndoManager` 并描述前后差异（`Ops/EditSupport`）。

## 六、规则归产品命令所有

| 表面 | 产品命令（唯一实现） | 本目录的适配 |
|---|---|---|
| 导入 `import.start` | `StandaloneMediaOperations::ImportOperation` 与 `planImport()`：解码、目标轨、容量截断、新轨、显轨、提交 | `Ops/ImportOps.cpp`（作业适配，映射 items/counts 与警告） |
| 编排 `arrangement.edit` / `arrangement.copy` | `performPlacementSplit/Merge/Delete/Move/Copy/Edit`：数据修改、dirty、条目入栈、结构通知一次完成 | `Ops/ArrangementOps.cpp` |
| 选择 `ui.setSelection` | `ArrangementViewComponent::commitSinglePlacementSelection()`，与一次点击走同一条路径 | `Ops/SelectionOps.cpp` |
| 工程 `project.*` | `ProjectSession`（原子写、打开结果、当前工程）与 `AppPreferences::clearRecentProjects()` | `Ops/ProjectOps.cpp` |
| 内容与时格 `content.*` | `ProcessorContentCommands`（`ContentEditCommands` 的产品实现）与产品的时格/分析服务 | `Ops/ContentEditOps`、`Ops/ContentTuneOps`、`Ops/TimingOps` |
| 偏好、设备、走带、轨道 | 产品偏好、音频设备与走带/轨道命令 | `Ops/PrefsOps`、`Ops/AudioDeviceOps`、`Ops/TransportOps`、`Ops/TrackOps` |
| 窗口与引导层 `ui.getState` / `ui.dismiss` / `ui.setWorkspace`、`app.quit` | 产品的模态窗口、引导覆盖层、视图按钮与窗口关闭按钮 | `Ops/UiOps`、`Ops/WorkspaceOps`、`Ops/AppQuitOps` |
| 导出 `export.start` | 产品的导出 worker 与文件落盘 | `Ops/ExportOps`（作业适配） |

两端读同一个结果：`Ops/WriteEnvelope` 把产品命令实际改动的对象、撤销身份与警告编码成
`revisionDiff` / `undo` / `warnings`；`dryRun` 时它编码的是同一产品规划给出的预测（`predicted()`），提交时
编码的是产品命令实际做过的改动。

## 七、线程与时间

- 连接线程：认证、帧、参数形状校验、响应编码与发送（socket 的唯一写者）。
- 消息线程：唯一能读改产品状态的地方（`ControlOpContext` 强制），也是作业推进的地方。
- 本目录自建的线程只有监听器与连接线程（`ControlServer`：一个 accept 线程，每条连接一个线程）和
  `ControlMessageThread` 的 deadline worker。消息线程方法（schema `x-otcp.mainThread` 为 true）由连接线程
  经 `juce::MessageManager::callAsync` 投递到消息线程，deadline worker 落实 `limits.dispatchTimeoutMs`
  （排队上限：未开始的工作被回答 `TIMEOUT/dispatch_timeout`，之后不再运行），并派发完成回调；声明
  `x-otcp.mainThread` 为 false 的读方法（`app.getLog`）不经消息线程，直接在连接线程上 `executeOffMainThread`
  读取实例事实，不参与消息线程排队与 `TIMEOUT`；同一上限也用作连接线程等待实例脱敏信息就绪的上界，超期回
  `INTERNAL`。解码、分析、渲染、保存的线程都属于产品。
- `steady_clock` 计量本目录的一切期限：排队期限、作业保留期、握手的 `limits.helloTimeoutMs`、连接的
  `limits.idleTimeoutMs` 与关闭时的冲刷期限；作业对象里的时间是墙上时间。
- 网络层是事件驱动的：监听线程无期限等待监听 socket 与唤醒 socket；每条连接线程等待 socket 可读/可写、
  握手或空闲的绝对期限以及唤醒 socket。`stop()`、回复入队与回复就绪向唤醒 socket 写一个字节，由连接线程
  完成整行响应编码与发送；没有周期轮询、固定 sleep 或 timer。作业前进的信号只有产品事件与 `job.cancel`
  的取消请求。

## 八、启用、文件与入口

- 构建：`-DOPENTUNE_ENABLE_CONTROL_API=ON`（仅 Windows 与 macOS 的 Standalone 应用）。
- 运行开关：环境变量 `OPENTUNE_CONTROL_API=1` 或命令行参数 `--control-api`；只有开关打开时才读取
  `--control-api-dir=`、`--control-api-ready-file=`、`--control-api-launch-nonce=`，其它情况忽略且不报错。
- 网络：只绑定字面地址 `127.0.0.1`，端口由系统分配；启动成功后写发现文件，`stop()` 删除。
- `ControlService`：本目录的门面，持有监听器、消息线程接入、分发器与作业注册表。创建时只读运行参数，
  不建线程、不碰文件。
- `ControlDispatcher`：请求入口与本目录方法表；`Ops/OpsRegistry`：方法表与共享读取助手。

## 九、协议表面一览

握手 `session.hello` 由监听器自己回答；其余方法按能力分组登记在 `Ops/OpsRegistry.cpp`：

- 读取：`session.info`、`project.get`、`transport.get`、`content.getNotes`、`content.getPitchCurve`、
  `content.segmentNotes`、`content.getDetails`、`prefs.get`、`audio.get`、`ui.getState`、`edit.getHistory`、
  `app.getLog`。
- 作业：`job.get`、`job.cancel`。
- 写入：`import.start`、`export.start`、`project.save`、`project.saveAs`、`project.saveCopy`、`project.open`、
  `project.clearRecent`、`content.setKey`、`content.autoTune`、`content.editNotes`、`content.setPitchShift`、
  `content.shiftTiming`、`content.editTimeGrid`、`edit.undo`、`edit.redo`、`transport.control`、
  `transport.setTempo`、`transport.setLoop`、`arrangement.edit`、`arrangement.copy`、`track.set`、`track.add`、
  `track.duplicate`、`track.delete`、`prefs.set`、`audio.set`、`ui.dismiss`、`ui.setSelection`、
  `ui.setWorkspace`、`app.quit`。

错误码、警告码与 `limits` 字段以 `ControlProtocol` 和各方法的参数校验为准：本文件只描述产品边界，
不重复契约正文。
