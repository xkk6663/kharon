/*
 * cloud_rpc.h —— 公网 MQTT 运维 RPC（L2）
 *
 * 只为 cloud_mqtt 服务：输入一条 ops 请求 JSON，输出一条 opsresp JSON。
 * 不认识的 op 会明确回错，不做前缀匹配、不做任意命令转发。
 */
#ifndef CLOUD_RPC_H_
#define CLOUD_RPC_H_

#include <stddef.h>

int cloud_rpc_handle(const char *payload, size_t len, char *out, size_t out_n);

#endif /* CLOUD_RPC_H_ */
