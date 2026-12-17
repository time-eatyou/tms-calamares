# 项目维护记录

## 项目概况

- 基于 Calamares 的系统安装程序打包项目；主程序项目固定路径为 `/home/jing/tms/tms-calamares`，主要源码位于 `calamares/`。
- 发行版配置项目固定路径为 `/home/jing/tms/tms-calamares-config`。

## 已完成工作与优化

- 修正 LVM 清理时将 `/dev/dm-N` 错误传给 `lvchange` 的问题，改用实际 `/dev/mapper/<name>` 路径。
- 创建空分区表后，如旧内核分区节点尚未消失，会触发分区表重读、等待 udev，并最多等待 5 秒；超时信息包含具体残留节点。
- `os-prober` 超时时会终止整个探测进程组并等待回收，防止其子进程继续占用目标分区。
- 新增 `enableOsProber` 分区模块配置项（默认 `true`）；本发行版设为 `false`，避免安装前探测损坏的旧文件系统并占用目标分区。
- 切换存储设备时清除上一设备遗留的分区错误；软件 RAID 自动分区拒绝改为明确提示在阵列设备上直接配置文件系统。
- 完整、活动的 RAID1 可作为整体执行自动安装：直接在阵列设备上创建根文件系统，同时在提交前校验容量、阵列状态和 BIOS/UEFI 引导冗余条件。
- RAID 设备初始状态固定为“未选择”，不继承普通磁盘的默认 `erase`；交换分区和自动加密等不适用于当前阵列布局的选项会被禁用。
- 手动分区页新增“拆除 RAID 并使用此磁盘”独立入口；仅支持完整 RAID1，执行前需要警告确认并准确输入目标磁盘路径，停止阵列后还会重新核对成员身份再清除全部成员元数据。
- 自动分区页支持直接选择既有 RAID1 的成员盘：确认后停止阵列、清除全部成员元数据、重新扫描，并将所选成员盘作为普通单盘自动分区。
- 自动分区页新增双盘 RAID1 选择：必须恰好选择两块经稳定身份校验的物理盘并确认；软件会清盘、为每盘建立 GPT 引导分区与 RAID 成员分区、创建干净 RAID1，并自动生成根文件系统预览。UEFI 每盘预留独立 512 MiB ESP，BIOS 每盘预留 8 MiB BIOS Boot 分区。
- 已有 RAID1 不再从设备下拉框直接提供保留阵列安装；只有本次安装器按双盘选择新建的 RAID1 才进入阵列自动安装路径。普通单盘、手动分区及其他存储类型逻辑保持原样。
- 所有已探测阵列的成员所属物理盘都会保留在设备模型中；用户在自动分区下拉框选择成员盘时，界面明确显示该盘所属的实际 RAID 级别和阵列设备名，并要求确认。手动分区页也会将这些磁盘作为 RAID 成员保护，禁止未经拆阵列流程直接改分区。
- 修复 RAID 拆除前将 `mdadm` 冒号格式 UUID 与 sysfs 连字符格式 UUID 直接比较造成的误拒绝；校验统一比较规范化的 32 位十六进制 UUID，并将笼统的状态错误细分为 UUID、级别、元数据、降级、同步和阵列状态错误。
- 成员盘确认改为纯计划操作：分区界面只保存阵列路径、UUID、成员稳定身份和目标磁盘，并在内存模型中生成自动分区预览；停止阵列和清除元数据由正式安装队列中的前置作业执行。安装前切换到普通磁盘会清除待执行计划。
- 修复成员盘确认后自动分区仍将其判定为未授权 RAID 成员、导致“下一步”不可用的问题；待解除磁盘使用独立且稳定的计划标记贯穿自动分区预览。
- 双盘 RAID1 创建改为完全延迟执行：分区界面只校验并保存两块磁盘的稳定身份、目标文件系统及 BIOS/UEFI 引导布局；清除旧阵列、分区、创建 RAID1、格式化根文件系统和生成冗余引导计划全部在正式安装队列中执行，避免界面刷新已失效设备模型导致闪退。
- 修复成员盘或双盘 RAID1 确认时，完整重置删除分区预览仍在引用的 `PartitionModel`、随后信号访问悬空选择模型导致闪退的问题；确认前清理旧预览改为逐盘原位恢复，保持界面模型对象有效。
- 修复延迟创建 RAID1 后仍将安装前旧分区表缓存写入引导确认计划的问题；RAID 创建作业现在先重新核验物理盘身份并接纳已写入的新分区表基线，再由引导阶段逐盘复核，保留对安装期间外部变化的阻断。
- RAID 引导目标稳定路径支持与分区模块一致的虚拟机身份规则：优先使用 WWN/序列号类 by-id；VMware/QEMU 等虚拟盘缺少 by-id 时，仅在有效虚拟机 UUID、唯一控制器槽位和实时身份三者一致时使用对应 by-path，物理机或身份不完整环境仍拒绝。
- 修复 BIOS RAID1 安装后停在 `Booting... GRUB _`：对已确认的 RAID 引导计划，在每个 BIOS 目标盘执行 `grub-install` 时显式嵌入 `part_gpt`、`mdraid09` 和 `mdraid1x`，确保 GRUB 核心阶段能够读取 GPT 与 mdadm RAID1；普通单盘安装仍使用发行版默认模块集。
- 整盘“擦除磁盘”现在允许覆盖扫描时已损坏、残留或无法解析的旧分区表（包括容量不匹配的 PMBR）；执行前仍强制复核稳定磁盘身份、容量、设备号及 Live 启动介质保护，建立新分区表后恢复严格分区表基线。`sfdisk --json` 前置诊断文字也会与 JSON 分离解析，普通保留/调整分区操作继续使用严格基线校验。
- 修复 Intel ISW/IMSM 阵列叠加 LVM 时的分区页闪退：容量无效的 md 容器在二次扫描前剔除，LVM 卷组通过运行时类型和目录设备节点兜底排除；同时移除 `BootLoaderModel` 与 `QStandardItemModel::clear()` 冲突的嵌套模型重置。
- 自动擦除单盘退化 IMSM RAID1 时，界面仅保存延迟计划；正式安装按“卸载/停 swap/停用 LVM → 停外部 RAID1 卷 → 停 IMSM 容器 → 复核成员盘身份与空闲状态 → 仅清除所选盘 IMSM 元数据”执行。只接受唯一可见成员、`[2/1]` 退化 RAID1 和单一 inactive IMSM 容器的精确拓扑，其他 IMSM 布局继续拒绝。
- 修复自动分区页选择磁盘后界面锁死：`BootLoaderModel` 更新时会同步触发下拉框读取模型，模型锁改为允许同线程重入，避免 `clear()` 持锁期间回调 `data()` 再次加锁形成自锁。
- 主机名继续使用启动安装器时生成的 `gg-` 加 16 位随机字符，但发行版配置将其锁定为只读；C++ 与 QML 用户页面均不可修改，配置层也拒绝覆盖已生成的随机值。
- 普通 BIOS 自动分区不再显示独立引导目标下拉框；系统盘切换、自动方案应用和离开页面时都会把引导安装目标同步为所选系统盘。既有 RAID1 的专用多盘或显式引导计划保持原逻辑。
- 实现作业层双分区执行引擎（默认 `sfdisk`，界面可手动切换 `parted` 兼容模式）：新增 `core/PartitionTool.h` 与 `core/PartedBackend.{h,cpp}`，强制 `LC_ALL=C`/`LANG=C`/`LANGUAGE=C` 与 `--align none unit s`，接入 `CreatePartitionTableJob`、`CreatePartitionJob`、`SetPartFlagsJob`、`DeletePartitionJob` 分流及 `ResizePartitionJob` 兜底拒绝；格式化直接复用原 `FileSystem` 对象以保留 LUKS 口令、内层文件系统及 `features`；`StorageExecutionGuard::readState()` 在 `sfdisk --json` 失败且 `wipefs` 证实存在分区表签名时提供只读 `parted -m + lsblk` 回退；`ChoicePage`、`PartitionPage`、`EditExistingPartitionDialog` 与 `PartitionViewStep` 摘要页实现双向工具切换、Alongside/Resize 拦截与中文翻译。

