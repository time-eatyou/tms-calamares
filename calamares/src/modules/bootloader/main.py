#!/usr/bin/env python3
# -*- coding: utf-8 -*-
#
# === This file is part of Calamares - <https://calamares.io> ===
#
#   SPDX-FileCopyrightText: 2014 Aurélien Gâteau <agateau@kde.org>
#   SPDX-FileCopyrightText: 2014 Anke Boersma <demm@kaosx.us>
#   SPDX-FileCopyrightText: 2014 Daniel Hillenbrand <codeworkx@bbqlinux.org>
#   SPDX-FileCopyrightText: 2014 Benjamin Vaudour <benjamin.vaudour@yahoo.fr>
#   SPDX-FileCopyrightText: 2014-2019 Kevin Kofler <kevin.kofler@chello.at>
#   SPDX-FileCopyrightText: 2015-2018 Philip Mueller <philm@manjaro.org>
#   SPDX-FileCopyrightText: 2016-2017 Teo Mrnjavac <teo@kde.org>
#   SPDX-FileCopyrightText: 2017 Alf Gaida <agaida@siduction.org>
#   SPDX-FileCopyrightText: 2017-2019 Adriaan de Groot <groot@kde.org>
#   SPDX-FileCopyrightText: 2017 Gabriel Craciunescu <crazy@frugalware.org>
#   SPDX-FileCopyrightText: 2017 Ben Green <Bezzy1999@hotmail.com>
#   SPDX-FileCopyrightText: 2021 Neal Gompa <ngompa13@gmail.com>
#   SPDX-License-Identifier: GPL-3.0-or-later
#
#   Calamares is Free Software: see the License-Identifier above.
#

import fileinput
import json
import os
import re
import shutil
import subprocess
import tempfile
import traceback
import uuid as uuidlib
from pathlib import Path

import libcalamares

from libcalamares.utils import check_target_env_call, check_target_env_output

import gettext

_ = gettext.translation("calamares-python",
                        localedir=libcalamares.utils.gettext_path(),
                        languages=libcalamares.utils.gettext_languages(),
                        fallback=True).gettext

# This is the sanitizer used all over to tidy up filenames
# to make identifiers (or to clean up names to make filenames).
file_name_sanitizer = str.maketrans(" /()", "_-__")


def pretty_name():
    return _("Install bootloader.")


def get_uuid():
    """
    Checks and passes 'uuid' to other routine.

    :return:
    """
    partitions = libcalamares.globalstorage.value("partitions")

    for partition in partitions:
        if partition["mountPoint"] == "/":
            libcalamares.utils.debug("Root partition uuid: \"{!s}\"".format(partition["uuid"]))
            return partition["uuid"]

    return ""


class RaidBootPlanError(RuntimeError):
    """Raised when a RAID root has no fully verified boot plan."""


def _raid_snapshot():
    snapshot = libcalamares.globalstorage.value("storageRaidSnapshot")
    return snapshot if isinstance(snapshot, list) else []


def _root_raid_array(partitions):
    root = next((p for p in partitions if p.get("mountPoint") == "/"), None)
    if not root or not root.get("device", "").startswith("/dev/md"):
        return None

    root_device = root["device"]
    for array in _raid_snapshot():
        if array.get("devicePath") == root_device:
            return array
    raise RaidBootPlanError(f"The root device {root_device} is a RAID array that was not in the verified storage snapshot.")


def _target_parent_disk(member):
    output = check_target_env_output(["lsblk", "-ndo", "PKNAME", member]).strip()
    names = [line.strip() for line in output.splitlines() if line.strip()]
    if not names:
        device_type = check_target_env_output(["lsblk", "-ndo", "TYPE", member]).strip()
        if device_type == "disk":
            return member
    if len(names) != 1:
        raise RaidBootPlanError(f"Could not resolve exactly one physical disk for RAID member {member!r}.")
    return "/dev/" + names[0]


def _stable_disk_path(disk):
    canonical = os.path.realpath(disk)
    by_id = "/dev/disk/by-id"
    prefixes = ("wwn-", "ata-", "nvme-", "scsi-", "virtio-", "usb-")
    if os.path.isdir(by_id):
        for name in sorted(os.listdir(by_id)):
            if not name.startswith(prefixes):
                continue
            candidate = os.path.join(by_id, name)
            if os.path.realpath(candidate) == canonical:
                return candidate

    # Some hypervisors expose neither a WWID nor a serial number. Match the
    # partition module's guarded fallback: a VM-wide UUID plus a unique virtual
    # controller slot makes a by-path link stable within this machine. Never
    # accept by-path alone on physical hardware or a VM without a valid UUID.
    by_path = "/dev/disk/by-path"
    if os.path.isdir(by_path):
        for path_entry in sorted(os.listdir(by_path)):
            candidate = os.path.join(by_path, path_entry)
            if os.path.realpath(candidate) != canonical:
                continue
            identity = _virtual_disk_identity(
                _read_sysfs_value("/sys/class/dmi/id/sys_vendor"),
                _read_sysfs_value("/sys/class/dmi/id/product_name"),
                _read_sysfs_value("/sys/class/dmi/id/product_uuid"),
                path_entry)
            if identity and _live_storage_identity(disk) == identity:
                return candidate
    raise RaidBootPlanError(f"No verified stable path was found for RAID boot target {disk}.")


def _raid_member_disks(array):
    members = array.get("members", [])
    if not isinstance(members, list) or len(members) < 2:
        raise RaidBootPlanError("A RAID1 boot plan requires at least two explicit member devices.")

    disks = []
    for member in members:
        disk = _stable_disk_path(_target_parent_disk(member))
        if disk not in disks:
            disks.append(disk)
    if len(disks) != len(members):
        raise RaidBootPlanError("RAID members do not resolve to distinct physical boot targets.")
    return disks


def _partition_target_disk(partition):
    device = partition.get("device", "")
    if not device.startswith("/dev/"):
        return None
    try:
        return _stable_disk_path(_target_parent_disk(device))
    except RaidBootPlanError:
        return None


def _is_bios_boot_partition(partition):
    parttype = str(partition.get("parttype", "")).casefold()
    return ("21686148-6449-6e6f-744e-656564454649" in parttype
            or "bios_grub" in parttype or "bios boot" in parttype)


def _is_efi_system_partition(partition):
    parttype = str(partition.get("parttype", "")).casefold()
    filesystem = str(partition.get("fs", "")).casefold()
    return parttype == "c12a7328-f81f-11d2-ba4b-00a0c93ec93b" and filesystem in ("fat32", "vfat")


def _bios_boot_targets(disks, partitions):
    targets = set()
    for partition in partitions:
        if not _is_bios_boot_partition(partition):
            continue
        disk = _partition_target_disk(partition)
        if disk in disks:
            targets.add(disk)
    missing = [disk for disk in disks if disk not in targets]
    if missing:
        raise RaidBootPlanError(
            "BIOS RAID1 requires a verified BIOS Boot partition on every member disk: " + ", ".join(missing))
    return disks


def _efi_boot_directories(disks, partitions):
    configured = libcalamares.job.configuration.get("raid1EfiDirectories", [])
    if configured:
        directories = sorted(set(configured))
    else:
        confirmed = libcalamares.globalstorage.value("storageRaidInstallPlan") or {}
        directories = confirmed.get("efiDirectories", [])
        if not directories:
            default_directory = libcalamares.globalstorage.value("efiSystemPartition")
            directories = [default_directory] if default_directory else []

    if any(not isinstance(directory, str) or not directory.startswith("/")
           or os.path.normpath(directory) != directory or directory == "/" for directory in directories):
        raise RaidBootPlanError("Each ESP needs a distinct absolute mount directory.")
    if len(directories) < len(disks):
        raise RaidBootPlanError(
            "UEFI RAID1 requires one explicitly mounted, independent ESP per physical member disk.")

    found = {}
    for partition in partitions:
        directory = partition.get("mountPoint")
        if directory not in directories or not _is_efi_system_partition(partition):
            continue
        disk = _partition_target_disk(partition)
        if disk in disks:
            if not partition.get("uuid"):
                raise RaidBootPlanError("An ESP has no filesystem UUID.")
            if disk in found or directory in found.values():
                raise RaidBootPlanError("ESP disks and mount directories must be unique.")
            found[disk] = directory

    missing = [disk for disk in disks if disk not in found]
    if missing:
        raise RaidBootPlanError(
            "UEFI RAID1 has no verified ESP mounted for member disk(s): " + ", ".join(missing))
    return sorted(set(found.values()))


def _target_file(path):
    root = libcalamares.globalstorage.value("rootMountPoint")
    return os.path.join(root, path.lstrip("/"))


