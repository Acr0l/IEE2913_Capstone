#include "crc16.h"

/* Tabla por nibble del polinomio 0x1021 (16 entradas: 32 B de flash). */
static const uint16_t crc_tab[16] = {
	0x0000, 0x1021, 0x2042, 0x3063, 0x4084, 0x50A5, 0x60C6, 0x70E7,
	0x8108, 0x9129, 0xA14A, 0xB16B, 0xC18C, 0xD1AD, 0xE1CE, 0xF1EF,
};

uint16_t crc16_ccitt(const uint8_t *data, size_t len)
{
	uint16_t crc = 0xFFFF;

	for (size_t i = 0; i < len; i++) {
		crc = (uint16_t)((crc << 4) ^ crc_tab[((crc >> 12) ^ (data[i] >> 4)) & 0x0F]);
		crc = (uint16_t)((crc << 4) ^ crc_tab[((crc >> 12) ^ data[i]) & 0x0F]);
	}
	return crc;
}
