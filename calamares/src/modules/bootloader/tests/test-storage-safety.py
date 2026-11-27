"""Regression tests without root privileges, chroots, or block-device access."""
import ast
import contextlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import traceback
import uuid as uuidlib
from types import SimpleNamespace
import unittest
from unittest.mock import patch

SOURCE = Path(__file__).resolve().parents[1] / 'main.py'


def load_functions(storage, configuration, calls):
    tree = ast.parse(SOURCE.read_text())
    # Run the real function bodies without loading the Calamares application.
    body = [node for node in tree.body if isinstance(node, (ast.FunctionDef, ast.ClassDef))
            or isinstance(node, ast.Assign) and any(
                isinstance(t, ast.Name) and (t.id == 'RAID_EFI_SYNC_SCRIPT' or t.id.startswith('RECOVERY_'))
                for t in node.targets)]
    lc = SimpleNamespace(globalstorage=SimpleNamespace(value=storage.get, insert=storage.__setitem__),
                         job=SimpleNamespace(configuration=configuration),
                         utils=SimpleNamespace(debug=lambda *args: None, warning=lambda *args: None,
                                               target_env_call=lambda args: calls.append(args) or 0))
    namespace = dict(os=os, re=re, shutil=shutil, subprocess=subprocess, json=json,
                     traceback=traceback, uuidlib=uuidlib, Path=Path, tempfile=tempfile,
                     libcalamares=lc, check_target_env_call=calls.append, _=lambda s: s)
    exec(compile(ast.Module(body=body, type_ignores=[]), str(SOURCE), 'exec'), namespace)
    return namespace


class BootloaderSafetyTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.calls = []
        self.storage = {'rootMountPoint': self.temp.name, 'bootLoader': {'installPath': '/dev/sda'}}
        self.config = {'grubInstall': 'grub-install', 'raid1EfiDirectories': ['/boot/efi', '/boot/efi2']}
        self.n = load_functions(self.storage, self.config, self.calls)
        self.n['is_zfs_root'] = lambda p: False
        self.n['_partition_target_disk'] = lambda p: p['disk']

    def test_bios_preserves_each_explicit_disk(self):
        for disk in ('/dev/disk/by-id/ata-A', '/dev/disk/by-id/ata-B'):
            self.n['run_grub_install']('bios', [], None, False, disk)
        self.assertEqual([call[-1] for call in self.calls],
                         ['/dev/disk/by-id/ata-A', '/dev/disk/by-id/ata-B'])

    def test_bios_raid_embeds_mdraid_modules_in_each_core_image(self):
        self.storage['storageRaidBootPlan'] = {'biosTargets': ['/dev/sda', '/dev/sdb']}
        for disk in ('/dev/sda', '/dev/sdb'):
            self.n['run_grub_install']('bios', [], None, False, disk)
        self.assertEqual([call[-2] for call in self.calls],
                         ['--modules=part_gpt mdraid09 mdraid1x',
                          '--modules=part_gpt mdraid09 mdraid1x'])

    def test_bios_explicit_disk_does_not_require_global_bootloader(self):
        self.storage['bootLoader'] = None
        self.n['run_grub_install']('bios', [], None, False, '/dev/disk/by-id/ata-B')
        self.assertEqual(self.calls[0][-1], '/dev/disk/by-id/ata-B')

    def test_whole_disk_raid_member_is_its_own_parent_disk(self):
        self.n['check_target_env_output'] = lambda command: "\n" if "PKNAME" in command else "disk\n"
        self.assertEqual(self.n['_target_parent_disk']('/dev/sdb'), '/dev/sdb')

    def test_ordinary_bios_retains_global_target(self):
        self.n['run_grub_install']('bios', [], None, False)
        self.assertEqual(self.calls[0][-1], '/dev/sda')

    def test_hybrid_efi_install_from_bios_does_not_use_nvram(self):
        self.storage['firmwareType'] = 'bios'
        self.n['efi_label'] = lambda directory: 'BBT-TMS-OS'
        self.n['get_grub_efi_parameters'] = lambda: ('x86_64-efi', 'grubx64.efi', 'BOOTX64.EFI')
        self.n['run_grub_install']('efi', [], '/boot/efi', True)
        self.assertIn('--no-nvram', self.calls[0])

    def test_hybrid_efi_install_from_uefi_registers_nvram(self):
        self.storage['firmwareType'] = 'efi'
        self.n['efi_label'] = lambda directory: 'BBT-TMS-OS'
        self.n['get_grub_efi_parameters'] = lambda: ('x86_64-efi', 'grubx64.efi', 'BOOTX64.EFI')
        self.n['run_grub_install']('efi', [], '/boot/efi', True)
        self.assertNotIn('--no-nvram', self.calls[0])

    def test_vmware_disk_identity_matches_partition_scan(self):
        machine_uuid = '564d6f1a-2c3b-4d5e-8f90-112233445566'
        slot = 'pci-0000:00:10.0-scsi-0:0:0:0'
        self.assertEqual(
            self.n['_virtual_disk_identity']('VMware, Inc.', 'VMware Virtual Platform', machine_uuid, slot),
            'vm-slot:{}:{}'.format(machine_uuid, slot))
        self.assertEqual(self.n['_virtual_disk_identity']('Physical Vendor', 'Workstation', machine_uuid, slot), '')

    def test_vmware_slot_path_is_stable_without_by_id(self):
        machine_uuid = '564d6f1a-2c3b-4d5e-8f90-112233445566'
        slot = 'pci-0000:00:10.0-scsi-0:0:1:0'
        candidate = '/dev/disk/by-path/' + slot
        identity = 'vm-slot:{}:{}'.format(machine_uuid, slot)
        values = {'/sys/class/dmi/id/sys_vendor': 'VMware, Inc.',
                  '/sys/class/dmi/id/product_name': 'VMware Virtual Platform',
                  '/sys/class/dmi/id/product_uuid': machine_uuid}
        self.n['_read_sysfs_value'] = lambda path: values.get(path, '')
        self.n['_live_storage_identity'] = lambda node: identity
        with patch('os.path.isdir', side_effect=lambda path: path in ('/dev/disk/by-id', '/dev/disk/by-path')), \
             patch('os.listdir', side_effect=lambda path: [] if path.endswith('by-id') else [slot]), \
             patch('os.path.realpath', side_effect=lambda path: '/dev/sdb' if path in ('/dev/sdb', candidate) else path):
            self.assertEqual(self.n['_stable_disk_path']('/dev/sdb'), candidate)

    def test_unreadable_vmware_wwid_is_treated_as_unavailable(self):
        with patch('builtins.open', side_effect=OSError(6, 'No such device or address')):
            self.assertEqual(self.n['_read_sysfs_value']('/sys/class/block/sda/device/wwid'), '')

    def test_bios_without_efi_bootloader_setting_defaults_to_grub(self):
        self.storage.update(firmwareType='bios', partitions=[{'mountPoint': '/', 'device': '/dev/sda1'}])
        self.config.pop('efiBootLoader', None)
        calls = []
        self.n['install_grub'] = lambda directory, firmware, hybrid: calls.append((directory, firmware, hybrid))
        self.n['prepare_bootloader']('bios', False)
        self.assertEqual(calls, [(None, 'bios', False)])

    def test_ui_hybrid_choice_overrides_disabled_configuration(self):
        self.config['installHybridGRUB'] = False
        self.storage['installHybridGRUB'] = True
        self.assertTrue(self.n['install_hybrid_grub_enabled']())

    def test_hybrid_configuration_is_fallback_without_ui_choice(self):
        self.config['installHybridGRUB'] = True
        self.storage.pop('installHybridGRUB', None)
        self.assertTrue(self.n['install_hybrid_grub_enabled']())

    def test_run_reports_preflight_programming_error(self):
        self.storage.update(firmwareType='bios', partitions=[])
        self.config.update(installHybridGRUB=True, efiBootLoader='systemd-boot')
        result = self.n['run']()
        self.assertEqual(result[0], 'Bootloader script error')
        self.assertIn('ValueError', result[1])

    def test_plain_fat_is_not_an_esp(self):
        self.assertFalse(self.n['_is_efi_system_partition']({'fs': 'fat32', 'parttype': 'ordinary-data'}))
        self.assertFalse(self.n['_is_efi_system_partition']({'fs': 'ext4', 'parttype': 'c12a7328-f81f-11d2-ba4b-00a0c93ec93b'}))

    def esps(self):
        return [dict(disk=disk, mountPoint=directory, uuid='uuid-' + disk, fs='fat32',
                     parttype='c12a7328-f81f-11d2-ba4b-00a0c93ec93b')
                for disk, directory in [('A', '/boot/efi'), ('B', '/boot/efi2')]]

    def test_independent_esps_are_accepted(self):
        self.assertEqual(self.n['_efi_boot_directories'](['A', 'B'], self.esps()), ['/boot/efi', '/boot/efi2'])

    def test_missing_esp_uuid_is_rejected(self):
        esps = self.esps()
        esps[1]['uuid'] = ''
        with self.assertRaises(self.n['RaidBootPlanError']):
            self.n['_efi_boot_directories'](['A', 'B'], esps)

    def test_mkinitcpio_adds_raid_before_filesystems(self):
        directory = Path(self.temp.name) / 'etc'
        directory.mkdir()
        config = directory / 'mkinitcpio.conf'
        config.write_text('HOOKS=(base udev block filesystems fsck)\n')
        self.n['have_program_in_target'] = lambda program: program == 'mkinitcpio'
        self.n['_regenerate_target_initramfs']()
        self.n['_regenerate_target_initramfs']()
        self.assertEqual(config.read_text().count('mdadm_udev'), 1)
        self.assertIn('block mdadm_udev filesystems', config.read_text())
        self.assertEqual(self.calls, [['mkinitcpio', '-P'], ['mkinitcpio', '-P']])

    def test_mkinitcpio_ambiguous_config_stops_before_build(self):
        directory = Path(self.temp.name) / 'etc'
        directory.mkdir()
        (directory / 'mkinitcpio.conf').write_text('HOOKS=($custom_hooks)\n')
        self.n['have_program_in_target'] = lambda program: program == 'mkinitcpio'
        with self.assertRaises(self.n['RaidBootPlanError']):
            self.n['_regenerate_target_initramfs']()
        self.assertEqual(self.calls, [])

    def test_missing_confirmed_plan_stops_before_target_configuration(self):
        root = [{'mountPoint': '/', 'device': '/dev/md0'}]
        with self.assertRaises(self.n['RaidBootPlanError']):
            self.n['prepare_raid_boot_plan']('bios', root)
        self.assertEqual(self.calls, [])

    def test_changed_member_is_rejected(self):
        confirmed = {'uuid': 'array', 'memberIdentities': {'/dev/sda2': 'wwid:old'},
                     'diskIdentities': {'/dev/sda': 'wwid:old'}}
        self.n['_live_storage_identity'] = lambda node: 'wwid:replacement'
        with self.assertRaises(self.n['RaidBootPlanError']):
            self.n['_validate_confirmed_raid'](confirmed)

    def test_confirmed_bios_plan_uses_all_physical_disks(self):
        confirmed = dict(devicePath='/dev/md0', uuid='array',
                         memberIdentities={'/dev/sda2': 'A', '/dev/sdb2': 'B'},
                         diskIdentities={'/dev/sda': 'DA', '/dev/sdb': 'DB'},
                         biosTargets=['/dev/sda', '/dev/sdb'])
        self.storage['storageRaidInstallPlan'] = confirmed
        self.n['_validate_confirmed_raid'] = lambda plan: None
        self.n['_raid_member_disks'] = lambda array: ['/dev/sda', '/dev/sdb']
        self.n['_stable_disk_path'] = lambda disk: disk
        self.n['_configure_target_mdadm'] = lambda array: None
        self.n['_regenerate_target_initramfs'] = lambda: None
        plan = self.n['prepare_raid_boot_plan']('bios', [{'mountPoint': '/', 'device': '/dev/md0'}])
        self.assertEqual(plan['biosTargets'], ['/dev/sda', '/dev/sdb'])

    def test_confirmed_bios_plan_accepts_explicit_external_boot_disk(self):
        confirmed = dict(devicePath='/dev/md0', uuid='array',
                         memberIdentities={'/dev/sdb': 'B', '/dev/sdc': 'C'},
                         diskIdentities={'/dev/sdb': 'B', '/dev/sdc': 'C', '/dev/sda': 'A'},
                         biosTargets=['/dev/sda'])
        self.storage['storageRaidInstallPlan'] = confirmed
        self.n['_validate_confirmed_raid'] = lambda plan: None
        self.n['_raid_member_disks'] = lambda array: ['/dev/sdb', '/dev/sdc']
        self.n['_stable_disk_path'] = lambda disk: disk
        self.n['_configure_target_mdadm'] = lambda array: None
        self.n['_regenerate_target_initramfs'] = lambda: None
        plan = self.n['prepare_raid_boot_plan']('bios', [{'mountPoint': '/', 'device': '/dev/md0'}])
        self.assertEqual(plan['biosTargets'], ['/dev/sda'])

    def test_sync_refuses_unmounted_or_replaced_esp(self):
        config = {'entries': [{'directory': self.temp.name, 'uuid': 'expected', 'label': 'test'}],
                  'program': 'grub-install', 'target': 'x86_64-efi'}
        script = self.n['RAID_EFI_SYNC_SCRIPT']
        with patch('builtins.open', return_value=io.StringIO(json.dumps(config))), \
             patch('subprocess.check_output', return_value='wrong-uuid\n'), \
             patch('subprocess.run') as run, contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit) as result:
                exec(compile(script, '<generated sync>', 'exec'), {})
            self.assertEqual(result.exception.code, 1)
            run.assert_not_called()

    def test_sync_updates_fallback_on_each_verified_esp(self):
        entries = []
        for label in ('A', 'B'):
            directory = Path(self.temp.name) / label
            source = directory / 'EFI' / 'installer' / 'grubx64.efi'
            source.parent.mkdir(parents=True)
            source.write_bytes(label.encode())
            entries.append(dict(directory=str(directory), uuid='uuid-' + label, label='installer'))
        config = dict(entries=entries, program='grub-install', target='x86_64-efi',
                      grubFile='grubx64.efi', fallbackFile='BOOTX64.EFI')
        real_open = open
        def fake_open(path, *args, **kwargs):
            return io.StringIO(json.dumps(config)) if path == '/etc/calamares-raid1-efi.json' else real_open(path, *args, **kwargs)
        with patch('builtins.open', side_effect=fake_open), \
             patch('subprocess.check_output', side_effect=['uuid-A\n', 'uuid-B\n']), \
             patch('subprocess.run') as run:
            exec(compile(self.n['RAID_EFI_SYNC_SCRIPT'], '<generated sync>', 'exec'), {})
            self.assertEqual(run.call_count, 2)
        for label in ('A', 'B'):
            self.assertEqual((Path(self.temp.name) / label / 'EFI/BOOT/BOOTX64.EFI').read_bytes(), label.encode())

    def test_resolve_recovery_layout_supports_single_and_slim_layouts(self):
        h = '0' * 128
        for third_line, expected in (
            (f'{h}  x86_64/airootfs.sha512', ('x86_64/airootfs.sha512', 'x86_64/airootfs.sfs', 'BBTTMS')),
            (f'{h}  recovery/x86_64/airootfs.sha512', ('recovery/x86_64/airootfs.sha512', 'recovery/x86_64/airootfs.sfs', 'BBTTMS/recovery')),
        ):
            src = Path(self.temp.name) / expected[2].replace('/', '_')
            src.mkdir(parents=True)
            (src / 'recovery.sha512').write_text(
                f'{h}  boot/x86_64/vmlinuz-linux\n{h}  boot/x86_64/initramfs-linux.img\n{third_line}\n',
                encoding='ascii')
            self.assertEqual(self.n['_resolve_recovery_layout'](src), expected)

        bad = Path(self.temp.name) / 'bad'
        bad.mkdir()
        (bad / 'recovery.sha512').write_text(f'{h}  boot/x86_64/vmlinuz-linux\n', encoding='ascii')
        with self.assertRaises(self.n['RecoveryInstallError']):
            self.n['_resolve_recovery_layout'](bad)

    def test_install_grub_dispatches_recovery_across_firmware_modes(self):
        for fw_type, hybrid, host_fw in (
            ('efi', False, 'efi'),
            ('efi', True, 'efi'),
            ('bios', True, 'bios'),
            ('bios', False, 'bios'),
        ):
            with self.subTest(fw_type=fw_type, hybrid=hybrid, host_fw=host_fw):
                calls = []
                recovery_calls = []
                storage = {
                    'rootMountPoint': self.temp.name,
                    'firmwareType': host_fw,
                    'bootLoader': {'installPath': '/dev/sda'},
                    'partitions': [
                        {'mountPoint': '/boot/efi', 'device': '/dev/sda1'},
                        {'mountPoint': '/', 'device': '/dev/sda2'},
                        {'device': '/dev/sda3', 'fs': 'ext4', 'uuid': 'u', 'claimed': True, 'recovery': True},
                    ],
                }
                config = {'grubInstall': 'grub-install', 'grubCfg': '/boot/grub/grub.cfg',
                          'installEFIFallback': False}
                n = load_functions(storage, config, calls)
                n['efi_label'] = lambda directory: 'BBT-TMS-OS'
                n['get_grub_efi_parameters'] = lambda: ('x86_64-efi', 'grubx64.efi', 'BOOTX64.EFI')
                n['run_grub_install'] = lambda mode, parts, efi_dir, hyb, target=None: calls.append((mode, hyb))
                n['_install_live_recovery'] = lambda parts, rec, efi_dir, cfg, fw, hyb: recovery_calls.append(
                    (rec['device'], efi_dir, cfg, fw, hyb))
                n['install_grub']('/boot/efi', fw_type, hybrid)
                self.assertEqual(recovery_calls, [('/dev/sda3', '/boot/efi', '/boot/grub/grub.cfg', fw_type, hybrid)])
                expected_modes = [('efi', True), ('bios', True)] if hybrid else [(fw_type, False)]
                self.assertEqual(calls, expected_modes)

    def test_install_grub_rejects_invalid_recovery_plans(self):
        base_parts = [
            {'mountPoint': '/boot/efi', 'device': '/dev/sda1'},
            {'mountPoint': '/', 'device': '/dev/sda2'},
            {'device': '/dev/sda3', 'fs': 'ext4', 'uuid': 'u', 'claimed': True, 'recovery': True},
        ]
        for label, fw_type, hybrid, efi_target, extra_storage, extra_parts in (
            ('two_recovery', 'efi', False, 'x86_64-efi', {},
             base_parts + [{'device': '/dev/sda4', 'fs': 'ext4', 'uuid': 'u2', 'claimed': True, 'recovery': True}]),
            ('raid_plan', 'bios', False, None, {'storageRaidBootPlan': {'biosTargets': ['/dev/sda', '/dev/sdb']}}, base_parts),
            ('ia32_efi', 'efi', True, 'i386-efi', {}, base_parts),
        ):
            with self.subTest(label=label):
                storage = {
                    'rootMountPoint': self.temp.name,
                    'firmwareType': fw_type,
                    'bootLoader': {'installPath': '/dev/sda'},
                    'partitions': extra_parts,
                    **extra_storage,
                }
                config = {'grubInstall': 'grub-install', 'grubCfg': '/boot/grub/grub.cfg',
                          'installEFIFallback': False}
                n = load_functions(storage, config, [])
                n['efi_label'] = lambda directory: 'BBT-TMS-OS'
                n['get_grub_efi_parameters'] = lambda: (efi_target, 'grub.efi', 'BOOT.EFI')
                n['run_grub_install'] = lambda *args, **kwargs: None
                n['_validate_confirmed_raid'] = lambda plan: None
                with self.assertRaises(n['RecoveryInstallError']):
                    n['install_grub']('/boot/efi', fw_type, hybrid)


if __name__ == '__main__':
    unittest.main()
