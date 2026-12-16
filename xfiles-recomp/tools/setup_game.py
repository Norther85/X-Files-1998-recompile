#!/usr/bin/env python3
"""Make game/ from the extracted discs: the minimum install plus QuickTime 3.

    py -3 tools/setup_game.py [--dvd ..\\dvd]

Expects the seven ISOs extracted as dvd/cd1 .. dvd/cd7 (7-Zip, overwriting,
so the data forks win over the hybrid discs' 286-byte resource forks):

    7z x -aoa -o..\\dvd\\cd1 XFiles-TheGame_CD1of7.iso   (and so on)

game/ gets dvd/cd1/MININST/* (what the installer copies) and QuickTime.qts,
unpacked from the QuickTime 3.0 installer's archive (dvd/cd1/QTW/DATA.Z,
InstallShield 3) with pcrecomp's is3extract.py. Nothing is run from the discs.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
PCRECOMP = os.environ.get('PCRECOMP', os.path.join(ROOT, '..', 'pcrecomp'))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--dvd', default=os.path.join(ROOT, '..', 'dvd'))
    args = ap.parse_args()
    cd1 = os.path.join(args.dvd, 'cd1')
    src = os.path.join(cd1, 'MININST')
    if not os.path.isdir(src):
        sys.exit('%s not found: extract the ISOs first (see this file)' % src)
    game = os.path.join(ROOT, 'game')
    os.makedirs(game, exist_ok=True)
    shutil.copytree(src, game, dirs_exist_ok=True)
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run([sys.executable, '-I', os.path.join(PCRECOMP, 'tools', 'assets', 'is3extract.py'),
                        os.path.join(cd1, 'QTW', 'DATA.Z'), '-o', tmp], check=True, stdout=subprocess.DEVNULL)
        shutil.copy(os.path.join(tmp, 'QuickTime.qts'), game)
    print('game/: %d files' % sum(len(f) for _, _, f in os.walk(game)))


if __name__ == '__main__':
    main()
