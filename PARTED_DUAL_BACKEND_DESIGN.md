# Calamares 双分区执行引擎（`sfdisk` / `parted`）详细技术设计与流程报告

> **状态**：设计方案待审阅（尚未修改任何源码与配置文件）
> **适用仓库**：主程序 `/home/jing/tms/tms-calamares`（源码 `calamares/`）、发行版配置 `/home/jing/tms/tms-calamares-config`
> **目标版本基线**：`calamares 3.4.2-47` / `kpmcore 25.12.0-1` / `util-linux 2.41.3-1` / `parted 3.6-2`

---

## 1. 背景、根因与已确认边界

### 1.1 问题根因
1. **故障本质**：现场磁盘 `AL14SEB030N`（Toshiba 300GB SAS 盘）暴露 `I/O 大小(最小/最佳)：512 字节 / 16776704 字节`（`16776704 = 32767 × 512 = 16 MiB - 512 B`，非 2 的幂最佳 I/O 大小）。在 `util-linux 2.41.3` 下，无论是 Calamares/KPMCore 管道调用还是终端手工执行 `sfdisk --force --append /dev/sdb`，均在打印 `旧状况：` 后触发 `SIGSEGV`（exit 139）。
2. **沿用分区为何正常**：手动使用 `parted` 完成建表/建分区后，Calamares 手动分区选择沿用仅触发格式化（`mkfs.*`）与只读探测，未进入 `sfdisk --force --append` 写分区表路径。
3. **KPMCore 架构约束**：`kpmcore 25.12.0-1` 仅内置 `pmsfdiskbackendplugin.so` 与空测桩 `pmdummybackendplugin.so`，上游早已移除 `libparted` 后端插件。因此应采用 **方案 1：Calamares 作业层双分区执行引擎**，不重写/维护独立 KPMCore 插件。

### 1.2 已确认的业务与功能边界
- **默认工具**：默认保持 `sfdisk`（走现有 KPMCore `pmsfdiskbackendplugin` 路径，不改变现有默认安装行为）；安装界面允许用户手动切换为 `parted`。
- **支持范围（`parted` 模式）**：
  - **完整支持**：整盘自动安装（UEFI / BIOS / 混合引导 / 5120 MiB Live 恢复分区 / Swap / LUKS 加密）、双盘 RAID1 自动创建、单盘拆阵列与 IMSM 自动释放、手动分区（新建分区表、新建主/扩展/逻辑分区、删除分区、格式化、沿用已有分区、修改分区标志与文件系统卷标、LVM 卷组管理）。
  - **明确不支持（阻断并提示切回 `sfdisk`）**：调整已有分区大小（手动 Resize）、并存安装（Alongside）。
- **安全红线**：严格沿用 `StorageExecutionGuard` 全套校验与“失败后绝不自动静默切换工具重试”原则。

---

## 2. 总体架构与核心流程

### 2.1 架构分层图

```mermaid
flowchart TD
    subgraph UI["界面与配置层"]
        CONF["partition.conf\npartitionTool / showPartitionToolSelector"]
        CFG["Config (QObject)\npartitionTool: Sfdisk | Parted"]
        CP["ChoicePage\n自动分区页：工具下拉框\nParted 模式下禁用 Alongside"]
        PP["PartitionPage\n手动分区页：工具下拉框\nParted 模式下锁定 Resize 控件"]
        SUM["PartitionViewStep::createSummaryWidget()\n展示当前分区工具与作业清单"]
    end

    subgraph MODEL["预览与规划层（继续 100% 复用 KPMCore 内存模型）"]
        SCAN["DeviceList / KPMCore Device & Partition 模型"]
        ACT["PartitionActions\n自动擦除 / 混合引导 / 恢复分区 / RAID1"]
        PCM["PartitionCoreModule::jobs()\n组装执行队列（切换工具不重置模型）"]
    end

    subgraph EXEC["作业执行层（按 GlobalStorage['partitionTool'] 分流）"]
        J1["CreatePartitionTableJob"]
        J2["CreatePartitionJob"]
        J3["SetPartFlagsJob"]
        J4["DeletePartitionJob"]
        J5["ResizePartitionJob"]
        J6["FormatPartitionJob / ChangeFilesystemLabelJob / LVM / RAID1"]
    end

    subgraph BACKEND["底层执行器"]
        KPM["sfdisk 引擎\nKPMHelpers::execute() → KPMCore Operation"]
        PTD["parted 引擎 (新增 PartedBackend)\nLC_ALL=C parted --script --align none unit s ..."]
        FS["KPMCore CreateFileSystemOperation\n（格式化 / LUKS / FS 卷标复用）"]
    end

    subgraph GUARD["安全守卫层"]
        SEG["StorageExecutionGuard\n身份核验 / Live 保护 / verifyUnused\n表核验（sfdisk --json + parted -m 只读兜底）"]
    end

    CONF --> CFG
    CFG <--> CP
    CFG <--> PP
    CFG --> SUM
    CP --> ACT --> PCM
    PP --> PCM
    SCAN --> PCM
    PCM --> J1 & J2 & J3 & J4 & J5 & J6

    J1 & J2 & J3 & J4 -->|Sfdisk| KPM
    J1 & J2 & J3 & J4 -->|Parted| PTD
    J2 -->|Parted 分区建好后格式化| FS
    J5 -->|Sfdisk| KPM
    J5 -->|Parted| REJ["执行期兜底拒绝\n提示切换 sfdisk"]
    J6 --> KPM

    KPM <--> SEG
    PTD <--> SEG
    FS <--> SEG
```

### 2.2 `parted` 模式下新建分区执行时序