def _configure_target_mdadm(array):
    if not have_program_in_target("mdadm"):
        raise RaidBootPlanError("The target system does not contain mdadm, so the RAID root cannot be assembled at boot.")

    paths = ["/etc/mdadm.conf", "/etc/mdadm/mdadm.conf"]
    config_path = next((path for path in paths if os.path.exists(_target_file(path))), paths[-1])
    full_path = _target_file(config_path)
    os.makedirs(os.path.dirname(full_path), exist_ok=True)
    line = "ARRAY {0} UUID={1}\n".format(array["devicePath"], array["uuid"])
    old = ""
    if os.path.exists(full_path):
        with open(full_path, "r", encoding="utf-8") as config_file:
            old = config_file.read()
    if line not in old:
        with open(full_path, "a", encoding="utf-8") as config_file:
            if old and not old.endswith("\n"):
                config_file.write("\n")
            config_file.write(line)


def _regenerate_target_initramfs():
    # Prefer the generator already used by the target distribution.  The
    # command is bounded by Calamares' process runner and a failure is fatal.
    if have_program_in_target("dracut"):
        dracut_conf = _target_file("/etc/dracut.conf.d/40-calamares-mdraid.conf")
        os.makedirs(os.path.dirname(dracut_conf), exist_ok=True)
        with open(dracut_conf, "w", encoding="utf-8") as config_file:
            config_file.write('add_dracutmodules+=" mdraid "\n')
        command = ["dracut", "--regenerate-all", "--force"]
    elif have_program_in_target("update-initramfs"):
        command = ["update-initramfs", "-u", "-k", "all"]
    elif have_program_in_target("mkinitcpio"):
        config = _target_file("/etc/mkinitcpio.conf")
        with open(config, "r", encoding="utf-8") as config_file:
            content = config_file.read()
        hooks = list(re.finditer(r"(?m)^HOOKS=\(([^)]*)\)", content))
        if len(hooks) != 1:
            raise RaidBootPlanError("Cannot safely update the target mkinitcpio HOOKS array.")
        names = hooks[0].group(1).split()
        if "mdadm_udev" not in names:
            if "block" not in names:
                raise RaidBootPlanError("The mkinitcpio block hook is missing.")
            names.insert(names.index("block") + 1, "mdadm_udev")
            content = content[:hooks[0].start()] + "HOOKS=(" + " ".join(names) + ")" + content[hooks[0].end():]
            with open(config, "w", encoding="utf-8") as config_file:
                config_file.write(content)
        command = ["mkinitcpio", "-P"]
    else:
        raise RaidBootPlanError("No supported initramfs generator is available for the RAID root.")

    if libcalamares.utils.target_env_call(command) != 0:
        raise RaidBootPlanError("The target initramfs could not be regenerated with mdraid support.")


def _install_raid_efi_sync(plan, partitions):
    """Install the Arch update hook and a boot-time retry for independent ESPs."""
    if not have_program_in_target("python3"):
        raise RaidBootPlanError("The target needs Python 3 for persistent RAID1 ESP synchronization.")
    efi_target, efi_grub_file, efi_boot_file = get_grub_efi_parameters()
    entries = []
    for directory in plan["efiDirectories"]:
        partition = next(p for p in partitions if p.get("mountPoint") == directory)
        entries.append({"directory": directory, "uuid": partition["uuid"],
                        "label": efi_label(directory)})
    if len({entry["uuid"] for entry in entries}) != len(entries):
        raise RaidBootPlanError("Cloned ESP filesystem UUIDs cannot identify independent boot targets.")
    config = {"entries": entries, "program": libcalamares.job.configuration["grubInstall"],
              "target": efi_target, "grubFile": efi_grub_file, "fallbackFile": efi_boot_file}
    config_path = _target_file("/etc/calamares-raid1-efi.json")
    with open(config_path, "w", encoding="utf-8") as output:
        json.dump(config, output)
    script = _target_file("/usr/local/sbin/calamares-raid1-efi-sync")
    os.makedirs(os.path.dirname(script), exist_ok=True)
    with open(script, "w", encoding="utf-8") as output:
        output.write(RAID_EFI_SYNC_SCRIPT)
    os.chmod(script, 0o755)
    hook = _target_file("/etc/pacman.d/hooks/95-calamares-raid1-efi.hook")
    os.makedirs(os.path.dirname(hook), exist_ok=True)
    with open(hook, "w", encoding="utf-8") as output:
        output.write("[Trigger]\nOperation = Install\nOperation = Upgrade\nType = Package\nTarget = grub\n"
                     "\n[Action]\nDescription = Update independent RAID1 EFI boot targets\n"
                     "When = PostTransaction\nExec = /usr/local/sbin/calamares-raid1-efi-sync\n")
    service = _target_file("/etc/systemd/system/calamares-raid1-efi-sync.service")
    os.makedirs(os.path.dirname(service), exist_ok=True)
    with open(service, "w", encoding="utf-8") as output:
        output.write("[Unit]\nDescription=Synchronize independent RAID1 EFI boot targets\nAfter=local-fs.target\n"
                     "\n[Service]\nType=oneshot\nExecStart=/usr/local/sbin/calamares-raid1-efi-sync\n"
                     "\n[Install]\nWantedBy=multi-user.target\n")
    wants = _target_file("/etc/systemd/system/multi-user.target.wants")
    os.makedirs(wants, exist_ok=True)
    link = os.path.join(wants, "calamares-raid1-efi-sync.service")
    if not os.path.lexists(link):
        os.symlink("../calamares-raid1-efi-sync.service", link)


RAID_EFI_SYNC_SCRIPT = r'''#!/usr/bin/python3
import json
import os
import shutil
import subprocess
import sys

with open("/etc/calamares-raid1-efi.json", encoding="utf-8") as source:
    config = json.load(source)
failed = []
for entry in config["entries"]:
    directory = entry["directory"]
    try:
        uuid = subprocess.check_output(["findmnt", "--noheadings", "--raw", "--mountpoint",
                                        directory, "--output", "UUID"], text=True).strip()
        if uuid != entry["uuid"]:
            raise RuntimeError("ESP is missing or its UUID changed: " + directory)
        subprocess.run([config["program"], "--target=" + config["target"],
                        "--efi-directory=" + directory, "--bootloader-id=" + entry["label"],
                        "--no-nvram", "--recheck"], check=True)
        source = os.path.join(directory, "EFI", entry["label"], config["grubFile"])
        destination = os.path.join(directory, "EFI", "BOOT", config["fallbackFile"])
        os.makedirs(os.path.dirname(destination), exist_ok=True)
        shutil.copyfile(source, destination + ".new")
        os.replace(destination + ".new", destination)
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        failed.append(str(error))
if failed:
    print("RAID1 ESP synchronization incomplete: " + "; ".join(failed), file=sys.stderr)
    sys.exit(1)
'''


def _virtual_disk_identity(system_vendor, product_name, product_uuid, path_entry):
    vendor = system_vendor.strip().lower()
    product = product_name.strip().lower()
    virtual_machine = ("vmware" in vendor or "qemu" in vendor or "xen" in vendor
                       or "parallels" in vendor
                       or ("innotek" in vendor and "virtualbox" in product)
                       or (vendor == "microsoft corporation" and "virtual machine" in product))
    try:
        machine_uuid = uuidlib.UUID(product_uuid.strip())
    except (AttributeError, ValueError):
        return ""
    if not virtual_machine or machine_uuid.int == 0 or not path_entry or "/" in path_entry:
        return ""
    return "vm-slot:{}:{}".format(str(machine_uuid), path_entry)


def _read_sysfs_value(path):
    try:
        with open(path, encoding="utf-8") as source:
            return source.read().strip()
    except OSError:
        return ""


def _live_storage_identity(node):
    name = os.path.basename(os.path.realpath(node))
    sys = "/sys/class/block/" + name
    if os.path.exists(sys + "/partition"):
        sys = os.path.dirname(os.path.realpath(sys))
    for prefix, suffix in (("md", "/md/uuid"), ("dm", "/dm/uuid"),
                           ("wwid", "/device/wwid"), ("wwid", "/wwid"),
                           ("serial", "/device/serial"), ("serial", "/serial")):
        value = _read_sysfs_value(sys + suffix)
        if value:
            return prefix + ":" + value
    for prefix in ("wwn-", "ata-", "nvme-", "scsi-", "virtio-", "usb-"):
        if not os.path.isdir("/dev/disk/by-id"):
            break
        for name in sorted(os.listdir("/dev/disk/by-id")):
            if name.startswith(prefix) and os.path.realpath("/dev/disk/by-id/" + name) == os.path.realpath(node):
                return "by-id:" + name
    if os.path.isdir("/dev/disk/by-path"):
        for path_entry in sorted(os.listdir("/dev/disk/by-path")):
            if os.path.realpath("/dev/disk/by-path/" + path_entry) != os.path.realpath(node):
                continue
            identity = _virtual_disk_identity(
                _read_sysfs_value("/sys/class/dmi/id/sys_vendor"),
                _read_sysfs_value("/sys/class/dmi/id/product_name"),
                _read_sysfs_value("/sys/class/dmi/id/product_uuid"),
                path_entry)
            if identity:
                return identity
    return ""


