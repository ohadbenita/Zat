#pragma once

#include <stdint.h>

static inline bool parseUnsignedSetting(const char *text, uint32_t minimum, uint32_t maximum,
                                        uint32_t &value) {
  if (!text || !*text) return false;
  uint32_t parsed = 0;
  for (const char *p = text; *p; p++) {
    if (*p < '0' || *p > '9') return false;
    const uint8_t digit = (uint8_t)(*p - '0');
    if (parsed > (UINT32_MAX - digit) / 10) return false;
    parsed = parsed * 10 + digit;
  }
  if (parsed < minimum || parsed > maximum) return false;
  value = parsed;
  return true;
}
