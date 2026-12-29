#!/bin/sh
# Arranca el C2-01 en el PC. Uso: tools/run_c201.sh CARPETA(con flash.bin y c_drive.img) [opciones de taurus]
# Ejemplo sin ventana: tools/run_c201.sh fw --headless --max-insns 40000000000 --lcd-ppm pantalla.ppm
d="$1"; shift
export TAURUS_CDRIVE="$d/c_drive.img" TAURUS_NOX3=1 TAURUS_ROUTE7C=1 TAURUS_HWCH= TAURUS_RET=f055598e=2 TAURUS_GPU2D=1
exec "$(dirname "$0")/../build/taurus" --flash "$d/flash.bin" --press r7@25+0.3 --press r7@45+0.3 --press r7@90+0.3 "$@"
