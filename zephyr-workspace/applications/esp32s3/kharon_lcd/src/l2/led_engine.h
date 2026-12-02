/*
 * led_engine.h —— 灯的唯一 owner（L2）
 *
 * 两路硬件：
 *   · IO8  8 颗 WS2812（DT_NODELABEL(led_strip8)，RMT ch1）
 *   · IO48 1 颗板载 WS2812（DT_ALIAS(led_strip)，RMT ch0），同一颗也承担链路状态呼吸
 *
 * 设计约束：
 *   · 只有本模块的渲染线程可以调 led_strip_update_rgb()；
 *     main 的按键、HTTP、MQTT 全部只改这里的状态，避免 25 fps 状态线程
 *     下一帧把网页刚设的颜色覆盖掉。
 *   · IO48 的“自动”模式仍走原来的链路/OTA 状态呼吸，手动模式则固定颜色，
 *     两者互斥，不会出现两个 writer。
 */
#ifndef LED_ENGINE_H_
#define LED_ENGINE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define LED8_COUNT 8

/* 模式名与 JSON/网页里用的字符串一一对应 */
enum led_mode {
	LED_MODE_STATIC = 0,
	LED_MODE_RAINBOW,
	LED_MODE_BREATHE,
	LED_MODE_CHASE,
	LED_MODE_SPARKLE,
	LED_MODE_WAVE,
	LED_MODE_CANDLE,
	LED_MODE_GRADIENT,
	LED_MODE_OFF,
	LED_MODE_COUNT
};

/* 全局控制 */
void led_engine_set_power(bool on);
bool led_engine_get_power(void);
void led_engine_set_bright(int pct);          /* 0..100 */
int  led_engine_get_bright(void);

/* 模式/速度 */
int  led_engine_set_mode(const char *name);   /* 返回 0 / -EINVAL */
const char *led_engine_mode_name(void);
void led_engine_set_speed(int ms);            /* 20..5000 */
int led_engine_get_speed(void);
int led_engine_last_rc(void);

/* 整串颜色：会切回 static 并把 8 颗都打开 */
void led_engine_set_all_color(uint8_t r, uint8_t g, uint8_t b);
void led_engine_set_all_level(int pct);
void led_engine_set_all_on(bool on);

/* 场景预设：warm/sunset/ocean/forest/party/reading/night/off */
int  led_engine_set_preset(const char *name);

/* 单颗：idx 0..7；r/g/b 0..255；level 0..100。
 * 设颜色会切回 static，符合“智能家居单灯调色”的直觉。 */
int  led_engine_set_pixel(int idx, uint8_t r, uint8_t g, uint8_t b, int level);
int  led_engine_set_pixel_on(int idx, bool on);
int  led_engine_set_pixel_level(int idx, int level);
void led_engine_get_pixel(int idx, uint8_t *r, uint8_t *g, uint8_t *b, int *level, bool *on);

/* IO48 单颗：auto=链路状态呼吸；manual=固定颜色；off=灭 */
void led_engine_set_led48_auto(void);
void led_engine_set_led48(bool on, uint8_t r, uint8_t g, uint8_t b, int bright);
void led_engine_led48_test(const char *color, int ms); /* 云端 led_test 兼容入口 */

/* 状态快照。返回写入的字节数；JSON 里不含 MQTT 字段（由接口层拼）。 */
size_t led_engine_state_json(char *out, size_t len);

/* 通用命令入口：网页与 MQTT 共用同一套 key，避免两套语义。
 * 支持的 key 见 docs/led-control.md。返回 0 表示至少命中一个 key。 */
int led_engine_apply_json(const char *json);

#endif /* LED_ENGINE_H_ */
