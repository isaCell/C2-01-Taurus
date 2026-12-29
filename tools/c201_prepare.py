#!/usr/bin/env python3
"""Genera flash.bin y c_drive.img del C2-01 a partir de tus archivos originales RM-721 v11.40.

    tools/c201_prepare.py CARPETA_CON_LOS_ARCHIVOS CARPETA_DE_SALIDA
"""
import glob, os, shutil, subprocess, sys
if len(sys.argv) != 3:
    sys.exit(__doc__)
src, out = sys.argv[1], sys.argv[2]
here = os.path.dirname(os.path.abspath(__file__))
def one(pattern):
    found = sorted(glob.glob(os.path.join(glob.escape(src), pattern)))
    if len(found) != 1:
        sys.exit(f'Hace falta exactamente un archivo {pattern} en {src} (hay {len(found)})')
    return found[0]
mcusw, ppm, image = one('rm721__11.40.mcusw'), one('rm721__11.40.ppm_*'), one('rm721__11.40.image_*')
run = lambda *a: subprocess.run([sys.executable, *a], check=True)
tmp = os.path.join(out, 'particiones')
run(os.path.join(here, 'mcusw.py'), 'extract', mcusw, tmp)
run(os.path.join(here, 'mcusw.py'), 'merge', ppm, os.path.join(tmp, 'flash.bin'))
shutil.move(os.path.join(tmp, 'flash.bin'), os.path.join(out, 'flash.bin'))
run(os.path.join(here, 'cnt_image.py'), image, os.path.join(out, 'c_drive.img'))
