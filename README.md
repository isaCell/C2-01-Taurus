# C2-01 en Taurus

Emulador del **Nokia C2-01** (RM-721, firmware v11.40, Series 40) para **Android ARM64** y PC, con su firmware
original. Basado en [Taurus](https://github.com/thorstenduval/Taurus) de Thorsten Duval (emulador del Nokia X3-00,
GPL-3, commit `e5adaa1`). Desarrollado con ayuda de una IA (Claude).

*Nokia C2-01 (Series 40) emulator for Android ARM64 and PC, forked from Taurus. No firmware included.*

> **No incluye firmware, ni lo incluira.** El firmware es de Nokia: cada quien pone su propia copia obtenida
> legalmente. Proyecto sin relacion con Nokia/HMD; "Nokia" y "Series 40" son marcas de sus duenos.

## Estado (prototipo)

Funciona: arranque, menu original y sus secciones, juegos Java, instalar JAR, musica y efectos, nivel de bateria
del telefono anfitrion, visor de camara con la camara de Android.

No funciona: senal, llamadas, SIM, radio, tonos de teclas, video. La foto se guarda en la galeria de Android,
no en la del Nokia. En cada arranque vuelve a preguntar SIM y fecha.

Probado en: Pixel 11 Pro (version 1.0: arranque, menu y uso general) y PC Linux x86-64 sin ventana. El visor de
camara y el importador de firmware de la app **todavia no se han probado en un telefono**.

## Usar en Android

1. Instala el APK de la pagina *Releases* (ARM64, Android 10 o mas).
2. Al abrir, elige a la vez tus 3 archivos: `rm721__11.40.mcusw`, `rm721__11.40.ppm_*` y `rm721__11.40.image_*`
   (probado con la variante MEAA 059Q2X1; otros paquetes de idioma no se han probado).
3. La tecla ⚙ instala JAR, reinicia o borra la memoria.

## Compilar para PC (Linux x86-64)

    cmake -B build && cmake --build build -j
    ctest --test-dir build
    python3 tools/c201_prepare.py CARPETA_ORIGINALES fw
    tools/run_c201.sh fw --headless --max-insns 40000000000 --lcd-ppm pantalla.ppm

Con SDL2 instalado Taurus abre una ventana; con el C2-01 esa ventana no se ha probado.

## Compilar para Android

Con [Zig](https://ziglang.org) (`pip install ziglang`):

    cmake -B build-android -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
      -DCMAKE_CXX_COMPILER=$PWD/android/zcxx -DCMAKE_EXE_LINKER_FLAGS="-static -s" -DTAURUS_LTO=OFF
    cmake --build build-android -j --target taurus
    D8_JAR=/ruta/r8.jar KEY_PASS=tu-clave python3 android/build.py

## Que cambia respecto a Taurus

- `src/cpu/jit_a64.cpp`: recompilador para ARM64.
- Parches HLE del C2-01: arranque, disco C:, audio, bateria, camara (`src/boot/`).
- GPU 2D por software (`src/machine/raps2.cpp`).
- Modo `--pipe` y app Android (`android/`).

Notas tecnicas: [`docs/c2-01.md`](docs/c2-01.md). Documentacion original: [`docs/TAURUS-README.md`](docs/TAURUS-README.md).

## Licencia

GPL-3, igual que Taurus (ver [`LICENSE`](LICENSE)).
