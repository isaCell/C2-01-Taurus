#!/usr/bin/env python3
"""Arma el APK (sin firmware). Antes hay que compilar el emulador para ARM64 (ver README).

Variables de entorno: ANDROID_JAR (android.jar, API 23 o mayor), D8_JAR (r8.jar), KEY_PASS (clave del
almacen de firma; si c201.jks no existe se genera uno). Necesita javac, aapt, zipalign y apksigner.
"""
import glob, os, shutil, subprocess, sys, zipfile
os.chdir(os.path.dirname(os.path.abspath(__file__)))
ANDROID = os.environ.get('ANDROID_JAR', '/usr/lib/android-sdk/platforms/android-23/android.jar')
D8 = os.environ.get('D8_JAR') or sys.exit('Falta D8_JAR=/ruta/a/r8.jar')
PASS = os.environ.get('KEY_PASS') or sys.exit('Falta KEY_PASS (6 caracteres o mas)')
run = lambda *c: subprocess.run(c, check=True)
for d in ('cls', 'dex', 'lib', 'out'):
    shutil.rmtree(d, ignore_errors=True); os.makedirs(d)
os.makedirs('lib/arm64-v8a'); shutil.copy('../build-android/taurus', 'lib/arm64-v8a/libtaurus.so')
run('javac', '-nowarn', '-encoding', 'utf8', '--release', '8', '-cp', ANDROID, '-d', 'cls', *glob.glob('src/**/*.java', recursive=True))
run('java', '-cp', D8, 'com.android.tools.r8.D8', '--release', '--min-api', '29', '--lib', ANDROID, '--output', 'dex',
    *glob.glob('cls/**/*.class', recursive=True))
run('aapt', 'package', '-f', '-M', 'AndroidManifest.xml', '-S', 'res', '-I', ANDROID, '-F', 'out/base.apk')
with zipfile.ZipFile('out/base.apk', 'a') as z:
    z.write('dex/classes.dex', 'classes.dex', zipfile.ZIP_DEFLATED)
    z.write('lib/arm64-v8a/libtaurus.so', 'lib/arm64-v8a/libtaurus.so', zipfile.ZIP_DEFLATED)
run('zipalign', '-f', '-p', '4', 'out/base.apk', 'out/aligned.apk')
if not os.path.exists('c201.jks'):
    run('keytool', '-genkeypair', '-keystore', 'c201.jks', '-storepass', PASS, '-keypass', PASS, '-alias', 'c201',
        '-keyalg', 'RSA', '-keysize', '2048', '-validity', '10000', '-dname', 'CN=C2-01')
run('apksigner', 'sign', '--ks', 'c201.jks', '--ks-pass', 'pass:' + PASS, '--out', 'out/C2-01.apk', 'out/aligned.apk')
run('apksigner', 'verify', 'out/C2-01.apk')
