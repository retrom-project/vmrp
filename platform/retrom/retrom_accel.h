#ifndef RETROM_ACCEL_H
#define RETROM_ACCEL_H

#include <stddef.h>
#include <stdint.h>
#include <unicorn/unicorn.h>

void retrom_accel_attach(uc_engine *uc, const uint8_t *code_buf, size_t code_len);

#endif
