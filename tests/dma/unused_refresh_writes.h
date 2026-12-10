/* The refresh fixtures poll $4212 or touch the SA-1. Builds whose linker
 * retains other bus branches still reject an accidental write through one. */
void ppu_wlog_note_reg(uint16_t reg, uint8_t val) {
  (void)reg; (void)val; abort();
}
void ppu_rasterRecord(uint16_t reg, uint16_t line, uint8_t val) {
  (void)reg; (void)line; (void)val; abort();
}
void joypad_write_iobit(Snes *snes, uint8_t val) {
  (void)snes; (void)val; abort();
}
void joypad_write_strobe(Snes *snes, uint8_t val) {
  (void)snes; (void)val; abort();
}
void ppudma_record_dma(int channel, int from_b, uint8_t bank, uint16_t addr,
                       uint8_t b_addr, uint16_t size) {
  (void)channel; (void)from_b; (void)bank; (void)addr; (void)b_addr; (void)size;
  abort();
}
