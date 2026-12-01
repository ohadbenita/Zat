#include <assert.h>
#include <stdint.h>

#include "../P1LoRaReceiver/management_logic.h"

int main() {
  assert(!timeoutElapsed(10, 10, 0));
  assert(!timeoutElapsed(4999, 0, 5000));
  assert(timeoutElapsed(5000, 0, 5000));
  assert(timeoutElapsed(4, UINT32_MAX - 4995, 5000));
  uint16_t minutes = 0;
  assert(parseTimeoutMinutes("0", minutes) && minutes == 0);
  assert(parseTimeoutMinutes("120", minutes) && minutes == 120);
  assert(!parseTimeoutMinutes("121", minutes));
  assert(!parseTimeoutMinutes("655360000000000000000", minutes));
  assert(!parseTimeoutMinutes("-1", minutes));
  assert(!parseTimeoutMinutes("", minutes));

  assert(parseMqttPort("1883", minutes) && minutes == 1883);
  assert(parseMqttPort("65535", minutes) && minutes == 65535);
  assert(!parseMqttPort("0", minutes));
  assert(!parseMqttPort("65536", minutes));
  assert(!parseMqttPort("1x", minutes));
  assert(validHost("broker.local", 253));
  assert(validHost("", 253));
  assert(!validHost("broker.local/path", 253));
  assert(!validHost("bad host", 253));
  assert(validOtaHostname("zat-rx-a101"));
  assert(!validOtaHostname("zat/rx"));
}
