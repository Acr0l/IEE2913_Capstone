#ifndef STUB_GPIO_H_
#define STUB_GPIO_H_
#include <zephyr/device.h>
struct gpio_dt_spec { const struct device *port; unsigned pin; };
#define GPIO_DT_SPEC_GET_BY_IDX(n, p, i) { &stub_spi_dev, 0 }
#define GPIO_OUTPUT_INACTIVE 1
#define GPIO_DISCONNECTED 2
#define GPIO_INPUT 4
#define GPIO_INT_EDGE_BOTH 8
/* Para test_aux_io.c (las implementa la prueba): botón con interrupción y LED por alias de devicetree. */
#include <stdint.h>
typedef uint32_t gpio_port_pins_t;
struct gpio_callback;
typedef void (*gpio_callback_handler_t)(const struct device *, struct gpio_callback *, gpio_port_pins_t);
struct gpio_callback { gpio_callback_handler_t handler; gpio_port_pins_t pin_mask; };
#define DT_ALIAS(a) a
#define GPIO_DT_SPEC_GET(n, p) { 0, 0 }
int gpio_pin_set_dt(const struct gpio_dt_spec *s, int v);
int gpio_pin_get_dt(const struct gpio_dt_spec *s);
void gpio_init_callback(struct gpio_callback *c, gpio_callback_handler_t h, gpio_port_pins_t m);
int gpio_add_callback(const struct device *p, struct gpio_callback *c);
int gpio_pin_interrupt_configure_dt(const struct gpio_dt_spec *s, int f);
static inline bool gpio_is_ready_dt(const struct gpio_dt_spec *s) { (void)s; return true; }
static inline int gpio_pin_configure(const struct device *p, unsigned pin, int f) { (void)p; (void)pin; (void)f; return 0; }
static inline int gpio_pin_configure_dt(const struct gpio_dt_spec *s, int f) { (void)s; (void)f; return 0; }
#endif
