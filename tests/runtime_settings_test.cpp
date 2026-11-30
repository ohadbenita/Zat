#include <assert.h>

#include "../P1LoRaReceiver/runtime_settings.h"

int main() {
  uint16_t value = 0;
  assert(parseBoundedUnsigned("1", 1, 15, value) && value == 1);
  assert(parseBoundedUnsigned("15", 1, 15, value) && value == 15);
  assert(parseBoundedUnsigned("0", 0, 3600, value) && value == 0);
  assert(parseBoundedUnsigned("3600", 0, 3600, value) && value == 3600);
  assert(!parseBoundedUnsigned(nullptr, 0, 3600, value));
  assert(!parseBoundedUnsigned("", 0, 3600, value));
  assert(!parseBoundedUnsigned("-1", 0, 3600, value));
  assert(!parseBoundedUnsigned("1x", 0, 3600, value));
  assert(!parseBoundedUnsigned("9", 0, 0, value));
  assert(!parseBoundedUnsigned("16", 1, 15, value));
  assert(!parseBoundedUnsigned("65536", 0, 65535, value));
}
