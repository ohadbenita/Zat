#pragma once

#include <stdint.h>

static inline bool timeoutElapsed(uint32_t now, uint32_t since, uint32_t timeoutMs) {
  return timeoutMs != 0 && (uint32_t)(now - since) >= timeoutMs;
}

static inline bool parseTimeoutMinutes(const char *text, uint16_t &minutes) {
  if (!text || !*text) return false;
  uint16_t parsed = 0;
  for (const char *p = text; *p; p++) {
    if (*p < '0' || *p > '9') return false;
    const uint8_t digit = (uint8_t)(*p - '0');
    if (parsed > (120 - digit) / 10) return false;
    parsed = (uint16_t)(parsed * 10 + digit);
  }
  minutes = parsed;
  return true;
}
