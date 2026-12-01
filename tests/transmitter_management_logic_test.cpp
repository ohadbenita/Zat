#include <assert.h>
#include <stdint.h>

#include "../P1LoRaTransmitter/management_logic.h"

int main() {
  uint32_t value = 0;
  assert(parseUnsignedSetting("2000", 2000, 30000, value) && value == 2000);
  assert(parseUnsignedSetting("30000", 2000, 30000, value) && value == 30000);
  assert(!parseUnsignedSetting("1999", 2000, 30000, value));
  assert(!parseUnsignedSetting("30001", 2000, 30000, value));
  assert(!parseUnsignedSetting("-1", 0, UINT32_MAX, value));
  assert(!parseUnsignedSetting("4294967296", 0, UINT32_MAX, value));
  assert(!parseUnsignedSetting("", 0, UINT32_MAX, value));
}
