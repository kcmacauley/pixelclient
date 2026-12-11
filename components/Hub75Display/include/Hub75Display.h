#pragma once
#include <stdbool.h>
#include <inttypes.h>

#ifdef __cplusplus
extern "C" {
#endif

void hub75DisplaySetup();
void hub75DisplayDraw(const uint8_t*);
void hub75DisplaySetEnabled(bool enabled);
bool hub75DisplayIsEnabled();
void hub75DisplaySetBrightness(uint8_t value);
uint8_t hub75DisplayGetBrightness();

#ifdef __cplusplus
} // extern "C"
#endif
