#!/usr/bin/env python3
"""Stage a NanoNCM release in packages/ (run `make dist`, not this directly).

    packages/NanoNCM-<ver>/
        Library/NanoNCM/nanoncm.hbapp   NetEase service
        Library/NanoNCM/cjk16.bin       CJK font (Droid Sans Fallback, 16 px)
        Library/NanoNet/nanonet.hbapp   NanoNET, which NanoNCM needs
        Apps/NetEase.nanoapp/           the player app
        Apps/BT PAN.nanoapp/            NanoNET's Bluetooth settings app
        LICENSE, NOTICE, THIRD_PARTY_LICENSES.md, README.md
    packages/NanoNCM-<ver>.zip
"""
import os, shutil, sys, zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent                  # NanoNCM/
NANONET = Path(os.environ.get('NANONET', HERE.parent / 'NanoNET')).resolve()
sys.path.insert(0, str(NANONET / 'tools'))
import dist as nanonet_dist                                     # NanoNET/tools/dist.py

FILES = {   # device path -> built file
    'Library/NanoNCM/nanoncm.hbapp': HERE / 'service/build/nanoncm.hbapp',
    'Library/NanoNCM/cjk16.bin': HERE / 'assets/build/cjk16.bin',
    'Library/NanoNet/nanonet.hbapp': NANONET / 'service/build/nanonet.hbapp',
}
APPS = [HERE / 'apps/netease', NANONET / 'apps/btpan']


def main():
    ver = (HERE / 'VERSION').read_text().strip()
    missing = [str(p) for p in list(FILES.values()) + [a / 'build' / (a.name + '.hbapp') for a in APPS]
               if not p.exists()]
    if missing:
        sys.exit('build first (make): ' + ', '.join(missing))
    out = HERE / 'packages'
    stage = out / f'NanoNCM-{ver}'
    if stage.exists():
        shutil.rmtree(stage)
    for dev, src in FILES.items():
        (stage / dev).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(src, stage / dev)
    for app in APPS:
        with zipfile.ZipFile(nanonet_dist.package(app)) as z:
            for info in z.infolist():
                if not info.is_dir():
                    dst = stage / 'Apps' / info.filename
                    dst.parent.mkdir(parents=True, exist_ok=True)
                    dst.write_bytes(z.read(info))
    for doc in nanonet_dist.DOCS:
        shutil.copyfile(HERE / doc, stage / doc)
    archive = out / f'NanoNCM-{ver}.zip'
    nanonet_dist.zipdir(archive, stage, out)
    for f in sorted(stage.rglob('*')):
        if f.is_file():
            print(f'{f.stat().st_size:>8}  {f.relative_to(out)}')
    print('zip:', archive)


if __name__ == '__main__':
    main()
