#!/usr/bin/env python3
"""Create the local makepkg source archive from the reviewed working tree."""
from pathlib import Path
import hashlib
import re
import subprocess
import zipfile

root = Path(__file__).resolve().parents[1]
paths = subprocess.check_output(['git', 'ls-files', '-z', '--cached', '--others', '--exclude-standard', '--', 'calamares'], cwd=root)
paths = sorted(set(p.decode() for p in paths.split(b'\0') if p))
paths = [name for name in paths
         if '__pycache__' not in Path(name).parts and not name.endswith(('.pyc', '.pyo'))]
archive = root / 'calamares.zip'
with zipfile.ZipFile(archive, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as output:
    for name in paths:
        path = root / name
        if not path.is_file():
            continue
        entry = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
        entry.compress_type = zipfile.ZIP_DEFLATED
        entry.external_attr = (path.stat().st_mode & 0xFFFF) << 16
        output.writestr(entry, path.read_bytes())
digest = hashlib.sha256(archive.read_bytes()).hexdigest()
pkgbuild = root / 'PKGBUILD'
content, count = re.subn(r"sha256sums=\('[0-9a-f]+'", "sha256sums=('" + digest + "'", pkgbuild.read_text(), count=1)
if count != 1:
    raise RuntimeError('Could not update the source checksum in PKGBUILD')
pkgbuild.write_text(content)
print(f'{archive}: {digest} ({len(paths)} source files)')
