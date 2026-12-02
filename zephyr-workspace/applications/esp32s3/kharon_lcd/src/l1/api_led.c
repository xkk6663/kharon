/*
 * api_led —— 局域网侧灯光控制接口（L1）
 *
 * 只做“参数 → led_engine 状态”的翻译，不直接碰 RMT。
 * 网页用 GET query（手机浏览器最省事），MQTT 用 JSON；两者最终都落同一套状态。
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/server.h>
#include <zephyr/net/http/service.h>
#include <zephyr/net/http/status.h>

#include "http_core.h"
#include "led_engine.h"
#include "cloud_mqtt.h"
#include "psram_mem.h"

LOG_MODULE_REGISTER(portal_api_led, LOG_LEVEL_INF);

static char g_led_json[1536] KHARON_PSRAM_BSS;

static bool get_str(const char *src, const char *key, char *dst, size_t len)
{
	size_t got = 0;

	return parse_form_field(src, key, dst, len, &got);
}

static int led_set_handler(struct http_client_ctx *client, enum http_transaction_status status,
			   const struct http_request_ctx *request_ctx,
			   struct http_response_ctx *response_ctx, void *user_data)
{
	ARG_UNUSED(user_data);

	AUTH_GUARD();
	DEV_GUARD();

	if (status == HTTP_SERVER_TRANSACTION_ABORTED) {
		return 0;
	}
	if (status == HTTP_SERVER_REQUEST_DATA_MORE) {
		response_ctx->final_chunk = false;
		return 0;
	}
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	const char *q = (request_ctx && request_ctx->data_len > 0) ?
			(const char *)request_ctx->data : "";
	char s[24];

	if (get_str(q, "power", s, sizeof(s))) {
		led_engine_set_power(s[0] == '1' || s[0] == 't' || s[0] == 'T');
	}
	if (get_str(q, "bright", s, sizeof(s))) {
		led_engine_set_bright(atoi(s));
	}
	if (get_str(q, "mode", s, sizeof(s))) {
		(void)led_engine_set_mode(s);
	}
	if (get_str(q, "speed", s, sizeof(s))) {
		led_engine_set_speed(atoi(s));
	}

	/* 8 颗整串颜色 / 亮度 / 开关 */
	int r = -1, g = -1, b = -1, lvl = -1;
	int pr = -1, pg = -1, pb = -1, pl = -1;

	if (get_str(q, "r", s, sizeof(s))) {
		r = atoi(s);
	}
	if (get_str(q, "g", s, sizeof(s))) {
		g = atoi(s);
	}
	if (get_str(q, "b", s, sizeof(s))) {
		b = atoi(s);
	}
	if (get_str(q, "level", s, sizeof(s))) {
		lvl = atoi(s);
	}

	if (get_str(q, "pixel", s, sizeof(s))) {
		int idx = atoi(s);

		if (get_str(q, "pr", s, sizeof(s))) {
			pr = atoi(s);
		}
		if (get_str(q, "pg", s, sizeof(s))) {
			pg = atoi(s);
		}
		if (get_str(q, "pb", s, sizeof(s))) {
			pb = atoi(s);
		}
		if (get_str(q, "plevel", s, sizeof(s))) {
			pl = atoi(s);
		}
		if (get_str(q, "pon", s, sizeof(s))) {
			(void)led_engine_set_pixel_on(idx, s[0] == '1');
		}
		if (pr >= 0 || pg >= 0 || pb >= 0 || pl >= 0) {
			uint8_t cr = 255, cg = 255, cb = 255;
			int cl = 100;

			led_engine_get_pixel(idx, &cr, &cg, &cb, &cl, NULL);
			(void)led_engine_set_pixel(idx,
						   (uint8_t)(pr >= 0 ? pr : cr),
						   (uint8_t)(pg >= 0 ? pg : cg),
						   (uint8_t)(pb >= 0 ? pb : cb),
						   pl >= 0 ? pl : cl);
		}
	} else {
		if (r >= 0 || g >= 0 || b >= 0) {
			led_engine_set_all_color((uint8_t)(r >= 0 ? r : 0),
						 (uint8_t)(g >= 0 ? g : 0),
						 (uint8_t)(b >= 0 ? b : 0));
		}
		if (lvl >= 0) {
			led_engine_set_all_level(lvl);
		}
	}

	/* IO48 单颗 */
	if (get_str(q, "led48", s, sizeof(s))) {
		if (strcmp(s, "auto") == 0) {
			led_engine_set_led48_auto();
		} else {
			int r48 = 255, g48 = 255, b48 = 255, br48 = 100;
			char v[12];

			if (get_str(q, "r48", v, sizeof(v))) {
				r48 = atoi(v);
			}
			if (get_str(q, "g48", v, sizeof(v))) {
				g48 = atoi(v);
			}
			if (get_str(q, "b48", v, sizeof(v))) {
				b48 = atoi(v);
			}
			if (get_str(q, "bright48", v, sizeof(v))) {
				br48 = atoi(v);
			}
			led_engine_set_led48(strcmp(s, "off") != 0, (uint8_t)r48,
					     (uint8_t)g48, (uint8_t)b48, br48);
		}
	}

	led_engine_state_json(g_led_json, sizeof(g_led_json));
	size_t n = strlen(g_led_json);
	char mq[128];

	if (n + 2 < sizeof(g_led_json)) {
		cloud_mqtt_status_json(mq, sizeof(mq));
		if (mq[0]) {
			snprintf(g_led_json + n, sizeof(g_led_json) - n - 1,
				 ",\"mqtt\":%s}", mq);
		}
	}

	response_ctx->status = HTTP_200_OK;
	response_ctx->headers = json_header;
	response_ctx->header_count = ARRAY_SIZE(json_header);
	response_ctx->body = (const uint8_t *)g_led_json;
	response_ctx->body_len = strlen(g_led_json);
	response_ctx->final_chunk = true;

	return 0;
}

struct http_resource_detail_dynamic led_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_DYNAMIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET) | BIT(HTTP_HEAD),
	},
	.cb = led_set_handler,
};
