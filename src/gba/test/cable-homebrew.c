/* SPDX-License-Identifier: MPL-2.0
 * Original multiplayer-cable diagnostic. Uses the existing RFU test entry stub.
 * Status at 02000000: stage, valid received transfers, sends, invalid transfers,
 * observed valid participant mask, local hardware ID, MULTI0/1, MULTI2/3.
 * Tolerates unplugging; hardware IDs give four distinct data patterns.
 */
typedef unsigned int u32;
typedef unsigned short u16;
#define R16(a) (*(volatile u16*)(a))
#define STATUS ((volatile u32*)0x02000000)
void rfu_main(void) {
    R16(0x04000208) = 0;
    for (unsigned i = 0; i < 8; ++i) STATUS[i] = 0;
    R16(0x04000134) = 0;
    R16(0x04000128) = 0x6003;
    STATUS[0] = 1;
    for (;;) {
        unsigned id = (R16(0x04000128) >> 4) & 3;
        STATUS[5] = id;
        R16(0x0400012A) = ((0xA + id) << 12) | ((STATUS[2] + 1) & 0xFFF);
        if (R16(0x04000202) & 0x80) {
            R16(0x04000202) = 0x80;
            ++STATUS[2];
            u16 first = R16(0x04000120), second = R16(0x04000122);
            unsigned mask = 0;
            for (unsigned i = 0; i < 4; ++i)
                if ((R16(0x04000120 + i * 2) & 0xF000) == ((0xA + i) << 12)) mask |= 1 << i;
            STATUS[6] = first | ((u32) second << 16);
            STATUS[7] = R16(0x04000124) | ((u32) R16(0x04000126) << 16);
            if ((first & 0xF000) == 0xA000 && (second & 0xF000) == 0xB000) {
                ++STATUS[1]; STATUS[0] = 3; STATUS[4] |= mask;
                R16(0x04000000) = 0x0403; R16(0x06000000) = 31 << 5;
            } else ++STATUS[3];
        }
#if ROLE == 0
        if (!(R16(0x04000128) & 0x80)) R16(0x04000128) = 0x6083;
#endif
        for (volatile unsigned wait = 0; wait < 10000; ++wait) {}
    }
}
