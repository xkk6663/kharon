/* 纯 C 协议层实现，不 include 任何 Zephyr 头文件（见 sysmon_proto.h） */

#include "sysmon_proto.h"

#include <string.h>

uint16_t sysmon_crc16(const uint8_t *data, size_t len)
{
	uint16_t crc = 0xFFFFu;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)((uint16_t)data[i] << 8);
		for (uint8_t bit = 0; bit < 8; bit++) {
			if (crc & 0x8000u) {
				crc = (uint16_t)((crc << 1) ^ 0x1021u);
			} else {
				crc = (uint16_t)(crc << 1);
			}
		}
	}

	return crc;
}

void sysmon_frame_seal(uint8_t frame[SYSMON_FRAME_LEN])
{
	frame[0] = SYSMON_MAGIC;
	frame[1] = SYSMON_VERSION;

	uint16_t crc = sysmon_crc16(frame, SYSMON_CRC_OFFSET);

	frame[SYSMON_CRC_OFFSET + 0] = (uint8_t)(crc & 0xFFu);
	frame[SYSMON_CRC_OFFSET + 1] = (uint8_t)((crc >> 8) & 0xFFu);
}

bool sysmon_frame_check(const uint8_t frame[SYSMON_FRAME_LEN])
{
	if (frame[0] != SYSMON_MAGIC || frame[1] != SYSMON_VERSION) {
		return false;
	}

	uint16_t crc = sysmon_crc16(frame, SYSMON_CRC_OFFSET);
	uint16_t got = (uint16_t)frame[SYSMON_CRC_OFFSET] |
		       (uint16_t)((uint16_t)frame[SYSMON_CRC_OFFSET + 1] << 8);

	return crc == got;
}

size_t sysmon_frame_scan(const uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == SYSMON_MAGIC) {
			return i;
		}
	}

	return len;
}

size_t sysmon_frag_pack(uint8_t frame_seq, uint8_t idx, uint8_t cnt,
			const uint8_t *payload, size_t len, uint8_t *out)
{
	out[0] = frame_seq;
	out[1] = idx;
	out[2] = cnt;
	memcpy(&out[SYSMON_FRAG_HDR_LEN], payload, len);

	return SYSMON_FRAG_HDR_LEN + len;
}

uint8_t sysmon_frag_count(size_t payload_len, size_t chunk)
{
	if (chunk == 0u) {
		return 0u;
	}

	uint8_t n = (uint8_t)((payload_len + chunk - 1u) / chunk);

	return (n == 0u) ? 1u : n;
}
