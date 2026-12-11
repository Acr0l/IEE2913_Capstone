# Pruebas en el PC de los módulos puros de presión y del hilo SD (sin Zephyr: solo libc y math; el hilo SD usa
# el Zephyr simulado de zephyr_stub/).
#   make -C tests          compila y corre todo
#   make -C tests health   solo nibp_health (paso 11)
#   make -C tests sdthread solo el hilo SD: ensamblado de tramas, catálogo de eventos y cierre (paso 13)
#   make -C tests ecg      cadena ECG real: calidad por ruido (0x12), ramas de filtrado, contador de Fast_Telemetry
# Los test_*.c viven en esta carpeta y incluyen los módulos con "../".
CC      ?= gcc
CFLAGS  ?= -std=c11 -Wall -Wextra -O1 -g
LDLIBS  := -lm
SRC     := ..

.PHONY: all test algo sched health sdthread sdinstr instr ecg golden banco bancoecg batt cycle tech rtc sim clean
all test: algo sched health sdthread sdinstr instr ecg golden banco bancoecg batt cycle tech rtc

# Vector de referencia del detector de onda R para la réplica del navegador (Nodo/data/holter_db.js, McuEcgReplica):
# ecg_analysis.c REAL, sin FMA (como el firmware: -ffp-contract=off en CMakeLists.txt). Escribe los archivos en
# Nodo/test/fixtures/ si la carpeta del Nodo está al lado; si no, aquí mismo. La prueba de Node
# (Nodo/test/test_mcu_replica.js) exige que la réplica dé exactamente los mismos latidos y FC.
GOLDEN_DIR := $(if $(wildcard $(SRC)/../Nodo/test),$(SRC)/../Nodo/test/fixtures,.)
test_ecg_golden: test_ecg_golden.c $(SRC)/ecg_analysis.c $(SRC)/filters.c $(SRC)/telemetry.c $(SRC)/app_config.h $(SRC)/sd_format.h
	$(CC) -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers -O1 -g -ffp-contract=off -DCONFIG_HOLTER_ENABLE_SD=1 \
		-DCONFIG_HOLTER_ENABLE_NIBP=1 -Izephyr_stub -I$(SRC) -o $@ test_ecg_golden.c $(SRC)/filters.c $(SRC)/telemetry.c $(LDLIBS)
golden: test_ecg_golden
	mkdir -p $(GOLDEN_DIR)
	./test_ecg_golden $(GOLDEN_DIR)/mcu_ecg_golden.bin $(GOLDEN_DIR)/mcu_ecg_golden.json

# Protocolo del firmware de BANCO (banco/banco_codec.c REAL). Escribe el vector común banco_vector.json junto al de
# la réplica (Nodo/test/fixtures/ si existe): Nodo/test/test_banco_proto.js lo decodifica con data_banco/banco_proto.js.
test_banco_proto: test_banco_proto.c $(SRC)/banco/banco_codec.c $(SRC)/banco/banco_codec.h $(SRC)/banco/banco_proto.h \
		  $(SRC)/banco/banco_params.h
	$(CC) $(CFLAGS) -I$(SRC)/banco -o $@ test_banco_proto.c $(SRC)/banco/banco_codec.c $(LDLIBS)
banco: test_banco_proto
	mkdir -p $(GOLDEN_DIR)
	./test_banco_proto $(GOLDEN_DIR)/banco_vector.json

# Cadena ECG REAL: ecg_analysis.c se incluye entero (como storage_sd.c) con el Zephyr simulado y se le dan muestras
# sintéticas (calidad por ruido, ramas de filtrado, contador de secuencia). `make -C tests sweep` imprime el barrido de
# spk/nrm contra ruido que justifica ECG_Q_SNR_MIN.
test_ecg_analysis: test_ecg_analysis.c $(SRC)/ecg_analysis.c $(SRC)/filters.c $(SRC)/telemetry.c $(SRC)/app_config.h
	$(CC) -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers -O1 -g -ffp-contract=off -DCONFIG_HOLTER_ENABLE_SD=1 -DCONFIG_HOLTER_ENABLE_NIBP=1 \
		-Izephyr_stub -I$(SRC) -o $@ test_ecg_analysis.c $(SRC)/filters.c $(SRC)/telemetry.c $(LDLIBS)

