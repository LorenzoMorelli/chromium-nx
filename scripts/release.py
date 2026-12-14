#!/usr/bin/env python3
"""Publishes what build-nx.sh laid out in gx/dist-nx as a release on GitHub.

    python3 scripts/release.py              # makes gx/dist-release, then publishes v<version>
    python3 scripts/release.py --dry-run    # makes gx/dist-release only
    python3 scripts/release.py --local DIR  # lays a release out in DIR as GitHub does, to
                                            # serve to a program built with UPDATE_RELEASES

A release has the SD card's files of gx/dist-nx/switch/chromium-nx and
manifest.txt, what the menu's updates read (gx/nx/update.c):

    chromium-nx.nro       the program
    chromium-full.sqfs    Chromium's image
    profile.ext4.gz       the empty profile, unpacked the first time
    programs.txt          the menu's entries

The release goes to the fork's own repository, LorenzoMorelli/chromium-nx,
which is the one the program looks at (UPDATE_REPO, gx/nx/update.h). The
version is gx/version.h's, the tag v<version>. --zip adds a zip of the SD
card's folder. Publishing needs gh, logged in to GitHub.
"""
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = 'LorenzoMorelli/chromium-nx'
OUT = os.path.join(ROOT, 'gx', 'dist-release')
APP = os.path.join(ROOT, 'gx', 'dist-nx', 'switch', 'chromium-nx')
# The release's files, under their names on the card.
FILES = ['chromium-nx.nro', 'chromium-full.sqfs', 'profile.ext4.gz', 'programs.txt']


def version():
    if os.environ.get('GX_VERSION'):   # as build-nx.sh takes it, for a test
        return os.environ['GX_VERSION']
    text = open(os.path.join(ROOT, 'gx', 'version.h')).read()
    return re.search(r'#define GX_VERSION "([^"]+)"', text).group(1)


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def main():
    p = argparse.ArgumentParser(description='Publishes gx/dist-nx as a release of %s.' % REPO)
    p.add_argument('--dry-run', action='store_true', help='make gx/dist-release only, publish nothing')
    p.add_argument('--local', metavar='DIR', help='lay the release out in DIR as GitHub serves it')
    p.add_argument('--notes', default='', help='what is new, for the release page')
    p.add_argument('--notes-file', help='the same, from a file (Markdown)')
    p.add_argument('--zip', action='store_true', help='also a zip of the SD card\'s folder')
    a = p.parse_args()
    if a.notes_file:   # read now: it may be in OUT, which is made again below
        a.notes = open(a.notes_file, encoding='utf-8').read()

    v = version()
    if not re.fullmatch(r'\d+\.\d+\.\d+', v):
        sys.exit('the version is %r: it is three numbers, major.minor.patch' % v)
    tag = 'v' + v
    for name in FILES:
        if not os.path.exists(os.path.join(APP, name)):
            sys.exit('%s is missing: run build-chromium.sh and build-nx.sh first' % os.path.join(APP, name))
    # A DEV=1 build has test entries in programs.txt: not for a release.
    if os.path.exists(os.path.join(APP, 'sysroot')):
        sys.exit('%s is a DEV=1 build: run build-nx.sh without DEV first' % APP)

    shutil.rmtree(OUT, ignore_errors=True)
    os.makedirs(OUT)
    lines = ['version=' + v, 'tag=' + tag]
    for name in FILES:
        src = os.path.join(APP, name)
        print('hashing', name)
        lines.append('file=%s %d %s' % (name, os.path.getsize(src), sha256(src)))
    manifest = os.path.join(OUT, 'manifest.txt')
    open(manifest, 'w', newline='\n').write('\n'.join(lines) + '\n')
    print(open(manifest).read())

    if a.local:
        # As GitHub has it: releases/latest/download/<name> is the newest
        # release's, releases/download/<tag>/<name> any release's.
        latest = os.path.join(a.local, 'latest', 'download')
        tagged = os.path.join(a.local, 'download', tag)
        os.makedirs(latest, exist_ok=True)
        os.makedirs(tagged, exist_ok=True)
        shutil.copy(manifest, latest)
        shutil.copy(manifest, tagged)
        for name in FILES:
            shutil.copy(os.path.join(APP, name), os.path.join(tagged, name))
        print('laid out in', a.local)
        return

    # Copies under their names in the release (gh names an asset after its
    # file).
    assets = [manifest]
    for name in FILES:
        dst = os.path.join(OUT, name)
        shutil.copy(os.path.join(APP, name), dst)
        assets.append(dst)
    if a.zip:
        z = os.path.join(OUT, 'chromium-nx-%s.zip' % v)
        print('zipping', z)
        with zipfile.ZipFile(z, 'w', zipfile.ZIP_STORED) as f:
            for name in FILES:
                f.write(os.path.join(OUT, name), 'switch/chromium-nx/' + name)
        assets.append(z)
    if a.dry_run:
        print('dry run: nothing published (it would be %s on %s, with %s)' %
              (tag, REPO, ', '.join(os.path.basename(x) for x in assets)))
        return

    if subprocess.run(['gh', 'release', 'view', tag, '-R', REPO], capture_output=True).returncode == 0:
        sys.exit('%s exists already on %s: change GX_VERSION in gx/version.h' % (tag, REPO))
    notes = a.notes or (
        'Copy the files to /switch/chromium-nx/ on the SD card (or only '
        'chromium-nx.nro: its menu offers the rest the first time).\n\n'
        'Already installed: the menu offers the update itself.')
    # Through a file: a long text of several lines on the command line is
    # lost on the way to gh on Windows.
    notes_path = os.path.join(OUT, 'notes.md')
    open(notes_path, 'w', encoding='utf-8', newline='\n').write(notes)
    subprocess.run(['gh', 'release', 'create', tag, '-R', REPO, '--title', 'Chromium NX ' + v,
                    '--notes-file', notes_path] + assets, check=True)


if __name__ == '__main__':
    main()
