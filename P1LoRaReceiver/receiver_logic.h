#pragma once

#include "p1_packet.h"

struct ReceiverState {
  uint32_t lastPacketMs = 0;
  uint32_t lastDataMs = 0;
  int lastRssiDbm = 0;
  uint16_t lastCrcErrors = 0;
  bool hasLastRssi = false;
  bool hasLatestReading = false;
  bool meterOnline = false;
  bool linkOn = false;
  P1Packet latestReading{};

  void recordPacket(const P1Packet &packet, int rssi, uint32_t now) {
    lastPacketMs = now;
    linkOn = true;
    hasLastRssi = rssi != 0;
    if (hasLastRssi) lastRssiDbm = rssi;
    lastCrcErrors = packet.crcErrors;
    if (packet.reading.present == 0) return;

    lastDataMs = now;
    meterOnline = true;
    latestReading = packet;
    hasLatestReading = true;
  }
};