```mermaid
sequenceDiagram
    participant Q as JobQueue
    participant J as CreatePartitionJob
    participant G as StorageExecutionGuard
    participant P as PartedBackend (LC_ALL=C)
    participant U as udev / sysfs / blkid
    participant K as KPMCore CreateFileSystemOperation

    Q->>J: exec()
    J->>J: 读取 GlobalStorage["partitionTool"] == "parted"
    J->>G: captureExecutionIdentity(device)
    J->>G: validatePlannedDevice() + verifyUnused({disk})
    alt 前置校验失败
        G-->>J: JobResult::error(reason)
    end
    J->>P: parted -s --align none <disk> unit s mkpart ... <first>s <last>s
    alt GPT 且有自定义 PARTLABEL
        J->>P: parted -s <disk> name <num> <label>
    end
    alt 指定了 GPT Type GUID 或 MSDOS Type ID
        J->>P: parted -s <disk> type <num> <typeIdOrGuid>
    end
    J->>U: Calamares::Partition::sync() + udevadm settle --timeout=10
    J->>U: 按起止扇区反查实际分区号、/dev 节点与 PARTUUID
    J->>J: 回填 m_partition->setNumber() / setPartitionPath() / setUUID()
    J->>G: probeBlockState() + matchesExecutionIdentity()
    J->>G: verifyPartition(disk, partPath, first, len, type) + verifyUnused({partPath})
    alt 无需格式化（Unformatted / Extended）
        J->>G: acceptVerifiedState(disk)
        J-->>Q: JobResult::ok()
    else 需要格式化（ext4/fat32/xfs/swap/luks 等）
        J->>K: CreateFileSystemOperation(*device, *partition, fsType) + 设 FS 卷标
        J->>G: acceptVerifiedState(disk)
        J-->>Q: JobResult::ok()
    end
```

---

## 3. 配置项与状态管理设计

### 3.1 `Config` 扩展
涉及文件：[Config.h](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/Config.h)、`Config.cpp`。

1. 新增枚举与属性：
   ```cpp
   enum class PartitionTool
   {
       Sfdisk,
       Parted
   };
   Q_ENUM( PartitionTool )
   static const NamedEnumTable< PartitionTool >& partitionToolNames(); // "sfdisk", "parted"
   ```
   - `Q_PROPERTY( PartitionTool partitionTool READ partitionTool WRITE setPartitionTool NOTIFY partitionToolChanged )`
   - `Q_PROPERTY( bool showPartitionToolSelector READ showPartitionToolSelector CONSTANT FINAL )`
   - 成员变量与默认值：
     - `PartitionTool m_partitionTool = PartitionTool::Sfdisk;`
     - `bool m_showPartitionToolSelector = true;`
2. 配置解析（`Config::setConfigurationMap()`）：
   - `partitionTool`：可选字符串，接受 `"sfdisk"` / `"parted"`（大小写不敏感）；缺省或非法值回退为 `PartitionTool::Sfdisk` 并记录 `cWarning()`。
   - `showPartitionToolSelector`：可选布尔，默认 `true`。
   - 同步写入 `GlobalStorage`：初始加载和每次 `setPartitionTool()` 变更时更新 `gs->insert( "partitionTool", ... )`，确保作业执行期与确认页随时读取最新值。
