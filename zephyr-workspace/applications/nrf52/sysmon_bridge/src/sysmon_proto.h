/*
 * sysmon_proto — 96 B 定长帧 + 3 B 分片头的纯 C 实现
 *
 * 这个文件故意不依赖 Zephyr：同一份代码可以在目标板、也可以在 PC 上用
 * gcc/clang 编成单元测试，保证「协议层」上板前就已经被验证过。
 *
 * 帧格式见 docs/zephyr/27-nice-nano-BLE系统资源监视器-可行性与技术方案.md §5.1
 *   [0]    magic 0xA5
 *   [1]    version 0x01
 *   [2..3] seq (uint16 LE)
 *   [4..7] uptime_s (uint32 LE)
 *   [8]    cpu_total_pct (0xFF = n/a)
 *   [9]    core_count (1..8)
 *   [10..17] core_pct[8]
 *   [18..21] mem_used_kb
 *   [22..25] mem_total_kb
 *   [26..29] swap_used_kb
 *   [30]   disk_count (0..4)
 *   [31..46] disk_free_mb[4]
 *   [47..62] disk_total_mb[4]
 *   [63]   proc_top1_pct
 *   [64..75] proc_top1_name (ASCII, 12 B)
 *   [76]   logical_core_count (host hint, 板子忽略)
 *   [77]   physical_core_count (host hint, 板子忽略)
 *   [78..93] reserved (0)
 *   [94..95] crc16
 */

#ifndef SYSMON_PROTO_H_
#define SYSMON_PROTO_H_

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#define SYSMON_MAGIC        0xA5u
#define SYSMON_VERSION      0x01u
#define SYSMON_FRAME_LEN    96
#define SYSMON_FRAG_HDR_LEN 3
#define SYSMON_CRC_OFFSET   94
#define SYSMON_CORE_MAX     8
#define SYSMON_DISK_MAX     4
#define SYSMON_NAME_LEN     12

/* CRC16-CCITT: poly 0x1021, init 0xFFFF, MSB-first, no reflect, xorout 0x0000.
 * 标准用例（"123456789" 走 8 位输入）= 0x29B1，单测里有这条向量。 */
uint16_t sysmon_crc16(const uint8_t *data, size_t len);

/* 把 94 字节内容补上 CRC（调用前字段必须已按上面布局填好） */
void sysmon_frame_seal(uint8_t frame[SYSMON_FRAME_LEN]);

/* 校验 magic / version / CRC；不修改内容 */
bool sysmon_frame_check(const uint8_t frame[SYSMON_FRAME_LEN]);

/* 在缓冲区里找下一个可能的帧起点：返回 magic 位置，找不到返回 len */
size_t sysmon_frame_scan(const uint8_t *buf, size_t len);

/* 分片：payload 最多 len 字节，输出 3 + len 字节（[seq][idx][cnt][chunk...]） */
size_t sysmon_frag_pack(uint8_t frame_seq, uint8_t idx, uint8_t cnt,
			const uint8_t *payload, size_t len, uint8_t *out);

/* 一组分片需要的片数（chunk = ATT_MTU - 3 - 3） */
uint8_t sysmon_frag_count(size_t payload_len, size_t chunk);

#endif /* SYSMON_PROTO_H_ */