def _validate_confirmed_raid(confirmed):
    if not confirmed or not confirmed.get("uuid") or not confirmed.get("diskIdentities"):
        raise RaidBootPlanError("There is no confirmed RAID1 installation plan.")
    for key in ("memberIdentities", "diskIdentities"):
        for node, identity in confirmed[key].items():
            if not identity or _live_storage_identity(node) != identity:
                raise RaidBootPlanError("A confirmed RAID1 device changed: " + node)
    sys = "/sys/class/block/" + os.path.basename(os.path.realpath(confirmed["devicePath"]))
    def read(name):
        with open(sys + "/md/" + name, encoding="utf-8") as source:
            return source.read().strip()
    members = set(confirmed["memberIdentities"])
    if (read("uuid") != confirmed["uuid"] or read("level") != "raid1"
            or read("metadata_version") not in ("1.0", "1.1", "1.2")
            or read("degraded") != "0" or read("sync_action") != "idle"
            or read("array_state") not in ("active", "clean", "readonly", "read-auto")
            or int(read("raid_disks")) != len(members)
            or {"/dev/" + name for name in os.listdir(sys + "/slaves")} != members):
        raise RaidBootPlanError("The RAID1 state or membership changed after confirmation.")
    for disk, expected_table in confirmed["diskTables"].items():
        actual_table = json.loads(check_target_env_output(["sfdisk", "--json", disk]))["partitiontable"]
        if actual_table != expected_table:
            raise RaidBootPlanError("A RAID1 boot partition table changed after confirmation: " + disk)


def prepare_raid_boot_plan(fw_type, partitions):
    root = next((p for p in partitions if p.get("mountPoint") == "/"), None)
    if not root or not root.get("device", "").startswith("/dev/md"):
        return None
    confirmed = libcalamares.globalstorage.value("storageRaidInstallPlan")
    try:
        _validate_confirmed_raid(confirmed)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        raise RaidBootPlanError("Cannot revalidate the confirmed RAID1 boot plan: " + str(error)) from error
    if os.path.realpath(root["device"]) != os.path.realpath(confirmed["devicePath"]):
        raise RaidBootPlanError("The root device differs from the confirmed RAID1 plan.")
    array = dict(devicePath=confirmed["devicePath"], uuid=confirmed["uuid"],
                 members=list(confirmed["memberIdentities"]), level="raid1")
    disks = _raid_member_disks(array)
    plan = {"array": array, "disks": disks, "efiDirectories": []}
    if fw_type == "bios":
        plan["biosTargets"] = [_stable_disk_path(disk) for disk in confirmed["biosTargets"]]
        confirmed_disks = {os.path.realpath(disk) for disk in confirmed["diskIdentities"]}
        if (not plan["biosTargets"]
                or any(os.path.realpath(target) not in confirmed_disks
                       for target in plan["biosTargets"])):
            raise RaidBootPlanError("A BIOS boot target differs from the confirmed RAID1 plan.")
    elif fw_type == "efi":
        plan["efiDirectories"] = _efi_boot_directories(disks, partitions)
        if set(plan["efiDirectories"]) != set(confirmed["efiDirectories"]):
            raise RaidBootPlanError("The ESP directories differ from the confirmed RAID1 plan.")
    else:
        raise RaidBootPlanError("The firmware mode is unknown for the RAID boot plan.")

    _configure_target_mdadm(array)
    _regenerate_target_initramfs()
    libcalamares.globalstorage.insert("storageRaidEfiLabels", {})
    libcalamares.globalstorage.insert("storageRaidBootPlan", plan)
    return plan


def get_kernel_line(kernel_type):
    """
    Passes 'kernel_line' to other routine based on configuration file.

    :param kernel_type:
    :return:
    """
    if kernel_type == "fallback":
        if "fallbackKernelLine" in libcalamares.job.configuration:
            return libcalamares.job.configuration["fallbackKernelLine"]
        else:
            return " (fallback)"
    else:
        if "kernelLine" in libcalamares.job.configuration:
            return libcalamares.job.configuration["kernelLine"]
        else:
            return ""


def get_zfs_root():
    """
    Looks in global storage to find the zfs root

    :return: A string containing the path to the zfs root or None if it is not found
    """

    zfs = libcalamares.globalstorage.value("zfsDatasets")

    if not zfs:
        libcalamares.utils.warning("Failed to locate zfs dataset list")
        return None

    # Find the root dataset
    for dataset in zfs:
        try:
            if dataset["mountpoint"] == "/":
                return dataset["zpool"] + "/" + dataset["dsName"]
        except KeyError:
            # This should be impossible
            libcalamares.utils.warning("Internal error handling zfs dataset")
            raise

    return None


def is_btrfs_root(partition):
    """ Returns True if the partition object refers to a btrfs root filesystem

    :param partition: A partition map from global storage
    :return: True if btrfs and root, False otherwise
    """
    return partition["mountPoint"] == "/" and partition["fs"] == "btrfs"


def is_zfs_root(partition):
    """ Returns True if the partition object refers to a zfs root filesystem

    :param partition: A partition map from global storage
    :return: True if zfs and root, False otherwise
    """
    return partition["mountPoint"] == "/" and partition["fs"] == "zfs"


def have_program_in_target(program : str):
    """Returns @c True if @p program is in path in the target"""
    return libcalamares.utils.target_env_call(["/usr/bin/which", program]) == 0


def get_kernel_params(uuid):
    # Configured kernel parameters (default "quiet"), if plymouth installed, add splash
    # screen parameter and then "rw".
    kernel_params = libcalamares.job.configuration.get("kernelParams", ["quiet"])
    if have_program_in_target("plymouth"):
        kernel_params.append("splash")
    kernel_params.append("rw")

    use_systemd_naming = have_program_in_target("dracut") or (libcalamares.utils.target_env_call(["/usr/bin/grep", "-q", "^HOOKS.*systemd", "/etc/mkinitcpio.conf"]) == 0)

    partitions = libcalamares.globalstorage.value("partitions")

    cryptdevice_params = []
    swap_uuid = ""
    swap_outer_mappername = None
    swap_outer_uuid = None

    # Take over swap settings:
    #  - unencrypted swap partition sets swap_uuid
    #  - encrypted root sets cryptdevice_params
    for partition in partitions:
        if partition["fs"] == "linuxswap" and not partition.get("claimed", None):
            # Skip foreign swap
            continue
        has_luks = "luksMapperName" in partition
        if partition["fs"] == "linuxswap" and not has_luks:
            swap_uuid = partition["uuid"]

        if partition["fs"] == "linuxswap" and has_luks:
            swap_outer_mappername = partition["luksMapperName"]
            swap_outer_uuid = partition["luksUuid"]

        if partition["mountPoint"] == "/" and has_luks:
            if use_systemd_naming:
                cryptdevice_params = [f"rd.luks.uuid={partition['luksUuid']}"]
            else:
                cryptdevice_params = [f"cryptdevice=UUID={partition['luksUuid']}:{partition['luksMapperName']}"]
            cryptdevice_params.append(f"root=/dev/mapper/{partition['luksMapperName']}")

    # btrfs and zfs handling
    for partition in partitions:
        # If a btrfs root subvolume wasn't set, it means the root is directly on the partition
        # and this option isn't needed
        if is_btrfs_root(partition):
            btrfs_root_subvolume = libcalamares.globalstorage.value("btrfsRootSubvolume")
            if btrfs_root_subvolume:
                kernel_params.append("rootflags=subvol=" + btrfs_root_subvolume)

        # zfs needs to be told the location of the root dataset
        if is_zfs_root(partition):
            zfs_root_path = get_zfs_root()
            if zfs_root_path is not None:
                kernel_params.append("root=ZFS=" + zfs_root_path)
            else:
                # Something is really broken if we get to this point
                libcalamares.utils.warning("Internal error handling zfs dataset")
                raise Exception("Internal zfs data missing, please contact your distribution")

    if cryptdevice_params:
        kernel_params.extend(cryptdevice_params)
    else:
        kernel_params.append("root=UUID={!s}".format(uuid))

    if swap_uuid:
        kernel_params.append("resume=UUID={!s}".format(swap_uuid))

    if use_systemd_naming and swap_outer_uuid:
        kernel_params.append(f"rd.luks.uuid={swap_outer_uuid}")

    if swap_outer_mappername:
        kernel_params.append(f"resume=/dev/mapper/{swap_outer_mappername}")

    return kernel_params