3. 发行版配置（[partition.conf](file:///home/jing/tms/tms-calamares-config/tms-calamares-config/etc/calamares/modules/partition.conf)）：
   ```yaml
   # Partitioning backend tool for table write jobs: "sfdisk" (default) or "parted"
   partitionTool: sfdisk
   showPartitionToolSelector: true
   ```

### 3.2 `GlobalStorage` 键约定
- 键名：`partitionTool`
- 取值：`"sfdisk"`（默认）或 `"parted"`
- 读取 helper：在新增的 `core/PartitionTool.h` 中提供统一函数 `PartitionTool::currentTool()`，当 `JobQueue` 或 `GlobalStorage` 尚未初始化（如独立单元测试）时，支持显式覆写或默认返回 `Sfdisk`。

---

## 4. 安装界面交互与边界约束设计

### 4.1 自动分区页（`ChoicePage`）
涉及文件：[ChoicePage.ui](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/gui/ChoicePage.ui)、[ChoicePage.h](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/gui/ChoicePage.h)、`ChoicePage.cpp`。

1. **控件位置与样式**：
   - 在 `m_drivesLayout` 右侧（或 `m_hybridBootloaderCheckBox` 同行右侧）新增水平子组：
     - `QLabel* m_partitionToolLabel`（文案：`分区工具：` / `Partition tool:`）
     - `QComboBox* m_partitionToolCombo`：
       - 项 0：`sfdisk（默认）`（`userData = Config::PartitionTool::Sfdisk`）
       - 项 1：`parted（兼容模式）`（`userData = Config::PartitionTool::Parted`）
   - 若 `m_config->showPartitionToolSelector()` 为 `false`，隐藏该标签与下拉框。
   - Tooltip 说明：“默认使用 sfdisk；若特定磁盘/阵列卡上 sfdisk 分区失败，可切换为 parted。parted 模式不支持并存安装和调整已有分区大小。”
2. **信号与状态联动（零模型重置）**：
   - `m_partitionToolCombo` 变更 → 调用 `m_config->setPartitionTool(...)`。
   - 监听 `Config::partitionToolChanged` → 同步更新下拉框当前项、更新 `m_alongsideButton` 可用性与提示文案、调用 `updateNextEnabled()`。
   - **严禁调用 `m_core->revert()` 或重建 `DeviceModel`/`PartitionModel`**，确保切换工具不会触发设备重扫或模型生命周期崩溃。
3. **Alongside（并存安装）边界处理**：
   - 当 `partitionTool == Parted`：
     - `m_alongsideButton` 设为不可选（`setEnabled(false)`），副标题追加明确提示：“当前已选择 parted 分区工具，不支持并存安装；如需缩小现有分区请先切回 sfdisk。”
     - 若用户原本已选中 `Alongside` 再切换为 `Parted`：自动取消 `Alongside` 选中（若 `Erase` 可用则回退或置 `NoChoice`），并在 `m_messageLabel` 提示，同时在 `calculateNextEnabled()` 中明确拦截 `installChoice == Alongside && partitionTool == Parted`。

### 4.2 手动分区页（`PartitionPage` 与 `EditExistingPartitionDialog`）
涉及文件：[PartitionPage.ui](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/gui/PartitionPage.ui)、`PartitionPage.h`、[PartitionPage.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/gui/PartitionPage.cpp)、[EditExistingPartitionDialog.h](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/gui/EditExistingPartitionDialog.h)、`EditExistingPartitionDialog.cpp`。

1. **顶部工具栏同步切换**：
   - 注意当前 [PartitionPage.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/gui/PartitionPage.cpp#L61) 构造函数接收的是 `const Config& config`，需改为 `Config* config`（由 [PartitionViewStep.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/PartitionViewStep.cpp#L379) 传入 `m_config`），以便在手动页修改 `Config::setPartitionTool()` 并与 `ChoicePage` 双向同步。
   - 在顶部 `horizontalLayout_2`（`deviceComboBox` 右侧、`revertButton` 左侧）放置同款 `分区工具` 标签与下拉框。
2. **Resize 拦截（双保险：对话框层 + 页面离开/队列检查层）**：
   - **第一道防线（对话框层）**：在 `EditExistingPartitionDialog` 中，若当前为 `Parted` 模式：
     - 禁用 `m_ui->partResizerWidget` 与 `m_ui->sizeSpinBox`（保持原始起止扇区只读），并在尺寸栏下方显示醒目提示标签：“当前分区工具为 parted，暂不支持调整已有分区大小；仍可沿用、格式化、修改挂载点或标志。如需调整大小请切回 sfdisk。”
     - 仍完全保留“保留内容 / 格式化”、挂载点、文件系统卷标、分区标志的编辑能力。
   - **第二道防线（切换工具时已有待执行 Resize 作业）**：
     - 若用户先在 `sfdisk` 模式下对某已有分区规划了 `ResizePartitionJob`，随后又把顶部下拉框切到 `parted`：
     - 在 `PartitionCoreModule` 新增 `bool hasPendingResizeJobs() const`；切到 `parted` 时立即弹窗提示：“当前计划中包含调整已有分区大小的操作，parted 模式暂不支持。请点击‘撤销所有更改’或切回 sfdisk。”
     - 同时在 `PartitionViewStep::isNextEnabled()` / `PartitionViewStep::onLeave()` 校验：若 `partitionTool == Parted && m_core->hasPendingResizeJobs()`，阻断进入下一步并给出同一明确提示。
   - **第三道防线（作业执行期）**：见第 6.5 节 `ResizePartitionJob::exec()` 硬拒绝。

### 4.3 摘要确认页（`PartitionViewStep::createSummaryWidget()`）
- 在 [PartitionViewStep.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/PartitionViewStep.cpp#L260) 的摘要表单顶部新增一行：`分区工具：sfdisk（默认）` 或 `分区工具：parted（兼容模式）`，并随作业描述一同记录到 `session.log`。

### 4.4 中文翻译
- 同步更新 `calamares/lang/calamares_zh_CN.ts`（并执行 `xmllint --noout` 校验 XML 合法性）。

---

## 5. 新增核心模块 `PartedBackend` 详细规格

新增文件：
- `calamares/src/modules/partition/core/PartedBackend.h`
- `calamares/src/modules/partition/core/PartedBackend.cpp`

### 5.1 统一命令执行规范（强制约束）
1. **环境变量强制 `LC_ALL=C` / `LANG=C`**：
   - 本机实测 `parted 3.6` 在 `zh_CN.UTF-8` 下会把 `-m` 机器输出里的标志翻译为中文（如 `1:2048s:65535s:63488s::ESP:启动, esp;`）。
   - 所有 `parted`、`blkid`、`lsblk`、`udevadm` 调用必须通过 `QProcess` 显式注入 `LC_ALL=C`、`LANG=C`、`LANGUAGE=C`（不可依赖全局环境），并记录脱敏后的完整命令、退出码与合并输出到 `cDebug()` / `cWarning()`。
2. **单位与对齐强制精确扇区**：
   - 凡涉及起止扇区的写操作，一律传 `--script --align none <device> unit s ... <firstSector>s <lastSector>s`。
   - **原因**：对于 `AL14SEB030N` 这类 `optimal_io_size = 16776704` B 的磁盘，如果使用 `--align optimal`，`parted` 会擅自把扇区边界重对齐到非预期的 16 MiB 倍数，导致与 KPMCore 预览起止扇区不一致，触发 `StorageExecutionGuard::verifyPartition()` 拒绝写入。Calamares/KPMCore 在预览阶段已经按 1 MiB 边界计算过精确 `firstSector` / `lastSector`，关闭 `parted` 二次对齐可确保 100% 精确落盘。
3. **超时设置**：
   - 分区表写命令（`mklabel` / `mkpart` / `rm` / `set` / `name` / `type`）：30 秒。
   - `udevadm settle --timeout=10`：12 秒。
   - `parted -s -m <dev> unit s print` 只读查询：15 秒。

### 5.2 核心数据结构与接口

```cpp
namespace PartedBackend
{
struct MachinePartition
{
    int number = -1;
    qint64 firstSector = -1;
    qint64 lastSector = -1;
    qint64 lengthSectors = -1;
    QString fsType;
    QString name;       // GPT PARTLABEL
    QStringList flags;  // 已按 LC_ALL=C 解析的小写标志名
};

struct MachineTable
{
    QString deviceNode;
    qint64 totalSectors = -1;
    qint64 logicalSectorSize = -1;
    qint64 physicalSectorSize = -1;
    QString labelType;  // "gpt", "msdos", "unknown", ...
    QList< MachinePartition > partitions;
};

// 纯解析函数（便于独立单元测试）
bool parseMachineOutput( const QByteArray& output, MachineTable& table, QString* reason = nullptr );
bool toSfdiskStyleTableJson( const MachineTable& table, QJsonObject& json, QString* reason = nullptr );

// 映射函数（便于独立单元测试）
QString partedFsHint( FileSystem::Type type );
QStringList mapFlagsToParted( PartitionTable::TableType tableType,
                              PartitionTable::Flags flags,
                              QStringList* unsupportedFlags = nullptr );
QString partitionDevicePath( const QString& diskNode, int number );

// 设备操作（包含前置/后置 StorageExecutionGuard 完整闭环）
Calamares::JobResult createPartitionTable( Device* device, PartitionTable::TableType type );
Calamares::JobResult createPartition( Device* device, Partition* partition );
Calamares::JobResult setPartitionFlags( Device* device, Partition* partition, PartitionTable::Flags flags );
Calamares::JobResult deletePartition( Device* device, Partition* partition );
bool readMachineTable( const QString& diskNode, MachineTable& table, QString* reason = nullptr );
}
```

### 5.3 `parted` 参数映射规则明细

#### A. 分区表类型（`mklabel`）
| KPMCore `PartitionTable::TableType` | `parted mklabel` 参数 | `verifyEmptyTable` 期望类型 |
| --- | --- | --- |
| `PartitionTable::gpt` | `gpt` | `"gpt"` |
| `PartitionTable::msdos` | `msdos` | `"dos"` |
| 其他类型 | 返回错误（不支持） | — |

#### B. `mkpart` 语法差异（GPT vs MSDOS）
- **GPT**：
  - `parted --script --align none <dev> unit s mkpart <partName> [<fsHint>] <first>s <last>s`
  - **关键细节**：GPT 语法中 `mkpart` 的第一个位置参数是 `PARTLABEL`（分区名）。如果 `m_partition->label()` 为空，须传 `""`（空参数，在 `QStringList` 中为 `QStringLiteral("")`，`QProcess` 按 `argv` 直接传递空字符串，不经 shell 拆分），防止把 `<fsHint>` 或 `<first>s` 误解析为分区名！若 `m_partition->label()` 非空且含冒号/空格，为稳妥可在 `mkpart` 先传 `""`，建完分区后再调用 `parted -s <dev> name <num> <label>` 设置。
- **MSDOS**：
  - 按 `m_partition->roles()` 确定 `part-type`：
    - `PartitionRole::Primary` → `primary`
    - `PartitionRole::Extended` → `extended`（不传 `<fsHint>`）
    - `PartitionRole::Logical` → `logical`
  - 命令：`parted --script --align none <dev> unit s mkpart <primary|extended|logical> [<fsHint>] <first>s <last>s`

#### C. `<fsHint>` 文件系统提示映射（仅影响分区表类型码，实际格式化仍由 `mkfs.*` 完成）
| KPMCore `FileSystem::Type` | `parted` `<fsHint>` | 说明 |
| --- | --- | --- |
| `Ext2` / `Ext3` / `Ext4` | `ext2` / `ext3` / `ext4` | Linux filesystem |
| `Xfs` / `Btrfs` / `F2fs` / `Jfs` / `ReiserFS` / `Nilfs2` / `Udf` | 对应名（`xfs`/`btrfs`/`ext4` 兜底） | `parted 3.6` 支持 `xfs`/`btrfs`/`ext4` |
| `Fat16` / `Fat32` | `fat16` / `fat32` | ESP 随后由 `SetPartFlagsJob` 设 `esp on` |
| `Ntfs` | `ntfs` | — |
| `LinuxSwap` | `linux-swap` | GPT/MSDOS 均自动设置 swap 类型码 |
| `Luks` / `Luks2` / `Lvm2_PV` / `LinuxRaidMember` / `Zfs` / `Unformatted` / `Extended` | **省略**（不传 `<fsHint>`） | 避免 `parted` 写入错误 FS 类型码；需要时通过 `set`/`type` 设定 |

#### D. `PartitionTable::Flags` 映射表（严格对照 `kpmcore/core/partitiontable.h`）
| KPMCore `PartitionTable::Flag` | GPT `parted` flag | MSDOS `parted` flag | 备注 |
| --- | --- | --- | --- |
| `Flag::Boot` | `esp` | `boot` | **重要**：GPT 下 `parted` 中 `boot` 与 `esp` 同义，统一映射到 `esp`，避免清除旧标志时把 `boot` 关掉连带清掉 `esp` |
| `Flag::BiosGrub` | `bios_grub` | 不支持（报错） | 混合引导 / BIOS+GPT 必须 |
| `Flag::Swap` | `swap` | 不适用（由 `linux-swap` 决定） | — |
| `Flag::Lvm` | `lvm` | `lvm` | — |
| `Flag::Raid` | `raid` | `raid` | — |
| `Flag::Hidden` | `hidden` | `hidden` | — |
| `Flag::LegacyBoot` | `legacy_boot` | 不支持（报错） | — |
| `Flag::MsftData` | `msftdata` | 不支持（忽略/报错） | — |
| `Flag::MsftReserved` | `msftres` | 不支持（报错） | — |
| `Flag::Diag` | `diag` | `diag` | — |
| `Flag::Lba` | 不适用 | `lba` | — |
| `Flag::Prep` / `Flag::Palo` / `Flag::Irst` / `Flag::HpService` / `Flag::AppleTvRecovery` | `prep` / `palo` / `irst` / `hp-service` / `atvrecv` | 仅对应支持项 | 不支持时明确返回错误 |

#### E. GPT Type GUID / MSDOS Type ID（`parted 3.6` 原生 `type` 命令）
- 当 `m_partition->type()` 非空时（例如 `partition.conf` 显式配置了 GPT Type GUID 或 MSDOS 16 进制类型码）：
  - 执行 `parted --script <dev> type <num> <m_partition->type()>`。
  - 若 `m_partition->attributes()` 非零（GPT 64 位属性位，如只读/隐藏位），检测系统中是否可用 `sgdisk`：可用则通过 `sgdisk --attributes=...` 设置；不可用则返回明确错误而非静默跳过。

---

## 6. 五大分区作业分流流程与细节

### 6.1 `CreatePartitionTableJob::exec()`
文件：[CreatePartitionTableJob.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/jobs/CreatePartitionTableJob.cpp)

- **公共前置不变**：保留全部 RAID 成员保护、`PartitionTablePolicy::decide()` 固件/容量策略、可用扇区边界检查。
- **分流**：
  - `Sfdisk`：保持现有 `KPMHelpers::execute( CreatePartitionTableOperation(...) )`。
  - `Parted`：调用 `PartedBackend::createPartitionTable( m_device, m_type )`：
    1. `captureExecutionIdentity(m_device)` → 校验几何合法。
    2. `validateWholeDiskErase(disk)`（允许覆盖损坏/不匹配 PMBR，同时强制 Live 介质与稳定身份保护）。
    3. 收集 `/sys/class/block/<disk>/*/partition` 全部现有分区节点，调用 `verifyUnused({disk, existingParts...})`。
    4. 执行 `wipefs --all <disk>`（清除旧表残留签名，与 RAID1 路径一致）→ `parted --script <disk> mklabel <gpt|msdos>`。
    5. `Calamares::Partition::sync()` → `probeBlockState()` + `matchesExecutionIdentity()`。
    6. `verifyEmptyTable(disk, gpt|dos)`（内含 `blockdev --rereadpt` + `udevadm settle` + 最多 5 秒等待旧内核分区节点消失）。
    7. `acceptVerifiedState(disk)` 更新安全基线。

### 6.2 `CreatePartitionJob::exec()`
文件：[CreatePartitionJob.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/jobs/CreatePartitionJob.cpp)

- **分流**：
  - `Sfdisk`：保持现有逻辑（ZFS 走 `createZfs()`，其余走 `KPMHelpers::execute( VerifiedNewOperation(...) )`）。
  - `Parted`：调用 `PartedBackend::createPartition( m_device, m_partition )`（同时覆盖普通分区、LUKS 加密分区、ESP、BIOS Boot、5120 MiB 恢复分区、Swap、Extended/Logical 以及 ZFS）：
    1. **前置守卫**：`captureExecutionIdentity()`、`validatePlannedDevice()`（若为 `md:` 设备校验 `validateRaidState()`）、`verifyUnused({disk})`。
    2. **记录创建前快照**（可选，用于断言恰好新增 1 个分区）并执行 `parted --script --align none <disk> unit s mkpart ... <first>s <last>s`。
    3. **识别新分区编号与路径**：
       - 调用 `Calamares::Partition::sync()` + `udevadm settle --timeout=10`。
       - 调用 `PartedBackend::readMachineTable(disk)`，按 `firstSector == m_partition->firstSector() && lengthSectors == m_partition->length()` 精确匹配新分区号 `num`（不允许仅猜 `max+1`，防止空洞编号错位）。
       - 计算设备节点 `partPath = partitionDevicePath(disk, num)`（数字结尾如 `nvme0n1` / `loop0` / `mmcblk0` / `md127` 拼 `p<num>`，否则拼 `<num>`）。
       - 等待节点出现（轮询最多 5 秒，每次 100ms，与项目其他等待策略一致），确认 `QFileInfo::exists(partPath)`。
    4. **设置 GPT 元数据（如有）**：
       - `GPT` 且 `!m_partition->label().isEmpty()` → `parted -s <disk> name <num> <label>`。
       - `!m_partition->type().isEmpty()` → `parted -s <disk> type <num> <type>`。
       - GPT 下通过 `blkid -p -o value -s PART_ENTRY_UUID <partPath>`（失败回退 `lsblk -no PARTUUID <partPath>`）读取内核/磁盘真实 `PARTUUID` 并调用 `m_partition->setUUID(partUuid)`。
       - 同步回填内存模型：`m_partition->setNumber(num)`、`m_partition->setPartitionPath(partPath)`、`m_partition->setState(Partition::State::None)`（使后续 `SetPartFlagsJob` 和 `FillGlobalStorageJob` 读取到正确路径与编号）。
    5. **格式化前安全核验（等价于 `VerifiedNewOperation` 中的 `VerifyCreatedPartitionJob`）**：
       - `probeBlockState()` + `matchesExecutionIdentity()`。
       - `verifyPartition(disk, partPath, firstSector, length, m_partition->type())`。
       - `verifyUnused({partPath})`。
    6. **文件系统格式化与卷标（复用 KPMCore，不重复造轮子）**：
       - 若 `fsType == Unformatted || fsType == Unknown || fsType == Extended || fsType == Zfs`：跳过格式化，直接执行 `acceptVerifiedState(disk)` 并返回 `ok()`。
       - 否则：先调用 `acceptVerifiedState(disk)` 接纳新分区表基线，再通过 `KPMHelpers::execute( CreateFileSystemOperation(*m_device, *m_partition, fsType), ..., m_device, m_partition )` 执行格式化（自动覆盖 `ext4`/`xfs`/`fat32`/`linuxswap`/`luks`/`luks2`、文件系统 features 如 `bigtime` 等）。
       - 若 `m_partition->fileSystem().label()` 非空且 `CreateFileSystemOperation` 未写入，再调用 `SetFileSystemLabelOperation`（注意 LUKS 加密分区在 `CreateFileSystemOperation` 打开映射后标签设置在内部文件系统上，复用 KPMCore 现有逻辑即可）。

> [!IMPORTANT]
> **为何必须在 `CreateFileSystemOperation` 之前调用 `acceptVerifiedState(disk)`？**
> 因为 `KPMHelpers::execute( CreateFileSystemOperation(...) )` 内部会先调 `StorageExecutionGuard::validatePlannedDevice(disk)` 比对当前盘表与缓存快照 `snapshots[disk].table`；如果不在 `parted mkpart` 校验通过后更新基线，后续格式化会因“分区表与扫描基线不一致”被安全守卫拦截。

### 6.3 `SetPartFlagsJob::exec()`
文件：[SetPartitionFlagsJob.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/jobs/SetPartitionFlagsJob.cpp)

- `Sfdisk`：保持 `KPMHelpers::execute( SetPartFlagsOperation(...) )`。
- `Parted`：调用 `PartedBackend::setPartitionFlags( m_device, partition(), m_flags )`：
  1. 前置守卫：`captureExecutionIdentity()`、`validatePlannedDevice()`、`verifyPartition(disk, partPath, first, len, QString())`、`verifyUnused({disk, partPath}, allowedHolders)`（沿用 [KPMHelpers.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/core/KPMHelpers.cpp#L401-L411) 对已打开 LUKS mapper 的 `allowedHolders` 放行逻辑！）。
  2. 通过 `readMachineTable(disk)` 读取当前分区已有 flags。
  3. 计算目标 `parted` flags 集合（`mapFlagsToParted(tableType, m_flags)`；若存在不支持标志则报错）。
  4. **差异化更新**：
     - 对 `target - current` 逐一执行 `parted -s <disk> set <num> <flag> on`。
     - 对 `current - target` 中属于可控标志集且不与 `target` 同义（尤其 GPT 下若目标含 `esp`，绝不对 `boot` 执行 `off`）的标志，逐一执行 `parted -s <disk> set <num> <flag> off`。
  5. `Calamares::Partition::sync()` + `probeBlockState()` + `matchesExecutionIdentity()` + `verifyPartition()` + `acceptVerifiedState(disk)`。
  6. 更新内存状态 `partition()->setFlags(m_flags)`。

### 6.4 `DeletePartitionJob::exec()`
文件：[DeletePartitionJob.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/jobs/DeletePartitionJob.cpp)

- `Sfdisk`：保持现有逻辑（ZFS 走 `removePartition()`，其余走 `KPMHelpers::execute( DeleteOperation(...) )`）。
- `Parted`：调用 `PartedBackend::deletePartition( m_device, m_partition )`（同时覆盖普通与 ZFS 分区）：
  1. 前置守卫：`captureExecutionIdentity()`、`validatePlannedDevice()`、`verifyUnused({disk, partPath})`。
  2. 通过 `readMachineTable(disk)` 按 `firstSector` & `length` 复核当前分区号 `num`（防止删错相邻逻辑分区编号）。
  3. 执行 `parted --script <disk> rm <num>`。
  4. `Calamares::Partition::sync()` + `udevadm settle --timeout=10`。
  5. 后置守卫：`probeBlockState()`、`matchesExecutionIdentity()`、`verifyRemovedRange(disk, firstSector, length)`、`acceptVerifiedState(disk)`。

### 6.5 `ResizePartitionJob::exec()`
文件：[ResizePartitionJob.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/jobs/ResizePartitionJob.cpp)

- `Sfdisk`：保持现有 `KPMHelpers::execute( ResizeOperation(...) )`。
- `Parted`：直接返回 `Calamares::JobResult::error(...)`（第三道兜底防线），提示“parted 模式不支持调整已有分区大小，请切换分区工具为 sfdisk 后重试。”

---

## 7. 安全校验层（`StorageExecutionGuard` & `bootloader`）衔接设计

### 7.1 `StorageExecutionGuard::readState()` 只读解析兜底
文件：[StorageExecutionGuard.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/core/StorageExecutionGuard.cpp#L63-L94)

目前 `readState()` 调用 `sfdisk --json <node>` 获取分区表结构，并把结果存入 `state.table`（JSON 对象，字段包含 `label`、`partitions[].node`、`partitions[].start`、`partitions[].size`、`partitions[].type`）。

虽然现场 `AL14SEB030N` 上 `sfdisk --json` 未崩，但为避免其他异常磁盘连只读也发生 SIGSEGV，设计如下兜底策略：
1. **默认模式（`sfdisk`）**：优先调用 `sfdisk --json <node>`；仅当 `sfdisk` **异常终止或返回非零**，且 `wipefs --json --no-act` 证明磁盘存在分区表签名时，尝试用 `PartedBackend::readMachineTable(node)` + `toSfdiskStyleTableJson()` 作为只读回退解析，并打印 `cWarning()` 记录降级原因。
2. **`parted` 模式**：可选择直接优先 `sfdisk --json`（保留 `type` GUID 完整性，因为 `parted -m` 不直接输出 Type GUID），失败时回退 `parted -m` + `lsblk --json --bytes --output PATH,START,SIZE,PARTTYPE` 补齐 `type` 字段。
3. **格式归一化**：`toSfdiskStyleTableJson()` 产出与 `sfdisk --json` 一致的 `label`（`"gpt"` / `"dos"`）和 `partitions[]`（`node`、`start`、`size`、`type`），使 `verifyEmptyTable()`、`verifyRemovedRange()`、`verifyPartition()` 和 `validatePlannedDevice()` 的全部下游逻辑无需重写。

> [!NOTE]
> **关于快照比较一致性**：`validatePlannedDevice()` 会将实时读取的 `actual.table` 与 `snapshots[node].table` 做深度相等比较。因此同一个设备在扫描阶段和执行阶段的只读解析来源应保持一致——**默认先试 `sfdisk --json`，只有当 `sfdisk --json` 失败时才走 `parted -m + lsblk` 回退**，可保证既不破坏正常磁盘的严格 JSON 比对，又在 `sfdisk` 异常崩溃时依然可用。

### 7.2 `bootloader/main.py` 核验衔接
文件：[bootloader/main.py](file:///home/jing/tms/tms-calamares/calamares/src/modules/bootloader/main.py#L433)
- 仅在 RAID1 引导计划校验处调用了 `sfdisk --json <disk>`（单盘安装不走此行）。
- 双盘 RAID1 原本就在 [PartitionCoreModule.cpp](file:///home/jing/tms/tms-calamares/calamares/src/modules/partition/core/PartitionCoreModule.cpp#L1662) 中用 `parted` 分区，与本次方案天然一致；如后续遇到 RAID1 盘上 `sfdisk --json` 也崩溃，可按同样模式在 Python 侧补充回退（本次可保持最小改动，按需在测试阶段评估）。

---

## 8. 场景兼容性矩阵

| 装机场景 | `sfdisk`（默认） | `parted`（兼容模式） | 关键说明 |
| --- | :---: | :---: | --- |
| 单盘整盘自动擦除（UEFI / BIOS） | 支持 | **支持** | `CreatePartitionTableJob` + `CreatePartitionJob` + `SetPartFlagsJob` 走 `parted`，格式化复用 KPMCore |
| 混合引导（Hybrid GRUB: 8 MiB BIOS Boot + ESP + `/`） | 支持 | **支持** | `parted` 创建 GPT、`bios_grub on`、`esp on` |
| 5120 MiB Live 恢复分区（UEFI / BIOS / Hybrid） | 支持 | **支持** | 末尾 ext4 恢复分区由 `parted mkpart` + KPMCore 格式化，`FillGlobalStorageJob` 正常输出 `recovery: true` 与 `uuid` |
| 自动擦除 + Swap（`small`） | 支持 | **支持** | `mkpart ... linux-swap` + KPMCore `mkswap` |
| 自动擦除 + LUKS 加密 | 支持 | **支持** | `parted mkpart` 建分区后由 KPMCore `CreateFileSystemOperation` 创建并打开 LUKS，再设 flags（保留 `allowedHolders` 放行） |
| 双盘 RAID1 自动创建 | 支持 | **支持** | 原本已直接调用 `parted` 建表和分区，保持不变 |
| 单盘拆阵列 / 退化 IMSM 自动释放 | 支持 | **支持** | 前置拆阵列/清元数据不变，后续单盘擦除走当前所选引擎 |
| 手动分区：新建分区表（GPT / MSDOS） | 支持 | **支持** | 走 `PartedBackend::createPartitionTable()` |
| 手动分区：新建主 / 扩展 / 逻辑分区 | 支持 | **支持** | 走 `PartedBackend::createPartition()` |
| 手动分区：删除分区 | 支持 | **支持** | 走 `PartedBackend::deletePartition()` |
| 手动分区：沿用分区 / 格式化 / 改挂载点 / 改卷标 / 改标志 | 支持 | **支持** | 格式化/改卷标复用 KPMCore，改标志走 `PartedBackend::setPartitionFlags()` |
| LVM 创建/调整/停用/移除卷组 | 支持 | **支持** | 底层走 `lvm2` 工具，不受影响 |
| 手动分区：调整已有分区大小（Resize） | 支持 | **禁用并提示切回 `sfdisk`** | 对话框锁死尺寸控件 + 页面拦截 + `ResizePartitionJob` 兜底拒绝 |
| 并存安装（Alongside） | 支持 | **禁用并提示切回 `sfdisk`** | `ChoicePage` 禁用单选项 + `calculateNextEnabled()` 拦截 |

---

## 9. 风险点与防护对策

| 风险点 | 具体表现 | 防护对策 |
| --- | --- | --- |
| `parted` 中文输出导致解析失败 | `zh_CN.UTF-8` 下 `parted -m` 将 `boot` 输出为 `启动` | 所有外部进程强制注入 `LC_ALL=C`、`LANG=C`、`LANGUAGE=C` |
| 异常 `optimal_io_size` 导致扇区漂移 | `16776704` B 磁盘下 `--align optimal` 会移动起止扇区，导致 `verifyPartition` 失败 | `mkpart` 统一强制 `--align none unit s <first>s <last>s` |
| GPT `boot` 与 `esp` 标志互清 | 设 `esp on` 后又把 `boot` 设为 `off`，导致 EFI 类型码被清回 Microsoft Basic Data | GPT 下将 `Flag::Boot` 归一化到 `esp`，清除差集时显式排除同义别名 |
| `FillGlobalStorageJob` 读不到 `PARTUUID` 或节点名 | 造成 `/etc/fstab`、GRUB 或 `recovery.efi` 查不到分区 | `CreatePartitionJob` 的 `parted` 路径强制回填 `number`、`partitionPath` 与 `blkid/lsblk` 查得的 `PARTUUID` |
| `CreateFileSystemOperation` 被 `StorageExecutionGuard` 拒绝 | `mkpart` 改了磁盘表但未刷新内存基线 | `mkpart` 并通过 `verifyPartition` 后、调用 `CreateFileSystemOperation` 前先执行 `acceptVerifiedState(disk)` |
| 切换工具引发 UI 闪退/死锁 | 若切换工具时触发 `revert()` / 重扫模型，易触发历史模型生命周期问题 | 切换工具仅改 `Config` 枚举与 UI 可用态，**严禁重扫设备或重置模型** |
| 半写入状态静默重试导致数据破坏 | `sfdisk` 失败后自动切 `parted` 重跑可能覆盖不确定状态 | 严禁自动静默切换重试；报错终止并提示用户手动切 `parted` 后重跑 |

---

## 10. 受影响文件清单

### 10.1 主程序仓库（`/home/jing/tms/tms-calamares`）
- **新增**：
  - `calamares/src/modules/partition/core/PartedBackend.h`
  - `calamares/src/modules/partition/core/PartedBackend.cpp`
  - `calamares/src/modules/partition/tests/PartedBackendTests.cpp`（单元测试）
- **修改**：
  - `calamares/src/modules/partition/CMakeLists.txt`（加入 `core/PartedBackend.cpp`）
  - `calamares/src/modules/partition/tests/CMakeLists.txt`（注册 `partedbackendtest`）
  - `calamares/src/modules/partition/Config.h` / `Config.cpp`
  - `calamares/src/modules/partition/PartitionViewStep.cpp`（传入 `Config*` 给 `PartitionPage`、Resize 拦截、Summary 显示工具）
  - `calamares/src/modules/partition/core/PartitionCoreModule.h` / `PartitionCoreModule.cpp`（新增 `hasPendingResizeJobs()`）
  - `calamares/src/modules/partition/core/StorageExecutionGuard.cpp`（只读 `parted -m + lsblk` 回退兜底）
  - `calamares/src/modules/partition/gui/ChoicePage.ui` / `ChoicePage.h` / `ChoicePage.cpp`
  - `calamares/src/modules/partition/gui/PartitionPage.ui` / `PartitionPage.h` / `PartitionPage.cpp`
  - `calamares/src/modules/partition/gui/EditExistingPartitionDialog.h` / `EditExistingPartitionDialog.cpp`
  - `calamares/src/modules/partition/jobs/CreatePartitionTableJob.cpp`
  - `calamares/src/modules/partition/jobs/CreatePartitionJob.cpp`
  - `calamares/src/modules/partition/jobs/SetPartitionFlagsJob.cpp`
  - `calamares/src/modules/partition/jobs/DeletePartitionJob.cpp`
  - `calamares/src/modules/partition/jobs/ResizePartitionJob.cpp`
  - `calamares/lang/calamares_zh_CN.ts`（中文翻译）
  - `PKGBUILD`（按项目流程更新 `pkgrel` 及 `calamares.zip` 校验）

### 10.2 配置仓库（`/home/jing/tms/tms-calamares-config`）
- **修改**：
  - `tms-calamares-config/etc/calamares/modules/partition.conf`（显式声明 `partitionTool: sfdisk`、`showPartitionToolSelector: true`）
  - 如需版本联动约束，按既有约定同步更新 `PKGBUILD`

---

## 11. 分阶段实施与验证计划

### 阶段 1：配置与 `PartedBackend` 核心实现 + 单元测试
- 实现 `Config::PartitionTool`、`PartedBackend`（解析器、标志/FS 映射、4 个写操作）与 `StorageExecutionGuard` 只读兜底。
- 编写 `PartedBackendTests` 覆盖：`parted -m` 解析（GPT/MSDOS/空表/多分区）、标志映射与 GPT `boot/esp` 去重、设备路径拼接（`sdb` vs `nvme0n1` vs `md127`）、`Config` 配置解析。

### 阶段 2：作业分流与 UI 联动
- 接入 5 个分区作业分流与 `ResizePartitionJob` 兜底拒绝。
- 实现 `ChoicePage`、`PartitionPage`、`EditExistingPartitionDialog` 与 Summary 页控件、双向绑定、Alongside/Resize 拦截与中文翻译。

### 阶段 3：编译、自动化回归与模拟验证
1. `git diff --check` 与 `xmllint --noout calamares/lang/calamares_zh_CN.ts`。
2. 完整链接 `libcalamares_viewmodule_partition.so`。
3. 运行全套单元测试：
   - 新增 `partedbackendtest`
   - 既有 `partitionconfigtest`、`partitiontablepolicytest`、`storageexecutionguardtest`、`raidprobetest`、`test-storage-safety.py`
4. **实机等效验证（关键）**：
   - 在 QEMU UEFI 与 Legacy BIOS 环境中分别测试默认 `sfdisk` 与手动切换 `parted` 的完整安装流程（含混合引导 + 5120 MiB 恢复分区 + 重启进系统与恢复菜单）。
   - 在隔离测试环境模拟异常最佳 I/O 几何（如 `scsi_debug` 设置非 2 的幂 `opt_blks`，或直接在故障 `AL14SEB030N` 实机上），验证切到 `parted` 后整盘自动安装一次通过，且不再触发 `sfdisk` SIGSEGV。
5. 通过 `tools/prepare-source.py` 重新归档 `calamares.zip` 并按现有 `r2-root` 流程构建与自检安装包。
