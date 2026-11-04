/* SPDX-License-Identifier: MPL-2.0
 * Original bare-metal RFU diagnostic, no commercial ROM or BIOS required.
 * Green screen means packets exchanged; red means a local protocol error.
 * Status words at 02000000: stage, packets received, packets sent, error. */
typedef unsigned int u32;
typedef unsigned short u16;
#define REG16(a) (*(volatile u16*)(a))
#define REG32(a) (*(volatile u32*)(a))
#define STATUS ((volatile u32*)0x02000000)
static void fail(u32 code) {
	STATUS[3] = code;
	REG16(0x04000000) = 0x0403;
	for (u32 i = 0; i < 240 * 160; ++i) REG16(0x06000000 + i * 2) = 31;
	for (;;) {}
}
static u32 spi(u32 word) {
	REG16(0x04000128) = 0x1003;
	REG32(0x04000120) = word;
	REG16(0x04000128) = 0x1083;
	u32 timeout = 100000;
	while ((REG16(0x04000128) & 128) && --timeout) {}
	if (!timeout) fail(1);
	u32 result = REG32(0x04000120);
	REG16(0x04000128) = 0x100B;
	if (REG16(0x04000128) & 4) fail(2);
	REG16(0x04000128) = 0x1003;
	return result;
}
static u32 response[32];
static unsigned command(unsigned cmd, unsigned n, const u32* args) {
	if (spi(0x99660000 | (n << 8) | cmd) != 0x80000000) fail(3);
	for (unsigned i = 0; i < n; ++i) if (spi(args[i]) != 0x80000000) fail(4);
	u32 header = spi(0x80000000);
	if ((header & 0xFFFF00FF) != (0x99660080 | cmd)) fail(0x100 | cmd);
	unsigned size = (header >> 8) & 255;
	if (size > 32) fail(5);
	for (unsigned i = 0; i < size; ++i) response[i] = spi(0x80000000);
	return size;
}
void rfu_main(void) {
	REG16(0x04000208) = 0;
	for (unsigned i = 0; i < 4; ++i) STATUS[i] = 0;
	REG16(0x04000134) = 0x8022;
	REG16(0x04000134) = 0;
	const u32 hello[] = {0x7FFF494E,0xFFFF494E,0xB6B1494E,0xB6B1544E,0xABB1544E,0xABB14E45,0xB1BA4E45,0xB1BA4F44,0xB0BB4F44,0xB0BB8001};
	for (unsigned i = 0; i < 10; ++i) spi(hello[i]);
	command(0x10, 0, 0);
	command(0x12, 0, 0);
	if (response[0] != 0x00830117) fail(6);
	u32 config = 0x003C0420;
	command(0x17, 1, &config);
	STATUS[0] = 1;
#if ROLE == 0
	u32 broadcast[] = {0xCAFE,1,2,3,4,5};
	command(0x16, 6, broadcast);
	command(0x19, 0, 0);
	while (!command(0x1A, 0, 0)) {}
	STATUS[0] = 2;
	for (;;) {
		u32 packet[] = {4, ++STATUS[2]};
		command(0x24, 2, packet);
		command(0x26, 0, 0);
		if (response[0]) {
			if (response[0] != (4 << 8) || !response[1]) fail(7);
			++STATUS[1];
		}
#else
	command(0x1C, 0, 0);
	while (!command(0x1D, 0, 0)) {}
	u32 host = response[0] & 65535;
	command(0x1E, 0, 0);
	command(0x1F, 1, &host);
	do { command(0x20, 0, 0); } while (response[0] & 0x01000000);
	unsigned slot = (response[0] >> 16) & 3;
	command(0x21, 0, 0);
	STATUS[0] = 2;
	for (;;) {
		u32 packet[] = {4 << (8 + slot * 5), ++STATUS[2]};
		command(0x24, 2, packet);
		command(0x26, 0, 0);
		if (response[0]) {
			if (response[0] != 4 || !response[1]) fail(8);
			++STATUS[1];
		}
#endif
		if (STATUS[1]) {
			STATUS[0] = 3;
			REG16(0x04000000) = 0x0403;
			REG16(0x06000000) = 31 << 5;
		}
		/* Leave radio time for the other independent emulation thread. */
		for (volatile unsigned wait = 0; wait < 10000; ++wait) {}
	}
}