def create_systemd_boot_conf(installation_root_path, efi_dir, uuid, kernel, kernel_version):
    """
    Creates systemd-boot configuration files based on given parameters.

    :param installation_root_path: A string containing the absolute path to the root of the installation
    :param efi_dir: A string containing the path to the efi dir relative to the root of the installation
    :param uuid: A string containing the UUID of the root volume
    :param kernel: A string containing the path to the kernel relative to the root of the installation
    :param kernel_version: The kernel version string
    """

    # Get the kernel params and write them to /etc/kernel/cmdline
    # This file is used by kernel-install
    kernel_params = " ".join(get_kernel_params(uuid))
    kernel_cmdline_path = os.path.join(installation_root_path, "etc", "kernel")
    os.makedirs(kernel_cmdline_path, exist_ok=True)
    with open(os.path.join(kernel_cmdline_path, "cmdline"), "w") as cmdline_file:
        cmdline_file.write(kernel_params)

    libcalamares.utils.debug(f"Configuring kernel version {kernel_version}")

    # get the machine-id
    with open(os.path.join(installation_root_path, "etc", "machine-id"), 'r') as machineid_file:
        machine_id = machineid_file.read().rstrip('\n')

    # Ensure the directory exists
    machine_dir = os.path.join(installation_root_path + efi_dir, machine_id)
    os.makedirs(machine_dir, exist_ok=True)

    # Call kernel-install for each kernel
    libcalamares.utils.target_env_process_output(["kernel-install",
                                                  "add",
                                                  kernel_version,
                                                  os.path.join("/", kernel)])


def create_loader(loader_path, installation_root_path):
    """
    Writes configuration for loader.

    :param loader_path: The absolute path to the loader.conf file
    :param installation_root_path: The path to the root of the target installation
    """

    # get the machine-id
    with open(os.path.join(installation_root_path, "etc", "machine-id"), 'r') as machineid_file:
        machine_id = machineid_file.read().rstrip('\n')

    try:
        loader_entries = libcalamares.job.configuration["loaderEntries"]
    except KeyError:
        libcalamares.utils.debug("No aditional loader entries found in config")
        loader_entries = []
        pass

    lines = [f"default {machine_id}*"]

    lines.extend(loader_entries)

    with open(loader_path, 'w') as loader_file:
        for line in lines:
            loader_file.write(line + "\n")


class SuffixIterator(object):
    """
    Wrapper for one of the "generator" classes below to behave like
    a proper Python iterator. The iterator is initialized with a
    maximum number of attempts to generate a new suffix.
    """

    def __init__(self, attempts, generator):
        self.generator = generator
        self.attempts = attempts
        self.counter = 0

    def __iter__(self):
        return self

    def __next__(self):
        self.counter += 1
        if self.counter <= self.attempts:
            return self.generator.next()
        raise StopIteration


class serialEfi(object):
    """
    EFI Id generator that appends a serial number to the given name.
    """

    def __init__(self, name):
        self.name = name
        # So the first call to next() will bump it to 0
        self.counter = -1

    def next(self):
        self.counter += 1
        if self.counter > 0:
            return "{!s}{!s}".format(self.name, self.counter)
        else:
            return self.name


def render_in_base(value, base_values, length=-1):
    """
    Renders @p value in base-N, where N is the number of
    items in @p base_values. When rendering, use the items
    of @p base_values (e.g. use "0123456789" to get regular decimal
    rendering, or "ABCDEFGHIJ" for letters-as-numbers 'encoding').

    If length is positive, pads out to at least that long with
    leading "zeroes", whatever base_values[0] is.
    """
    if value < 0:
        raise ValueError("Cannot render negative values")
    if len(base_values) < 2:
        raise ValueError("Insufficient items for base-N rendering")
    if length < 1:
        length = 1
    digits = []
    base = len(base_values)
    while value > 0:
        place = value % base
        value = value // base
        digits.append(base_values[place])
    while len(digits) < length:
        digits.append(base_values[0])
    return "".join(reversed(digits))


class randomEfi(object):
    """
    EFI Id generator that appends a random 4-digit hex number to the given name.
    """

    def __init__(self, name):
        self.name = name
        # So the first call to next() will bump it to 0
        self.counter = -1

    def next(self):
        self.counter += 1
        if self.counter > 0:
            import random
            v = random.randint(0, 65535)  # 16 bits
            return "{!s}{!s}".format(self.name, render_in_base(v, "0123456789ABCDEF", 4))
        else:
            return self.name


class phraseEfi(object):
    """
    EFI Id generator that appends a random phrase to the given name.
    """
    words = ("Sun", "Moon", "Mars", "Soyuz", "Falcon", "Kuaizhou", "Gaganyaan")

    def __init__(self, name):
        self.name = name
        # So the first call to next() will bump it to 0
        self.counter = -1

    def next(self):
        self.counter += 1
        if self.counter > 0:
            import random
            desired_length = 1 + self.counter // 5
            v = random.randint(0, len(self.words) ** desired_length)
            return "{!s}{!s}".format(self.name, render_in_base(v, self.words))
        else:
            return self.name


def get_efi_suffix_generator(name):
    """
    Handle EFI bootloader Ids with ${<something>} for suffix-processing.
    """
    if "${" not in name:
        raise ValueError("Misplaced call to get_efi_suffix_generator, no ${}")
    if not name.endswith("}"):
        raise ValueError("Misplaced call to get_efi_suffix_generator, no trailing ${}")
    if name.count("${") > 1:
        raise ValueError("EFI ID {!r} contains multiple generators".format(name))
    import re
    prefix, generator_name = re.match(r"(.*)\${([^}]*)}$", name).groups()
    if generator_name not in ("SERIAL", "RANDOM", "PHRASE"):
        raise ValueError("EFI suffix {!r} is unknown".format(generator_name))

    generator = None
    if generator_name == "SERIAL":
        generator = serialEfi(prefix)
    elif generator_name == "RANDOM":
        generator = randomEfi(prefix)
    elif generator_name == "PHRASE":
        generator = phraseEfi(prefix)
    if generator is None:
        raise ValueError("EFI suffix {!r} is unsupported".format(generator_name))

    return generator


def change_efi_suffix(efi_directory, bootloader_id):
    """
    Returns a label based on @p bootloader_id that is usable within
    @p efi_directory. If there is a ${<something>} suffix marker
    in the given id, tries to generate a unique label.
    """
    if bootloader_id.endswith("}") and "${" in bootloader_id:
        # Do 10 attempts with any suffix generator
        g = SuffixIterator(10, get_efi_suffix_generator(bootloader_id))
    else:
        # Just one attempt
        g = [bootloader_id]

    for candidate_name in g:
        if not os.path.exists(os.path.join(efi_directory, candidate_name)):
            return candidate_name
    return bootloader_id


def efi_label(efi_directory):
    """
    Returns a sanitized label, possibly unique, that can be
    used within @p efi_directory.
    """
    raid_plan = libcalamares.globalstorage.value("storageRaidBootPlan")
    labels = libcalamares.globalstorage.value("storageRaidEfiLabels") or {}
    if raid_plan and efi_directory in labels:
        return labels[efi_directory]
    if "efiBootloaderId" in libcalamares.job.configuration:
        efi_bootloader_id = change_efi_suffix(efi_directory, libcalamares.job.configuration["efiBootloaderId"])
    else:
        branding = libcalamares.globalstorage.value("branding")
        efi_bootloader_id = branding["bootloaderEntryName"]

    label = efi_bootloader_id.translate(file_name_sanitizer)
    if raid_plan:
        labels[efi_directory] = label
        libcalamares.globalstorage.insert("storageRaidEfiLabels", labels)
    return label


def efi_word_size():
    # get bitness of the underlying UEFI
    try:
        sysfile = open("/sys/firmware/efi/fw_platform_size", "r")
        efi_bitness = sysfile.read(2)
    except Exception:
        # if the kernel is older than 4.0, the UEFI bitness likely isn't
        # exposed to the userspace so we assume a 64 bit UEFI here
        efi_bitness = "64"
    return efi_bitness


def efi_boot_next():
    """
    Tell EFI to definitely boot into the just-installed
    system next time.
    """
    boot_mgr = libcalamares.job.configuration["efiBootMgr"]
    boot_entry = None
    efi_bootvars = subprocess.check_output([boot_mgr], universal_newlines=True)
    for line in efi_bootvars.split('\n'):
        if not line:
            continue
        words = line.split()
        if len(words) >= 2 and words[0] == "BootOrder:":
            boot_entry = words[1].split(',')[0]
            break
    if boot_entry:
        subprocess.call([boot_mgr, "-n", boot_entry])