## 注意事项

- `src/calamares/` 是当前本地构建所用的解包源码；受版本控制的正式源码位于 `calamares/`。
- 保留工作区内与本次修复无关的既有修改。

## 项目约定

- 修改正式源码后，打包前通过 `tools/prepare-source.py` 重新生成 `calamares.zip`。

## 下载与缓存记录

- 已重新生成 `calamares.zip`，SHA-256：`9ad800fe4392725e6477c14bfe9a4ffa98b3643c4e3d9abce29c06a9e64c2a57`。
- 测试包 `calamares-3.4.2-21-x86_64.pkg.tar.zst`，SHA-256：`37b414bf214bdaf6f18bf70bde48ffe764f94e69f0e41fd94a76cf95b1c8e2fa`。
- 整盘成员 RAID 修复包 `calamares-3.4.2-23-x86_64.pkg.tar.zst`，SHA-256：`6d71919607b2601e4b7c80ff0df7116fd321721314f41b61166d8a548326ecf8`。
- 整盘成员执行校验修复包 `calamares-3.4.2-24-x86_64.pkg.tar.zst`，SHA-256：`455636506be9ca736f7b5289bfe0c85eeceb01325cadf0e06739872cfcc5ea31`。
- 双盘自动创建 RAID1 包 `calamares-3.4.2-25-x86_64.pkg.tar.zst`，SHA-256：`8db5a8f713ad03755fe360fd1a9785e1e03ea9314f80915418e89208dd124aa7`。
- RAID1 成员盘可见性修复包 `calamares-3.4.2-26-x86_64.pkg.tar.zst`，SHA-256：`12efaebc1572b24aae1e114de0fb4e7981aa1d5f2b1f979ed9f4d0ab1b2ef9ac`。
- 全部 RAID 成员盘显示与归属提示包 `calamares-3.4.2-27-x86_64.pkg.tar.zst`，SHA-256：`8b3219d749ccb0e336e960e5f7eda63723c49e0557ad28bc1b3376e7000e8634`。
- RAID UUID 格式兼容修复包 `calamares-3.4.2-28-x86_64.pkg.tar.zst`，SHA-256：`840720b4eabf924fea3326d53739bce36ef202327525b25bcae968e4963e4061`。
- RAID 成员盘延迟执行包 `calamares-3.4.2-29-x86_64.pkg.tar.zst`，SHA-256：`e65d66de33e9e32d144e8ad896c9b16edc2207f329384a2dce7e0c67da06503c`。
- RAID 预选择延迟执行修复包 `calamares-3.4.2-30-x86_64.pkg.tar.zst`，SHA-256：`465cd72b81ff10f5eb721f678dfec30e80b6c2f1dd64cdfee1cfc05f6c06b4e1`。
- RAID 确认界面模型生命周期修复包 `calamares-3.4.2-31-x86_64.pkg.tar.zst`，SHA-256：`3081782dbc2bfb0e83c98384dcecc1d36df79b84cd4030a5be8082b03455ad6f`。
- RAID 创建后引导分区表基线修复包 `calamares-3.4.2-32-x86_64.pkg.tar.zst`，SHA-256：`93627d3fe675451dcee6367743795276fab3868c9d02f1b737851decc29a1031`。
- VMware RAID 引导稳定槽位路径修复包 `calamares-3.4.2-33-x86_64.pkg.tar.zst`，SHA-256：`76a21a3aa850e2351a2fc2d3fca4ef87dbb6669438e0986712957f4cb7f56ad0`。
- BIOS RAID GRUB 模块修复包 `calamares-3.4.2-34-x86_64.pkg.tar.zst`，SHA-256：`cfdc6df401ea4bdc47a8ce3e42c2f44b8987e518a71bdb2b6bf74a4153a5b8a9`。
- 整盘擦除损坏分区表修复包 `calamares-3.4.2-35-x86_64.pkg.tar.zst`，SHA-256：`75ed51d435f2a1ab60d63a920305528a8a6ba9ea3e10b26f7147d9226c5064e5`。
- ISW/IMSM 无效设备闪退修复包 `calamares-3.4.2-36-x86_64.pkg.tar.zst`，SHA-256：`5c0e617b2a01dd11bbad1dc6f9dfae64f4bd2841e2864dd91e686c993ec8e48e`。
- IMSM 单盘自动释放包 `calamares-3.4.2-37-x86_64.pkg.tar.zst`，SHA-256：`d5ee51a7aa130a4b1e177ff56b3239f221a170a65e62b35ccbc72d7c5b35ef40`。
- 磁盘选择界面自锁修复包 `calamares-3.4.2-38-x86_64.pkg.tar.zst`，SHA-256：`b3698aa34675c8fc51d042ce0b4508e42c3e0f298c6dbc67a2d4c7266c11b694`。
- 随机主机名锁定与 BIOS 引导盘自动跟随包 `calamares-3.4.2-39-x86_64.pkg.tar.zst`，SHA-256：`18354324effd44232bef6feae7cbc3b19e6db31aa5bac765e148f1ed4b571e8c`。
- 当前 `calamares.zip` SHA-256：`263fbc04d34c147f039c1cbce0fa9d627bdcefaf5f302798870fbd5dd1fa8d51`。
- 双分区执行引擎（`sfdisk` / `parted`）测试包 `calamares-3.4.2-48-x86_64.pkg.tar.zst`，SHA-256：`7c4d05be26d537e61dc8001b3e0fee0e9cee30d0f886d943c7e2ed70082a0132`（调试包 `calamares-debug-3.4.2-48-x86_64.pkg.tar.zst`，SHA-256：`021ec758fe3ff2e8a8a88b056bff66981ca91f752a324a9da211358f33aa359d`）。

