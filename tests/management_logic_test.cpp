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
}