def get_kernels(installation_root_path):
    """
    Gets a list of kernels and associated values for each kernel.  This will work as is for many distros.
    If not, it should be safe to modify it to better support your distro

    :param installation_root_path: A string with the absolute path to the root of the installation

    Returns a list of 3-tuples

    Each 3-tuple contains the kernel, kernel_type and kernel_version
    """
    try:
        kernel_search_path = libcalamares.job.configuration["kernelSearchPath"]
    except KeyError:
        libcalamares.utils.warning("No kernel pattern found in configuration, using '/usr/lib/modules'")
        kernel_search_path = "/usr/lib/modules"
        pass

    kernel_list = []

    try:
        kernel_pattern = libcalamares.job.configuration["kernelPattern"]
    except KeyError:
        libcalamares.utils.warning("No kernel pattern found in configuration, using 'vmlinuz'")
        kernel_pattern = "vmlinuz"
        pass

    # find all the installed kernels
    for root, dirs, files in os.walk(os.path.join(installation_root_path, kernel_search_path.lstrip('/'))):
        for file in files:
            if re.search(kernel_pattern, file):
                rel_root = os.path.relpath(root, installation_root_path)
                kernel_list.append((os.path.join(rel_root, file), "default", os.path.basename(root)))

    return kernel_list


def install_clr_boot_manager():
    """
    Installs clr-boot-manager as the bootloader for EFI systems
    """
    libcalamares.utils.debug("Bootloader: clr-boot-manager")

    installation_root_path = libcalamares.globalstorage.value("rootMountPoint")
    kernel_config_path = os.path.join(installation_root_path, "etc", "kernel")
    os.makedirs(kernel_config_path, exist_ok=True)
    cmdline_path = os.path.join(kernel_config_path, "cmdline")

    # Get the kernel params
    uuid = get_uuid()
    kernel_params = " ".join(get_kernel_params(uuid))

    # Write out the cmdline file for clr-boot-manager
    with open(cmdline_path, "w") as cmdline_file:
        cmdline_file.write(kernel_params)

    check_target_env_call(["clr-boot-manager", "update"])


def install_systemd_boot(efi_directory):
    """
    Installs systemd-boot as bootloader for EFI setups.

    :param efi_directory:
    """
    libcalamares.utils.debug("Bootloader: systemd-boot")
    installation_root_path = libcalamares.globalstorage.value("rootMountPoint")
    install_efi_directory = installation_root_path + efi_directory
    uuid = get_uuid()
    loader_path = os.path.join(install_efi_directory,
                               "loader",
                               "loader.conf")
    subprocess.call(["bootctl",
                     "--path={!s}".format(install_efi_directory),
                     "install"])

    for (kernel, kernel_type, kernel_version) in get_kernels(installation_root_path):
        create_systemd_boot_conf(installation_root_path,
                                 efi_directory,
                                 uuid,
                                 kernel,
                                 kernel_version)

    create_loader(loader_path, installation_root_path)


def get_grub_efi_parameters():
    """
    Returns a 3-tuple of suitable parameters for GRUB EFI installation,
    depending on the host machine architecture. The return is
        - target name
        - grub.efi name
        - boot.efi name
    all three are strings. May return None if there is no suitable
    set for the current machine. May return unsuitable values if the
    host architecture is unknown (e.g. defaults to x86_64).
    """
    import platform
    efi_bitness = efi_word_size()
    cpu_type = platform.machine()

    if efi_bitness == "32":
        # Assume all 32-bitters are legacy x86
        return "i386-efi", "grubia32.efi", "bootia32.efi"
    elif efi_bitness == "64" and cpu_type == "aarch64":
        return "arm64-efi", "grubaa64.efi", "bootaa64.efi"
    elif efi_bitness == "64" and cpu_type == "loongarch64":
        return "loongarch64-efi", "grubloongarch64.efi", "bootloongarch64.efi"
    elif efi_bitness == "64":
        # If it's not ARM, must by AMD64
        return "x86_64-efi", "grubx64.efi", "bootx64.efi"
    libcalamares.utils.warning(
        "Could not find GRUB parameters for bits {b} and cpu {c}".format(b=repr(efi_bitness), c=repr(cpu_type)))
    return None


def run_grub_mkconfig(partitions, output_file):
    """
    Runs grub-mkconfig in the target environment

    :param partitions: The partitions list from global storage
    :param output_file: A string containing the path to the generating grub config file
    :return:
    """

    # zfs needs an environment variable set for grub-mkconfig
    if any([is_zfs_root(partition) for partition in partitions]):
        check_target_env_call(["sh", "-c", "ZPOOL_VDEV_NAME_PATH=1 " +
                               libcalamares.job.configuration["grubMkconfig"] + " -o " + output_file])
    else:
        # The input file /etc/default/grub should already be filled out by the
        # grubcfg job module.
        check_target_env_call([libcalamares.job.configuration["grubMkconfig"], "-o", output_file])


def run_grub_install(fw_type, partitions, efi_directory, install_hybrid_grub, boot_loader_install_path=None):
    """
    Runs grub-install in the target environment

    :param fw_type: A string which is "efi" for UEFI installs.  Any other value results in a BIOS install
    :param partitions: The partitions list from global storage
    :param efi_directory: The path of the efi directory relative to the root of the install
    :return:
    """
    libcalamares.utils.debug("run_grub_install------")

    is_zfs = any([is_zfs_root(partition) for partition in partitions])

    # zfs needs an environment variable set for grub
    if is_zfs:
        check_target_env_call(["sh", "-c", "echo ZPOOL_VDEV_NAME_PATH=1 >> /etc/environment"])

    if fw_type == "efi":
        assert efi_directory is not None
        efi_bootloader_id = efi_label(efi_directory)
        efi_target, efi_grub_file, efi_boot_file = get_grub_efi_parameters()

        efi_install_options = ["--target=" + efi_target,
                               "--efi-directory=" + efi_directory,
                               "--bootloader-id=" + efi_bootloader_id,
                               "--force"]
        # A hybrid install may be started while the live system itself was
        # booted in legacy BIOS mode. The ESP can still be populated, but
        # efibootmgr cannot access EFI variables in that environment. The
        # fallback EFI/BOOT file is installed below, so no NVRAM entry is
        # required for this case.
        if install_hybrid_grub and libcalamares.globalstorage.value("firmwareType") != "efi":
            efi_install_options.append("--no-nvram")

        if is_zfs:
            check_target_env_call(["sh", "-c", "ZPOOL_VDEV_NAME_PATH=1 " + libcalamares.job.configuration["grubInstall"]
                                   + " " + " ".join(efi_install_options)])
        else:
            check_target_env_call([libcalamares.job.configuration["grubInstall"]] + efi_install_options)
    else:

        if boot_loader_install_path is None and libcalamares.globalstorage.value("bootLoader") is None and install_hybrid_grub:
            efi_install_path = libcalamares.globalstorage.value("efiSystemPartition")
            if efi_install_path is None or efi_install_path == "":
                efi_install_path = "/boot/efi"
            find_esp_disk_command = f"lsblk -o PKNAME \"$(df --output=source '{efi_install_path}' | tail -n1)\""
            boot_loader_install_path = check_target_env_output(["sh", "-c", find_esp_disk_command]).strip()
            if not "\n" in boot_loader_install_path:
                libcalamares.utils.warning(_("Cannot find the drive containing the EFI system partition!"))
                return
            boot_loader_install_path = "/dev/" + boot_loader_install_path.split("\n")[1]
        elif boot_loader_install_path is None:
            boot_loader = libcalamares.globalstorage.value("bootLoader")
            boot_loader_install_path = boot_loader["installPath"]
            if "stableIdentity" in boot_loader and (not boot_loader["stableIdentity"]
                    or _live_storage_identity(boot_loader_install_path) != boot_loader["stableIdentity"]):
                raise RaidBootPlanError("The BIOS boot disk changed after storage scanning.")
            libcalamares.utils.debug(f"boot_loader_install_path: {boot_loader_install_path}")
            if boot_loader_install_path is None:
                libcalamares.utils.debug(f"boot_loader_install_path-none: {boot_loader_install_path}")
                return
            
        # boot_loader_install_path points to the physical disk to install GRUB
        # to. It should start with "/dev/", and be at least as long as the
        # string "/dev/sda".
        if not boot_loader_install_path.startswith("/dev/") or len(boot_loader_install_path) < 8:
            raise ValueError(f"boot_loader_install_path contains unexpected value '{boot_loader_install_path}'")

        if is_zfs:
            check_target_env_call(["sh", "-c", "ZPOOL_VDEV_NAME_PATH=1 "
                                   + libcalamares.job.configuration["grubInstall"]
                                   + " --target=i386-pc --recheck --force "
                                   + boot_loader_install_path])
        else:
            libcalamares.utils.debug(f"grubInstall-boot_loader_install_path: {boot_loader_install_path}")
            grub_install_options = ["--target=i386-pc", "--recheck", "--force"]
            # A BIOS RAID1 root needs the mdraid modules in GRUB's core image.
            # Without explicitly embedding them, stage1 can print "GRUB" and
            # hang before loading grub.cfg (especially with mdadm metadata 1.x).
            # Keep this scoped to the verified RAID plan so ordinary installs
            # retain the distro's default module set.
            if libcalamares.globalstorage.value("storageRaidBootPlan"):
                grub_install_options.append("--modules=part_gpt mdraid09 mdraid1x")
            grub_install_options.append(boot_loader_install_path)
            check_target_env_call([libcalamares.job.configuration["grubInstall"]] + grub_install_options)