test_nibp_algo: test_nibp_algo.c $(SRC)/nibp_algo.c $(SRC)/filters.c $(SRC)/nibp_algo.h $(SRC)/filters.h
	$(CC) $(CFLAGS) -o $@ test_nibp_algo.c $(SRC)/nibp_algo.c $(SRC)/filters.c $(LDLIBS)

test_nibp_sched: test_nibp_sched.c $(SRC)/nibp_sched.c $(SRC)/nibp_sched.h
	$(CC) $(CFLAGS) -o $@ test_nibp_sched.c $(SRC)/nibp_sched.c $(LDLIBS)

test_nibp_health: test_nibp_health.c $(SRC)/nibp_health.c $(SRC)/nibp_health.h
	$(CC) $(CFLAGS) -o $@ test_nibp_health.c $(SRC)/nibp_health.c $(LDLIBS)

# storage_sd.c se incluye entero en la prueba (para llamar a sus funciones internas) y se compila con gnu11
# porque el Zephyr simulado usa extensiones de GNU.
test_storage_sd: test_storage_sd.c zephyr_stub/stub_impl.c $(SRC)/storage_sd.c $(SRC)/storage_sd.h \
		 $(SRC)/sd_format.c $(SRC)/sd_format.h $(SRC)/crc16.c
	$(CC) -std=gnu11 -Wall -Wextra -O1 -g -DCONFIG_HOLTER_ENABLE_SD=1 -DCONFIG_HOLTER_ENABLE_NIBP=1 \
		-Izephyr_stub -I$(SRC) -o $@ test_storage_sd.c zephyr_stub/stub_impl.c $(SRC)/sd_format.c \
		$(SRC)/crc16.c $(LDLIBS)

# Build de prueba (CONFIG_HOLTER_TEST, PROTOCOLO_VALIDACION.md): el hilo SD con la instrumentación de latencia, y los
# cálculos puros de test_instr_calc.h.
test_storage_sd_instr: test_storage_sd_instr.c zephyr_stub/stub_impl.c $(SRC)/storage_sd.c $(SRC)/storage_sd.h \
		 $(SRC)/sd_format.c $(SRC)/sd_format.h $(SRC)/crc16.c $(SRC)/test_instr.h
	$(CC) -std=gnu11 -Wall -Wextra -O1 -g -DCONFIG_HOLTER_ENABLE_SD=1 -DCONFIG_HOLTER_ENABLE_NIBP=1 \
		-Izephyr_stub -I$(SRC) -o $@ test_storage_sd_instr.c zephyr_stub/stub_impl.c $(SRC)/sd_format.c \
		$(SRC)/crc16.c $(LDLIBS)

test_instr: test_instr.c $(SRC)/test_instr_calc.h
	$(CC) $(CFLAGS) -o $@ test_instr.c $(LDLIBS)

algo: test_nibp_algo
	./test_nibp_algo
sched: test_nibp_sched
	./test_nibp_sched
health: test_nibp_health
	./test_nibp_health
ecg: test_ecg_analysis
	./test_ecg_analysis
sweep: test_ecg_analysis
	./test_ecg_analysis sweep
sdinstr: test_storage_sd_instr
	./test_storage_sd_instr
instr: test_instr
	./test_instr

# Sesión de validación completa simulada (15 min): firmware real de la SD y del planificador, test_mode.js real del
# navegador y el análisis real (python/validacion). Necesita gcc, node y python3 con numpy/scipy/matplotlib.
sim:
	sh sim/run_sim.sh
