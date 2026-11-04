/* SPDX-License-Identifier: MPL-2.0
 * Original network-cable regression: delayed consumption with IME masked.
 * No commercial game code or data is included.
 */
typedef unsigned int u32;
typedef unsigned short u16;
#define R16(a) (*(volatile u16*)(a))
#define STATUS ((volatile u32*)0x02000000)
void rfu_main(void) {
    for (unsigned i = 0; i < 8; ++i) STATUS[i] = 0;
    R16(0x04000208) = 0;
    R16(0x04000200) = 0x80;
    R16(0x04000134) = 0;
    R16(0x04000128) = 0x6003;
    unsigned id = (R16(0x04000128) >> 4) & 3;
    STATUS[0] = 1; STATUS[5] = id;
    R16(0x0400012A) = ((0xA + id) << 12) | 1;
    unsigned previous = 0, seen = 0;
    for (;;) {
        if (R16(0x04000202) & 0x80) {
#if ROLE == 1
            for (volatile unsigned delay = 0; delay < 6000; ++delay) {}
#endif
            u16 first = R16(0x04000120), second = R16(0x04000122);
            if ((first & 0xF000) == 0xA000 && (second & 0xF000) == 0xB000) {
                unsigned received = (id ? first : second) & 0xFFF;
                if (seen && received != ((previous + 1) & 0xFFF)) ++STATUS[3];
                previous = received; seen = 1;
                ++STATUS[1]; STATUS[0] = 3; STATUS[4] = 3;
            }
            ++STATUS[2];
            STATUS[6] = first | ((u32) second << 16);
            R16(0x0400012A) = ((0xA + id) << 12) | ((STATUS[2] + 1) & 0xFFF);
            R16(0x04000202) = 0x80;
        }
#if ROLE == 0
        if ((R16(0x04000128) & 8) && !(R16(0x04000128) & 0x80) && !(R16(0x04000202) & 0x80)) R16(0x04000128) = 0x6083;
#endif
        for (volatile unsigned wait = 0; wait < 2000; ++wait) {}
    }
}
