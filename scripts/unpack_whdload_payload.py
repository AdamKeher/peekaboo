#!/usr/bin/env python3
"""Unpack the WHDLoad payload PuAE compiles in into Peekaboo's own whdload/ data folder.

libretro-uae embeds two byte arrays (xxd -i output) and installs them on a WHDLoad launch:

  retrodep/WHDLoad_files.zip.c   a zip of the WHDLoad: volume (WHDLoad, AmigaOS commands and
                                 libraries, the xpk/xfd libraries, RTB tables, S/ scripts)
  retrodep/WHDLoad_prefs.gz.c    the default WHDLoad.prefs, gzipped

This script writes the bytes PuAE actually installs (not libretro-uae's whdload/WHDLoad_files/
folder, which may differ) to:

  whdload/WHDLoad_files/...      every zip entry, directories included
  whdload/WHDLoad.prefs          the gunzipped prefs
  whdload/MANIFEST.txt           one line per directory and file, which the host's install
                                 and the unit test read (git keeps no empty directories)

Run it again after a PuAE pin bump:

  python scripts/unpack_whdload_payload.py <libretro-uae dir> [<repo root>] [--check]

--check writes nothing and exits 1 when whdload/ differs from the arrays.
"""

import gzip
import io
import os
import re
import sys
import zipfile

FNV_OFFSET = 0xCBF29CE484222325
FNV_PRIME = 0x100000001B3


def fnv1a64(data):
    h = FNV_OFFSET
    for b in data:
        h ^= b
        h = (h * FNV_PRIME) & 0xFFFFFFFFFFFFFFFF
    return h


def read_xxd_array(path, name):
    text = open(path, 'r', encoding='ascii').read()
    m = re.search(r'unsigned char\s+' + re.escape(name) + r'\[\]\s*=\s*\{(.*?)\};', text, re.S)
    if not m:
        raise SystemExit('%s: no array %s' % (path, name))
    data = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', m.group(1)))
    n = re.search(r'unsigned int\s+' + re.escape(name) + r'_len\s*=\s*(\d+)\s*;', text)
    if not n or int(n.group(1)) != len(data):
        raise SystemExit('%s: %s has %d bytes, its _len says %s'
                         % (path, name, len(data), n.group(1) if n else 'nothing'))
    return data


def payload(libretro_uae):
    retrodep = os.path.join(libretro_uae, 'retrodep')
    zip_bytes = read_xxd_array(os.path.join(retrodep, 'WHDLoad_files.zip.c'),
                               '___whdload_WHDLoad_files_zip')
    prefs_gz = read_xxd_array(os.path.join(retrodep, 'WHDLoad_prefs.gz.c'),
                              '___whdload_WHDLoad_prefs_gz')
    dirs = []
    files = []  # (relative path under WHDLoad_files, bytes)
    with zipfile.ZipFile(io.BytesIO(zip_bytes)) as z:
        for info in z.infolist():
            name = info.filename
            if '..' in name.split('/') or name.startswith('/'):
                raise SystemExit('unsafe zip entry %r' % name)
            if name.endswith('/'):
                dirs.append(name.rstrip('/'))
            else:
                files.append((name, z.read(info)))
    prefs = gzip.decompress(prefs_gz)
    return dirs, files, prefs


def manifest_text(dirs, files, prefs):
    lines = ['# The WHDLoad payload as PuAE installs it. Written by scripts/unpack_whdload_payload.py.',
             '# D <directory under WHDLoad_files>',
             '# F <FNV-1a 64 of the bytes, hex> <size> <path under whdload/>']
    for d in dirs:
        lines.append('D %s' % d)
    for name, data in files:
        lines.append('F %016x %d WHDLoad_files/%s' % (fnv1a64(data), len(data), name))
    lines.append('F %016x %d WHDLoad.prefs' % (fnv1a64(prefs), len(prefs)))
    return ('\n'.join(lines) + '\n').encode('ascii')


def main(argv):
    args = [a for a in argv[1:] if not a.startswith('--')]
    check = '--check' in argv
    if not args:
        raise SystemExit(__doc__)
    libretro_uae = args[0]
    root = args[1] if len(args) > 1 else os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    out = os.path.join(root, 'whdload')

    dirs, files, prefs = payload(libretro_uae)
    wanted = {'WHDLoad.prefs': prefs, 'MANIFEST.txt': manifest_text(dirs, files, prefs)}
    for name, data in files:
        wanted['WHDLoad_files/' + name] = data

    if check:
        bad = 0
        for rel, data in sorted(wanted.items()):
            path = os.path.join(out, *rel.split('/'))
            try:
                have = open(path, 'rb').read()
            except OSError:
                print('missing  %s' % rel)
                bad += 1
                continue
            if have != data:
                print('differs  %s (%d bytes, want %d)' % (rel, len(have), len(data)))
                bad += 1
        for d in dirs:
            if not os.path.isdir(os.path.join(out, 'WHDLoad_files', *d.split('/'))):
                # git keeps no empty folder (L/); the install makes every folder the manifest names
                print('no dir   WHDLoad_files/%s (fine when empty: the install makes it)' % d)
                if any(rel.startswith('WHDLoad_files/%s/' % d) for rel in wanted):
                    bad += 1
        tree = os.path.join(out, 'WHDLoad_files')
        for base, _, names in os.walk(tree):
            for n in names:
                rel = 'WHDLoad_files/' + os.path.relpath(os.path.join(base, n), tree).replace(os.sep, '/')
                if rel not in wanted:
                    print('extra    %s' % rel)
                    bad += 1
        print('%d files, %d directories: %s' % (len(files) + 1, len(dirs), 'ok' if not bad else '%d problems' % bad))
        return 1 if bad else 0

    for d in dirs:
        os.makedirs(os.path.join(out, 'WHDLoad_files', *d.split('/')), exist_ok=True)
    for rel, data in wanted.items():
        path = os.path.join(out, *rel.split('/'))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(data)
    print('wrote %d files and %d directories to %s' % (len(files) + 1, len(dirs), out))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv))
