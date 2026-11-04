/* SPDX-License-Identifier: MPL-2.0
 * Original two-player normal 8/32-bit cable register and IRQ diagnostic.
 * Status: stage, valid receive count, completions, invalid receive count,
 * observed bit width, role, last received word, last sent word.
 */
typedef unsigned int u32;
typedef unsigned short u16;
#define R16(a) (*(volatile u16*)(a))
#define R32(a) (*(volatile u32*)(a))
#define STATUS ((volatile u32*)0x02000000)
#if BITS == 32
#define CONTROL 0x5002
#define DATA R32(0x04000120)
#else
#define CONTROL 0x4002
#define DATA R16(0x0400012A)
#endif
void rfu_main(void) {
    R16(0x04000208) = 0;
    for (unsigned i = 0; i < 8; ++i) STATUS[i] = 0;
    STATUS[0] = 1; STATUS[5] = ROLE;
    R16(0x04000134) = 0;
    R16(0x04000128) = CONTROL | !ROLE;
    for (;;) {
        if (R16(0x04000202) & 0x80) {
            R16(0x04000202) = 0x80;
            u32 received = DATA;
            STATUS[6] = received; ++STATUS[2];
#if BITS == 32
            unsigned valid = ROLE ? (received & 0xFFFF0000) == 0xA1000000 : received == 0xFFFFFFFF;
#else
            unsigned valid = ROLE ? (received & 0xF0) == 0xA0 : received == 255;
#endif
            if (valid) { ++STATUS[1]; STATUS[0] = 3; STATUS[4] = BITS; }
            else ++STATUS[3];
        }
        if (!(R16(0x04000128) & 0x80)) {
#if BITS == 32
            STATUS[7] = (ROLE ? 0xB1000000 : 0xA1000000) | ((STATUS[2] + 1) & 0xFFFF);
#else
            STATUS[7] = (ROLE ? 0xB0 : 0xA0) | ((STATUS[2] + 1) & 15);
#endif
            DATA = STATUS[7];
            R16(0x04000128) = CONTROL | !ROLE | 0x80;
        }
        for (volatile unsigned wait = 0; wait < 10000; ++wait) {}
    }
}
