#ifndef UNUSED_PINS_H_
#define UNUSED_PINS_H_

/* ============================================================================
 *  unused_pins.h — Pines sin uso (P1.06 y P1.10, más los de secciones desactivadas; lista en
 *  UNUSED_PINS_LIST de app_config.h).
 *
 *  unused_pins_init() los deja DESCONECTADOS (buffer de entrada apagado, sin pull, sin salida):
 *  no consumen ni leen nada. Es además el estado de reset del nRF52840; se fuerza
 *  explícitamente para no depender de lo que haya dejado el bootloader UF2.
 *
 *  Llamar PRIMERO en main(), antes de inicializar cualquier módulo.
 * ============================================================================ */

void unused_pins_init(void);

#endif /* UNUSED_PINS_H_ */
