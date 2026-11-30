/*
 * 运行日志落盘（批次 E）
 *
 * 把 log_ring 里的新日志追加写到 /sdcard/logs/terminal.log，按 512 KB
 * 轮转到 terminal.log.1，重启后继续追加（不清空、不覆盖）。
 *
 * 线程模型：
 *   - 只有一个低优先级任务（1 s / 4096 B / prio 2）做文件 IO，文件句柄
 *     只在该任务里打开和关闭，绝不跨线程；
 *   - 每拍用 log_ring_snapshot_since() 只取增量，不整环拷贝；
 *   - 统计字段由临界区保护，HTTP 线程读到的值最多旧一拍。
 *
 * 容错：
 *   - 卡不在位 / 挂载失败 / fopen 失败只静默重试，首次 WARN，之后每
 *     60 s 最多一条；
 *   - 目录创建最多每 30 s 尝试一次，失败不阻塞日志钩子。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

/** @brief 启动落盘任务（幂等） */
void log_file_init(void);

/**
 * @brief 读取日志文件统计（供 /api/v1/logs 使用）
 *
 * 所有输出参数都可以为 NULL。文件当前没有成功打开时 *mounted = false。
 *
 * @return true 表示模块已初始化且统计有效
 */
bool log_file_get_stats(bool *mounted, uint64_t *bytes,
                        uint32_t *lines_written, uint32_t *dropped);