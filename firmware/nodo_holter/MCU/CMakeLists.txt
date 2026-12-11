# ============================================================
#  IEE2913 - Holter cardiovascular - CMakeLists.txt
#  Grupo 2 (Hoffmann / Landeta / Lorca)
#
#  Placa real (Pro Micro nRF52840, flasheo por USB + RST):
#    west build -b promicro_nrf52840/nrf52840/uf2 . -- \
#      -DDTC_OVERLAY_FILE="promicro_nrf52840.overlay;usb_console.overlay" \
#      -DEXTRA_CONF_FILE=promicro_nrf52840_uf2.conf
#  Kit de desarrollo (DK, flasheo por SWD):
#    west build -b nrf52840dk/nrf52840 .
#  (nrf52840dk_nrf52840.overlay y boards/nrf52840dk_nrf52840.conf se
#  detectan solos por el nombre del board; ver README_PROGRAMACION.md.)
# ============================================================
cmake_minimum_required(VERSION 3.20.0)

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(holter_iee2913_grupo2)

target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Sin FMA: cada suma y producto en float se redondea por separado, igual que en el navegador (Math.fround).
# Así el Nodo replica bit a bit el detector de onda R desde la SD (Nodo/data/holter_db.js, McuEcgReplica).
target_compile_options(app PRIVATE -ffp-contract=off)

# --- FIRMWARE DE BANCO (CONFIG_HOLTER_BANCO=y, fragmento banco.conf; ver banco/BANCO.md) ---
#     Pruebas de hardware por etapas: MCU/banco/ más la capa de hardware que no depende de la sesión. No compila
#     nada del monitoreo. Se compila en su propia carpeta (build_banco): Zephyr recuerda EXTRA_CONF_FILE.
if(CONFIG_HOLTER_BANCO)
    target_include_directories(app PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/banco)
    target_sources(app PRIVATE
        banco/banco_main.c
        banco/banco_codec.c     # mensajes del protocolo y tabla de parámetros (C puro, probado en el PC)
        banco/banco_param.c
        banco/banco_core.c      # órdenes, estado y política ante la pérdida del enlace
        banco/banco_ble.c       # servicio GATT del banco
        banco/banco_log.c       # LOG_* por BLE
        banco/banco_alim.c      # VCC, P1.00
        banco/banco_act.c       # riel, bomba y válvula con PWM configurable en caliente
        banco/banco_io.c        # SW1 / SW2 y PARO local
        banco/banco_ui.c        # LED rojo y buzzer
        banco/banco_sen.c       # SAADC: ECG, presión DC y AC, lead-off, STREAM
        banco/banco_ecg.c       # cadena de filtros y detector de onda R de producción sobre el ECG del banco
        filters.c               # filtros de producción (C puro)
        banco/banco_i2c.c       # escaneo, ADS (batería), DS3231, LSM6DS3 y OLED
        banco/banco_sd.c        # microSD en su propio hilo (info, prueba, .BIN real, lista)
        sd_format.c             # formato de tramas de producción (C puro)
        crc16.c
        # Capa de hardware de producción, sin cambios:
        vcc.c
        i2c_bus.c
        unused_pins.c
    )
    message(WARNING "FIRMWARE DE BANCO (CONFIG_HOLTER_BANCO=y, banco.conf): pruebas de hardware, se anuncia como "
                    "Holter-BANCO. NO es el firmware de monitoreo ni para pacientes.")
    return()
endif()

