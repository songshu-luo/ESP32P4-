/*
 * 运行日志环形缓冲（诊断日志卡 / /api/v1/logs / SD 落盘）
 *
 * 目的：把最近若干条 ESP_LOG 留在内存里，设置页可以直接显示，
 * 现场没有串口时也能看到「刚才哪一步失败」。
 *
 * 用法约束：
 *   - log_ring_init() 必须在其它模块初始化**之前**调用，否则会漏掉
 *     启动早期最关键的几条日志（板级信息、屏驱初始化）；
 *   - 钩子内部调用的是保存下来的原始 vprintf，串口输出保持原样；
 *   - 环形缓冲固定 64 行 × 200 字节（静态 12.8 KB），不占堆。
 *
 * 增量读取：每条入环的行都会拿到一个 32 位单调递增的序号（不受环形
 * 覆盖影响）。落盘任务用 log_ring_snapshot_since() 只取自己上次读到的
 * 位置之后的新行，避免每秒全量拷贝。
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* 环形缓冲容量：64 行 × 200 字节，静态分配（D01）。
 * 放在头文件里是让 /api/v1/logs 的 n 上限与落盘任务共用同一个常量。 */
#define LOG_RING_LINES      (64)
#define LOG_RING_LINE_LEN   (200)

/**
 * @brief 安装日志钩子（幂等，重复调用无副作用）
 *
 * 必须在其它初始化之前调用。安装后每条 ESP_LOG 会同时：
 *   1. 原样输出到串口；
 *   2. 按行切分后进入 64 行环形缓冲。
 */
void log_ring_init(void);

/**
 * @brief 当前环形缓冲里已有的行数（0 表示确实还没有日志）
 *
 * 只读计数、不加锁，供 UI 区分「没有日志」和「这一拍 snapshot 拿锁失败」。
 */
size_t log_ring_count(void);

/**
 * @brief 取最近 max_lines 行日志（最新一行在最后，行间用 '\n' 分隔）
 *
 * @param out       输出缓冲，调用方负责提供
 * @param out_len   缓冲大小；放不下的行会被舍弃，不会写出越界
 * @param max_lines 最多取几行（内部再按 LOG_RING_LINES 截断）
 *
 * @return 实际写入的行数（不是字节数）；0 表示没有日志
 */
size_t log_ring_snapshot(char *out, size_t out_len, int max_lines);

/**
 * @brief 自 *seq_io 之后新增的行（最新在最后），并把 *seq_io 推进到已取出的位置
 *
 * 只取出「已消费位置之后」的行；如果这期间环形缓冲已经被覆盖，会把
 * *seq_io 直接推到最旧的可读位置，缺口由调用方用推进量减去实际行数
 * 自行统计。取锁超时为 0，绝不在日志钩子或 UI 线程上等待。
 *
 * @param seq_io    读到的序号（输入输出）；首次调用传 0
 * @param out       输出缓冲
 * @param out_len   缓冲大小
 * @param max_lines 最多取几行（内部再按 LOG_RING_LINES 截断）
 *
 * @return 实际写入的行数；0 表示没有新日志或这一拍没拿到锁
 */
size_t log_ring_snapshot_since(uint32_t *seq_io, char *out, size_t out_len, int max_lines);

/** @brief 开机以来累计写入过环的行数（32 位单调递增，不受环形覆盖影响） */
uint32_t log_ring_total(void);