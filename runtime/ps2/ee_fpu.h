#pragma once
#include <stdint.h>
void ee_fpu_s(uint32_t op);          /* COP1 S format */
void ee_fpu_w(uint32_t op);          /* COP1 W format */
uint32_t ee_fcr_read(int n);
void ee_fcr_write(int n, uint32_t v);