## 命令记录

- 在项目根目录运行 `git diff --check` 检查补丁格式。
- 在 `src/build/` 中按目标构建受影响的 C++ 对象以验证编译。
- 在项目根目录运行 `ninja -C src/build src/modules/partition/libcalamares_viewmodule_partition.so` 验证分区模块完整链接。
- 在项目根目录运行 `makepkg -Cfs --noconfirm` 完整构建 3.4.2-21 软件包。
- 在项目根目录运行 `python3 calamares/src/modules/bootloader/tests/test-storage-safety.py`，23 项存储安全测试通过。
- 在项目根目录运行 `makepkg -efs --noconfirm` 构建 3.4.2-24 软件包。
- 在项目根目录运行 `makepkg -Cfs --noconfirm`，从正式 `calamares.zip` 干净构建 3.4.2-25 主包和调试包。
- 在项目根目录重新链接分区模块后运行 `makepkg -efs --noconfirm`，构建 3.4.2-26 主包和调试包。
- 在项目根目录重新链接分区模块后运行 `makepkg -efs --noconfirm`，构建 3.4.2-27 主包和调试包。
- 将构建目录临时配置为 `BUILD_TESTING=ON`，运行 `src/build/storageexecutionguardtest -maxwarnings 0`，16 项 C++ 存储执行校验测试通过（包含 mdadm/sysfs UUID 格式回归测试）。
- 在项目根目录运行 `makepkg -efs --noconfirm`，构建 3.4.2-28 主包和调试包。
- 在项目根目录运行 `makepkg -efs --noconfirm`，构建 3.4.2-29 主包和调试包。
- 在项目根目录运行 `makepkg -efs --noconfirm`，构建 3.4.2-30 主包和调试包。
- 在项目根目录重新链接分区模块，运行 16 项 C++ 存储执行测试、23 项引导存储安全测试、中文 XML 和补丁格式检查后，运行 `makepkg -efs --noconfirm` 构建 3.4.2-31 主包和调试包。
- 在项目根目录重新链接分区模块，运行 16 项 C++ 存储执行测试、23 项引导存储安全测试和补丁格式检查后，运行 `makepkg -efs --noconfirm` 构建 3.4.2-32 主包和调试包。
- 在项目根目录运行新增 VMware by-path 回归后的 24 项引导存储安全测试、Python 编译和补丁格式检查，再运行 `makepkg -efs --noconfirm` 构建 3.4.2-33 主包和调试包。
- 在项目根目录运行两份引导存储安全测试，各 25 项通过；验证 `grub-install --modules=part_gpt mdraid09 mdraid1x` 参数可解析、补丁格式检查通过，再运行 `makepkg -efs --noconfirm` 构建 3.4.2-34 主包和调试包。
- 在项目根目录运行 `xmllint --noout calamares/lang/calamares_zh_CN.ts` 校验新增中文界面翻译。
- 从正式源码新建测试构建目录，运行 `storageexecutionguardtest -maxwarnings 0`，17 项通过；完整链接分区模块、运行补丁格式检查，并以 `makepkg -Cfs --noconfirm` 从新生成的归档干净构建 3.4.2-35 主包和调试包。
- 在 `/tmp/tms-calamares-tests-20260922` 的测试构建中运行 `storageexecutionguardtest -maxwarnings 0`（17 项通过）和 `partitiondevicestest -maxwarnings 0`（4 项通过）；完整链接分区模块并以 `makepkg -Cfs --noconfirm` 干净构建 3.4.2-36 主包和调试包。
- 在 `/tmp/tms-calamares-imsm-tests` 从正式源码启用测试构建，完整链接分区模块，并运行 `raidprobetest`、`partitionclearmountsjobtest`（均通过）；随后以 `makepkg -Cfs --noconfirm` 从新归档干净构建 3.4.2-37 主包和调试包。
- 在项目根目录运行 `git diff --check`，随后以 `makepkg -Cfs --noconfirm` 从新归档干净构建 3.4.2-38 主包和调试包；包含 `BootLoaderModel.cpp` 的分区模块编译和完整链接均通过。
- 在 `/tmp/tms-calamares-hostname-boot-tests` 从正式源码启用测试构建，`userstest` 56 项、`partitionconfigtest` 9 项、`storageexecutionguardtest` 17 项、`raidprobetest` 14 项及引导存储安全测试 25 项全部通过；`users`、`usersq`、`partition` 模块完整链接成功。随后在项目根目录运行 `makepkg -Cfs --noconfirm` 干净构建 3.4.2-39 主包和调试包。配置 schema 验证未运行，因为当前 Python 环境缺少 `PyYAML` 和 `jsonschema`。