class RecoveryInstallError(RuntimeError):
    pass


RECOVERY_LABEL = "BBTTMS Remote Maintenance"
RECOVERY_EFI = r"\EFI\BBTTMS-Recovery\recovery.efi"
RECOVERY_KERNEL = "boot/x86_64/vmlinuz-linux"
RECOVERY_INITRAMFS = "boot/x86_64/initramfs-linux.img"
RECOVERY_CHECKSUM = "recovery/x86_64/airootfs.sha512"
RECOVERY_LEGACY_CHECKSUM = "x86_64/airootfs.sha512"


def _resolve_recovery_layout(source):
    manifest = (source / "recovery.sha512").read_text(encoding="ascii").splitlines()
    if len(manifest) != 3:
        raise RecoveryInstallError("Invalid Live recovery checksum manifest.")
    for line, name in zip(manifest[:2], (RECOVERY_KERNEL, RECOVERY_INITRAMFS)):
        if not re.fullmatch(r"[0-9a-f]{128}  " + re.escape(name), line):
            raise RecoveryInstallError("Invalid Live recovery checksum manifest.")
    if re.fullmatch(r"[0-9a-f]{128}  " + re.escape(RECOVERY_CHECKSUM), manifest[2]):
        return RECOVERY_CHECKSUM, "recovery/x86_64/airootfs.sfs", "BBTTMS/recovery"
    if re.fullmatch(r"[0-9a-f]{128}  " + re.escape(RECOVERY_LEGACY_CHECKSUM), manifest[2]):
        return RECOVERY_LEGACY_CHECKSUM, "x86_64/airootfs.sfs", "BBTTMS"
    raise RecoveryInstallError("Invalid Live recovery checksum manifest.")


def _copy_verified_recovery(source, destination):
    checksum_rel, sfs_rel, archiso_basedir = _resolve_recovery_layout(source)
    manifest_files = (RECOVERY_KERNEL, RECOVERY_INITRAMFS, checksum_rel)

    for name in (*manifest_files, sfs_rel, "recovery.sha512"):
        target = destination / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source / name, target)

    try:
        subprocess.run(["sha512sum", "--check", "--strict", "--status", "recovery.sha512"],
                       cwd=destination, check=True)
        image_dir = (destination / checksum_rel).parent
        if not re.fullmatch(r"[0-9a-f]{128}  airootfs\.sfs\n",
                            (image_dir / "airootfs.sha512").read_text(encoding="ascii")):
            raise RecoveryInstallError("Invalid Live SquashFS checksum file.")
        subprocess.run(["sha512sum", "--check", "--strict", "--status", "airootfs.sha512"],
                       cwd=image_dir, check=True)
    except subprocess.CalledProcessError as error:
        raise RecoveryInstallError("Live recovery payload failed SHA-512 verification.") from error
    return archiso_basedir


def _efi_order(efibootmgr):
    output = subprocess.check_output([efibootmgr], text=True)
    order = re.search(r"^BootOrder:\s*([0-9A-Fa-f]{4}(?:,[0-9A-Fa-f]{4})*)$", output, re.M)
    if not order:
        raise RecoveryInstallError("Could not read the normal UEFI boot order.")
    entries = dict(re.findall(r"^Boot([0-9A-Fa-f]{4})\*?\s+([^\t\n]+)", output, re.M))
    return order.group(1).upper(), {number.upper(): label.strip() for number, label in entries.items()}


def _mount_matches_device(path, device):
    major_minor = subprocess.check_output(
        ["findmnt", "-nro", "MAJ:MIN", "--mountpoint", str(path)], text=True).strip()
    dev = os.stat(device).st_rdev
    return major_minor == f"{os.major(dev)}:{os.minor(dev)}"


def _install_live_recovery(partitions, recovery, efi_directory, grub_cfg, fw_type="efi", install_hybrid_grub=False):
    source = libcalamares.job.configuration.get("recoveryImageDirectory")
    if not source or not os.path.isabs(source):
        raise RecoveryInstallError("Missing absolute path to the ISO Live recovery image.")
    source = Path(source)
    root = Path(libcalamares.globalstorage.value("rootMountPoint"))

    use_efi = (fw_type == "efi" or bool(install_hybrid_grub))
    host_fw = libcalamares.globalstorage.value("firmwareType") or fw_type
    write_nvram = use_efi and host_fw == "efi"

    if use_efi:
        if not efi_directory:
            efi_directory = "/boot/efi"
        esp = next((p for p in partitions if p.get("mountPoint") == efi_directory), None)
        if esp is None:
            raise RecoveryInstallError("Could not find the EFI system partition in the partition plan.")
        disk = _target_parent_disk(esp["device"])
        if recovery.get("fs") != "ext4" or not recovery.get("claimed") or (
                _target_parent_disk(recovery["device"]) != disk):
            raise RecoveryInstallError("The recovery filesystem and EFI partition are not on the planned disk.")
    else:
        root_part = next((p for p in partitions if p.get("mountPoint") == "/"), None)
        if root_part is None:
            raise RecoveryInstallError("Could not find the root partition in the partition plan.")
        disk = _target_parent_disk(root_part["device"])
        if recovery.get("fs") != "ext4" or not recovery.get("claimed") or (
                _target_parent_disk(recovery["device"]) != disk):
            raise RecoveryInstallError("The recovery filesystem and root partition are not on the planned disk.")

    recovery_uuid = recovery.get("uuid", "")
    actual_uuid = subprocess.check_output(
        ["blkid", "-p", "-s", "UUID", "-o", "value", recovery["device"]], text=True).strip()
    if (not re.fullmatch(r"[0-9a-f]{8}(?:-[0-9a-f]{4}){3}-[0-9a-f]{12}", recovery_uuid)
            or actual_uuid != recovery_uuid):
        raise RecoveryInstallError("The recovery filesystem UUID does not match the partition plan.")

    efi_dir = None
    esp_number = None
    if use_efi:
        esp_path = root / efi_directory.lstrip("/")
        if not _mount_matches_device(esp_path, esp["device"]):
            raise RecoveryInstallError("The target EFI mount does not match the partition plan.")
        esp_number = subprocess.check_output(
            ["lsblk", "-nro", "PARTN", esp["device"]], text=True).strip()
        if not esp_number.isdecimal():
            raise RecoveryInstallError("Could not determine the target EFI partition number.")
        efi_parent = Path(vfat_correct_case(esp_path, "EFI"))
        efi_dir = efi_parent / "BBTTMS-Recovery"

    search = f"search --no-floppy --fs-uuid --set=recovery {recovery_uuid}"
    load_config = f"""insmod part_gpt
insmod part_msdos
insmod ext2
insmod search_fs_uuid
if {search}; then
    configfile ($recovery)/boot/grub/grub.cfg
else
    echo 'BBTTMS recovery partition is unavailable.'
fi
"""
    grub_script = root / "etc/grub.d/42_bbttms_recovery"
    output = root / grub_cfg.lstrip("/")
    output.parent.mkdir(parents=True, exist_ok=True)
    efibootmgr = libcalamares.job.configuration.get("efiBootMgr", "efibootmgr")
    entry = None
    published_efi = False
    published_script = False
    try:
        with tempfile.TemporaryDirectory(prefix="bbttms-recovery-") as temp:
            stage = Path(temp)
            # Keep the mount outside TemporaryDirectory so cleanup cannot
            # recurse into the recovery filesystem if unmounting fails.
            mount = Path(tempfile.mkdtemp(prefix="bbttms-recovery-mount-"))
            mounted = False
            try:
                subprocess.run(["mount", "-t", "ext4", "-o", "nosuid,nodev,noexec",
                                "--", recovery["device"], str(mount)], check=True)
                mounted = True
                if not _mount_matches_device(mount, recovery["device"]):
                    raise RecoveryInstallError("The recovery mount does not match the partition plan.")
                archiso_basedir = _copy_verified_recovery(source, mount / "BBTTMS")
                maintenance_cfg = f"""insmod part_gpt
insmod part_msdos
insmod ext2
insmod search_fs_uuid
set timeout=0
set default=0
menuentry '{RECOVERY_LABEL}' {{
    {search}
    linux ($recovery)/BBTTMS/{RECOVERY_KERNEL} archisobasedir={archiso_basedir} archisosearchuuid={recovery_uuid} copytoram=n cow_spacesize=4G checksum=y
    initrd ($recovery)/BBTTMS/{RECOVERY_INITRAMFS}
}}
"""
                config = mount / "boot/grub/grub.cfg"
                config.parent.mkdir(parents=True, exist_ok=True)
                config.write_text(maintenance_cfg, encoding="ascii")
                subprocess.run(["grub-script-check", str(config)], check=True)
            finally:
                if mounted:
                    subprocess.run(["umount", "--", str(mount)], check=True)
                mount.rmdir()

            if use_efi:
                embedded = stage / "embedded.cfg"
                embedded.write_text(load_config, encoding="ascii")
                subprocess.run(["grub-script-check", str(embedded)], check=True)
                efi_file = stage / "recovery.efi"
                subprocess.run(["grub-mkstandalone", "-O", "x86_64-efi",
                                "--modules=part_gpt part_msdos ext2 search_fs_uuid configfile linux normal",
                                "-o", str(efi_file),
                                f"boot/grub/grub.cfg={embedded}"], check=True)
                efi_dir.mkdir()
                published_efi = True
                shutil.copyfile(efi_file, efi_dir / "recovery.efi")

        with grub_script.open("x", encoding="ascii") as script:
            published_script = True
            script.write(f"#!/bin/sh\ncat <<'GRUB_EOF'\nmenuentry '{RECOVERY_LABEL}' {{\n"
                         f"{load_config}}}\nGRUB_EOF\n")
        grub_script.chmod(0o755)
        with tempfile.TemporaryDirectory(prefix=".recovery-", dir=output.parent) as temp:
            staged_cfg = Path(temp) / output.name
            run_grub_mkconfig(partitions, "/" + str(staged_cfg.relative_to(root)))
            if f"menuentry '{RECOVERY_LABEL}'" not in staged_cfg.read_text(encoding="utf-8"):
                raise RecoveryInstallError("GRUB did not include the verified Live recovery entry.")

            if write_nvram:
                order, existing = _efi_order(efibootmgr)
                stale = sorted(number for number, label in existing.items() if label == RECOVERY_LABEL)
                for old_entry in stale:
                    subprocess.run([efibootmgr, "--bootnum", old_entry, "--delete-bootnum"], check=False)
                if stale:
                    order, before = _efi_order(efibootmgr)
                else:
                    before = existing
                result = subprocess.run(
                    [efibootmgr, "--create-only", "--disk", disk, "--part", esp_number,
                     "--label", RECOVERY_LABEL, "--loader", RECOVERY_EFI], capture_output=True, text=True)
                _, after = _efi_order(efibootmgr)
                created = [number for number in after.keys() - before.keys() if after[number] == RECOVERY_LABEL]
                if len(created) == 1:
                    entry = created[0]
                if result.returncode or entry is None:
                    raise RecoveryInstallError("Could not create the UEFI maintenance entry. " + result.stderr.strip())
                remaining_order = [
                    number for number in order.split(",")
                    if number and number not in stale and number != entry
                ]
                subprocess.run([efibootmgr, "--bootorder", ",".join(remaining_order + [entry])], check=True)
            staged_cfg.replace(output)
    except Exception:
        if entry is not None:
            subprocess.run([efibootmgr, "--bootnum", entry, "--delete-bootnum"], check=False)
        if published_script:
            grub_script.unlink()
        if published_efi:
            shutil.rmtree(efi_dir)
        raise


