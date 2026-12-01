#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

template <typename Token>
static inline void keepCsrfToken(Token &current, const Token &candidate) {
  if (current.length() == 0) current = candidate;
}

template <typename Value>
static inline bool configValueChanged(const Value &current, const Value &next) {
  return !(current == next);
}

template <typename Value>
static inline Value passwordAfterEdit(const Value &saved, const Value &entered, bool clear) {
  if (clear) return Value();
  return entered.length() == 0 ? saved : entered;
}

static inline void formatUptime(char *out, size_t size, uint64_t seconds) {
  snprintf(out, size, "%llud %02u:%02u:%02u", (unsigned long long)(seconds / 86400),
           (unsigned)((seconds / 3600) % 24), (unsigned)((seconds / 60) % 60),
           (unsigned)(seconds % 60));
}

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

static inline bool parseSensorGraceSeconds(const char *text, uint16_t &seconds) {
  if (!text || !*text) return false;
  uint16_t parsed = 0;
  for (const char *p = text; *p; p++) {
    if (*p < '0' || *p > '9') return false;
    const uint8_t digit = (uint8_t)(*p - '0');
    if (parsed > (600 - digit) / 10) return false;
    parsed = (uint16_t)(parsed * 10 + digit);
  }
  if (parsed < 10) return false;
  seconds = parsed;
  return true;
}

static inline bool parseMqttPort(const char *text, uint16_t &port) {
  if (!text || !*text) return false;
  uint32_t parsed = 0;
  for (const char *p = text; *p; p++) {
    if (*p < '0' || *p > '9') return false;
    const uint32_t digit = (uint32_t)(*p - '0');
    if (parsed > (65535U - digit) / 10U) return false;
    parsed = parsed * 10U + digit;
  }
  if (parsed == 0) return false;
  port = (uint16_t)parsed;
  return true;
}

static inline bool validHost(const char *text, uint16_t maxLength) {
  if (!text) return false;
  uint16_t length = 0;
  for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
    if (*p <= 32 || *p >= 127 || *p == '/' || *p == '\\' || *p == '?' || *p == '#') return false;
    if (++length > maxLength) return false;
  }
  return true;
}

static inline bool validOtaHostname(const char *text) {
  if (!text || !*text) return false;
  uint8_t length = 0;
  for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
    const bool alphaNumeric = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                              (*p >= '0' && *p <= '9');
    if (!alphaNumeric && *p != '-' && *p != '.') return false;
    if (++length > 32) return false;
  }
  return true;
}
