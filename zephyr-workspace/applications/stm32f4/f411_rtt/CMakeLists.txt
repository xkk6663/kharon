cmake_minimum_required(VERSION 3.20.0)
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(f411_rtt)

target_sources(app PRIVATE src/main.c)

# 版本号的唯一来源是本目录下的 VERSION 文件：Zephyr 在 find_package 时就读它，
# 生成 zephyr/include/generated/zephyr/app_version.h（APP_VERSION_STRING=1.3.0），
# 镜像头（imgtool --version）用的也是同一个数。横幅里再用一次，省得"镜像头一个
# 版本、日志里另一个版本"：改版本只改 VERSION，不用再翻 main.c。
#
# 坑：project(f411_rtt) 没给 VERSION 参数，所以 CMake 的 PROJECT_VERSION 是空串
# （Zephyr 自己的 4.5.99 不会继承过来）。早先用 ${PROJECT_VERSION} 时横幅被编成
# "v (单槽 overwrite)" —— 版本号整个消失，而且编译阶段一声不响。
target_compile_definitions(app PRIVATE FW_VERSION="${APP_VERSION_STRING}")
