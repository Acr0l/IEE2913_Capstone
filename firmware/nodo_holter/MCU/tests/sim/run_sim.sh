#!/bin/sh
# Simulación de la sesión de validación completa (15 min) con el código real del firmware de prueba, el test_mode.js
# real del navegador y el análisis real. Uso: make -C MCU/tests sim   (o sh MCU/tests/sim/run_sim.sh)
set -e
cd "$(dirname "$0")"
SRC=../..
gcc -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers -O2 -DCONFIG_HOLTER_ENABLE_SD=1 -DCONFIG_HOLTER_ENABLE_NIBP=1 \
    -I../zephyr_stub -I$SRC -o sim_sesion sim_sesion.c ../zephyr_stub/stub_impl.c $SRC/sd_format.c $SRC/crc16.c \
    $SRC/nibp_sched.c -lm
./sim_sesion
NODO_DATA=${NODO_DATA:-$SRC/../Nodo/data}
node sim_red.js paquetes.csv "$NODO_DATA/test_mode.js"
python3 sim_verificar.py .