target_sources(app PRIVATE
    main.c
    unused_pins.c           # pines sin uso / de secciones inactivas: desconectados
    vcc.c                   # VCC conmutado (P0.13): OLED, DS3231, AD8232 y microSD
    session.c               # secuencia de inicio/parada del monitoreo (única autoridad sobre VCC)

    # --- Estado global / máquina de estados ---
    telemetry.c
    state_machine.c
    rtc_time.c

    # --- Árbitro del bus I2C compartido (OLED > RTC > ADC de batería) ---
    i2c_bus.c

    # --- Alarmas y umbrales persistentes ---
    alarm_manager.c
    nvs_thresholds.c

    # --- Sensado y análisis en tiempo real ---
    saadc_stream.c          # TIMER3 -> PPI -> SAADC -> EasyDMA (ECG + NIBP)
    ecg_analysis.c
    nibp_hw.c               # sección de presión, capa de hardware: riel P0.09 + arranque seguro (stub con NIBP=n)
    nibp_control.c          # sección de presión (stub solo con CONFIG_HOLTER_ENABLE_NIBP=n, bring-up)
    lead_off.c
    battery_monitor.c
    filters.c

    # --- IMU: compilado como stub inactivo a propósito (ver imu.h/imu.c;
    #     imu_init()/imu_read() no son llamados desde main.c/ecg_analysis.c
    #     mientras no haya hardware IMU integrado). Se mantiene en la build
    #     para que reactivarlo sea solo descomentar las llamadas. ---
    imu.c

    # --- Interfaz de usuario local (solo el OLED: sin botones, buzzer ni alarma manual) ---
    ui_oled.c

    # --- Almacenamiento (microSD: stub si CONFIG_HOLTER_ENABLE_SD=n) ---
    storage_sd.c
    sd_format.c             # formato de tramas de 512 B (C puro)
    crc16.c

    # --- Comunicación BLE con el Nodo Cuidador ---
    ble_gatt.c

    # --- Robustez embebida ---
    watchdog.c
    reset_diag.c            # causa del último reinicio (alimentación / watchdog / error fatal) para el Nodo
)

# --- Módulos de la sección de presión (pasos 7, 10 y 11; C puro, sin Zephyr, probables en el PC).
#     nibp_control.c los incluye, así que se compilan con CONFIG_HOLTER_ENABLE_NIBP=y. De nibp_health.c el
#     firmware solo usa los tipos de las métricas (los detectores de falla no se llaman). Si falta alguno
#     el build se detiene acá con un mensaje claro, en vez de fallar más adelante en el compilador. ---
if(CONFIG_HOLTER_ENABLE_NIBP)
    foreach(f nibp_algo.c nibp_sched.c nibp_health.c)
        if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${f})
            target_sources(app PRIVATE ${f})
        else()
            message(FATAL_ERROR "Falta ${f}: lo exige nibp_control.c (pasos 7, 10 y 11 del plan). "
                                "Copiar los archivos de esos pasos a esta carpeta.")
        endif()
    endforeach()
endif()

# --- Diagnóstico por puerto serial (solo con CONFIG_HOLTER_DIAG=y, ver diag.conf) ---
if(CONFIG_HOLTER_DIAG)
    target_sources(app PRIVATE diag.c)
endif()

# --- Build de prueba para la validación cuantitativa (solo con CONFIG_HOLTER_TEST=y, ver holter_test.conf) ---
if(CONFIG_HOLTER_TEST)
    target_sources(app PRIVATE test_instr.c)
    # Aviso bien visible en la salida del build: este firmware dice "MODO PRUEBA" y NO es para pacientes. OJO: la
    # carpeta de build recuerda EXTRA_CONF_FILE; para el firmware normal se compila en OTRA carpeta (build) o con
    # "pristine" (west build -p always), si no holter_test.conf sigue activo aunque ya no se lo pase.
    message(WARNING "BUILD DE PRUEBA (CONFIG_HOLTER_TEST=y, holter_test.conf): el OLED dira MODO PRUEBA. "
                    "NO es el firmware normal ni para pacientes.")
endif()
if(CONFIG_HOLTER_TEST_BATT_FIXED_100)
    message(WARNING "PRUEBA DE BANCO (test_batt100.conf): bateria FIJA en 100 %, sin alarma de bateria baja ni "
                    "Apagado Seguro. NO es para pacientes.")
endif()
