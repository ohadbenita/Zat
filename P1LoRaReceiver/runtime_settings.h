#pragma once

#include <stdint.h>

static inline bool parseBoundedUnsigned(const char *text, uint16_t minimum, uint16_t maximum,
                                        uint16_t &value) {
  if (!text || !*text) return false;
  uint32_t parsed = 0;
  for (const char *p = text; *p; p++) {
    if (*p < '0' || *p > '9') return false;
    const uint8_t digit = (uint8_t)(*p - '0');
    if (digit > maximum || parsed > ((uint32_t)maximum - digit) / 10) return false;
    parsed = parsed * 10 + digit;
  }
  if (parsed < minimum || parsed > maximum) return false;
  value = (uint16_t)parsed;
  return true;
}