## 命令位置与查找方式

- 打包入口：项目根目录的 `build.sh`。
- 源码归档工具：`tools/prepare-source.py`。

## 环境信息

- 当前已配置构建目录：`src/build/`，源码目录：`src/calamares/`。

## 变更日志

- 2026-09-13：修复旧内核分区节点刷新较慢时过早中止安装的问题，并增强失败详情。
- 2026-09-13：实机日志确认 `/dev/sda3` 仍被占用且 `BLKRRPART` 返回 `EBUSY`；修复超时 `os-prober` 进程树未被终止的问题。
- 2026-09-13：进程组清理生效后实机仍出现 `/dev/sda3` 占用；本发行版关闭安装前 `os-prober` 扫描，从源头规避其磁盘探测路径。
- 2026-09-13：针对 `/dev/md126` 选择手动分区后仍显示自动分区策略错误的问题，修复跨设备残留提示并补充软件 RAID 操作指引。
- 2026-09-14：实现保留 RAID1 的自动安装、RAID 默认动作隔离，以及双重确认的独立拆阵列入口；完成全量构建和测试机部署验证。
- 2026-09-14：修复空白 RAID 阵列在 KPMcore 中没有分区对象时被误拒绝的问题；支持整盘 RAID1 成员及明确选择的独立 BIOS 启动盘，并修复失败回滚后的设备指针生命周期问题。
- 2026-09-14：修复执行前安全校验只接受分区成员、错误拒绝整盘 RAID1 成员的问题；整盘成员仍须是当前阵列的直接块设备成员且稳定身份一致。
- 2026-09-14：按新交互改为成员盘单选自动拆阵列、双盘选择自动创建 RAID1；新阵列为每块盘预留独立 BIOS/UEFI 引导分区，并完成模块链接、23 项存储安全测试、中文翻译 XML 校验和 3.4.2-25 完整打包。
- 2026-09-14：根据实机界面确认 RAID1 成员盘仍被设备扫描安全规则过滤；改为仅放行完整、活动 RAID1 的成员物理盘进入选择模型，其他受保护 RAID 成员继续隐藏；完成模块链接、23 项存储安全测试、中文资源校验和 3.4.2-26 打包。
- 2026-09-14：按后续要求改为显示所有已探测阵列的成员物理盘；自动分区选择提示改为显示实际 RAID 级别与阵列设备名，手动分区同步保护所有显示出的成员盘。
- 2026-09-14：实机 `/dev/md126` 确认为 clean RAID1、成员 `/dev/sdb` 与 `/dev/sdc`；定位到 `mdadm` UUID `740f5e51:4fe655a8:39b8acfa:1bc54005` 与 sysfs UUID `740f5e51-4fe6-55a8-39b8-acfa1bc54005` 格式不同导致拆阵列安全校验误拒绝，改为规范化后比较并新增回归测试。
- 2026-09-14：按安装器预选择语义，将自动分区页的成员盘确认从即时拆阵列改为延迟计划；实际拆阵列作业排在正式安装阶段的临时挂载清理之后、普通分区作业之前，并在执行时重新核对确认时保存的 UUID 与全部成员稳定身份。
- 2026-09-14：根据实机崩溃栈定位到双盘按钮在界面阶段重建 RAID 后刷新分区模型造成悬空访问；双盘创建现改为正式安装阶段执行，同时修复单成员盘计划标记在自动分区路径中识别失败的问题。
- 2026-09-14：继续定位成员盘与双盘确认共同闪退路径，确认两处仍使用会删除全部 `DeviceInfo/PartitionModel` 的完整重置；改为保留预览模型对象的逐盘恢复，并完成 3.4.2-31 构建与静态、单元测试验证。
- 2026-09-14：测试机 3.4.2-31 已不再在双盘确认时闪退并进入正式安装；日志确认延迟作业成功创建 `/dev/md127`、格式化 ext4 并完成系统复制，但引导阶段因计划仍含安装前旧分区表而拒绝 `/dev/sdb`。已改为在 RAID 创建后更新经身份复核的新表基线并构建 3.4.2-32。
- 2026-09-14：测试机 `192.168.10.220` 的 3.4.2-32 已通过新分区表基线复核并运行到 bootloader；实机是 VMware，`/dev/sdb`、`/dev/sdc` 无 WWID、序列号和常规 by-id，但具有有效 DMI UUID 与不同 SCSI 槽位 by-path。修复 Python 引导层未复用 C++ 虚拟盘稳定身份规则的问题并构建 3.4.2-33。
- 2026-09-14：根据安装后停在 `Booting... GRUB _` 的现象，补充 BIOS RAID1 的 GRUB 核心模块嵌入（GPT、mdraid09、mdraid1x），新增每个启动目标盘的参数回归测试并构建 3.4.2-34；远端主机当时无法连接，待恢复后验证。
- 2026-09-14：连接恢复后的 `192.168.10.220` Live 环境以 BIOS 模式只读检查；确认 sdb 单盘系统及 GRUB 配置完整，sda 仍残留无对应 `/boot` 的旧 GRUB，当前启动卡死更符合固件从 sda 启动而非 sdb 的情况；未执行写盘修复。
- 2026-09-16：实机 PERC H310 `/dev/sda` 残留容量不匹配的 PMBR；`sfdisk --json` 的前置警告导致安全基线解析失败，整盘擦除在写盘前以 `No verified scan baseline` 终止。修复为整盘擦除只要求已确认磁盘身份与 Live 介质安全、允许替换任意旧分区元数据，并兼容带诊断前缀的 `sfdisk` JSON；普通非整盘操作不放宽。
- 2026-09-22：实机日志显示 Intel ISW/IMSM 拓扑同时暴露有效 `/dev/md126`、容量 0B 的 `/dev/md127` 和 LVM 卷组 `/dev/cl`；后两者错误进入设备模型，自动分区对 `/dev/cl` 建立擦除预览，并伴随 `BootLoaderModel` 嵌套 reset 警告后闪退。以设备枚举边界过滤和模型 reset 修正完成最小范围修复。
- 2026-09-22：为实机 `/dev/sdb → md126 → md126p3 → LVM`、`md127` IMSM 容器拓扑增加严格限定的延迟自动释放流程；确认阶段不写盘，安装阶段在每个破坏性边界重新核验磁盘身份和 RAID 拓扑，并构建 3.4.2-37。
- 2026-09-22：测试机 `192.168.10.220` 的 3.4.2-37 在自动分区页切换 `/dev/md127 → /dev/sdb → /dev/sda` 后界面锁死；日志停在 `BootLoaderModel` 清空及恢复选择，主线程内核栈为 futex 等待。定位为模型更新持有不可重入锁时，Qt 下拉框同步回调 `data()` 再次获取同一锁；改用递归互斥锁并构建 3.4.2-38。
- 2026-09-22：按发行版交互要求锁定安装器自动生成的随机主机名，并让普通 BIOS 自动分区的引导安装目标始终跟随用户所选系统盘；移除该路径的独立引导盘选择，同时保留 RAID1 专用引导规划，完成单元测试、模块链接和 3.4.2-39 干净构建。

