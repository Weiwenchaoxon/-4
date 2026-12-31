#ifndef CLAP_OLED_H
#define CLAP_OLED_H
#include <stdint.h>
void OLED_Init(void);
void OLED_Show(const char *name, uint32_t count);
void OLED_Retry(void);
#endif