def install_grub(efi_directory, fw_type, install_hybrid_grub, _raid_single=False):
    """
    Installs grub as bootloader, either in pc or efi mode.

    :param efi_directory:
    :param fw_type:
    :param install_hybrid_grub:
    """
    # get the partition from global storage
    partitions = libcalamares.globalstorage.value("partitions")
    if not partitions:
        libcalamares.utils.warning(_("Failed to install grub, no partitions defined in global storage"))
        return

    if fw_type != "bios" and fw_type != "efi":
        raise ValueError("fw_type must be 'bios' or 'efi'")

    raid_plan = None if _raid_single else libcalamares.globalstorage.value("storageRaidBootPlan")
    if raid_plan and fw_type == "efi" and len(raid_plan.get("efiDirectories", [])) > 1:
        if not libcalamares.job.configuration.get("installEFIFallback", True):
            raise RaidBootPlanError("RAID1 requires an EFI fallback file on every ESP.")
        for raid_efi_directory in raid_plan["efiDirectories"]:
            _validate_confirmed_raid(libcalamares.globalstorage.value("storageRaidInstallPlan"))
            install_grub(raid_efi_directory, fw_type, install_hybrid_grub, True)
        _install_raid_efi_sync(raid_plan, partitions)
        return

    efi_target = None
    if fw_type == "efi" or install_hybrid_grub:
        libcalamares.utils.debug("Bootloader: grub (efi)")
        libcalamares.utils.debug(f"install_hybrid_grub: {install_hybrid_grub}")
        installation_root_path = libcalamares.globalstorage.value("rootMountPoint")
        install_efi_directory = installation_root_path + efi_directory

        if not os.path.isdir(install_efi_directory):
            os.makedirs(install_efi_directory)

        efi_bootloader_id = efi_label(efi_directory)

        efi_target, efi_grub_file, efi_boot_file = get_grub_efi_parameters()

        run_grub_install("efi", partitions, efi_directory, install_hybrid_grub)

        # VFAT is weird, see issue CAL-385
        install_efi_directory_firmware = (vfat_correct_case(
            install_efi_directory,
            "EFI"))
        if not os.path.exists(install_efi_directory_firmware):
            os.makedirs(install_efi_directory_firmware)

        # there might be several values for the boot directory
        # most usual they are boot, Boot, BOOT

        install_efi_boot_directory = (vfat_correct_case(
            install_efi_directory_firmware,
            "boot"))
        if not os.path.exists(install_efi_boot_directory):
            os.makedirs(install_efi_boot_directory)

        # Workaround for some UEFI firmwares
        fallback = "installEFIFallback"
        libcalamares.utils.debug("UEFI Fallback: " + str(libcalamares.job.configuration.get(fallback, "<unset>")))
        if libcalamares.job.configuration.get(fallback, True):
            libcalamares.utils.debug("  .. installing '{!s}' fallback firmware".format(efi_boot_file))
            efi_file_source = os.path.join(install_efi_directory_firmware,
                                           efi_bootloader_id,
                                           efi_grub_file)
            efi_file_target = os.path.join(install_efi_boot_directory, efi_boot_file)

            shutil.copy2(efi_file_source, efi_file_target)
    if fw_type == "bios" or install_hybrid_grub:
        libcalamares.utils.debug("Bootloader: grub (bios)")
        bios_targets = raid_plan.get("biosTargets", []) if raid_plan else []
        if bios_targets:
            for target in bios_targets:
                _validate_confirmed_raid(libcalamares.globalstorage.value("storageRaidInstallPlan"))
                run_grub_install("bios", partitions, efi_directory, install_hybrid_grub, target)
        else:
            run_grub_install("bios", partitions, efi_directory, install_hybrid_grub)

    grub_cfg = libcalamares.job.configuration["grubCfg"]
    recovery = [p for p in partitions if p.get("recovery")]
    if recovery:
        use_efi = (fw_type == "efi" or bool(install_hybrid_grub))
        if len(recovery) != 1 or raid_plan or (use_efi and efi_target != "x86_64-efi"):
            raise RecoveryInstallError("Invalid partition or firmware plan for independent Live recovery.")
        _install_live_recovery(partitions, recovery[0], efi_directory, grub_cfg, fw_type, install_hybrid_grub)
    else:
        run_grub_mkconfig(partitions, grub_cfg)


def install_secureboot(efi_directory):
    """
    Installs the secureboot shim in the system by calling efibootmgr.
    """
    efi_bootloader_id = efi_label(efi_directory)

    installation_root_path = libcalamares.globalstorage.value("rootMountPoint")
    install_efi_directory = installation_root_path + efi_directory

    if efi_word_size() == "64":
        install_efi_bin = "shimx64.efi"
    elif efi_word_size() == "32":
        install_efi_bin = "shimia32.efi"
    else:
        libcalamares.utils.warning(f"Unknown efi word size of {efi_word_size()} found")
        return None

    # Copied, roughly, from openSUSE's install script,
    # and pythonified. *disk* is something like /dev/sda,
    # while *drive* may return "(disk/dev/sda,gpt1)" ..
    # we're interested in the numbers in the second part
    # of that tuple.
    efi_drive = subprocess.check_output([
        libcalamares.job.configuration["grubProbe"],
        "-t", "drive", "--device-map=", install_efi_directory]).decode("ascii")
    efi_disk = subprocess.check_output([
        libcalamares.job.configuration["grubProbe"],
        "-t", "disk", "--device-map=", install_efi_directory]).decode("ascii")

    efi_drive_partition = efi_drive.replace("(", "").replace(")", "").split(",")[1]
    # Get the first run of digits from the partition
    efi_partition_number = None
    c = 0
    start = None
    while c < len(efi_drive_partition):
        if efi_drive_partition[c].isdigit() and start is None:
            start = c
        if not efi_drive_partition[c].isdigit() and start is not None:
            efi_partition_number = efi_drive_partition[start:c]
            break
        c += 1
    if efi_partition_number is None:
        raise ValueError("No partition number found for %s" % install_efi_directory)

    subprocess.call([
        libcalamares.job.configuration["efiBootMgr"],
        "-c",
        "-w",
        "-L", efi_bootloader_id,
        "-d", efi_disk,
        "-p", efi_partition_number,
        "-l", install_efi_directory + "/" + install_efi_bin])

    efi_boot_next()

    # The input file /etc/default/grub should already be filled out by the
    # grubcfg job module.
    check_target_env_call([libcalamares.job.configuration["grubMkconfig"],
                           "-o", os.path.join(efi_directory, "EFI",
                                              efi_bootloader_id, "grub.cfg")])