## TODO 与待确认事项

- 需使用出现问题的 Maxsun 128GB A6L 实机重新安装验证内核节点刷新行为。
- 测试主机 `192.168.10.225` 已恢复 SSH；`/dev/md126` 实机确认为 clean、完整 `[UU]` 的原生 metadata 1.2 RAID1，成员为 `/dev/sdb1`、`/dev/sdc1`，阵列设备尚无文件系统。
- 已将 2026-09-13 23:44 重新构建的 `calamares-3.4.2-20-x86_64.pkg.tar.zst` 覆盖安装到测试 Live 环境并重启 Calamares；启动日志确认阵列被识别为受支持 RAID1，未触发重新组装或成员盘写入。
- RAID 当前决定：已有 RAID1 不直接保留安装；选择其中一块成员盘时必须确认后自动拆阵列并走普通单盘自动分区；选择两块物理盘时必须再次确认后由安装器创建带冗余引导布局的 RAID1，不确认则只能使用一块盘。
- 测试机已安装 `calamares 3.4.2-21`；安装包校验一致，程序可正常启动，验证后 `/dev/md126` 仍为 clean、2 个活动成员、0 个失败成员。未实际触发拆阵列操作。
- 当前 `/dev/md126` 只有 7.99 GiB，而发行版要求至少 10 GiB；其 BIOS 成员布局也没有独立 BIOS boot 空间，因此该主机上的“保留 RAID1 自动安装”应安全拒绝，需使用容量与引导布局符合要求的阵列进行成功路径验证。
- 2026-09-14 启动器联网检查将测试机 `tms-calamares-config` 从 2026.09-13 降级到仓库版 2026.08-13；这不是本次源码修改，后续实机验证前需确认测试配置版本。
- 测试机 `192.168.10.219`：`/dev/md126` 为 11.99 GiB、clean RAID1，成员直接为整盘 `/dev/sdb` 和 `/dev/sdc`；`/dev/sda` 具有 GPT BIOS Boot 分区并作为明确选择的启动盘。部署 3.4.2-23 后，自动安装预览成功显示直接将 `/dev/md126` 格式化为 ext4，未创建内部分区表，阵列仍为 clean、2 个活动成员、0 个失败成员。
- 测试机 `192.168.10.219` 已部署 3.4.2-24；使用安装器实际导出的 `validateRaidState()` 对 `/dev/md126` 执行只读校验返回 `VALID`，界面预览仍为直接格式化阵列并使用 `/dev/sda` 引导。验证后阵列为 clean、2 个活动成员、0 个失败成员，`blkid /dev/md126` 仍无文件系统结果；本次未执行最终格式化安装。
- 测试机 `192.168.10.219` 已部署 3.4.2-28，传输前后包 SHA-256 均为 `840720b4eabf924fea3326d53739bce36ef202327525b25bcae968e4963e4061`；已重启 Calamares 并确认新进程运行。部署后 `/dev/md126` 仍为 clean、2 个活动成员、0 个失败成员；实机 `mdadm` 与 sysfs UUID 规范化结果均为 `740f5e514fe655a839b8acfa1bc54005`，比较一致。本次未点击会实际停止和清除阵列的确认按钮。
- 测试机旧版即时拆阵列流程已使 `/dev/sdb`、`/dev/sdc` 变为空白盘；只读确认两盘无分区、文件系统和 RAID 元数据后，已恢复为测试用 `/dev/md126` clean RAID1（UUID `9877b561:5894a822:4ac8c8cd:63fc7de6`），未触碰 `/dev/sda`。
- 测试机已部署并启动 `calamares 3.4.2-29`，传输包 SHA-256 与本地一致；当前 `/dev/md126` 为 clean、2 个活动成员、0 个失败成员，等待在界面确认成员盘后再次只读核对阵列未变化。
- 测试机 `192.168.10.219` 已部署并启动最终 `calamares 3.4.2-30`，传输前后 SHA-256 均为 `465cd72b81ff10f5eb721f678dfec30e80b6c2f1dd64cdfee1cfc05f6c06b4e1`；新进程 PID 39601 正常运行，启动后 `/dev/md127` 仍为 clean `[UU]`，成员 `/dev/sdb2`、`/dev/sdc2` 未发生变化，未出现新崩溃记录。
- 待在隔离测试磁盘上实机验证新包：分区界面确认单成员盘或双盘 RAID1 计划后，阵列与磁盘必须保持不变且可以进入下一步；只有点击正式安装后才允许停止阵列、清除元数据、重建分区和 RAID1。
- 测试机 `192.168.10.219` 已安装 3.4.2-31；双盘正式安装已创建 clean `[UU]` 的 `/dev/md127`（成员 `/dev/sdb2`、`/dev/sdc2`，根文件系统 ext4），但 GRUB 前的旧分区表基线误报导致安装终止。3.4.2-32 已准备好，因远端上传需要用户明确批准，尚未部署。
- 测试机 `192.168.10.220` 已安装 3.4.2-32；当前 `/dev/md127` 为 clean `[UU]`，成员 `/dev/sdb2`、`/dev/sdc2`，失败点为 GRUB 目标缺少常规 by-id。3.4.2-33 已准备好，尚未获得上传和覆盖安装的明确批准。
- 测试机 `192.168.10.220` 在本次“安装后停在 `Booting... GRUB _`”反馈期间暂时无法 SSH 连接，尚未能读取已安装系统的启动模式、GRUB 日志或磁盘元数据；3.4.2-34 已构建，待主机恢复后再部署并验证 BIOS/UEFI 实际启动路径。
- 测试机 `192.168.10.220` Live 环境已恢复并以 BIOS 模式启动；只读检查确认安装日志中的目标为 `/dev/sdb`，其 `/dev/sdb1` 为 8 MiB BIOS Boot、`/dev/sdb2` 为 EFI 分区、`/dev/sdb3` 为 ext4 根分区，`/boot/grub/grub.cfg` 与 `/etc/fstab` UUID 一致，安装时 `storageRaidInstallPlan` 为空（本次为单盘安装）。同时 `/dev/sda` 的 MBR 仍含旧 GRUB，但 sda1 没有 `/boot`，固件若默认从 sda 启动会停在 `GRUB _`；未改写任何磁盘。
- 待在出现容量不匹配 PMBR 的 PERC H310 `/dev/sda` 实机上安装 3.4.2-35，验证选择“擦除磁盘”后可建立新 GPT 并继续安装；本地验证未对真实磁盘执行破坏性写入。
- 待在当前单成员 IMSM 实机上安装 3.4.2-37，验证确认界面不改变阵列，正式安装能依次释放 `cl-*`、停止 `/dev/md126` 与 `/dev/md127`、清除 `/dev/sdb` IMSM 元数据并继续自动分区；本地测试未执行真实磁盘写入。
- 3.4.2-38 尚未上传到 `192.168.10.220`：远端写入安全审查要求用户明确授权上传和覆盖安装。授权后需重复切换 `/dev/md127 → /dev/sdb → /dev/sda`，确认界面可操作，并只读核对 `/dev/md127` 仍为 clean `[UU]`、成员和磁盘签名未变化。
- 2026-11-30：针对 `util-linux 2.41.3` 在 `AL14SEB030N`（`optimal_io_size=16776704`）执行 `sfdisk --force --append` 发生 SIGSEGV 的问题，已按 `PARTED_DUAL_BACKEND_DESIGN.md` 完成双分区执行引擎源码实现、单元测试（`partedbackendtest` 22 项、`partitionconfigtest` 10 项、`partitiontablepolicytest` 11 项、`storageexecutionguardtest` 17 项、`raidprobetest` 14 项、`partitionclearmountsjobtest` 3 项、`partitioncreatelayoutstest` 5 项、`test-storage-safety.py` 28 项、`xmllint` 及 `git diff --check` 全部通过）及 `calamares 3.4.2-48` 干净构建与 `ldd`/离屏启动自检；待在 QEMU 及故障 `AL14SEB030N` 实机上安装测试端到端写盘流程。

