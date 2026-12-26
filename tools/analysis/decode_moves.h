#pragma once

static void decode_moves(const uint64_t *buf, unsigned count, uint32_t *regs)
{
   for (unsigned n = 0; n < count; n++) {
      pan_cast_and_unpack(&buf[n], CS_BASE, base);
      if (base.opcode == MALI_CS_OPCODE_MOVE48) {
         pan_cast_and_unpack(&buf[n], CS_MOVE48, move);
         if (move.destination >= 95 || move.destination % 2)
            abort();
         regs[move.destination] = move.immediate;
         regs[move.destination + 1] = move.immediate >> 32;
      } else if (base.opcode == MALI_CS_OPCODE_MOVE32) {
         pan_cast_and_unpack(&buf[n], CS_MOVE32, move);
         if (move.destination >= 96)
            abort();
         regs[move.destination] = move.immediate;
      } else {
         abort();
      }
   }
}
