#include <assert.h>

#include "../P1LoRaReceiver/receiver_logic.h"

int main() {
  P1Packet status{};
  status.networkId = 0xA101;
  ReceiverState state;
  state.recordPacket(status, -89, 500);
  assert(state.linkOn);
  assert(!state.meterOnline);
  assert(!state.hasLatestReading);

  P1Packet packet{};
  packet.networkId = 0xA101;
  packet.seq = 42;
  packet.crcErrors = 3;
  packet.reading.present = 1UL << F_POWER;
  packet.reading.value[F_POWER] = 1532;

  state.recordPacket(packet, -91, 1000);

  assert(state.lastPacketMs == 1000);
  assert(state.linkOn);
  assert(state.meterOnline);
  assert(state.lastDataMs == 1000);
  assert(state.hasLatestReading);
  assert(state.latestReading.reading.value[F_POWER] == 1532);
  assert(state.lastCrcErrors == 3);
  assert(state.hasLastRssi && state.lastRssiDbm == -91);

  status.crcErrors = 4;
  state.recordPacket(status, -90, 1500);
  assert(state.lastPacketMs == 1500);
  assert(state.lastDataMs == 1000);
  assert(state.meterOnline);
  assert(state.lastCrcErrors == 4);
  assert(state.latestReading.reading.value[F_POWER] == 1532);
}
