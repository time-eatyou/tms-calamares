#!/usr/bin/env python3
"""Hermetic tests for calamares_polkit updater, checks, and rollback."""

import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import threading
import time
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "calamares_polkit"
ARCH = platform.machine()


def make_elf_binary(path: Path, version: str, fail_version: bool = False, missing_lib: bool = False):
    c_src = path.with_suffix(".c")
    if missing_lib:
        c_src.write_text("extern int missing_sym(void); int main(void) { return missing_sym(); }\n")
        fake_lib_dir = path.parent / "_fake_lib"
        fake_lib_dir.mkdir(exist_ok=True)
        fake_so = fake_lib_dir / "libnonexistent_test_99.so"
        fake_so_c = fake_lib_dir / "fake.c"
        fake_so_c.write_text("int missing_sym(void) { return 0; }\n")
        subprocess.run(["cc", "-shared", "-fPIC", "-Wl,-soname,libnonexistent_test_99.so",
                        str(fake_so_c), "-o", str(fake_so)], check=True)
        subprocess.run(["cc", str(c_src), str(fake_so), "-Wl,--no-as-needed", "-o", str(path)], check=True)
        shutil.rmtree(fake_lib_dir)
        c_src.unlink()
        return

    exit_code = 1 if fail_version else 0
    c_src.write_text(f'''
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {{
    for (int i = 1; i < argc; i++) {{
        if (strcmp(argv[i], "--version") == 0) {{
            printf("calamares {version}\\n");
            return {exit_code};
        }}
    }}
    const char *log_path = getenv("CALAMARES_TEST_LAUNCH_LOG");
    if (log_path) {{
        FILE *f = fopen(log_path, "a");
        if (f) {{
            fprintf(f, "{version}");
            for (int i = 1; i < argc; i++) fprintf(f, " %s", argv[i]);
            fprintf(f, "\\n");
            fclose(f);
        }}
    }}
    return 0;
}}
''')
    subprocess.run(["cc", str(c_src), "-o", str(path)], check=True)
    c_src.unlink()


def make_shared_lib(path: Path):
    c_src = path.with_suffix(".c")
    c_src.write_text("int calamares_part_dummy(void) { return 42; }\n")
    subprocess.run(["cc", "-shared", "-fPIC", str(c_src), "-o", str(path)], check=True)
    c_src.unlink()


def build_pkg(out_dir: Path, pkgname: str, pkgver: str, files: dict[str, bytes],
              depends: list[str] | None = None, executable_paths: set[str] | None = None) -> Path:
    staging = out_dir / f"stage-{pkgname}-{pkgver}"
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)
    pkginfo = [
        f"pkgname = {pkgname}",
        f"pkgbase = {pkgname}",
        f"pkgver = {pkgver}",
        "pkgdesc = Test package",
        "url = https://example.invalid",
        "builddate = 1795800000",
        "packager = Test",
        "size = 4096",
        f"arch = {ARCH}",
    ]
    for dep in (depends or []):
        pkginfo.append(f"depend = {dep}")
    (staging / ".PKGINFO").write_text("\n".join(pkginfo) + "\n")

    exec_set = executable_paths or set()
    rel_entries = [".PKGINFO"]
    for rel, content in files.items():
        rel = rel.lstrip("/")
        target = staging / rel
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(content)
        target.chmod(0o755 if rel in exec_set else 0o644)
        rel_entries.append(rel)

    pkg_path = out_dir / f"{pkgname}-{pkgver}-{ARCH}.pkg.tar.zst"
    subprocess.run(["bsdtar", "--zstd", "-cf", str(pkg_path), "-C", str(staging), *rel_entries], check=True)
    shutil.rmtree(staging)
    return pkg_path


class CalamaresUpdaterTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="cal-updater-test-")
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.root = self.base / "rootfs"
        self.repo_dir = self.base / "repo"
        self.build_dir = self.base / "pkgbuild"
        (self.root / "var/lib/pacman/local").mkdir(parents=True)
        (self.root / "etc/calamares/modules").mkdir(parents=True)
        (self.root / "usr/bin").mkdir(parents=True)
        (self.root / "usr/lib/calamares/modules/partition").mkdir(parents=True)
        (self.root / "usr/lib/calamares/modules/bootloader").mkdir(parents=True)
        self.repo_dir.mkdir(parents=True)
        self.build_dir.mkdir(parents=True)

        self.good_bin = self.base / "good-calamares"
        make_elf_binary(self.good_bin, "3.4.2-43")
        self.new_bin = self.base / "new-calamares"
        make_elf_binary(self.new_bin, "3.4.2-44")
        self.bad_ver_bin = self.base / "bad-ver-calamares"
        make_elf_binary(self.bad_ver_bin, "3.4.2-44", fail_version=True)
        self.bad_ldd_bin = self.base / "bad-ldd-calamares"
        make_elf_binary(self.bad_ldd_bin, "3.4.2-44", missing_lib=True)
        self.good_so = self.base / "good-part.so"
        make_shared_lib(self.good_so)

        self.conf = self.base / "updater.pacman.conf"
        self.conf.write_text(
            f"[options]\nArchitecture = {ARCH}\nSigLevel = Optional TrustAll\n"
            f"LocalFileSigLevel = Optional\n\n"
            f"[bbttms-live]\nSigLevel = Optional TrustAll\nServer = {self.repo_dir.as_uri()}\n"
        )
        self.cmdline = self.base / "cmdline"
        self.cmdline.write_text("quiet splash\n")
        self.launch_log = self.base / "launch.log"

        base_cal = build_pkg(
            self.build_dir, "calamares", "3.4.2-43",
            {
                "usr/bin/calamares": self.good_bin.read_bytes(),
                "usr/lib/calamares/modules/partition/libcalamares_viewmodule_partition.so": self.good_so.read_bytes(),
                "usr/lib/calamares/modules/bootloader/main.py": b"def run():\n    return None\n",
            },
            executable_paths={"usr/bin/calamares"},
        )
        base_cfg = build_pkg(
            self.build_dir, "tms-calamares-config", "2026.11-27",
            {
                "etc/calamares/settings.conf": b"sequence:\n  - show:\n    - welcome\n",
                "etc/calamares/modules/partition.conf": b"recoveryPartitionMiB: 5120\n",
            },
            depends=["calamares>=3.4.2-42"],
        )
        subprocess.run([
            "pacman", "--config", str(self.conf), "--root", str(self.root),
            "--dbpath", str(self.root / "var/lib/pacman"),
            "--logfile", str(self.base / "init-pacman.log"),
            "-Udd", "--noconfirm", str(base_cal), str(base_cfg),
        ], check=True, stdout=subprocess.DEVNULL)

    def publish(self, *pkgs: Path):
        copied = []
        for p in pkgs:
            dst = self.repo_dir / p.name
            shutil.copyfile(p, dst)
            copied.append(str(dst))
        subprocess.run(["repo-add", "--quiet", str(self.repo_dir / "bbttms-live.db.tar.gz"), *copied], check=True)
        (self.repo_dir / "bbttms-live.db").unlink(missing_ok=True)
        (self.repo_dir / "bbttms-live.db").symlink_to("bbttms-live.db.tar.gz")

    def pkg_version(self, pkgname: str) -> str:
        out = subprocess.check_output([
            "pacman", "--config", str(self.conf), "--root", str(self.root),
            "--dbpath", str(self.root / "var/lib/pacman"), "-Q", pkgname,
        ], text=True).strip()
        return out.split()[1]

    def run_launcher(self, *args: str, bootmnt_label: str = "BBTTMS-202611",
                     conf: Path | None = None, timeout_max: int = 2,
                     extra_env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
        env = dict(
            os.environ,
            CALAMARES_UPDATER_CONF=str(conf or self.conf),
            CALAMARES_UPDATER_REPO="bbttms-live",
            CALAMARES_UPDATER_TIMEOUT_MAX=str(timeout_max),
            CALAMARES_BOOTMNT_LABEL=bootmnt_label,
            CALAMARES_PROC_CMDLINE=str(self.cmdline),
            CALAMARES_ROOT_DIR=str(self.root),
            CALAMARES_PACMAN_DB_DIR=str(self.root / "var/lib/pacman"),
            CALAMARES_PACMAN_LOG=str(self.base / "updater-pacman.log"),
            CALAMARES_BIN=str(self.root / "usr/bin/calamares"),
            CALAMARES_PARTITION_SO=str(self.root / "usr/lib/calamares/modules/partition/libcalamares_viewmodule_partition.so"),
            CALAMARES_BOOTLOADER_PY=str(self.root / "usr/lib/calamares/modules/bootloader/main.py"),
            CALAMARES_CONFIG_SETTINGS=str(self.root / "etc/calamares/settings.conf"),
            CALAMARES_CONFIG_PARTITION=str(self.root / "etc/calamares/modules/partition.conf"),
            CALAMARES_SUDO="",
            CALAMARES_TEST_LAUNCH_LOG=str(self.launch_log),
        )
        if extra_env:
            env.update(extra_env)
        return subprocess.run(["bash", str(SCRIPT), *args], env=env, capture_output=True, text=True)

    def test_01_recovery_autostart_skips_update_and_launch(self):
        new_cfg = build_pkg(
            self.build_dir, "tms-calamares-config", "2026.11-28",
            {"etc/calamares/settings.conf": b"updated: true\n",
             "etc/calamares/modules/partition.conf": b"recoveryPartitionMiB: 5120\n"},
        )
        self.publish(new_cfg)
        res = self.run_launcher("--autostart", bootmnt_label="BBTTMS-Recovery")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("BBTTMS-Recovery", res.stdout)
        self.assertFalse(self.launch_log.exists())
        self.assertEqual(self.pkg_version("tms-calamares-config"), "2026.11-27")

    def test_02_recovery_manual_launch_skips_update_and_starts(self):
        res = self.run_launcher(bootmnt_label="BBTTMS-Recovery")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("跳过在线更新", res.stdout)
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")

    def test_03_kernel_noupdate_param_skips_update(self):
        new_cfg = build_pkg(
            self.build_dir, "tms-calamares-config", "2026.11-28",
            {"etc/calamares/settings.conf": b"updated: true\n",
             "etc/calamares/modules/partition.conf": b"recoveryPartitionMiB: 5120\n"},
        )
        self.publish(new_cfg)
        self.cmdline.write_text("quiet bbttms.noupdate=1 splash\n")
        res = self.run_launcher("--autostart")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("bbttms.noupdate=1", res.stdout)
        self.assertEqual(self.pkg_version("tms-calamares-config"), "2026.11-27")
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")

    def test_04_unreachable_repo_falls_back_quickly(self):
        bad_conf = self.base / "missing.conf"
        bad_conf.write_text(
            f"[options]\nArchitecture = {ARCH}\n[bbttms-live]\nServer = file:///nonexistent-bbttms-repo-xyz\n"
        )
        res = self.run_launcher("--autostart", conf=bad_conf, timeout_max=1)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("不可达", res.stdout)
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")

    def test_05_downgrade_protection_keeps_newer_installed_versions(self):
        old_cal = build_pkg(
            self.build_dir, "calamares", "3.4.2-41",
            {
                "usr/bin/calamares": self.good_bin.read_bytes(),
                "usr/lib/calamares/modules/partition/libcalamares_viewmodule_partition.so": self.good_so.read_bytes(),
                "usr/lib/calamares/modules/bootloader/main.py": b"def run():\n    return None\n",
            },
            executable_paths={"usr/bin/calamares"},
        )
        old_cfg = build_pkg(
            self.build_dir, "tms-calamares-config", "2026.11-26",
            {"etc/calamares/settings.conf": b"old: true\n",
             "etc/calamares/modules/partition.conf": b"recoveryPartitionMiB: 2560\n"},
        )
        self.publish(old_cal, old_cfg)
        res = self.run_launcher("--autostart")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(self.pkg_version("calamares"), "3.4.2-43")
        self.assertEqual(self.pkg_version("tms-calamares-config"), "2026.11-27")
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")

    def test_06_valid_upgrade_updates_both_packages_and_launches_new_version(self):
        new_cal = build_pkg(
            self.build_dir, "calamares", "3.4.2-44",
            {
                "usr/bin/calamares": self.new_bin.read_bytes(),
                "usr/lib/calamares/modules/partition/libcalamares_viewmodule_partition.so": self.good_so.read_bytes(),
                "usr/lib/calamares/modules/bootloader/main.py": b"def run():\n    return 'v44'\n",
            },
            executable_paths={"usr/bin/calamares"},
        )
        new_cfg = build_pkg(
            self.build_dir, "tms-calamares-config", "2026.11-28",
            {"etc/calamares/settings.conf": b"sequence:\n  - show:\n    - welcome\n# v28\n",
             "etc/calamares/modules/partition.conf": b"recoveryPartitionMiB: 5120\n"},
            depends=["calamares>=3.4.2-44"],
        )
        self.publish(new_cal, new_cfg)
        res = self.run_launcher("--autostart")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("在线更新并自检通过", res.stdout)
        self.assertEqual(self.pkg_version("calamares"), "3.4.2-44")
        self.assertEqual(self.pkg_version("tms-calamares-config"), "2026.11-28")
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-44 -d")

    def test_07_incompatible_config_dependency_is_skipped(self):
        new_cfg = build_pkg(
            self.build_dir, "tms-calamares-config", "2026.11-29",
            {"etc/calamares/settings.conf": b"incompatible: true\n",
             "etc/calamares/modules/partition.conf": b"recoveryPartitionMiB: 5120\n"},
            depends=["calamares>=9.9.9-1"],
        )
        self.publish(new_cfg)
        res = self.run_launcher("--autostart")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("需要 calamares>=9.9.9-1", res.stdout)
        self.assertEqual(self.pkg_version("tms-calamares-config"), "2026.11-27")
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")

    def test_08_broken_python_syntax_triggers_full_rollback(self):
        bad_cal = build_pkg(
            self.build_dir, "calamares", "3.4.2-44",
            {
                "usr/bin/calamares": self.new_bin.read_bytes(),
                "usr/lib/calamares/modules/partition/libcalamares_viewmodule_partition.so": self.good_so.read_bytes(),
                "usr/lib/calamares/modules/bootloader/main.py": b"def broken(:\n",
                "usr/share/calamares/extra-broken-file.txt": b"orphan\n",
            },
            executable_paths={"usr/bin/calamares"},
        )
        self.publish(bad_cal)
        res = self.run_launcher("--autostart")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("已回退到内置版本", res.stdout)
        self.assertEqual(self.pkg_version("calamares"), "3.4.2-43")
        self.assertFalse((self.root / "usr/share/calamares/extra-broken-file.txt").exists())
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")

    def test_09_broken_binary_version_triggers_full_rollback(self):
        bad_cal = build_pkg(
            self.build_dir, "calamares", "3.4.2-45",
            {
                "usr/bin/calamares": self.bad_ver_bin.read_bytes(),
                "usr/lib/calamares/modules/partition/libcalamares_viewmodule_partition.so": self.good_so.read_bytes(),
                "usr/lib/calamares/modules/bootloader/main.py": b"def run():\n    return None\n",
            },
            executable_paths={"usr/bin/calamares"},
        )
        self.publish(bad_cal)
        res = self.run_launcher("--autostart")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("已回退到内置版本", res.stdout)
        self.assertEqual(self.pkg_version("calamares"), "3.4.2-43")
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")

    def test_10_missing_shared_lib_triggers_full_rollback(self):
        bad_cal = build_pkg(
            self.build_dir, "calamares", "3.4.2-46",
            {
                "usr/bin/calamares": self.bad_ldd_bin.read_bytes(),
                "usr/lib/calamares/modules/partition/libcalamares_viewmodule_partition.so": self.good_so.read_bytes(),
                "usr/lib/calamares/modules/bootloader/main.py": b"def run():\n    return None\n",
            },
            executable_paths={"usr/bin/calamares"},
        )
        self.publish(bad_cal)
        res = self.run_launcher("--autostart")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("已回退到内置版本", res.stdout)
        self.assertEqual(self.pkg_version("calamares"), "3.4.2-43")
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")

    def _make_fake_xfconf_query(self, log_path: Path) -> Path:
        xfconf = self.base / "fake-xfconf-query"
        xfconf.write_text(
            "#!/bin/bash\n"
            f"printf '%s\\n' \"$*\" >> {str(log_path)!r}\n"
        )
        xfconf.chmod(0o755)
        return xfconf

    def test_11_disables_thunar_volman_on_install_media(self):
        xfconf_log = self.base / "xfconf.log"
        fake_xfconf = self._make_fake_xfconf_query(xfconf_log)
        bad_conf = self.base / "missing-for-volman.conf"
        bad_conf.write_text(
            f"[options]\nArchitecture = {ARCH}\n[bbttms-live]\nServer = file:///nonexistent-bbttms-repo-xyz\n"
        )
        res = self.run_launcher(
            "--autostart",
            bootmnt_label="BBTTMS-202611",
            conf=bad_conf,
            timeout_max=1,
            extra_env={"CALAMARES_XFCONF_QUERY": str(fake_xfconf)},
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        lines = xfconf_log.read_text().splitlines()
        self.assertEqual(lines, [
            "-c thunar-volman -p /automount-drives/enabled -n -t bool -s false",
            "-c thunar-volman -p /automount-media/enabled -n -t bool -s false",
            "-c thunar-volman -p /autobrowse/enabled -n -t bool -s false",
        ])

    def test_12_does_not_touch_thunar_volman_in_recovery_autostart(self):
        xfconf_log = self.base / "xfconf-recovery.log"
        fake_xfconf = self._make_fake_xfconf_query(xfconf_log)
        res = self.run_launcher(
            "--autostart",
            bootmnt_label="BBTTMS-Recovery",
            extra_env={"CALAMARES_XFCONF_QUERY": str(fake_xfconf)},
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertFalse(xfconf_log.exists())
        self.assertFalse(self.launch_log.exists())

    def test_13_backup_and_cleanup_invoke_run_root(self):
        sudo_log = self.base / "sudo.log"
        fake_sudo = self.base / "fake-sudo"
        fake_sudo.write_text(
            "#!/bin/bash\n"
            f"printf '%s\\n' \"$*\" >> {str(sudo_log)!r}\n"
            "exec \"$@\"\n"
        )
        fake_sudo.chmod(0o755)
        cfg_pkg = build_pkg(
            self.build_dir, "tms-calamares-config", "2026.11-28",
            {
                "etc/calamares/settings.conf": b"updated: 28\n",
                "etc/calamares/modules/partition.conf": b"recoveryPartitionMiB: 5120\n",
            },
            depends=["calamares>=3.4.2-42"],
        )
        # Ensure installed settings.conf has 0600 permissions before backup & upgrade.
        (self.root / "etc/calamares/settings.conf").chmod(0o600)
        self.publish(cfg_pkg)
        res = self.run_launcher(
            "--autostart",
            extra_env={
                "CALAMARES_SUDO": str(fake_sudo),
                "CALAMARES_FORCE_SUDO": "1",
            },
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(self.pkg_version("tms-calamares-config"), "2026.11-28", res.stdout + res.stderr)
        logged = sudo_log.read_text()
        self.assertIn("bash -c", logged)
        self.assertIn("cp -a", logged)
        self.assertIn("tar -cf", logged)
        self.assertIn("pacman", logged)
        self.assertIn("-Udd", logged)
        self.assertIn("test -s", logged)
        self.assertIn("rm -rf /tmp/calamares-updater.", logged)

    def test_14_default_probe_timeout_is_30s(self):
        self.assertIn("CALAMARES_UPDATER_TIMEOUT_MAX:-30", SCRIPT.read_text(encoding="utf-8"))

    def test_15_delayed_repo_availability_retries_and_updates(self):
        new_cfg = build_pkg(
            self.build_dir, "tms-calamares-config", "2026.11-28",
            {
                "etc/calamares/settings.conf": b"updated: delayed-28\n",
                "etc/calamares/modules/partition.conf": b"recoveryPartitionMiB: 5120\n",
            },
            depends=["calamares>=3.4.2-42"],
        )

        def publish_later():
            time.sleep(2.2)
            self.publish(new_cfg)

        t = threading.Thread(target=publish_later, daemon=True)
        t.start()
        res = self.run_launcher("--autostart", timeout_max=8)
        t.join(timeout=5)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("继续检测中", res.stdout)
        self.assertEqual(self.pkg_version("tms-calamares-config"), "2026.11-28", res.stdout + res.stderr)
        self.assertEqual(self.launch_log.read_text().strip(), "3.4.2-43 -d")


if __name__ == "__main__":
    unittest.main(verbosity=2)