## BBTTMS 单盘 Live 恢复集成

- 3.4.2-40 按发行版的 `recoveryPartitionMiB` 设置在 x86_64 纯 UEFI 单盘自动擦除布局末尾保留 ext4，分区作业沿用现有存储安全验证。恢复分区由安装器部署时临时挂载。
- GRUB 引导作业从 `recoveryImageDirectory` 复制并校验 Live 内核、initramfs 和 SquashFS。恢复 GRUB 配置位于 ext4，正常菜单与 ESP 上的独立 EFI 文件按 UUID 查找。UEFI 维护入口追加到 BootOrder 末尾。
- Live 介质有恢复校验清单时，`calamares_polkit` 使用 ISO 内的配套安装器和配置包。
- 从项目根目录使用 `PYTHONDONTWRITEBYTECODE=1 python calamares/src/modules/bootloader/tests/test-storage-safety.py`，25 项测试通过。Archiso 项目 `out/calamares-recovery/check-recovery.py` 另验证正确校验后发布和损坏内核、SquashFS 时拒绝发布。测试使用临时文件与真实 GRUB 工具，外部挂载和 NVRAM 调用在测试中模拟。
- 2026-11-27 故障盘实测发现 3.4.2-40 生成的 `recovery.efi` 未预加载 `part_gpt`/`ext2`/`search_fs_uuid` 导致 GRUB `search --fs-uuid` 报 `no such device`。已在 `calamares/src/modules/bootloader/main.py` 的 `load_config` 增加 `insmod part_gpt`/`insmod ext2`/`insmod search_fs_uuid`，在 `grub-mkstandalone` 增加 `--modules=part_gpt ext2 search_fs_uuid configfile linux normal`，并扩展 `_copy_verified_recovery()` 同时支持精简维护布局（`recovery/x86_64/airootfs.sha512` → `archisobasedir=BBTTMS/recovery`）与旧布局。重新运行 `test-storage-safety.py`（25 项）和更新后的 `check-recovery.py`（2 项）均通过；已通过 `tools/prepare-source.py` 更新 `calamares.zip`（SHA-256 `20b9cbdc67c325d1f8c662769410cbc25aeefc3dd4b8170f082e7d62f5f0802d`）并在 `r2-root` 隔离 chroot 构建 `calamares 3.4.2-41`（SHA-256 `bd25dc4799b1b0af99c7f179c2698e1658f40b51399403e70171b439932b81f3`），纳入 `2026-11-27-r4` 快照并完成精简维护盘 UEFI 启动验证。
- 2026-11-28 `r5`（`calamares 3.4.2-42`）扩展支持多物理盘主机、混合引导（Hybrid GRUB）与纯 Legacy BIOS 自动创建及部署独立 Live 恢复分区：`calamares/src/modules/partition/core/PartitionActions.cpp` 移除 `core->deviceModel()->rowCount() == 1`、`isEfi` 和 `!createHybridBootloaderLayout` 限制，同时支持 `gpt` 与 `msdos` 分区表，仅在 `isEfi` 为真时检查 `fw_platform_size == "64"`，并按实际布局扣除 `biosSectors`（8 MiB）和 `espSectors` 后校验最小容量；`calamares/src/modules/bootloader/main.py` 扩展 `install_grub()` 与 `_install_live_recovery()` 统一支持纯 UEFI、混合引导（UEFI 宿主机写 NVRAM，BIOS 宿主机跳过 `efibootmgr`）与纯 Legacy BIOS（按 `/` 根分区校验同盘与 ext4 UUID，跳过 `recovery.efi` 与 `efibootmgr`），并在 `load_config`、`maintenance_cfg` 与 `grub-mkstandalone --modules` 中均加入 `part_msdos`。`test-storage-safety.py`（28 项）、Archiso `check-recovery.py`（6 项）、分区模块 `libcalamares_viewmodule_partition.so` 完整链接以及 `partitiontablepolicytest`（11 项）、`partitionconfigtest`（9 项）、`storageexecutionguardtest`（17 项）、`raidprobetest`（14 项）均全部通过；通过 `tools/prepare-source.py` 更新 `calamares.zip`（SHA-256 `3c419fce1cb98ce8437151475f9601fd4c06a7f2eeacddf4641dce60ea6c24ae`）并在 `r2-root` 构建 `calamares 3.4.2-42`（SHA-256 `b53b39c01fcaf92a21c17b8721442bb6f1e39de07a74e7b1be6eabed2b0e148d`），纳入 `2026-11-27-r5` 快照并完成 UEFI 与 Legacy BIOS 无 ISO 启动验证。
- 2026-11-28 `r6`（`calamares 3.4.2-43`）实现 Live 装机环境专用 ABI 隔离在线安全自更新与本机恢复分区隔离：`calamares.desktop` 传入 `--autostart` 区分开机自启与手动启动；重写 `calamares_polkit`（SHA-256 `d6ba32b71d25c584ba5cbd016b844e12b3ad3582224b1fb36450a7e6585e7f18`）：当 `/run/archiso/bootmnt` 标签为 `BBTTMS-Recovery` 时，`--autostart` 直接退出（不拉起安装器），手动启动跳过在线更新；保留 `bbttms.noupdate=1` 内核参数禁用开关，移除旧 `recovery.sha512` 硬屏蔽；通过 `curl -fsSI` 直接探测 `/etc/calamares-updater.pacman.conf` 中 `[bbttms-live]` 的 `.db`（最长等待 8 秒），仅同步该单一仓库并通过 `vercmp > 0` 严格只升不降（含校验 `tms-calamares-config` 依赖中的 `calamares` 最低版本），`-Swdd` 下载并在备份已有文件及本地 pacman DB 后执行 `-Udd`，随后运行 4 项快检（`ldd` 无 `not found`、`QT_QPA_PLATFORM=offscreen /usr/bin/calamares --version`、`python3` 字节码编译 `bootloader/main.py`、`settings.conf` 与 `partition.conf` 非空），任一失败即原子回退文件与 pacman 数据库。`fakeroot python3 tests/test-calamares-updater.py` 10 项测试全部通过；在 `r2-root` 构建 `calamares 3.4.2-43`（SHA-256 `8ea722f4fd22c586844fdee13ae883fa017e69767589b252ddf5e2314fface29`），纳入 `2026-11-28-r6` 快照与 `BBTTMS-repo` 的 `bbttms-live/2026-11/x86_64` 仓库并完成 UEFI QEMU 实机隔离/升级/回滚验收。
- 2026-11-28 `r7`（`calamares 3.4.2-44`）：在 `calamares_polkit`（SHA-256 `62f2a1661259195ade94b2afc8d034f912a8077be07302cf5363415933833a0f`）新增 `disable_live_thunar_volman()`，仅在非 `BBTTMS-Recovery` 安装介质启动前通过 `xfconf-query` 关闭 `thunar-volman` 的 `automount-drives`、`automount-media` 与 `autobrowse`，避免格式化/部署阶段自动挂载目标分区并弹出 Thunar；`tests/test-calamares-updater.py` 新增 2 项回归测试后 12/12 全部通过，`test-storage-safety.py` 28/28 通过。在 `r2-root` 构建 `calamares 3.4.2-44`（SHA-256 `3cb856fd7c28b819a95657227934aa1021084fc482a827a271ae81be27b60549`），已同步到 `BBTTMS-repo` `bbttms-live/2026-11/x86_64` 与 `2026-11-28-r7` 快照并完成 UEFI QEMU 实机验收（含实测 `tms-calamares-config` 与 `calamares` 顺序卸载清理）。
- 2026-11-29 `r7` 热修（`calamares 3.4.2-45`）：针对实机以 `liveuser` 普通用户触发自更新备份 `0600` 权限配置（`packages.conf` 等）时 `tar` 报 `权限不够` 的问题，重写 `calamares_polkit`（SHA-256 `8cecfaa7b4ccedf261d782347a8cbf1e1a982f21fc394f8353055be03171b62b`）：将 `collect_pkg_files()` 文件存在性检查、`run_self_checks()` 配置文件非空校验、`perform_safe_update()` 备份旧本地 pacman DB（`cp -a`）与旧包文件（`tar -cf`）以及 `cleanup_updater_tmp()`（`rm -rf`）统一经 `run_root` 执行（`run_root` 支持 `CALAMARES_FORCE_SUDO=1` 供测试覆盖）。`tests/test-calamares-updater.py` 新增 `test_13_backup_and_cleanup_invoke_run_root` 后 13/13 全部通过（`42.602s`）；在 `r2-root` 构建 `calamares 3.4.2-45`（SHA-256 `6a49522c7ad71299bc8feda7d7d9e85f2fc05a89086a3cf45cd1b3c847f493e3`）并增量更新到 `BBTTMS-repo` `bbttms-live/2026-11/x86_64`。
- 2026-11-29 `r8` 热修（`calamares 3.4.2-46`）：修复同一主机反复重装时主板 UEFI NVRAM 累积重复 `BBTTMS Remote Maintenance` 启动项的问题。在 `calamares/src/modules/bootloader/main.py` 的 `_install_live_recovery()` 写入新 NVRAM 启动项前，先通过 `efibootmgr --bootnum <N> --delete-bootnum` 清理已存在的同标签 `BBTTMS Remote Maintenance` 条目并从 `BootOrder` 剔除旧编号后再 `--create-only`；`check-recovery.py` 新增 `test_stale_recovery_nvram_entries_are_deduplicated` 后 7/7 通过，`test-storage-safety.py` 28/28 通过，`fakeroot python3 tests/test-calamares-updater.py` 13/13 通过；通过 `tools/prepare-source.py` 生成 `calamares.zip`（SHA-256 `9497266dca6e7b93047113abf7adfee51257f3744c2e56df87d048321be45e2c`），以无特权 `bwrap` 挂载 `r2-root` 构建 `calamares 3.4.2-46`（SHA-256 `78f4a9699bbf0093b0df127822e1e48ff2cea859691ec90002f44783fd8c8160`），经 `r2-root` 内 `ldd`（0 项 `not found`）与 `QT_QPA_PLATFORM=offscreen calamares --version` 校验通过，并更新至 `BBTTMS-repo` `bbttms-live/2026-11/x86_64`。
- 2026-11-29 `r9`（`calamares 3.4.2-47`）：针对实机刚进 Live 桌面网卡/DHCP 慢于 8 秒导致跳过在线更新的问题，将 `calamares_polkit`（SHA-256 `caba525f9031f200ec126ec4a8deffa58535cb95070f1e876332b5861066d6d0`）默认更新源探测上限调整为 30 秒（`CALAMARES_UPDATER_TIMEOUT_MAX:-30`），按剩余时间限制单次 `curl` 超时（最长 2s 连接 / 3s 总时长），连通即立即更新、不可达则每秒重试满 30 秒并每 5 秒输出等待进度。`tests/test-calamares-updater.py` 新增 `test_14_default_probe_timeout_is_30s` 与 `test_15_delayed_repo_availability_retries_and_updates` 后 15/15 通过（`82.800s`）；在 `r2-root` 通过无特权 `bwrap` 构建 `calamares 3.4.2-47`（SHA-256 `308ed6ffd6a49248397796c81a05323de8cbcae9912119c90b22a24af7525547`），经 `ldd` 0 `not found` 与 `QT_QPA_PLATFORM=offscreen calamares --version` 校验，已更新到 `BBTTMS-repo` `bbttms-live/2026-11/x86_64` 并纳入 `2026-11-29-r9` 快照与 ISO。
- 镜像构建、单盘虚拟机验收及未决事项见 Archiso 仓库 `MAINTENANCE.md` 的单盘远程维护交接。
