/*
 * proto_test — 主机侧（MinGW gcc）单元测试，验证与固件同一份 sysmon_proto.c
 *
 * 输出：
 *   CRC=<hex>            "123456789" 的 CRC16
 *   FRAME <hex>          一条固定内容的 96 B 帧（给 Python 对拍）
 * 任何失败以非 0 退出。
 */

#include "sysmon_proto.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void expect(const char *name, int ok)
{
	if (!ok) {
		printf("FAIL %s\n", name);
		failures++;
	}
}

int main(void)
{
	const uint8_t vec[] = "123456789";
	uint16_t crc = sysmon_crc16(vec, 9);

	printf("CRC=%04x\n", crc);
	expect("crc vector 0x29b1", crc == 0x29B1);

	uint8_t frame[SYSMON_FRAME_LEN];

	memset(frame, 0, sizeof(frame));
	/* 与 host/selftest.py 里 python_frame 的入参完全一致 */
	frame[2] = 0x34;
	frame[3] = 0x12;
	frame[4] = 0x04;
	frame[5] = 0x03;
	frame[6] = 0x02;
	frame[7] = 0x01;
	frame[8] = 55;
	frame[9] = 4;
	frame[10] = 1;
	frame[11] = 2;
	frame[12] = 3;
	frame[13] = 4;
	frame[18] = 0x44;
	frame[19] = 0x33;
	frame[20] = 0x22;
	frame[21] = 0x11;
	frame[22] = 0x88;
	frame[23] = 0x77;
	frame[24] = 0x66;
	frame[25] = 0x55;
	frame[30] = 2;
	frame[31] = 0x0A; /* disk_free[0] */
	frame[35] = 0x0C; /* disk_free[1] */
	frame[47] = 0x0B; /* disk_total[0] */
	frame[51] = 0x0D; /* disk_total[1] */
	frame[63] = 77;
	memcpy(&frame[64], "abcdefghijkl", 12);

	sysmon_frame_seal(frame);
	expect("sealed frame valid", sysmon_frame_check(frame));

	printf("FRAME ");
	for (int i = 0; i < SYSMON_FRAME_LEN; i++) {
		printf("%02x", frame[i]);
	}
	printf("\n");

	frame[20] ^= 0xFF;
	expect("tampered rejected", !sysmon_frame_check(frame));
	frame[20] ^= 0xFF;

	frame[1] = 0x02;
	expect("bad version rejected", !sysmon_frame_check(frame));
	frame[1] = SYSMON_VERSION;

	expect("frag count mtu23", sysmon_frag_count(96, 17) == 6);
	expect("frag count mtu185", sysmon_frag_count(96, 179) == 1);

	uint8_t out[8];

	sysmon_frag_pack(0x5A, 2, 6, (const uint8_t *)"abc", 3, out);
	expect("frag header", out[0] == 0x5A && out[1] == 2 && out[2] == 6 && out[3] == 'a');

	printf(failures ? "FAILURES=%d\n" : "ALL OK\n", failures);

	return failures ? 1 : 0;
}
