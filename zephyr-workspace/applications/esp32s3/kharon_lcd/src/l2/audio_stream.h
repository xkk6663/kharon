/*
 * audio_stream.h —— INMP441 / I2S 单声道 PCM 采集 + PSRAM 环形缓冲 + MQTT 上行
 *
 * 采样格式：16 kHz / 16-bit / mono，云端和网页都按 s16le 解释。
 * 线程：
 *   audio_cap  I2S RX（32-bit stereo 槽）→ 取左声道 → 去直流 → 16-bit → ring
 *   audio_tx   ring 里按 1 KB 取块 → cloud_mqtt_publish_audio()
 *
 * OTA 语义：内部 Flash 写窗口里 PSRAM 可能不可访问，而 ring 在 PSRAM。
 * OTA 进入 recv/verify/ready 时通过 audio_stream_ota_gate(true) 同步置门闩，
 * 采集线程只会在门闩为 false 时碰 ring；写 Flash 前 g_ring_lock 会等
 * 当前一次 ring memcpy 完成。
 */
#ifndef AUDIO_STREAM_H_
#define AUDIO_STREAM_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define AUDIO_STREAM_RATE 16000
#define AUDIO_STREAM_CHANNELS 1

int audio_stream_start(void);

/* OTA 活动门闩：true 进入写 Flash 窗口，false 恢复。实现里会先拿 ring 锁，
 * 保证返回后没有线程还在写 PSRAM ring。 */
void audio_stream_ota_gate(bool active);

/* 给本地 /api/status 或串口调试用；没有启动时返回 false。 */
bool audio_stream_active(void);
void audio_stream_status_json(char *out, size_t len);

#endif /* AUDIO_STREAM_H_ */
