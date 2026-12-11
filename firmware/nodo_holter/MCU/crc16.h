#ifndef CRC16_H_
#define CRC16_H_

#include <stdint.h>
#include <stddef.h>

/* CRC-16/CCITT-FALSE, usado para el código de redundancia cíclica de
 * cada trama de 512 B en la microSD. */
uint16_t crc16_ccitt(const uint8_t *data, size_t len);

#endif /* CRC16_H_ */
