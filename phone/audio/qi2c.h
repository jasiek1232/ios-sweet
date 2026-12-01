/* GENI I2C on miami's audio bus (QUPv3 wrapper 1 SE4, i2c@4c90000) through /dev/pmem; see qi2c.c */
#ifndef QI2C_H
#define QI2C_H
#include <stdint.h>

extern int qi2c_quiet;		/* 1: no message on NACK / timeout (probing) */
int qi2c_init(void);		/* clocks, pins, FIFO mode, 100 kHz; 0 = ready */
int qi2c_read(unsigned addr, uint8_t reg, uint8_t *buf, unsigned n);
int qi2c_write(unsigned addr, uint8_t reg, const uint8_t *data, unsigned n);

#endif
