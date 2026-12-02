cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(sysmon_bridge)

target_sources(app PRIVATE
	src/main.c
	src/sysmon_proto.c
)

# 协议层不依赖 Zephyr，PC 侧单测直接拿同一份源码编译（见 test/run_host_test.ps1）
target_include_directories(app PRIVATE src)
