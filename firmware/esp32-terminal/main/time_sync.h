#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 屏幕校时：用 windows-main 每帧信封里的 timestamp_utc（UTC 整秒）校准板子时钟。
 *
 * time_sync_note(): 收帧处调用，仅对 device_id == "windows-main" 生效；
 *                   记录"该帧时间 + 到达时刻"，首次收到即自动校准一次。
 * time_sync_apply(): 用最近一次时间源 + 单调时钟补正到"现在"，设置系统时间；
 *                    无时间源返回 false 且不修改时钟。
 * time_sync_has_source(): 是否收到过合法时间源。 */
void time_sync_note(const char *device_id, const char *timestamp_utc, int64_t recv_us);
bool time_sync_apply(void);
bool time_sync_has_source(void);

#ifdef __cplusplus
}
#endif
