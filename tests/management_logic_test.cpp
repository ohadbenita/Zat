#include <assert.h>
#include <stdint.h>
#include <string>
#include <string.h>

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

  assert(parseSensorGraceSeconds("10", minutes) && minutes == 10);
  assert(parseSensorGraceSeconds("120", minutes) && minutes == 120);
  assert(parseSensorGraceSeconds("600", minutes) && minutes == 600);
  assert(!parseSensorGraceSeconds("9", minutes));
  assert(!parseSensorGraceSeconds("601", minutes));
  assert(!parseSensorGraceSeconds("655360000000000000000", minutes));
  assert(!parseSensorGraceSeconds("-1", minutes));
  assert(!parseSensorGraceSeconds("", minutes));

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

  std::string csrfToken;
  keepCsrfToken(csrfToken, std::string("first tab"));
  keepCsrfToken(csrfToken, std::string("second tab"));
  assert(csrfToken == "first tab");
  assert(!configValueChanged(std::string("saved"), std::string("saved")));
  assert(configValueChanged(std::string("saved"), std::string("new")));
  assert(!configValueChanged((uint16_t)1883, (uint16_t)1883));
  assert(passwordAfterEdit(std::string("saved"), std::string(), false) == "saved");
  assert(passwordAfterEdit(std::string("saved"), std::string("new"), false) == "new");
  assert(passwordAfterEdit(std::string("saved"), std::string("new"), true).empty());

  char uptime[32];
  formatUptime(uptime, sizeof(uptime), 0);
  assert(strcmp(uptime, "0d 00:00:00") == 0);
  formatUptime(uptime, sizeof(uptime), 90061);
  assert(strcmp(uptime, "1d 01:01:01") == 0);
  formatUptime(uptime, sizeof(uptime), (uint64_t)50 * 86400 + 1);
  assert(strcmp(uptime, "50d 00:00:01") == 0);
}
