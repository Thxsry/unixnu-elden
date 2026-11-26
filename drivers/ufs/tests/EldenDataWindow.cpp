// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../EldenDataWindow.h"
#include <cassert>
#include <cstdint>
#include <cstring>

static void write10(uint8_t (&cdb)[10], uint32_t lba, uint16_t blocks) {
  cdb[0] = 0x2a; cdb[1] = 8;
  for (unsigned i = 0; i < 4; ++i) cdb[2+i] = static_cast<uint8_t>(lba >> (24-8*i));
  cdb[7] = static_cast<uint8_t>(blocks >> 8);
  cdb[8] = static_cast<uint8_t>(blocks);
}
int main() {
  assert(eldenDataRegionMatches(10017666,238820473));
  assert(!eldenDataRegionMatches(10017665,238820474));
  assert(!eldenDataRegionMatches(10017666,238820474));
  uint8_t cdb[10] = {};
  write10(cdb,10017666,1);
  assert(eldenDataWriteCommand(true,0,cdb,10,1,4096));
  assert(!eldenDataWriteCommand(false,0,cdb,10,1,4096));
  assert(!eldenDataWriteCommand(true,1,cdb,10,1,4096));
  assert(!eldenDataWriteCommand(true,0,cdb,10,1,8192));
  write10(cdb,10017665,1);
  assert(!eldenDataWriteCommand(true,0,cdb,10,1,4096));
  write10(cdb,248838138,2);
  assert(!eldenDataWriteCommand(true,0,cdb,10,1,8192));
  write10(cdb,248838138,1);
  assert(eldenDataWriteCommand(true,0,cdb,10,1,4096));
  assert(!eldenDataWriteCommand(true,0,cdb,10,2,4096));
  cdb[1]=0;
  assert(!eldenDataWriteCommand(true,0,cdb,10,1,4096));
  cdb[0]=0x42;
  assert(!eldenDataWriteCommand(true,0,cdb,10,1,4096));
  std::memset(cdb,0,sizeof(cdb));
  cdb[0]=0x35;
  assert(eldenDataWriteCommand(true,0,cdb,10,0,0));
  assert(!eldenDataWriteCommand(false,0,cdb,10,0,0));
  cdb[1]=2;
  assert(!eldenDataWriteCommand(true,0,cdb,10,0,0));
}