sdthread: test_storage_sd
	./test_storage_sd
	python3 $(SRC)/python/read_holter.py stub_sd_root/26101701.BIN --events > /dev/null

clean:
	rm -rf test_nibp_algo test_nibp_sched test_nibp_health test_storage_sd test_storage_sd_instr test_instr test_ecg_analysis test_ecg_golden test_banco_proto test_banco_ecg test_battery test_nibp_cycle test_tech_params test_rtc_retry stub_sd_root \
		sim/sim_sesion sim/sd sim/paquetes.csv sim/verdad.txt sim/verdad_red.json sim/nodo.log sim/nav.csv \
		sim/navegador_f0.BIN sim/resultados

# Análisis de ECG del BANCO (banco/banco_ecg.c REAL) contra el vector golden de ecg_analysis.c (make golden).
test_banco_ecg: test_banco_ecg.c $(SRC)/banco/banco_ecg.c $(SRC)/banco/banco_codec.c $(SRC)/filters.c $(SRC)/app_config.h
	$(CC) -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers -O1 -g -ffp-contract=off -Izephyr_stub -I$(SRC) \
		-I$(SRC)/banco -o $@ test_banco_ecg.c $(SRC)/banco/banco_codec.c $(SRC)/filters.c $(LDLIBS)
bancoecg: test_banco_ecg
	./test_banco_ecg $(GOLDEN_DIR)/mcu_ecg_golden.bin $(GOLDEN_DIR)/mcu_ecg_golden.json

# Ciclo de presión completo (nibp_control.c REAL) contra una manga simulada: la medición siempre se completa, solo la
# corta la presión máxima, y la falla del sistema de actuación se informa al terminar. Incluye el Modo Técnico.
test_nibp_cycle: test_nibp_cycle.c $(SRC)/nibp_control.c $(SRC)/nibp_algo.c $(SRC)/nibp_sched.c $(SRC)/nibp_health.c \
		 $(SRC)/filters.c $(SRC)/app_config.h
	$(CC) -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers -Wno-unused-function -O1 -g -DCONFIG_HOLTER_ENABLE_NIBP=1 \
		-DCONFIG_HOLTER_ENABLE_SD=1 -Izephyr_stub -I$(SRC) -o $@ test_nibp_cycle.c $(SRC)/nibp_algo.c $(SRC)/nibp_sched.c \
		$(SRC)/nibp_health.c $(SRC)/filters.c $(LDLIBS)
cycle: test_nibp_cycle
	./test_nibp_cycle

# Parámetros del Modo Técnico y umbrales (nvs_thresholds.c REAL, con la NVS simulada en RAM).
test_tech_params: test_tech_params.c $(SRC)/nvs_thresholds.c $(SRC)/nvs_thresholds.h $(SRC)/app_config.h
	$(CC) -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers -O1 -g -Izephyr_stub -I$(SRC) -o $@ test_tech_params.c $(LDLIBS)
tech: test_tech_params
	./test_tech_params

# Reloj (rtc_time.c REAL) con un DS3231 simulado que no se deja programar: la sesión sigue y se reintenta.
test_rtc_retry: test_rtc_retry.c $(SRC)/rtc_time.c $(SRC)/rtc_time.h $(SRC)/app_config.h
	$(CC) -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers -O1 -g -Izephyr_stub -I$(SRC) -o $@ test_rtc_retry.c $(LDLIBS)
rtc: test_rtc_retry
	./test_rtc_retry

# Monitor de batería (battery_monitor.c REAL) con el divisor RC de la PCB v2 y un ADS simulado.
test_battery: test_battery.c $(SRC)/battery_monitor.c $(SRC)/app_config.h
	$(CC) -std=gnu11 -Wall -Wextra -Wno-missing-field-initializers -O1 -g -Izephyr_stub -I$(SRC) -o $@ test_battery.c $(LDLIBS)
batt: test_battery
	./test_battery
