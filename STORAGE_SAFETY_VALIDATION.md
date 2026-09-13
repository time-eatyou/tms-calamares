# 存储安全修复验证记录

日期：2026-09-08。基于 `codex/storage-safety` 的 `b77e407` 修复。

## 本轮代码修复

- 在扫描阶段保存设备身份、设备号、容量、分区表及 RAID 成员基线。执行阶段重新读取实际状态，拒绝身份冲突、路径复用、外部表修改以及 live/安装源底层设备。
- 缺少可靠标识时不再使用设备节点路径作为稳定身份；重扫选择使用缓存身份，重复标识不选盘。支持 md UUID，以及常见物理盘、virtio 和 USB 标识。无序列号的已识别虚拟机磁盘使用虚拟机 UUID 与控制器槽位组合，避免 VMware 测试盘在重扫后被误判为消失。
- 清理范围从实际任务生成，按依赖顺序释放挂载、swap、LUKS 和 LV。共享依赖超出范围时阻止，不停用整个 VG。覆盖 swap 文件、Btrfs 多设备挂载与 loop backing file；不重建 swap 签名。
- 破坏性操作前重新检查占用。创建文件系统之前核对真实分区表及内核节点；建表、删除完成后验证预期状态。成功操作才推进表基线，失败不自动重试。
- 执行中禁止重扫替换任务持有的模型；自动挂载设置在队列结束（包括失败）或任务销毁时恢复。
- RAID 使用阵列本身的设备视图。已分区成员组成的 native RAID1 仅允许直接根文件系统以及显式 ESP 的格式化；不开放阵列建表、删除或调整大小。写入前生成独立引导计划，检查成员、状态和每块物理盘的引导区域，再转为可写并复核。未满足条件的计划在分区写入前失败。
- 安装器自行组装的阵列记录跨重扫保留；正常退出时重新核对 UUID、只读状态与占用，仅停止仍未使用的自建阵列。已转为可写或仍被使用的阵列保留，不在退出清理中强制卸载。
- BIOS 保留逐盘传入的 GRUB 目标；UEFI 严格检查 ESP 类型与文件系统，并保存独立 ESP 更新脚本、pacman hook 和启动时同步服务。每次引导安装重新检查已确认的成员身份与表。
- mkinitcpio 明确加入 mdadm_udev；配置无法安全修改或生成失败时停止。
- 本机使用 KPMcore 25.12.0 完成编译验证；VMware 重扫、引导器身份复核及启动器防降级修复对应 pkgrel 17。源码包通过 `tools/prepare-source.py` 从当前工作区重建并更新校验值，避免继续打包旧 ZIP。

## 已执行的验证

编译环境：本机 KPMcore 包 `25.12.0-1`，Qt 6，已有构建目录 `/tmp/calamares-storage-build`。

成功构建 partition 模块及相关测试目标（包括 partitionjobtest；未执行该破坏性测试）。

以下 8 个 CTest 目标全部通过：

- test-bootloader-efiname
- test-storage-bootloader-safety（14 个 Python 回归用例）
- partitionclearmountsjobtest
- partitioncreatelayoutstest
- partitionconfigtest
- partitiontablepolicytest
- raidprobetest
- storageexecutionguardtest

新增回归覆盖设备号复用/身份变化、无可靠身份、非法探测结果、共享依赖顺序与跨盘拒绝、只读 mdstat 和多行 metadata、未知成员数、BIOS 双盘参数、ESP 类型/UUID、缺失已确认计划、initramfs hook，以及 ESP 同步拒绝错误挂载和更新各回退文件。

重现命令：

```sh
QT_QPA_PLATFORM=offscreen ctest --test-dir /tmp/calamares-storage-build \
  -R '^(test-storage-bootloader-safety|test-bootloader-efiname|partitiontablepolicytest|raidprobetest|storageexecutionguardtest|partitionclearmountsjobtest|partitionconfigtest|partitioncreatelayoutstest)$' \
  --output-on-failure
python tools/prepare-source.py
makepkg --verifysource
```

本轮 `makepkg --verifysource` 对四个本地输入全部校验通过。此检查不是完整包或 ISO 构建。

## 仍然是发布门槛的验证

当前环境没有 `qemu-system-x86_64`，本轮没有执行真实写盘、候选 ISO 启动、专用物理机测试，或 RAID1 分别移除成员后的启动验证。单元测试与编译不能替代这些证据，不能据此宣布计划阶段 7/8 或 RAID1 正式发布验收完成。

发布前必须在不透传宿主磁盘的隔离虚拟机内验证：

1. 普通盘 BIOS/UEFI，2 TiB 边界及 4Kn，连续建表/分区/格式化、加密安装。
2. 共享依赖、清理失败、热插拔、部分写入、内核重读/udev 超时；拒绝前后表与签名未发生非计划写入。
3. RAID1 metadata 1.0/1.1/1.2 的既有分区成员布局、只读组装后安装、initramfs 自动组装，以及不支持布局的拒绝。
4. BIOS 和 UEFI 分别拔掉每个成员后启动；GRUB 更新后每个 ESP 的文件与回退路径均有效。
5. 自动挂载恢复和安装器新增阵列状态的退出/取消清理。新增阵列的完整退出生命周期仍需与实际应用退出路径一起验证。

本轮没有创建发布标签，也没有将自动化测试通过写成实际启动验收通过。
