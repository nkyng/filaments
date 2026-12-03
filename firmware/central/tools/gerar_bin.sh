#!/bin/bash
# Compila e gera os .bin unicos (gravar em 0x0).
#   bin/central-cyd.bin, bin/central-cyd-st7789.bin  -> sem a Mont (vao para o Git)
#   bin/central-cyd-mont.bin                         -> com a Mont (so no Mac, fora do Git)
# A versao com a Mont exige src/fontes_mont/mont.h (tools/gerar_fontes.py).
set -e
cd "$(dirname "$0")/.."
PIO=~/.platformio/penv/bin/pio
PY=~/.esptool-venv/bin/python
BOOT=~/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin

merge() {  # merge <ambiente> <saida>
  local d=.pio/build/$1
  $PY -m esptool --chip esp32 merge_bin -o "$2" --flash_mode dio --flash_freq 40m --flash_size 4MB \
    0x1000 $d/bootloader.bin 0x8000 $d/partitions.bin 0xe000 $BOOT 0x10000 $d/firmware.bin | tail -1
}

for e in cyd cyd-st7789; do
  PLATFORMIO_BUILD_FLAGS=-DSEM_MONT $PIO run -e $e | tail -1
  merge $e bin/central-$e.bin
done

if [ -f src/fontes_mont/mont.h ]; then
  $PIO run -e cyd | tail -1
  merge cyd bin/central-cyd-mont.bin
  cp .pio/build/cyd/firmware.bin bin/central-cyd-mont-app.bin  # so o programa (0x10000): mantem calibracao e Wi-Fi
else
  echo "Sem src/fontes_mont/mont.h: rode tools/gerar_fontes.py para a versao com a Mont."
fi