def vfat_correct_case(parent, name):
    for candidate in os.listdir(parent):
        if name.lower() == candidate.lower():
            return os.path.join(parent, candidate)
    return os.path.join(parent, name)


def efi_partitions(efi_boot_path):
    """
    The (one) partition mounted on @p efi_boot_path, or an empty list.
    """
    return [p for p in libcalamares.globalstorage.value("partitions") if p["mountPoint"] == efi_boot_path]


def update_refind_config(efi_directory, installation_root_path):
    """
    :param efi_directory: The path to the efi directory relative to the root
    :param installation_root_path: The path to the root of the installation
    """
    try:
        kernel_list = libcalamares.job.configuration["refindKernelList"]
    except KeyError:
        libcalamares.utils.warning('refindKernelList not set.  Skipping updating refind.conf')
        return

    # Update the config in the file
    for line in fileinput.input(installation_root_path + efi_directory + "/EFI/refind/refind.conf", inplace=True):
        line = line.strip()
        if line.startswith("#extra_kernel_version_strings") or line.startswith("extra_kernel_version_strings"):
            line = line.lstrip("#")
            for kernel in kernel_list:
                if kernel not in line:
                    line += "," + kernel
        print(line)


def install_refind(efi_directory):
    try:
        installation_root_path = libcalamares.globalstorage.value("rootMountPoint")
    except KeyError:
        libcalamares.utils.warning('Global storage value "rootMountPoint" missing')

    install_efi_directory = installation_root_path + efi_directory
    uuid = get_uuid()
    kernel_params = " ".join(get_kernel_params(uuid))
    conf_path = os.path.join(installation_root_path, "boot/refind_linux.conf")

    check_target_env_call(["refind-install"])

    with open(conf_path, "r") as refind_file:
        filedata = [x.strip() for x in refind_file.readlines()]

    with open(conf_path, 'w') as refind_file:
        for line in filedata:
            if line.startswith('"Boot with standard options"'):
                line = f'"Boot with standard options"    "{kernel_params}"'
            elif line.startswith('"Boot to single-user mode"'):
                line = f'"Boot to single-user mode"    "{kernel_params}" single'
            refind_file.write(line + "\n")

    update_refind_config(efi_directory, installation_root_path)


def prepare_bootloader(fw_type, install_hybrid_grub):
    """
    Prepares bootloader.
    Based on value 'efi_boot_loader', it either calls systemd-boot
    or grub to be installed.

    :param fw_type:
    :return:
    """

    # Get the boot loader selection from global storage if it is set in the config file.
    # A BIOS-only configuration historically omitted efiBootLoader; GRUB is the
    # only supported BIOS path and must still be initialized explicitly.
    gs_name = libcalamares.job.configuration.get("efiBootLoaderVar")
    if gs_name:
        if libcalamares.globalstorage.contains(gs_name):
            efi_boot_loader = libcalamares.globalstorage.value(gs_name)
        else:
            libcalamares.utils.warning(
                f"Specified global storage value not found in global storage")
            return None
    else:
        efi_boot_loader = libcalamares.job.configuration.get("efiBootLoader")
        if not efi_boot_loader:
            if fw_type == "efi" or install_hybrid_grub:
                libcalamares.utils.warning("Configuration missing both efiBootLoader and efiBootLoaderVar on an EFI-enabled "
                                           "system, bootloader not installed")
                return None
            efi_boot_loader = "grub"

    # If the user has selected not to install bootloader, bail out here
    if efi_boot_loader.casefold() == "none":
        libcalamares.utils.debug("Skipping bootloader installation since no bootloader was selected")
        return None

    efi_directory = libcalamares.globalstorage.value("efiSystemPartition")

    if efi_boot_loader == "clr-boot-manager":
        if fw_type != "efi":
            # Grub has to be installed first on non-EFI systems
            install_grub(efi_directory, fw_type, install_hybrid_grub)
        install_clr_boot_manager()
    elif efi_boot_loader == "systemd-boot" and fw_type == "efi":
        install_systemd_boot(efi_directory)
    elif efi_boot_loader == "sb-shim" and fw_type == "efi":
        install_secureboot(efi_directory)
    elif efi_boot_loader == "refind" and fw_type == "efi":
        install_refind(efi_directory)
    elif efi_boot_loader == "grub" or fw_type != "efi":
        install_grub(efi_directory, fw_type, install_hybrid_grub)
    else:
        libcalamares.utils.debug("WARNING: the combination of "
                                 "boot-loader '{!s}' and firmware '{!s}' "
                                 "is not supported.".format(efi_boot_loader, fw_type))


def install_hybrid_grub_enabled():
    """Return the UI choice when present, otherwise the module default."""
    install_hybrid_grub = libcalamares.globalstorage.value("installHybridGRUB")
    if install_hybrid_grub is None:
        install_hybrid_grub = libcalamares.job.configuration.get("installHybridGRUB", False)
    return bool(install_hybrid_grub)


def _run():
    """
    Starts procedure and passes 'fw_type' to other routine.

    :return:
    """

    fw_type = libcalamares.globalstorage.value("firmwareType")
    boot_loader = libcalamares.globalstorage.value("bootLoader")

    install_hybrid_grub = install_hybrid_grub_enabled()
    efi_boot_loader = libcalamares.job.configuration.get("efiBootLoader", "")

    if install_hybrid_grub == True and efi_boot_loader != "grub":
        raise ValueError(f"efi_boot_loader '{efi_boot_loader}' is illegal when install_hybrid_grub is 'true'!")

    if boot_loader is None and fw_type != "efi":
        libcalamares.utils.warning("Non-EFI system, and no bootloader is set.")
        return None

    partitions = libcalamares.globalstorage.value("partitions")
    if fw_type == "efi":
        efi_system_partition = libcalamares.globalstorage.value("efiSystemPartition")
        esp_found = [p for p in partitions if p["mountPoint"] == efi_system_partition]
        if not esp_found:
            libcalamares.utils.warning("EFI system, but nothing mounted on {!s}".format(efi_system_partition))
            return None

    try:
        raid_plan = prepare_raid_boot_plan(fw_type, partitions)
        if raid_plan and efi_boot_loader not in ("", "grub"):
            raise RaidBootPlanError("Only GRUB has a validated multi-target RAID1 boot path.")
    except RaidBootPlanError as e:
        libcalamares.utils.warning(str(e))
        return (_("RAID boot configuration error"), str(e))
    except Exception as e:
        details = traceback.format_exc()
        libcalamares.utils.warning(details)
        return (_("Bootloader script error"), "{}: {}".format(type(e).__name__, e))

    try:
        prepare_bootloader(fw_type, install_hybrid_grub)
    except RecoveryInstallError as e:
        return (_("Live recovery installation error"), str(e))
    except RaidBootPlanError as e:
        return (_("RAID boot configuration error"), str(e))
    except subprocess.CalledProcessError as e:
        libcalamares.utils.warning(str(e))
        libcalamares.utils.debug("stdout:" + str(e.stdout))
        libcalamares.utils.debug("stderr:" + str(e.stderr))
        return (_("Bootloader installation error"),
                _("The bootloader could not be installed. The installation command <pre>{!s}</pre> returned error "
                  "code {!s}.")
                .format(e.cmd, e.returncode))
    except Exception as e:
        details = traceback.format_exc()
        libcalamares.utils.warning(details)
        return (_("Bootloader script error"), "{}: {}".format(type(e).__name__, e))

    return None


def run():
    """Run the bootloader job and always return an actionable Python error."""
    try:
        return _run()
    except Exception as e:
        details = traceback.format_exc()
        libcalamares.utils.warning(details)
        return (_("Bootloader script error"), "{}: {}".format(type(e).__name__, e))
