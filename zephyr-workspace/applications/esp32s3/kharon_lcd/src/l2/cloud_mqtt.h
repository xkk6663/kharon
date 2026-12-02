/*
 * cloud_mqtt.h —— 公网 MQTT 通道（L2）
 */
#ifndef CLOUD_MQTT_H_
#define CLOUD_MQTT_H_

#include <stdbool.h>
#include <stddef.h>

void cloud_mqtt_start(void);
bool cloud_mqtt_connected(void);
void cloud_mqtt_status_json(char *out, size_t len);
void cloud_mqtt_publish_state(void);
/* 仅 LAN 开发者接口 / 受运维令牌保护的公网 RPC 调用：
 * 写入 NVS kharon/mqtt/user|pass 并触发重连 */
int cloud_mqtt_set_credentials(const char *user, const char *pass);

#endif /* CLOUD_MQTT_H_ */
